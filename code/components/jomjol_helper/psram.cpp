#include "ClassLogFile.h"
#include "../../include/defines.h"
#include "psram.h"

#include <atomic>
#include <mutex>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char* TAG = "PSRAM";

using namespace std;


static void *shared_region = NULL;
static uint32_t allocatedBytesForSTBI = 0; // handed out to STBI since the last "TakeImage" claim (guarded by the mutex)

// Size of the shared region (reserve_psram_shared_region())
static const size_t SHARED_REGION_SIZE = (size_t)(TENSOR_ARENA_SIZE) + (size_t)(MAX_MODEL_SIZE);

// Who uses the shared region now ("" = nobody), the task that claimed it and a detail on the claim ("" = none; e.g.
// "cutref" for a "TakeImage" claim made by the /editflow handler, so that a skipped round can name it). Read and
// written by the flow task and by httpd handlers (/editflow?task=cutref, test_take, test_align), so every access goes
// through shared_in_use_mutex: a std::string is not safe to read while another task assigns it. Never log while
// holding the mutex (the log may take its own locks).
static std::string sharedMemoryInUseFor = "";
static std::string sharedMemoryHolderDetail = "";
static TaskHandle_t sharedMemoryOwnerTask = NULL;
// The region is held for a setup page's alignment test (psram_claim_shared_region_for_setup_alignment()): an
// "Aligning" claim kept across the whole step, inside which the step's own tmpImage claim (made by the same task) is
// taken (sharedSetupTmpImageOut) and given back without giving back the hold
static bool sharedSetupHold = false;
static bool sharedSetupTmpImageOut = false;
static std::mutex shared_in_use_mutex;

// The current holder as reported to a caller whose claim failed: "<user>" or "<user> (<detail>)". Mutex held.
static std::string shared_holder_locked(void)
{
    if (sharedMemoryHolderDetail.empty()) {
        return sharedMemoryInUseFor;
    }
    return sharedMemoryInUseFor + " (" + sharedMemoryHolderDetail + ")";
}

// Claims the shared region for new_user (with detail, may be NULL) if it is free, or if its current user is
// also_allowed_from (may be NULL / "") and the claim was made by this task (the tensor arena and the model of one
// CTfLiteClass). Returns true if claimed; otherwise false and *in_use_for (if not NULL) gets the current holder
// (shared_holder_locked()).
static bool shared_claim(const char *new_user, const char *also_allowed_from, std::string *in_use_for,
                         const char *detail = NULL)
{
    const TaskHandle_t me = xTaskGetCurrentTaskHandle();
    std::lock_guard<std::mutex> lock(shared_in_use_mutex);
    if (sharedMemoryInUseFor.empty() ||
        ((also_allowed_from != NULL) && (also_allowed_from[0] != '\0') && (sharedMemoryInUseFor == also_allowed_from) &&
         (sharedMemoryOwnerTask == me))) {
        sharedMemoryInUseFor = new_user;
        sharedMemoryHolderDetail = (detail != NULL) ? detail : "";
        sharedMemoryOwnerTask = me;
        return true;
    }
    if (in_use_for != NULL) {
        *in_use_for = shared_holder_locked();
    }
    return false;
}

// Gives the region back if it is claimed for user (or also_user, may be NULL) and not held for a setup page's
// alignment test (that hold is given back only by psram_release_shared_region_for_setup_alignment()); anything else
// (free, or someone else's claim) is left as it is: false, and *in_use_for gets the current holder ("" = free)
static bool shared_release(const char *user, const char *also_user, std::string *in_use_for)
{
    std::lock_guard<std::mutex> lock(shared_in_use_mutex);
    if ((!sharedMemoryInUseFor.empty()) && !sharedSetupHold &&
        ((sharedMemoryInUseFor == user) || ((also_user != NULL) && (sharedMemoryInUseFor == also_user)))) {
        sharedMemoryInUseFor.clear();
        sharedMemoryHolderDetail.clear();
        sharedMemoryOwnerTask = NULL;
        return true;
    }
    *in_use_for = shared_holder_locked();
    return false;
}

// A release that found the region not claimed for its step: nothing given back (logged, outside the mutex)
static void log_release_refused(const char *step, const std::string &in_use_for)
{
    LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string("Shared memory in PSRAM is not claimed for ") + step +
                                                (in_use_for.empty() ? std::string(" (free)")
                                                                    : " (in use for " + in_use_for + ")") +
                                                ": left as it is");
}


/** Reserve a large block in the PSRAM which will be shared between the different steps.
 * Each step uses it differently but only wiuthin itself. */
bool reserve_psram_shared_region(void) {
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Allocating shared PSRAM region (" + 
            std::to_string(SHARED_REGION_SIZE) + " bytes)...");
    shared_region = malloc_psram_heap("Shared PSRAM region", SHARED_REGION_SIZE, 
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (shared_region == NULL) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to allocating shared PSRAM region!");
        return false;
    }
    else {
        return true;
    }
}


size_t psram_shared_region_size(void) {
    return (shared_region != NULL) ? SHARED_REGION_SIZE : 0;
}


static const uint64_t PSRAM_TAKE_IMAGE_SLACK_BYTES = 256;
static const int PSRAM_TAKE_IMAGE_MAX_SIDE = 65535; // a JPEG's largest width / height

uint64_t psram_take_image_region_bytes(int width, int height) {
    if ((width <= 0) || (height <= 0)) {
        return 0;
    }
    // Absurd sizes (above a JPEG's largest, 65535): UINT64_MAX, which no region holds (and the sums below cannot
    // overflow for sizes near INT_MAX)
    if ((width > PSRAM_TAKE_IMAGE_MAX_SIDE) || (height > PSRAM_TAKE_IMAGE_MAX_SIDE)) {
        return UINT64_MAX;
    }
    const uint64_t w = (uint64_t)width;
    const uint64_t h = (uint64_t)height;
    // stb_image's baseline JPEG decode (stbi__process_frame_header(), stbi__load_jpeg_image()), all three buffers of
    // 100000 bytes or more and so in the region, one after the other (a free there gives nothing back):
    // - per component the coefficient plane, raw_data = w2 * h2 + 15 (stbi__malloc_mad2(w2, h2, 15), aligned to 16),
    //   w2 / h2 = the MCU count x the component's sampling factor x 8. With sampling factors of 1 or 2 (every camera
    //   JPEG: 4:4:4, 4:2:2, 4:2:0) no plane is larger than ceil16(w) x ceil16(h): bounded by three such planes
    //   (4:4:4 has three planes of ceil8(w) x ceil8(h), the subsampled ones less);
    // - the output, w * h * 3 + 1 (RGB, STBI_rgb; stbi__malloc_mad3(3, w, h, 1)).
    // Plus a small slack (PSRAM_TAKE_IMAGE_SLACK_BYTES) for another stb version's alignment or padding.
    // The stbi__jpeg struct and the per-component line buffers (w + 3 bytes) are below 100000 bytes (the PSRAM heap)
    // for any width the cameras give. Baseline JPEGs (the cameras'); a progressive one (only possible as a demo image
    // from the card) needs a coefficient buffer of w2 * h2 * 2 per component more and may not fit.
    const uint64_t w16 = (w + 15) / 16 * 16;
    const uint64_t h16 = (h + 15) / 16 * 16;
    const uint64_t decode = 3 * (w16 * h16 + 15) + (w * h * 3 + 1) + PSRAM_TAKE_IMAGE_SLACK_BYTES;
    // Then the alignment's tmpImage (w * h * 3) at the start of the region: less than the decode
    const uint64_t tmpImage = w * h * 3;
    return (decode > tmpImage) ? decode : tmpImage;
}



/*******************************************************************
 * Memory used in Take Image (STBI)
 *******************************************************************/
bool psram_init_shared_memory_for_take_image_step(std::string *in_use_for, const char *holder_detail) {
    std::string user;
    if (shared_region == NULL) { // not reserved at boot: nothing to claim
        if (in_use_for != NULL) {
            in_use_for->clear(); // the caller reports it ("" = not reserved)
        }
        else {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Shared memory in PSRAM was not reserved!");
        }
        return false;
    }
    if (!shared_claim("TakeImage", NULL, &user, holder_detail)) {
        if (in_use_for != NULL) {
            *in_use_for = user; // the caller reports it (e.g. rate-limited)
        }
        else {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Shared memory in PSRAM already in use for " + user + "!");
        }
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(shared_in_use_mutex);
        allocatedBytesForSTBI = 0; // nothing handed out under this claim yet
    }

    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Init shared memory for step 'Take Image' (STBI buffers)");

    return true;
}


void psram_deinit_shared_memory_for_take_image_step(void) {
    std::string user;
    if (!shared_release("TakeImage", NULL, &user)) {
        log_release_refused("TakeImage", user);
        return;
    }
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Deinit shared memory for step 'Take Image' (STBI buffers)");
}


void *psram_reserve_shared_stbi_memory(size_t size) {
    /* Only large buffers should be placed in the shared PSRAM 
     * If we also place all smaller STBI buffers here, we get artefacts for some reasons. */
    if (size >= 100000) {
        // Only while this task holds the "TakeImage" claim (the picture of a round, a /editflow cutref): the region is
        // then free for STBI. Any other time (the alignment's marker templates while "Aligning" holds the region for
        // the tmpImage, an image loaded with the region free or claimed by another task) the heap below is used: the
        // region would otherwise be handed out on top of its current user (e.g. over the tmpImage at its start).
        enum { STBI_HEAP, STBI_REGION, STBI_NO_REGION, STBI_TOO_SMALL } where = STBI_HEAP;
        void *p = NULL;
        size_t available = 0;
        const TaskHandle_t me = xTaskGetCurrentTaskHandle();
        {
            std::lock_guard<std::mutex> lock(shared_in_use_mutex);
            if ((sharedMemoryInUseFor == "TakeImage") && (sharedMemoryOwnerTask == me)) {
                if (shared_region == NULL) { // not reached (no claim without a region): nothing handed out
                    where = STBI_NO_REGION;
                }
                else {
                    available = SHARED_REGION_SIZE - allocatedBytesForSTBI; // allocatedBytesForSTBI <= the size
                    if (size > available) { // checked without allocatedBytesForSTBI + size (no overflow)
                        where = STBI_TOO_SMALL;
                    }
                    else {
                        p = (uint8_t *)shared_region + allocatedBytesForSTBI;
                        allocatedBytesForSTBI += size;
                        where = STBI_REGION;
                    }
                }
            }
        }

        if (where == STBI_NO_REGION) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Shared memory in PSRAM was not reserved (STBI)!");
            return NULL;
        }
        if (where == STBI_TOO_SMALL) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Shared memory in PSRAM too small (STBI) to fit additional " + 
                    std::to_string(size) + " bytes! Available: " + std::to_string(available) + " bytes!");
            return NULL;
        }
        if (where == STBI_REGION) {
            LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Allocating memory (" + std::to_string(size) + " bytes) for STBI (use shared memory in PSRAM)...");
            return p;
        }
    }
    // Normal PSRAM
    return malloc_psram_heap("STBI", size, MALLOC_CAP_SPIRAM);
}


void *psram_reallocate_shared_stbi_memory(void *ptr, size_t newsize) {
    char buf[20];
    snprintf(buf, sizeof(buf), "%p", ptr);
    LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "STBI requested realloc for " + std::string(buf) + " (" +
            std::to_string(newsize) + " bytes) but this is currently unsupported!");
    return NULL;
}


void psram_free_shared_stbi_memory(void *p) {
    if (p == NULL) {
        return;
    }
    // Anywhere inside the shared region is never given to the heap: the whole region, not only the part handed out
    // since the last init (allocatedBytesForSTBI is 0 again after the next claim, so an image freed after that, e.g.
    // by CImageBasis' destructor, would otherwise be heap_caps_free()d)
    if ((shared_region != NULL) && ((uint8_t *)p >= (uint8_t *)shared_region) &&
        ((uint8_t *)p < ((uint8_t *)shared_region + SHARED_REGION_SIZE))) { // inside the shared memory
        LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Part of shared memory used for STBI (PSRAM, part of shared memory) is free again");
    }
    else { // Normal PSRAM
        free_psram_heap("STBI", p);
    }
}



/*******************************************************************
 * Memory used in Aligning Step 
 * During this step we only use the shared part of the PSRAM
 * for the tmpImage. 
 *******************************************************************/
void *psram_reserve_shared_tmp_image_memory(size_t size) {
    // A size that does not fit: one ERROR until one fits again (a lasting state: the camera's ImageSize)
    static std::atomic<bool> tooLargeLogged{false};

    if (shared_region == NULL) { // not reserved at boot: nothing to hand out (and no claim that is never given back)
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Shared memory in PSRAM was not reserved!");
        return NULL;
    }
    if (size > SHARED_REGION_SIZE) { // e.g. an ImageSize above what the region holds: nothing claimed
        if (!tooLargeLogged.exchange(true)) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "tmpImage of " + std::to_string(size) + " bytes does not fit the "
                                                    "shared memory in PSRAM (" + std::to_string(SHARED_REGION_SIZE) +
                                                    " bytes; logged once until one fits again)");
        }
        return NULL;
    }
    tooLargeLogged.store(false);

    std::string user;
    bool inSetupHold = false;
    {
        // Inside a setup page's alignment test (this task holds the region for it): the step's tmpImage is the
        // hold's one user (one at a time)
        const TaskHandle_t me = xTaskGetCurrentTaskHandle();
        std::lock_guard<std::mutex> lock(shared_in_use_mutex);
        if (sharedSetupHold && (sharedMemoryOwnerTask == me) && !sharedSetupTmpImageOut) {
            sharedSetupTmpImageOut = true;
            inSetupHold = true;
        }
    }
    if (!inSetupHold && !shared_claim("Aligning", NULL, &user)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Shared memory in PSRAM already in use for " + user + "!");
        return NULL;
    }

    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Allocating tmpImage (" + std::to_string(size) + " bytes, use shared memory in PSRAM)...");
    return shared_region; // Use 1th part of the shared memory for the tmpImage (only user)
}


void psram_free_shared_temp_image_memory(void) {
    {
        // The tmpImage of a setup page's alignment test: given back to the hold, which stays
        const TaskHandle_t me = xTaskGetCurrentTaskHandle();
        std::lock_guard<std::mutex> lock(shared_in_use_mutex);
        if (sharedSetupHold && (sharedMemoryOwnerTask == me) && sharedSetupTmpImageOut) {
            sharedSetupTmpImageOut = false;
            return;
        }
    }
    std::string user;
    if (!shared_release("Aligning", NULL, &user)) {
        log_release_refused("Aligning (tmpImage)", user);
        return;
    }
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Shared memory used for tmpImage (PSRAM, part of shared memory) is free again");
}



bool psram_claim_shared_region_for_setup_alignment(std::string *in_use_for) {
    if (shared_region == NULL) { // not reserved at boot: nothing to claim (the caller reports it)
        in_use_for->clear();
        return false;
    }
    std::string user;
    // Reported to others as PSRAM_SETUP_ALIGNMENT_HOLDER (psram.h)
    if (!shared_claim("Aligning", NULL, &user, "test_align")) {
        *in_use_for = user;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(shared_in_use_mutex);
        // Set just after the claim, not under the same lock: shared_release() does not check the owner task, so
        // another task's "Aligning" release (the flow's tmpImage free) could give the claim back in between. Safe
        // only because /editflow makes this claim while the flow is idle (no round, so no such release)
        sharedSetupHold = true;
        sharedSetupTmpImageOut = false;
    }
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Shared memory in PSRAM held for a setup page's alignment test");
    return true;
}


void psram_release_shared_region_for_setup_alignment(void) {
    bool released = false;
    std::string user;
    {
        const TaskHandle_t me = xTaskGetCurrentTaskHandle();
        std::lock_guard<std::mutex> lock(shared_in_use_mutex);
        if (sharedSetupHold && (sharedMemoryOwnerTask == me)) {
            // A tmpImage still out (not deleted by the step) would be left without its claim: the region is only
            // reused after this release by a new claim, which never hands out the tmpImage's buffer (the step's
            // ClassFlowAlignment::doFlow() deletes its tmpImage before it returns)
            sharedSetupHold = false;
            sharedSetupTmpImageOut = false;
            sharedMemoryInUseFor.clear();
            sharedMemoryHolderDetail.clear();
            sharedMemoryOwnerTask = NULL;
            released = true;
        }
        else {
            user = shared_holder_locked();
        }
    }
    if (!released) {
        log_release_refused("Aligning (test_align)", user);
    }
}


/*******************************************************************
 * Memory used in Digitization Steps
 * During this step we only use the shared part of the PSRAM for the
 * Tensor Arena and one of the Models.
 * The shared memory is large enough for the largest model and the
 * Tensor Arena. Therefore we do not need to monitor the usage.
 *
 * The "also allowed" rule (shared_claim()'s also_allowed_from): the
 * arena (the region's first TENSOR_ARENA_SIZE bytes) and the model
 * (the MAX_MODEL_SIZE bytes after it) do not overlap and are used
 * together by one CTfLiteClass, which claims each once (the arena in
 * its constructor, then the model in ReadFileToModel()). So the
 * second of the two may be claimed while the first is held, but only
 * by the task that holds it; the claim's name then becomes the second
 * one (no count), and the one free gives both back. Not for anything
 * else: a "Digitization_*" claim taken over this way by another part
 * of the same task would hand out the same addresses twice. Two
 * CTfLiteClass objects are never alive at once (ClassFlowCNNGeneral
 * deletes each before the next step), and each object's claims are
 * made once (CTfLiteClass::sharedTensorClaimed / sharedModelClaimed).
 *******************************************************************/
void *psram_get_shared_tensor_arena_memory(void) {
    if (shared_region == NULL) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Shared memory in PSRAM was not reserved!");
        return NULL;
    }
    std::string user;
    if (shared_claim("Digitization_Tensor", "Digitization_Model", &user)) {
        LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Allocating Tensor Arena (" + std::to_string(TENSOR_ARENA_SIZE) + " bytes, use shared memory in PSRAM)...");
        return shared_region; // Use 1th part of the shared memory for Tensor
    }
    else {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Shared memory in PSRAM already in use for " + user + "!");
        return NULL;
    }
}


void *psram_get_shared_model_memory(void) {
    if (shared_region == NULL) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Shared memory in PSRAM was not reserved!");
        return NULL;
    }
    std::string user;
    if (shared_claim("Digitization_Model", "Digitization_Tensor", &user)) {
        LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Allocating Model memory (" + std::to_string(MAX_MODEL_SIZE) + " bytes, use shared memory in PSRAM)...");
        return (uint8_t *)shared_region + TENSOR_ARENA_SIZE; // Use 2nd part of the shared memory (after Tensor Arena) for the model
    }
    else {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Shared memory in PSRAM already in use for " + user + "!");
        return NULL;
    }
}


void psram_free_shared_tensor_arena_and_model_memory(void) {
    std::string user;
    if (!shared_release("Digitization_Tensor", "Digitization_Model", &user)) {
        log_release_refused("Digitization (tensor arena / model)", user);
        return;
    }
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Shared memory used for Tensor Arena and model (PSRAM, part of shared memory) is free again");
}



/*******************************************************************
 * General
 *******************************************************************/
void *malloc_psram_heap(std::string name, size_t size, uint32_t caps) {
	void *ptr;

	ptr = heap_caps_malloc(size, caps);
    if (ptr != NULL) {
	    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Allocated " + to_string(size) + " bytes in PSRAM for '" + name + "'");
	}
    else {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to allocate " + to_string(size) + " bytes in PSRAM for '" + name + "'!");
    }

	return ptr;
}


void *realloc_psram_heap(std::string name, void *ptr, size_t size, uint32_t caps) {
	ptr = heap_caps_realloc(ptr, size, caps);
    if (ptr != NULL) {
	    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Reallocated " + to_string(size) + " bytes in PSRAM for '" + name + "'");
	}
    else {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to reallocate " + to_string(size) + " bytes in PSRAM for '" + name + "'!");
    }

	return ptr;
}


void *calloc_psram_heap(std::string name, size_t n, size_t size, uint32_t caps) {
	void *ptr;

	ptr = heap_caps_calloc(n, size, caps);
    if (ptr != NULL) {
	    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Allocated " + to_string(size) + " bytes in PSRAM for '" + name + "'");
	}
    else {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to allocate " + to_string(size) + " bytes in PSRAM for '" + name + "'!");
    }

	return ptr;
}


void free_psram_heap(std::string name, void *ptr) {
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Freeing memory in PSRAM used for '" + name + "'...");
    heap_caps_free(ptr);
}
