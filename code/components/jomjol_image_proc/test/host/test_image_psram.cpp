// Host tests of the shared PSRAM region (jomjol_helper/psram.cpp) and of CImageBasis' buffer ownership through a
// simulated reading round: the "TakeImage" claim with the picture decoded by stb (STBI_MALLOC / STBI_FREE into
// psram.cpp) into the region and its CImageBasis deleted, the alignment's "tmpImage" claim and release (also a second
// tmpImage whose claim fails, a marker template loaded while it is held, a picture too large for the region), the
// tensor arena / model claim, and images loaded from a file. The fake heap_caps_* count every allocation and free:
// a free of a pointer the heap never gave out (e.g. one inside the region) or a leak fails the test.
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "CImageBasis.h"
#include "ClassLogFile.h"
#include "Helper.h"
#include "psram.h"
#include "server_ota.h"
#include "../../include/defines.h"

#include "freertos/task.h"

static int failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            failures++;                                                                \
        }                                                                              \
    } while (0)

// ---- fakes --------------------------------------------------------------------------------------------------------

// The PSRAM heap: every live allocation with its size
static std::map<void *, size_t> live;
static int alloc_count = 0;
static int free_count = 0;
static int foreign_frees = 0; // frees of a pointer the heap did not give out (or gave out and took back already)

void *heap_caps_malloc(size_t size, uint32_t)
{
    void *p = malloc(size ? size : 1);
    if (p != NULL) {
        live[p] = size;
        alloc_count++;
    }
    return p;
}

void *heap_caps_calloc(size_t n, size_t size, uint32_t caps)
{
    void *p = heap_caps_malloc(n * size, caps);
    if (p != NULL) {
        memset(p, 0, n * size);
    }
    return p;
}

void *heap_caps_realloc(void *ptr, size_t size, uint32_t caps)
{
    if (ptr == NULL) {
        return heap_caps_malloc(size, caps);
    }
    if (live.find(ptr) == live.end()) {
        foreign_frees++;
        return NULL;
    }
    void *p = realloc(ptr, size ? size : 1);
    if (p != NULL) {
        live.erase(ptr);
        live[p] = size;
    }
    return p;
}

void heap_caps_free(void *ptr)
{
    if (ptr == NULL) {
        return;
    }
    auto it = live.find(ptr);
    if (it == live.end()) {
        fprintf(stderr, "heap_caps_free(%p): not from the heap (or freed already)\n", ptr);
        foreign_frees++;
        return; // never handed to free(): it may be inside the region
    }
    live.erase(it);
    free_count++;
    free(ptr);
}

ClassLogFile LogFile;

void ClassLogFile::WriteToFile(esp_log_level_t level, std::string tag, std::string message)
{
    if ((level == ESP_LOG_ERROR) || (level == ESP_LOG_WARN)) {
        lines.push_back(std::string(level == ESP_LOG_ERROR ? "E " : "W ") + tag + ": " + message);
    }
}

void ClassLogFile::WriteHeapInfo(std::string) {}

static int reboots = 0;
void doReboot() { reboots++; }

std::size_t file_size(const std::string &file_name)
{
    struct stat st;
    return (stat(file_name.c_str(), &st) == 0) ? (std::size_t)st.st_size : 0;
}

std::string getFileType(std::string filename)
{
    const size_t dot = filename.rfind('.');
    return (dot == std::string::npos) ? "" : filename.substr(dot + 1);
}

esp_err_t httpd_resp_send_chunk(httpd_req_t *, const char *, ssize_t) { return ESP_OK; }

static int task_a = 0, task_b = 0; // two task "handles"
static TaskHandle_t current_task = &task_a;
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return current_task; }
void vTaskDelay(TickType_t) {}

// ---- helpers ------------------------------------------------------------------------------------------------------

static void append_bytes(void *context, void *data, int size)
{
    std::vector<uint8_t> *v = (std::vector<uint8_t> *)context;
    v->insert(v->end(), (uint8_t *)data, (uint8_t *)data + size);
}

// A w x h RGB JPEG in memory (a busy pattern, so the decoder works on real data). stb's writer allocates with malloc
// (STBIW_MALLOC), not through the counted heap.
static std::vector<uint8_t> make_jpeg(int w, int h, int quality = 90)
{
    std::vector<uint8_t> rgb((size_t)w * h * 3);
    for (size_t i = 0; i < rgb.size(); i++) {
        rgb[i] = (uint8_t)((i * 7) ^ (i >> 5));
    }
    std::vector<uint8_t> jpg;
    // stb's writer: quality above 90 writes 4:4:4 (no chroma subsampling), 90 and below 4:2:0
    stbi_write_jpg_to_func(append_bytes, &jpg, w, h, 3, rgb.data(), quality);
    return jpg;
}

static std::string write_jpeg_file(int w, int h)
{
    const std::vector<uint8_t> jpg = make_jpeg(w, h);
    char path[] = "/tmp/test_image_psram_XXXXXX";
    const int fd = mkstemp(path);
    CHECK(fd >= 0);
    CHECK(write(fd, jpg.data(), jpg.size()) == (ssize_t)jpg.size());
    close(fd);
    return path;
}

static uint8_t *region_start = NULL;

static bool in_region(const void *p)
{
    const size_t size = psram_shared_region_size();
    return (region_start != NULL) && ((const uint8_t *)p >= region_start) && ((const uint8_t *)p < region_start + size);
}

// The region is free: a "TakeImage" claim succeeds (and is given back)
static bool region_free(void)
{
    std::string user;
    if (!psram_init_shared_memory_for_take_image_step(&user)) {
        return false;
    }
    psram_deinit_shared_memory_for_take_image_step();
    return true;
}

static std::string region_user(void)
{
    std::string user;
    if (psram_init_shared_memory_for_take_image_step(&user)) {
        psram_deinit_shared_memory_for_take_image_step();
        return "";
    }
    return user;
}

// ---- tests --------------------------------------------------------------------------------------------------------

static void test_without_region(void)
{
    CHECK(psram_shared_region_size() == 0);
    std::string user = "x";
    CHECK(!psram_init_shared_memory_for_take_image_step(&user));
    CHECK(user.empty()); // "" = not reserved
    CHECK(psram_reserve_shared_tmp_image_memory(100) == NULL);
    CHECK(psram_get_shared_tensor_arena_memory() == NULL);
    CHECK(psram_get_shared_model_memory() == NULL);
    // No claim: a large STBI buffer comes from the heap
    const int before = (int)live.size();
    void *p = psram_reserve_shared_stbi_memory(200000);
    CHECK(p != NULL);
    CHECK((int)live.size() == before + 1);
    psram_free_shared_stbi_memory(p);
    CHECK((int)live.size() == before);
}

static void test_reserve_region(void)
{
    CHECK(reserve_psram_shared_region());
    CHECK(psram_shared_region_size() == (size_t)(TENSOR_ARENA_SIZE) + (size_t)(MAX_MODEL_SIZE));
    CHECK(live.size() == 1);
    region_start = (uint8_t *)live.begin()->first;
    CHECK(region_free());
}

// The capture of a round: the JPEG decoded into the region under the "TakeImage" claim, copied into the raw image,
// the decoded image deleted (nothing of the region given to the heap), the claim given back
static void test_take_image_round(CImageBasis *rawImage)
{
    const std::vector<uint8_t> jpg = make_jpeg(640, 480);
    const size_t heap_before = live.size();
    const int frees_before = free_count;

    std::string user;
    CHECK(psram_init_shared_memory_for_take_image_step(&user));

    // A second claim (another cutref, a round) fails while this one is held, and names it
    std::string other;
    CHECK(!psram_init_shared_memory_for_take_image_step(&other));
    CHECK(other == "TakeImage");

    CImageBasis *zw = new CImageBasis("zwImage");
    CHECK(zw->LoadFromMemory((stbi_uc *)jpg.data(), (int)jpg.size(), false));
    CHECK(zw->ImageOkay());
    CHECK(zw->width == 640 && zw->height == 480 && zw->channels == 3);
    CHECK(in_region(zw->rgb_image)); // the decoded picture is in the region
    CHECK(zw->getMemsize() == 640 * 480 * 3);
    // The decoder's own buffers went back: what it took from the heap (small ones) it gave back
    CHECK(live.size() == heap_before);

    memcpy(rawImage->rgb_image, zw->rgb_image, 640 * 480 * 3);
    delete zw; // nothing of the region is freed (a heap free of it would count as foreign)
    CHECK(live.size() == heap_before);
    CHECK(foreign_frees == 0);

    psram_deinit_shared_memory_for_take_image_step();
    CHECK(region_free());

    // A deinit without the claim (never called so, but harmless): nothing given back, logged
    LogFile.lines.clear();
    psram_deinit_shared_memory_for_take_image_step();
    CHECK(!LogFile.lines.empty());
    CHECK(region_free());
    CHECK(free_count >= frees_before);
}

// A large STBI buffer goes into the region only for the task that holds the "TakeImage" claim
static void test_stbi_only_for_take_image_owner(void)
{
    CHECK(psram_init_shared_memory_for_take_image_step(NULL));

    current_task = &task_b; // e.g. an httpd handler while the flow task holds the claim
    void *other = psram_reserve_shared_stbi_memory(200000);
    CHECK(other != NULL);
    CHECK(!in_region(other));
    psram_free_shared_stbi_memory(other);
    current_task = &task_a;

    void *mine = psram_reserve_shared_stbi_memory(200000);
    CHECK(in_region(mine));
    CHECK(mine == region_start); // the first under this claim: the start
    void *mine2 = psram_reserve_shared_stbi_memory(100000);
    CHECK(mine2 == region_start + 200000);
    // Too large for the rest: NULL, and the counter does not move
    const size_t rest = psram_shared_region_size() - 300000;
    CHECK(psram_reserve_shared_stbi_memory(rest + 1) == NULL);
    void *last = psram_reserve_shared_stbi_memory(rest);
    CHECK(last == region_start + 300000);
    CHECK(psram_reserve_shared_stbi_memory(100000) == NULL); // full
    // Small buffers: always the heap
    void *small = psram_reserve_shared_stbi_memory(1000);
    CHECK(small != NULL && !in_region(small));
    psram_free_shared_stbi_memory(small);
    // Frees inside the region (also its last byte) never reach the heap
    psram_free_shared_stbi_memory(mine);
    psram_free_shared_stbi_memory(mine2);
    psram_free_shared_stbi_memory(region_start + psram_shared_region_size() - 1);
    CHECK(foreign_frees == 0);

    psram_deinit_shared_memory_for_take_image_step();

    // A new claim starts again at the start of the region
    CHECK(psram_init_shared_memory_for_take_image_step(NULL));
    void *again = psram_reserve_shared_stbi_memory(200000);
    CHECK(again == region_start);
    psram_deinit_shared_memory_for_take_image_step();

    // No claim at all: the heap
    void *unclaimed = psram_reserve_shared_stbi_memory(200000);
    CHECK(unclaimed != NULL && !in_region(unclaimed));
    psram_free_shared_stbi_memory(unclaimed);
}

// The alignment: tmpImage (a copy of the raw image) in the region, claimed for "Aligning"
static void test_tmp_image(CImageBasis *rawImage, const std::string &marker_file)
{
    const size_t heap_before = live.size();

    CImageBasis *tmp = new CImageBasis("tmpImage", rawImage);
    CHECK(tmp->ImageOkay());
    CHECK(tmp->rgb_image == region_start);
    CHECK(memcmp(tmp->rgb_image, rawImage->rgb_image, 640 * 480 * 3) == 0);
    CHECK(region_user() == "Aligning");
    CHECK(live.size() == heap_before); // no heap buffer

    // A second tmpImage while the region is held: no buffer, no claim; deleting it does not give back the first's
    CImageBasis *tmp2 = new CImageBasis("tmpImage", rawImage);
    CHECK(!tmp2->ImageOkay());
    CHECK(tmp2->getMemsize() == 0);
    delete tmp2;
    CHECK(region_user() == "Aligning");

    // The tensor arena / model claims fail while it is held, and their free leaves it alone
    CHECK(psram_get_shared_tensor_arena_memory() == NULL);
    CHECK(psram_get_shared_model_memory() == NULL);
    LogFile.lines.clear();
    psram_free_shared_tensor_arena_and_model_memory(); // (CTfLiteClass no longer calls it without a claim)
    CHECK(!LogFile.lines.empty());
    CHECK(region_user() == "Aligning");

    // A marker template loaded while "Aligning" holds the region (CFindTemplate: stbi_load): even a large one comes
    // from the heap, never over the tmpImage at the start of the region
    tmp->rgb_image[0] = 0x5a;
    tmp->rgb_image[640 * 480 * 3 - 1] = 0xa5;
    const std::vector<uint8_t> before(tmp->rgb_image, tmp->rgb_image + 640 * 480 * 3);
    int w = 0, h = 0, bpp = 0;
    uint8_t *tpl = stbi_load(marker_file.c_str(), &w, &h, &bpp, 3);
    CHECK(tpl != NULL);
    CHECK(w == 200 && h == 200);
    CHECK(!in_region(tpl));
    CHECK(memcmp(before.data(), tmp->rgb_image, before.size()) == 0); // the tmpImage is untouched
    stbi_image_free(tpl);
    CHECK(live.size() == heap_before);

    delete tmp; // gives the region back
    CHECK(region_free());
    CHECK(live.size() == heap_before);
    CHECK(foreign_frees == 0);

    // A copy of an image without a buffer: nothing claimed, no buffer
    CImageBasis empty("empty");
    CImageBasis *tmp3 = new CImageBasis("tmpImage", &empty);
    CHECK(!tmp3->ImageOkay());
    delete tmp3;
    CHECK(region_free());

    // A heap copy (any other name) is freed by its destructor
    CImageBasis *copy = new CImageBasis("alg_roi", rawImage);
    CHECK(copy->ImageOkay() && !in_region(copy->rgb_image));
    CHECK(live.size() == heap_before + 1);
    delete copy;
    CHECK(live.size() == heap_before);
}

// A picture larger than the region: the tmpImage gets no buffer, nothing is claimed or written past the region's end
static void test_tmp_image_too_large(void)
{
    CImageBasis big("big");
    big.CreateEmptyImage(1600, 1200, 3); // 5760000 bytes, above the region
    CHECK(big.ImageOkay());
    CHECK((size_t)big.getMemsize() > psram_shared_region_size());
    LogFile.lines.clear();
    CImageBasis *tmp = new CImageBasis("tmpImage", &big);
    CHECK(!tmp->ImageOkay());
    CHECK(!LogFile.lines.empty());
    delete tmp;
    CHECK(region_free());
    // Exactly the region's size still fits
    void *p = psram_reserve_shared_tmp_image_memory(psram_shared_region_size());
    CHECK(p == region_start);
    CHECK(psram_reserve_shared_tmp_image_memory(psram_shared_region_size() + 1) == NULL);
    psram_free_shared_temp_image_memory();
    CHECK(region_free());
}

// The digitization: tensor arena and model, claimed by one task (CTfLiteClass), given back once
static void test_tensor_and_model(void)
{
    uint8_t *arena = (uint8_t *)psram_get_shared_tensor_arena_memory();
    CHECK(arena == region_start);
    // Another task cannot take the model part of this claim
    current_task = &task_b;
    CHECK(psram_get_shared_model_memory() == NULL);
    current_task = &task_a;
    uint8_t *model = (uint8_t *)psram_get_shared_model_memory();
    CHECK(model == region_start + TENSOR_ARENA_SIZE);
    CHECK(region_user() == "Digitization_Model");
    // A tmpImage or STBI decode cannot get the region meanwhile
    CHECK(psram_reserve_shared_tmp_image_memory(100) == NULL);
    psram_free_shared_tensor_arena_and_model_memory();
    CHECK(region_free());

    // A free of a "TakeImage" claim by the tensor / model free is refused
    CHECK(psram_init_shared_memory_for_take_image_step(NULL));
    psram_free_shared_tensor_arena_and_model_memory();
    psram_free_shared_temp_image_memory();
    CHECK(region_user() == "TakeImage");
    psram_deinit_shared_memory_for_take_image_step();
    CHECK(region_free());
}

// Images from a file (stbi_load) and buffers replaced: each freed once with the allocator it came from
static void test_image_buffers(const std::string &marker_file)
{
    const size_t heap_before = live.size();
    {
        CImageBasis f("file", marker_file); // no claim: the heap
        CHECK(f.ImageOkay() && !in_region(f.rgb_image));
        CHECK(f.getMemsize() == 200 * 200 * 3);
        CHECK(live.size() == heap_before + 1);
    }
    CHECK(live.size() == heap_before);

    // Under the "TakeImage" claim (cutref): a large one in the region, freed by nobody
    CHECK(psram_init_shared_memory_for_take_image_step(NULL));
    {
        CImageBasis f("cutref", marker_file);
        CHECK(f.ImageOkay() && in_region(f.rgb_image));
        CHECK(live.size() == heap_before);
    }
    psram_deinit_shared_memory_for_take_image_step();
    CHECK(live.size() == heap_before);

    // LoadFromMemory over an empty image's heap buffer: that one freed, the decoded one freed by the destructor
    {
        const std::vector<uint8_t> jpg = make_jpeg(64, 48);
        CImageBasis img("img");
        img.CreateEmptyImage(32, 32, 3);
        CHECK(live.size() == heap_before + 1);
        CHECK(img.LoadFromMemory((stbi_uc *)jpg.data(), (int)jpg.size(), false));
        CHECK(img.width == 64 && img.height == 48);
        CHECK(live.size() == heap_before + 1);
        img.Resize(32, 24); // a new heap buffer, the decoded one freed
        CHECK(img.width == 32 && img.height == 24);
        CHECK(live.size() == heap_before + 1);
    }
    CHECK(live.size() == heap_before);

    // An external buffer stays its owner's; SetIndepended() takes it over (a heap buffer)
    {
        uint8_t *buf = (uint8_t *)heap_caps_malloc(10 * 10 * 3, MALLOC_CAP_SPIRAM);
        {
            CImageBasis ext("ext", buf, 3, 10, 10, 3);
        }
        CHECK(live.find(buf) != live.end());
        CImageBasis *own = new CImageBasis("own", buf, 3, 10, 10, 3);
        own->SetIndepended();
        delete own;
        CHECK(live.find(buf) == live.end());
    }
    CHECK(live.size() == heap_before);

    // A decode that fails: no buffer, no reboot (rebootOnFailure false), nothing leaked
    {
        uint8_t garbage[64] = {0};
        CImageBasis bad("bad");
        CHECK(!bad.LoadFromMemory(garbage, sizeof(garbage), false));
        CHECK(!bad.ImageOkay());
    }
    CHECK(live.size() == heap_before);
    CHECK(reboots == 0);
}

// psram_take_image_region_bytes(): what a round's picture needs of the region (its decode, then the tmpImage)
static void test_take_image_region_bytes(void)
{
    const uint64_t region = psram_shared_region_size();
    CHECK(region == 2182348); // TENSOR_ARENA_SIZE + MAX_MODEL_SIZE
    // VGA: 3 planes of 640 x 480 (+ 15 each) + the RGB output 921600 (+ 1) + 256 bytes of slack
    CHECK(psram_take_image_region_bytes(640, 480) == 3 * (640 * 480 + 15) + 640 * 480 * 3 + 1 + 256);
    CHECK(psram_take_image_region_bytes(640, 480) == 1843502);
    CHECK(psram_take_image_region_bytes(640, 480) <= region);
    // Smaller sizes fit, SVGA and up do not
    CHECK(psram_take_image_region_bytes(320, 240) <= region);
    CHECK(psram_take_image_region_bytes(400, 296) <= region);
    CHECK(psram_take_image_region_bytes(800, 600) == 3 * (800 * 608 + 15) + 800 * 600 * 3 + 1 + 256); // 600 -> 608
    CHECK(psram_take_image_region_bytes(800, 600) == 2899502);
    CHECK(psram_take_image_region_bytes(800, 600) > region);
    CHECK(psram_take_image_region_bytes(1024, 768) > region);
    CHECK(psram_take_image_region_bytes(1600, 1200) > region);
    // Never below the tmpImage (w * h * 3); nothing for no size
    CHECK(psram_take_image_region_bytes(17, 1) >= 17 * 1 * 3);
    CHECK(psram_take_image_region_bytes(0, 480) == 0);
    CHECK(psram_take_image_region_bytes(640, -1) == 0);
    // No overflow for the largest JPEG size, nor for absurd sizes up to INT_MAX (UINT64_MAX: fits no region)
    CHECK(psram_take_image_region_bytes(65535, 65535) > region);
    CHECK(psram_take_image_region_bytes(65535, 65535) < UINT64_MAX);
    CHECK(psram_take_image_region_bytes(65536, 1) == UINT64_MAX);
    CHECK(psram_take_image_region_bytes(1, 65536) == UINT64_MAX);
    CHECK(psram_take_image_region_bytes(INT_MAX, INT_MAX) == UINT64_MAX);
    CHECK(psram_take_image_region_bytes(INT_MAX - 1, 480) == UINT64_MAX);
    CHECK(psram_take_image_region_bytes(640, INT_MAX) == UINT64_MAX);
    CHECK(psram_take_image_region_bytes(INT_MAX, INT_MAX) > region);

    // The real decode under a "TakeImage" claim uses no more of the region than the bound (4:4:4 and 4:2:0, sizes
    // that are not multiples of 8 or 16). What it used: the next large buffer's offset in the region
    struct { int w, h, quality; } cases[] = {
        {640, 480, 95}, {640, 480, 90}, {641, 479, 95}, {633, 471, 50}, {400, 296, 100}, {320, 240, 95},
    };
    for (const auto &c : cases) {
        const std::vector<uint8_t> jpg = make_jpeg(c.w, c.h, c.quality);
        CHECK(psram_init_shared_memory_for_take_image_step(NULL));
        CImageBasis *zw = new CImageBasis("zwImage");
        CHECK(zw->LoadFromMemory((stbi_uc *)jpg.data(), (int)jpg.size(), false));
        CHECK(zw->width == c.w && zw->height == c.h);
        CHECK(in_region(zw->rgb_image));
        void *next = psram_reserve_shared_stbi_memory(100000);
        CHECK(next != NULL && in_region(next));
        const uint64_t used = (uint64_t)((uint8_t *)next - region_start);
        const uint64_t bound = psram_take_image_region_bytes(c.w, c.h);
        if (used > bound) {
            fprintf(stderr, "decode %dx%d q%d used %llu bytes of the region, bound %llu\n", c.w, c.h, c.quality,
                    (unsigned long long)used, (unsigned long long)bound);
        }
        CHECK(used <= bound);
        // 4:4:4 at a multiple of 16 with planes of 100000 bytes or more (smaller ones come from the heap): the bound is
        // exact but for the slack
        if ((c.quality > 90) && (c.w % 16 == 0) && (c.h % 16 == 0) && (c.w * c.h >= 100000)) {
            CHECK(used + 256 == bound);
        }
        CHECK(used >= (uint64_t)c.w * c.h * 3); // at least the output
        psram_free_shared_stbi_memory(next);
        delete zw;
        psram_deinit_shared_memory_for_take_image_step();
        CHECK(region_free());
    }
    CHECK(foreign_frees == 0);
}

// The holder's detail: a claim made by an /editflow task names it to a claim that fails
static void test_holder_detail(void)
{
    CHECK(psram_init_shared_memory_for_take_image_step(NULL, "cutref"));
    std::string other;
    CHECK(!psram_init_shared_memory_for_take_image_step(&other));
    CHECK(other == "TakeImage (cutref)");
    CHECK(psram_reserve_shared_tmp_image_memory(100) == NULL);
    psram_deinit_shared_memory_for_take_image_step();
    CHECK(region_free());
    // The next claim without a detail reports none
    CHECK(psram_init_shared_memory_for_take_image_step(NULL));
    CHECK(!psram_init_shared_memory_for_take_image_step(&other));
    CHECK(other == "TakeImage");
    psram_deinit_shared_memory_for_take_image_step();
    CHECK(region_free());
}

// A setup page's alignment test: the region held for the whole step, the step's own tmpImage inside the hold
static void test_setup_alignment_hold(CImageBasis *rawImage)
{
    const size_t heap_before = live.size();
    std::string user;
    CHECK(psram_claim_shared_region_for_setup_alignment(&user));
    CHECK(region_user() == PSRAM_SETUP_ALIGNMENT_HOLDER); // a round's TakeImage claim fails and names it

    // Another task's claim of the hold fails, also its tmpImage
    current_task = &task_b;
    std::string other;
    CHECK(!psram_claim_shared_region_for_setup_alignment(&other));
    CHECK(other == PSRAM_SETUP_ALIGNMENT_HOLDER);
    CHECK(psram_reserve_shared_tmp_image_memory(100) == NULL);
    LogFile.lines.clear();
    psram_release_shared_region_for_setup_alignment(); // not its hold: refused, logged
    CHECK(!LogFile.lines.empty());
    current_task = &task_a;
    CHECK(region_user() == PSRAM_SETUP_ALIGNMENT_HOLDER);

    // The step's tmpImage (same task) inside the hold; a second one meanwhile gets nothing
    for (int i = 0; i < 2; i++) { // the step may run twice under one hold
        CImageBasis *tmp = new CImageBasis("tmpImage", rawImage);
        CHECK(tmp->ImageOkay());
        CHECK(tmp->rgb_image == region_start);
        CImageBasis *tmp2 = new CImageBasis("tmpImage", rawImage);
        CHECK(!tmp2->ImageOkay());
        delete tmp2;
        // The tensor / TakeImage releases leave the hold alone
        psram_deinit_shared_memory_for_take_image_step();
        psram_free_shared_tensor_arena_and_model_memory();
        delete tmp; // back to the hold, which stays
        CHECK(region_user() == PSRAM_SETUP_ALIGNMENT_HOLDER);
    }
    // A large STBI buffer meanwhile (a marker template): the heap
    void *p = psram_reserve_shared_stbi_memory(200000);
    CHECK(p != NULL && !in_region(p));
    psram_free_shared_stbi_memory(p);

    psram_release_shared_region_for_setup_alignment();
    CHECK(region_free());
    // A release without the hold: refused, logged, nothing changed
    LogFile.lines.clear();
    psram_release_shared_region_for_setup_alignment();
    CHECK(!LogFile.lines.empty());
    CHECK(region_free());
    // Outside a hold, the tmpImage claims and gives back the region as before
    CImageBasis *tmp = new CImageBasis("tmpImage", rawImage);
    CHECK(tmp->ImageOkay() && region_user() == "Aligning");
    delete tmp;
    CHECK(region_free());
    CHECK(live.size() == heap_before);
    CHECK(foreign_frees == 0);
}

int main()
{
    test_without_region();
    test_reserve_region();

    CImageBasis *rawImage = new CImageBasis("rawImage");
    rawImage->CreateEmptyImage(640, 480, 3);
    CHECK(rawImage->ImageOkay() && !in_region(rawImage->rgb_image));

    const std::string marker_file = write_jpeg_file(200, 200); // 120000 bytes decoded: a "large" STBI buffer

    // Two rounds: nothing accumulates
    for (int round = 0; round < 2; round++) {
        test_take_image_round(rawImage);
        test_tmp_image(rawImage, marker_file);
        test_tensor_and_model();
    }
    test_stbi_only_for_take_image_owner();
    test_take_image_region_bytes();
    test_holder_detail();
    test_setup_alignment_hold(rawImage);
    test_tmp_image_too_large();
    test_image_buffers(marker_file);

    delete rawImage;
    unlink(marker_file.c_str());

    CHECK(region_free());
    CHECK(live.size() == 1); // only the region (reserved for good at boot)
    CHECK(live.begin()->first == region_start);
    CHECK(foreign_frees == 0);
    CHECK(reboots == 0);

    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("test_image_psram: all checks passed (%d heap allocations, %d frees)\n", alloc_count, free_count);
    return 0;
}
