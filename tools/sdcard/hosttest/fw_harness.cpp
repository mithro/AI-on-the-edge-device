// Host end-to-end harness: the firmware's writers (prealloc_text/image, manifest) on a card image
// made by tools/sdcard/prepare_sdcard.py, through ESP-IDF's FatFS, with a BlockDevice and an
// ExtentResolver that mirror sd_partitions.cpp / sd_block_device.cpp.
//
// Used by tools/sdcard/test_cards.py (FirmwareHarness) when g++ and ESP-IDF's FatFS sources are
// available. Build: gcc -c ff.c ffunicode.c; g++ -std=c++17 -I. -I<jomjol_storage>
// -I<jomjol_helper> fw_harness.cpp <jomjol_storage>/{prealloc_text,prealloc_image,manifest}.cpp
// <jomjol_helper>/wlan_secret_path.cpp ff.o ffunicode.o
//
// fw_harness parse [txt|jpg]               parse a manifest from stdin with parse_manifest(),
//                                          with that default ext (as storage_service.cpp does:
//                                          "txt" for the log manifest, "jpg" for the image one)
//                                          ("OK [kind|dir|slots|bytes|ext]..." or "ERR why")
// fw_harness wlan                          isWlanSecretFile() (jomjol_helper/wlan_secret_path.cpp)
//                                          for each stdin line (the path in hex): prints 1 or 0
// fw_harness IMAGE MODE OUTDIR DAYS IMGS_PER_DAY SEED
//   MODE noreboot | reboot | crash | crashend: write logs and images like the firmware (a clean
//   reboot after day 1; crash: a power cut at noon of the last day; crashend: images saved and
//   lines lost in a power cut at the end), expectations to OUTDIR/expect_*.tsv
// fw_harness IMAGE fwread                  firmware read() of the newest index line per slot
// fw_harness IMAGE fwdump OUTDIR           what the firmware reads: OUTDIR/<kind>/<day>.txt for
//                                          every text day (read_day_chunk), and
//                                          OUTDIR/images.tsv: kind slot length time ok
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cassert>
#include <cinttypes>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

extern "C" {
#include "ff.h"
#include "diskio.h"
}
#include "block_device.h"
#include "manifest.h"
#include "prealloc_image.h"
#include "prealloc_text.h"
#include "wlan_secret_path.h"

static int g_fd = -1;
static uint64_t g_capacity = 0;   // sectors

// ---- mirror of sd_partitions.cpp ----
struct Part {
    bool present = false, valid = false, mounted = false, read_only = false;
    uint32_t first_lba = 0, sector_count = 0;
    FATFS fs;
    char drive[4] = {0};
};
static Part g_parts[3];
static const char *k_mounts[3] = {"/sdcard/ro", "/sdcard", "/sdcard/img"};
static long g_fatfs_writes = 0;          // writes FatFS made through diskio (must stay 0)
static long g_fatfs_reads = 0;

static bool io(bool write, uint32_t abs_lba, void *buf, uint32_t count)
{
    off_t off = (off_t)abs_lba * 512;
    size_t n = (size_t)count * 512;
    ssize_t r = write ? pwrite(g_fd, buf, n, off) : pread(g_fd, buf, n, off);
    return r == (ssize_t)n;
}
static bool range_ok(const Part &p, uint32_t lba, uint32_t count)
{
    return count > 0 && (uint64_t)lba + count <= p.sector_count;
}

extern "C" {
const PARTITION VolToPart[FF_VOLUMES] = {{0, 0}, {1, 0}, {2, 0}, {3, 0}};   // ESP-IDF: auto
DSTATUS disk_status(BYTE pdrv)
{
    if (pdrv > 2 || !g_parts[pdrv].valid) return STA_NOINIT;
    return g_parts[pdrv].read_only ? STA_PROTECT : 0;
}
DSTATUS disk_initialize(BYTE pdrv) { return disk_status(pdrv); }
DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
    if (pdrv > 2 || !g_parts[pdrv].valid) return RES_NOTRDY;
    if (!range_ok(g_parts[pdrv], sector, count)) return RES_PARERR;
    g_fatfs_reads++;
    return io(false, g_parts[pdrv].first_lba + sector, buff, count) ? RES_OK : RES_ERROR;
}
DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
    if (pdrv > 2 || !g_parts[pdrv].valid) return RES_NOTRDY;
    if (g_parts[pdrv].read_only) return RES_WRPRT;
    if (!range_ok(g_parts[pdrv], sector, count)) return RES_PARERR;
    g_fatfs_writes++;
    fprintf(stderr, "FATFS WRITE drive %d lba %u x%u\n", pdrv, (unsigned)sector, count);
    return io(true, g_parts[pdrv].first_lba + sector, (void *)buff, count) ? RES_OK : RES_ERROR;
}
DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    if (pdrv > 2 || !g_parts[pdrv].valid) return RES_NOTRDY;
    switch (cmd) {
    case CTRL_SYNC: return RES_OK;
    case GET_SECTOR_COUNT: *(DWORD *)buff = g_parts[pdrv].sector_count; return RES_OK;
    case GET_SECTOR_SIZE: *(WORD *)buff = 512; return RES_OK;
    case GET_BLOCK_SIZE: return RES_ERROR;
    }
    return RES_PARERR;
}
void *ff_memalloc(UINT msize) { return malloc(msize); }
void ff_memfree(void *mblock) { free(mblock); }
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static bool fat_type_ok(uint8_t t) { return t == 4 || t == 6 || t == 0x0E || t == 0x0B || t == 0x0C; }

static bool parse_mbr()
{
    uint8_t mbr[512];
    if (!io(false, 0, mbr, 1)) return false;
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) { fprintf(stderr, "no 55AA\n"); return false; }
    struct E { uint8_t boot, type; uint32_t start, count; bool ok; } e[4];
    for (int i = 0; i < 4; i++) {
        const uint8_t *pe = mbr + 446 + 16 * i;
        e[i] = {pe[0], pe[4], le32(pe + 8), le32(pe + 12), false};
        if (e[i].boot != 0 && e[i].boot != 0x80) { fprintf(stderr, "not an MBR\n"); return false; }
    }
    for (int i = 0; i < 4; i++) {
        if (!e[i].type) continue;
        if (!e[i].start || !e[i].count || (uint64_t)e[i].start + e[i].count > g_capacity) continue;
        e[i].ok = true;
    }
    bool ov[4] = {};
    for (int i = 0; i < 4; i++)
        for (int j = i + 1; j < 4; j++) {
            if (!e[i].ok || !e[j].ok) continue;
            uint64_t a0 = e[i].start, a1 = a0 + e[i].count, b0 = e[j].start, b1 = b0 + e[j].count;
            if (a0 < b1 && b0 < a1) ov[i] = ov[j] = true;
        }
    for (int i = 0; i < 3; i++) {
        Part &p = g_parts[i];
        p.present = e[i].type != 0;
        p.first_lba = e[i].start;
        p.sector_count = e[i].count;
        p.valid = e[i].ok && !ov[i] && (!p.present || fat_type_ok(e[i].type));
        p.read_only = i == 0;
    }
    return true;
}

static void mount_all()
{
    for (int i = 0; i < 3; i++) {
        Part &p = g_parts[i];
        if (!p.valid) continue;
        snprintf(p.drive, sizeof p.drive, "%d:", i);
        FRESULT fr = f_mount(&p.fs, p.drive, 1);
        p.mounted = fr == FR_OK;
        printf("partition %d: lba %u sectors %u mount=%d fs_type=%d csize=%u database=%u\n", i + 1,
               p.first_lba, p.sector_count, fr, p.fs.fs_type, p.fs.csize, (unsigned)p.fs.database);
    }
}

static bool path_part(const char *vfs_path, int *part)
{
    const char *mounts[4] = {k_mounts[0], k_mounts[1], k_mounts[2], "/sdcard/config"};
    size_t len = strlen(vfs_path);
    int best = -1;
    size_t best_len = 0;
    for (int i = 0; i < 4; i++) {
        size_t ml = strlen(mounts[i]);
        if (len < ml || memcmp(vfs_path, mounts[i], ml) != 0) continue;
        if (len > ml && vfs_path[ml] != '/') continue;
        if (best < 0 || ml > best_len) { best = i; best_len = ml; }
    }
    if (best < 0 || best == 3) return false;
    *part = best;
    return true;
}

// mirror of sd_partitions_file_extent()
static int file_extent(const char *vfs_path, int *part, uint32_t *first_lba, uint32_t *sector_count)
{
    int pt;
    if (!path_part(vfs_path, &pt) || !g_parts[pt].mounted) return -1;
    char path[160];
    const char *rest = vfs_path + strlen(k_mounts[pt]);
    snprintf(path, sizeof path, "%s%s", g_parts[pt].drive, *rest ? rest : "/");
    FIL *fp = (FIL *)calloc(1, sizeof(FIL));
    FRESULT fr = f_open(fp, path, FA_READ | FA_OPEN_EXISTING);
    if (fr != FR_OK) { free(fp); return -2; }
    int ret = 0;
    const FATFS *fs = fp->obj.fs;
    const FSIZE_t size = f_size(fp);
    const DWORD sclust = fp->obj.sclust;
    const DWORD clsz = (DWORD)fs->csize * 512;
    if (size == 0 || sclust < 2) ret = -3;
    else {
        DWORD prev = sclust - 1;
        FSIZE_t left = size;
        while (left > 0) {
            DWORD step = left >= clsz ? clsz : (DWORD)left;
            fr = f_lseek(fp, f_tell(fp) + step);
            if (fr != FR_OK) { ret = -4; break; }
            if (fp->clust != prev + 1) { ret = -5; break; }
            prev = fp->clust;
            left -= step;
        }
    }
    if (ret == 0) {
        uint64_t lba = (uint64_t)fs->database + (uint64_t)(sclust - 2) * fs->csize;
        uint64_t sectors = (size + 511) / 512;
        if (lba + sectors > g_parts[pt].sector_count) ret = -6;
        else { *part = pt; *first_lba = (uint32_t)lba; *sector_count = (uint32_t)sectors; }
    }
    f_close(fp);
    free(fp);
    return ret;
}

// ---- BlockDevice per partition, logging every write ----
struct Extent2 { int part; uint32_t first, count; std::string path; };
static std::vector<Extent2> g_resolved;     // every extent the resolver handed out
struct WriteRec { int part; uint32_t lba, count; };
static std::vector<WriteRec> g_writes;

struct PartDev : BlockDevice {
    int part;
    explicit PartDev(int p) : part(p) {}
    bool read(uint32_t lba, void *buf, uint32_t count) override
    {
        const Part &p = g_parts[part];
        if (!p.valid || !range_ok(p, lba, count)) return false;
        return io(false, p.first_lba + lba, buf, count);
    }
    bool write(uint32_t lba, const void *buf, uint32_t count) override
    {
        const Part &p = g_parts[part];
        if (!p.valid || p.read_only || !range_ok(p, lba, count)) return false;
        g_writes.push_back({part, lba, count});
        return io(true, p.first_lba + lba, (void *)buf, count);
    }
};
static PartDev g_devs[3] = {PartDev(0), PartDev(1), PartDev(2)};

struct Resolver : ExtentResolver {
    long calls = 0, fails = 0;
    bool resolve(const std::string &path, Extent &out) override
    {
        calls++;
        int part; uint32_t first, count;
        int r = file_extent(path.c_str(), &part, &first, &count);
        if (r != 0) { fails++; fprintf(stderr, "resolve %s failed %d\n", path.c_str(), r); return false; }
        out.dev = &g_devs[part];
        out.first_lba = first;
        out.sector_count = count;
        g_resolved.push_back({part, first, count, path});
        return true;
    }
};

static bool read_file(const char *path, std::string &out)
{
    FIL f;
    if (f_open(&f, path, FA_READ) != FR_OK) return false;
    char buf[4096];
    UINT n;
    out.clear();
    while (f_read(&f, buf, sizeof buf, &n) == FR_OK && n) out.append(buf, n);
    f_close(&f);
    return true;
}

// ---- deterministic data ----
static uint64_t g_rng = 88172645463325252ULL;
static uint64_t rnd() { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return g_rng; }

static std::vector<uint8_t> make_jpeg(size_t len)
{
    std::vector<uint8_t> v(len);
    for (auto &b : v) b = (uint8_t)rnd();
    v[0] = 0xFF; v[1] = 0xD8; v[len - 2] = 0xFF; v[len - 1] = 0xD9;
    return v;
}

struct Stores {
    std::vector<ManifestEntry> lm, im;
    std::map<std::string, std::unique_ptr<PreallocTextLog>> text;
    std::map<std::string, std::unique_ptr<PreallocImageStore>> img;
};

static Resolver g_res;

static bool make_stores(Stores &s)
{
    std::string t, err;
    if (!read_file("1:/log/manifest.txt", t)) { fprintf(stderr, "no log manifest\n"); return false; }
    if (!parse_manifest(t, s.lm, &err, "txt")) { fprintf(stderr, "log manifest: %s\n", err.c_str()); return false; }
    if (!read_file("2:/manifest.txt", t)) { fprintf(stderr, "no img manifest\n"); return false; }
    if (!parse_manifest(t, s.im, &err, "jpg")) { fprintf(stderr, "img manifest: %s\n", err.c_str()); return false; }
    for (auto &e : s.lm)
        s.text[e.kind].reset(new PreallocTextLog(&g_res, std::string("/sdcard/") + e.dir, e.kind, e.slots, 4096, 60));
    PreallocTextLog *index = s.text.count("images") ? s.text["images"].get() : nullptr;
    if (!index) return false;
    for (auto &e : s.im)
        s.img[e.kind].reset(new PreallocImageStore(&g_res, "/sdcard/img", e.kind, e.slots, e.bytes, index, e.dir));
    return true;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "parse")) {
        std::string text, err;
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) text.append(buf, n);
        std::vector<ManifestEntry> out;
        bool ok = parse_manifest(text, out, &err, argc >= 3 ? argv[2] : nullptr);
        printf("%s", ok ? "OK" : ("ERR " + err).c_str());
        for (auto &e : out) printf(" [%s|%s|%u|%u|%s]", e.kind.c_str(), e.dir.c_str(), e.slots, e.bytes, e.ext.c_str());
        printf("\n");
        return ok ? 0 : 1;
    }
    if (argc >= 2 && !strcmp(argv[1], "wlan")) {
        char line[1024];
        while (fgets(line, sizeof line, stdin)) {
            std::string path;
            for (size_t i = 0; line[i] && line[i + 1] && line[i] != '\n'; i += 2) {
                char hex[3] = {line[i], line[i + 1], 0};
                path.push_back((char)strtoul(hex, nullptr, 16));
            }
            printf("%d\n", isWlanSecretFile(path.c_str()) ? 1 : 0);
        }
        return 0;
    }
    if (argc >= 3 && (!strcmp(argv[2], "fwread") || !strcmp(argv[2], "fwdump"))) {
        const bool dump = !strcmp(argv[2], "fwdump");
        if (dump && argc < 4) { fprintf(stderr, "usage\n"); return 2; }
        g_fd = open(argv[1], O_RDONLY);
        g_capacity = (uint64_t)lseek(g_fd, 0, SEEK_END) / 512;
        if (!parse_mbr()) return 1;
        g_parts[1].read_only = g_parts[2].read_only = true;   // read only run
        mount_all();
        Stores *s = new Stores;
        if (!make_stores(*s)) return 1;
        // newest line per (kind, slot): days in header order, then position (as read_card)
        std::map<std::pair<std::string, uint32_t>, std::pair<long long, uint32_t>> newest;
        std::vector<std::pair<long, unsigned>> days;
        PreallocTextLog *idx = s->text["images"].get();
        for (unsigned sl = 0; sl < idx->slot_count(); sl++) {
            long d;
            if (idx->slot_day(sl, &d) == PreallocTextLog::FIND_FOUND) days.push_back({d, sl});
        }
        std::sort(days.begin(), days.end());
        if (dump) {
            for (auto &kv : s->text) {
                std::string kdir = std::string(argv[3]) + "/" + kv.first;
                mkdir(kdir.c_str(), 0755);
                for (unsigned sl = 0; sl < kv.second->slot_count(); sl++) {
                    long d;
                    if (kv.second->slot_day(sl, &d) != PreallocTextLog::FIND_FOUND) continue;
                    time_t t = (time_t)d * 86400;
                    struct tm tm;
                    gmtime_r(&t, &tm);
                    char fn[64];
                    strftime(fn, sizeof fn, "/%Y-%m-%d.txt", &tm);
                    FILE *f = fopen((kdir + fn).c_str(), "wb");
                    uint64_t off = 0, next = 0;
                    bool eof = false;
                    char buf[4096];
                    size_t n;
                    while (!eof && kv.second->read_day_chunk(d, off, buf, sizeof buf, &n, &next, &eof)) {
                        fwrite(buf, 1, n, f);
                        off = next;
                    }
                    fclose(f);
                }
            }
        }
        FILE *itsv = dump ? fopen((std::string(argv[3]) + "/images.tsv").c_str(), "w") : nullptr;
        for (auto &dd : days) {
            std::string text;
            uint64_t off = 0, next = 0;
            bool eof = false;
            char buf[4096];
            size_t n;
            while (!eof && idx->read_day_chunk(dd.first, off, buf, sizeof buf, &n, &next, &eof)) { text.append(buf, n); off = next; }
            size_t pos = 0;
            while (pos < text.size()) {
                size_t e = text.find('\n', pos);
                if (e == std::string::npos) break;
                std::string k; uint32_t slot, len; long long t;
                if (text[pos] != '#' && PreallocImageStore::parse_index_line(text.data() + pos, e - pos, &k, &slot, &len, &t))
                    newest[{k, slot}] = {t, len};
                pos = e + 1;
            }
        }
        int ok = 0, bad = 0;
        for (auto &kv : newest) {
            std::vector<uint8_t> v;
            auto it = s->img.find(kv.first.first);
            bool good = it != s->img.end() && it->second->read(kv.first.second, kv.second.second, v, kv.second.first);
            if (good) ok++;
            else { bad++; printf("fw read() refuses %s slot %u len %u\n", kv.first.first.c_str(), kv.first.second, kv.second.second); }
            if (itsv) fprintf(itsv, "%s\t%u\t%u\t%lld\t%d\n", kv.first.first.c_str(), kv.first.second, kv.second.second, kv.second.first, good ? 1 : 0);
        }
        if (itsv) fclose(itsv);
        printf("fwread: %zu index days, %d newest lines readable, %d refused\n", days.size(), ok, bad);
        delete s;
        return 0;
    }
    if (argc < 7) { fprintf(stderr, "usage\n"); return 2; }
    const char *outdir = argv[3];
    int days = atoi(argv[4]), per_day = atoi(argv[5]);
    g_rng ^= (uint64_t)atoll(argv[6]) * 0x9E3779B97F4A7C15ULL;
    g_fd = open(argv[1], O_RDWR);
    if (g_fd < 0) { perror(argv[1]); return 2; }
    g_capacity = (uint64_t)lseek(g_fd, 0, SEEK_END) / 512;
    if (!parse_mbr()) return 1;
    mount_all();
    for (int i = 0; i < 3; i++) if (!g_parts[i].mounted) { fprintf(stderr, "partition %d not mounted\n", i + 1); return 1; }

    Stores *s = new Stores;
    if (!make_stores(*s)) return 1;
    for (auto &e : s->lm) printf("log kind %s dir %s slots %u bytes %u\n", e.kind.c_str(), e.dir.c_str(), e.slots, e.bytes);
    for (auto &e : s->im) printf("img kind %s dir %s slots %u bytes %u\n", e.kind.c_str(), e.dir.c_str(), e.slots, e.bytes);

    // Expected data
    FILE *exp_text = fopen((std::string(outdir) + "/expect_text.tsv").c_str(), "w");   // day\tkind\tline
    FILE *exp_img = fopen((std::string(outdir) + "/expect_img.tsv").c_str(), "w");     // time\tkind\tslot\tlen\tname\tfile
    std::string mode = argv[2];
    time_t t0 = 1797811200;   // 2026-12-21 00:00 UTC (+ TZ offset effects handled by firmware)
    long base_day = PreallocTextLog::day_number(t0);
    int saved = 0, failed = 0, imgno = 0;
    // A clean reboot after day 1 (flush + new objects) and a power cut (reset, no flush) on the
    // last day at noon, to test resume and ring recovery.
    for (int d = 0; d < days; d++) {
        for (int step = 0; step < 288; step++) {   // every 5 minutes
            time_t now = t0 + (time_t)d * 86400 + step * 300 + 7;
            bool lose = (mode == "crash" && d == days - 1 && step >= 144 && step < 146) ||
                        (mode == "crashend" && d == days - 1 && step >= 286);
            char line[200];
            snprintf(line, sizeof line, "[%lld] day %d step %d INFO: round %d value=%u", (long long)now, d, step, step, (unsigned)(rnd() % 100000));
            long day = PreallocTextLog::day_number(now);
            if (s->text["message"]->append(now, line)) fprintf(exp_text, "%ld\tmessage\t%s\t%d\n", day, line, lose ? 1 : 0);
            snprintf(line, sizeof line, "%lld,main,%u.%03u,0.1,ok", (long long)now, (unsigned)(rnd() % 99999), (unsigned)(rnd() % 1000));
            if (s->text["data"]->append(now, line)) fprintf(exp_text, "%ld\tdata\t%s\t%d\n", day, line, lose ? 1 : 0);
            if (step % (288 / per_day ? 288 / per_day : 1) == 0 || (mode == "crashend" && lose)) {
                for (auto &kv : s->img) {
                    size_t maxb = kv.second->max_image_bytes();
                    size_t len;
                    switch (imgno % 5) {
                    case 0: len = 4 + rnd() % 2000; break;
                    case 1: len = maxb; break;            // exactly the largest allowed
                    case 2: len = ((rnd() % (maxb / 512)) + 1) * 512; break;   // multiple of 512
                    case 3: len = ((rnd() % (maxb / 512)) + 1) * 512 - 20 + 1; break; // trailer just won't fit
                    default: len = 4 + rnd() % (maxb - 4); break;
                    }
                    if (len > maxb) len = maxb;
                    std::vector<uint8_t> jpg = make_jpeg(len);
                    char name[96];
                    snprintf(name, sizeof name, "Main/%lld_%s_%d.jpg", (long long)now, kv.first.c_str(), imgno++);
                    uint32_t slot = 0;
                    if (kv.second->save(now, name, jpg.data(), jpg.size(), &slot)) {
                        saved++;
                        std::string fn = std::string(outdir) + "/img_" + std::to_string(imgno) + ".bin";
                        FILE *f = fopen(fn.c_str(), "wb");
                        fwrite(jpg.data(), 1, jpg.size(), f);
                        fclose(f);
                        fprintf(exp_img, "%lld\t%s\t%u\t%zu\t%s\t%s\t%d\n", (long long)now, kv.first.c_str(), slot, len, name, fn.c_str(), lose ? 1 : 0);
                        // firmware read-back right away
                        std::vector<uint8_t> back;
                        if (!kv.second->read(slot, len, back, now) || back != jpg) { printf("READBACK FAIL %s slot %u\n", kv.first.c_str(), slot); return 1; }
                    } else failed++;
                }
            }
            if (mode == "crash" && d == days - 1 && step == 145) {   // power cut: RAM lost
                for (auto &kv : s->text) kv.second->reset();
                delete s; s = new Stores; if (!make_stores(*s)) return 1;
                printf("rebooted (power cut)\n");
            }
            if (mode == "crashend" && d == days - 1 && step == 287) {
                for (auto &kv : s->text) kv.second->reset();
                printf("power cut at the end\n");
                break;
            }
            for (auto &kv : s->text) kv.second->tick(now);
            if (mode != "noreboot" && d == 0 && step == 287) {      // clean reboot
                for (auto &kv : s->text) kv.second->flush();
                delete s; s = new Stores; if (!make_stores(*s)) return 1;
                printf("rebooted (clean)\n");
            }
            if (mode == "crash" && d == days - 1 && step == 143) {
                for (auto &kv : s->text) kv.second->flush();
            }
        }
    }
    if (mode != "crashend") for (auto &kv : s->text) kv.second->flush();
    // Firmware-side check of the newest image per slot through read() is done in Python from the
    // expect file; here print stats.
    printf("saved %d failed %d resolver calls %ld fails %ld fatfs_writes %ld writes %zu\n", saved, failed,
           g_res.calls, g_res.fails, g_fatfs_writes, g_writes.size());
    for (auto &kv : s->text) printf("text %s dropped %u io_errors %u\n", kv.first.c_str(), kv.second->dropped(), kv.second->io_errors());
    // every raw write must be inside an extent the resolver handed out for that partition
    long outside = 0;
    for (auto &w : g_writes) {
        bool ok = false;
        for (auto &e : g_resolved)
            if (e.part == w.part && w.lba >= e.first && (uint64_t)w.lba + w.count <= (uint64_t)e.first + e.count) { ok = true; break; }
        if (!ok) outside++;
    }
    printf("writes outside resolved extents: %ld\n", outside);
    FILE *wl = fopen((std::string(outdir) + "/writes.tsv").c_str(), "w");
    for (auto &w : g_writes) fprintf(wl, "%d\t%u\t%u\n", w.part + 1, g_parts[w.part].first_lba + w.lba, w.count);
    fclose(wl);
    fclose(exp_text); fclose(exp_img);
    printf("base_day %ld\n", base_day);
    delete s;
    for (int i = 0; i < 3; i++) f_unmount(g_parts[i].drive);
    close(g_fd);
    return (g_fatfs_writes || outside) ? 3 : 0;
}
