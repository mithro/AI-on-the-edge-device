// LittleFS settings partition in ESP32 flash. See STORAGE_DESIGN.md, "Settings partition".
#include "settings_fs.h"
#include "storage_paths.h"

#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <new>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "diskio_impl.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_vfs_fat.h"
#include "ff.h"

#include "ClassLogFile.h"
#include "sd_partitions.h"

// jomjol_helper (Helper.h, not included here: it has "using namespace std"). True for wlan.ini
// and its copies (wlan.ini.bak, short names, ...) in any folder: they hold the WiFi + HTTP passwords.
bool isWlanSecretFile(const char *path);

static const char *TAG = "SETTINGS_FS";

static bool s_mounted = false;

static const size_t COPY_CHUNK = 4096;

// ---------------------------------------------------------------------------
// Mount

static esp_err_t register_littlefs(bool format_if_failed)
{
    esp_vfs_littlefs_conf_t conf = {};
    conf.base_path = STORAGE_SETTINGS_MOUNT;
    conf.partition_label = STORAGE_SETTINGS_LABEL;
    conf.format_if_mount_failed = format_if_failed ? 1 : 0;
    conf.read_only = 0;
    conf.dont_mount = 0;
    conf.grow_on_mount = 0;
    return esp_vfs_littlefs_register(&conf);
}

// LittleFS keeps its superblock in blocks 0 and 1; each holds the magic "littlefs" near the
// start of the block (offset 8 in a compacted metadata block). Returns:
//   1  a LittleFS superblock is present (a filesystem exists, even if it did not mount)
//   0  no superblock: the partition is erased (all 0xFF) or holds foreign data, e.g. bytes of
//      an old firmware image from the stock partition table, where ota_1 covered this range
//  -1  the partition could not be read
static int settings_superblock_state(void)
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, STORAGE_SETTINGS_LABEL);
    if (!part) {
        return -1;
    }
    static const char MAGIC[] = "littlefs";
    static const size_t BLOCK = 4096;
    static const size_t SCAN = 64;   // the magic is at offset 8; allow some slack
    uint8_t buf[SCAN];
    for (size_t block = 0; block < 2 && (block + 1) * BLOCK <= part->size; ++block) {
        if (esp_partition_read(part, block * BLOCK, buf, SCAN) != ESP_OK) {
            return -1;
        }
        for (size_t i = 0; i + sizeof(MAGIC) - 1 <= SCAN; ++i) {
            if (memcmp(buf + i, MAGIC, sizeof(MAGIC) - 1) == 0) {
                return 1;
            }
        }
    }
    return 0;
}

bool settings_fs_partition_exists(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY,
                                    STORAGE_SETTINGS_LABEL) != nullptr;
}

bool settings_fs_init(void)
{
    if (s_mounted) {
        return true;
    }
    if (!settings_fs_partition_exists()) {
        // Stock partition table: this firmware got here by OTA from stock firmware. OTA cannot
        // change the partition table; settings in flash need one USB flash (docs/FLASHING.md).
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG,
                            "No '" STORAGE_SETTINGS_LABEL "' partition in the partition table (stock "
                            "partition table: firmware installed by OTA?). Settings in flash are "
                            "unavailable; a stock card is read the upstream way, read only. Flash this "
                            "firmware once over USB, see docs/FLASHING.md.");
        return false;
    }

    // First try without formatting, so that a format can be reported loudly.
    esp_err_t err = register_littlefs(false);
    if (err == ESP_FAIL) {
        // ESP_FAIL is "mount failed". Only format a partition that holds no LittleFS at all
        // (new partition table: erased flash or stale bytes of an old firmware image). A
        // filesystem that exists but does not mount (corruption, or a disk version written by
        // a newer LittleFS) is left alone, so wlan.ini and config.ini are not wiped by mistake.
        int sb = settings_superblock_state();
        if (sb == 0) {
            LogFile.WriteToFile(ESP_LOG_WARN, TAG,
                                "Settings partition '" STORAGE_SETTINGS_LABEL "' holds no LittleFS "
                                "(new partition table?): formatting it. Settings will be seeded "
                                "from the card (" STORAGE_SEED_DIR ") if present.");
            err = register_littlefs(true);
        } else {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG,
                                std::string("Settings partition '" STORAGE_SETTINGS_LABEL "' ") +
                                    (sb > 0 ? "has a LittleFS filesystem that does not mount "
                                              "(corrupt, or written by a newer LittleFS)"
                                            : "cannot be read") +
                                    ": NOT formatting it, settings stay unavailable. To start "
                                    "afresh, erase the partition over USB (see docs/FLASHING.md).");
            s_mounted = false;
            return false;
        }
    }

    if (err != ESP_OK) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG,
                            std::string("Settings partition '" STORAGE_SETTINGS_LABEL
                                        "' unavailable: ") + esp_err_to_name(err));
        s_mounted = false;
        return false;
    }

    s_mounted = true;

    size_t total = 0, used = 0;
    if (esp_littlefs_info(STORAGE_SETTINGS_LABEL, &total, &used) == ESP_OK) {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG,
                            "Settings partition mounted at " STORAGE_SETTINGS_MOUNT ": " +
                                std::to_string(used / 1024) + " of " +
                                std::to_string(total / 1024) + " KiB used");
    }
    return true;
}

bool settings_fs_mounted(void)
{
    return s_mounted;
}

// ---------------------------------------------------------------------------
// Helpers

static bool path_exists(const std::string &path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

static bool is_dir(const std::string &path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static bool ensure_dir(const std::string &path)
{
    if (is_dir(path)) {
        return true;
    }
    if (mkdir(path.c_str(), 0775) == 0 || errno == EEXIST) {
        return true;
    }
    LogFile.WriteToFile(ESP_LOG_ERROR, TAG,
                        "mkdir " + path + " failed: " + std::string(strerror(errno)));
    return false;
}

static std::string basename_of(const std::string &path)
{
    size_t pos = path.find_last_of('/');
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

// Copy one file in 4 KiB chunks.
static bool copy_file(const std::string &from, const std::string &to)
{
    FILE *in = fopen(from.c_str(), "rb");
    if (!in) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Seed: cannot open " + from);
        return false;
    }
    FILE *out = fopen(to.c_str(), "wb");
    if (!out) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Seed: cannot create " + to);
        fclose(in);
        return false;
    }

    char *buf = new (std::nothrow) char[COPY_CHUNK];
    bool ok = buf != nullptr;
    while (ok) {
        size_t n = fread(buf, 1, COPY_CHUNK, in);
        if (n > 0 && fwrite(buf, 1, n, out) != n) {
            ok = false;
        }
        if (n < COPY_CHUNK) {
            if (ferror(in)) {
                ok = false;
            }
            break;
        }
    }
    delete[] buf;
    fclose(in);
    if (fclose(out) != 0) {
        ok = false;
    }
    if (!ok) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Seed: copy failed " + from + " -> " + to);
        unlink(to.c_str());
    }
    return ok;
}

static bool ieq_prefix(const std::string &s, size_t pos, const char *word)
{
    size_t n = strlen(word);
    if (pos + n > s.size()) {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        if (tolower((unsigned char)s[pos + i]) != tolower((unsigned char)word[i])) {
            return false;
        }
    }
    return true;
}

static size_t skip_blanks(const std::string &s, size_t pos)
{
    while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) {
        ++pos;
    }
    return pos;
}

// "Model = /config/<x>" -> "Model = /ro/models/<x>", keeping indentation, a leading ';'
// (disabled line), the spacing around '=' and the line ending. Other lines are unchanged.
static std::string rewrite_model_line(const std::string &line, bool *changed)
{
    size_t p = skip_blanks(line, 0);
    if (p < line.size() && line[p] == ';') {
        p = skip_blanks(line, p + 1);
    }
    if (!ieq_prefix(line, p, "model")) {
        return line;
    }
    p += 5;
    if (p < line.size() && line[p] != ' ' && line[p] != '\t' && line[p] != '=') {
        return line;   // e.g. "ModelType"
    }
    p = skip_blanks(line, p);
    if (p >= line.size() || line[p] != '=') {
        return line;
    }
    p = skip_blanks(line, p + 1);
    static const char OLD_DIR[] = "/config/";
    if (line.compare(p, sizeof(OLD_DIR) - 1, OLD_DIR) != 0) {
        return line;
    }
    *changed = true;
    return line.substr(0, p) + "/ro/models/" + line.substr(p + sizeof(OLD_DIR) - 1);
}

// Copy config.ini, rewriting model paths. Written to a temporary name and renamed into place
// (both inside LittleFS), so an interrupted seed leaves no config.ini and is redone next boot.
static bool copy_config_ini(const std::string &from, const std::string &to)
{
    FILE *in = fopen(from.c_str(), "r");
    if (!in) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Seed: cannot open " + from);
        return false;
    }
    std::string tmp = to + ".tmp";
    FILE *out = fopen(tmp.c_str(), "w");
    if (!out) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Seed: cannot create " + tmp);
        fclose(in);
        return false;
    }

    char *buf = new (std::nothrow) char[COPY_CHUNK];
    bool ok = buf != nullptr;
    int rewritten = 0;
    std::string line;
    while (ok) {
        // Read one whole line, however long, in chunks.
        line.clear();
        bool got = false;
        while (fgets(buf, COPY_CHUNK, in)) {
            got = true;
            line += buf;
            if (!line.empty() && line.back() == '\n') {
                break;
            }
        }
        if (!got) {
            break;
        }
        bool changed = false;
        std::string outline = rewrite_model_line(line, &changed);
        if (changed) {
            ++rewritten;
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Seed: model path rewritten: " + outline);
        }
        if (fputs(outline.c_str(), out) < 0) {
            ok = false;
        }
    }
    if (ok && ferror(in)) {
        ok = false;
    }
    delete[] buf;
    fclose(in);
    if (fclose(out) != 0) {
        ok = false;
    }

    if (ok) {
        unlink(to.c_str());
        if (rename(tmp.c_str(), to.c_str()) != 0) {
            ok = false;
        }
    }
    if (!ok) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Seed: writing " + to + " failed");
        unlink(tmp.c_str());
        return false;
    }
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Seed: config.ini written, " +
                                               std::to_string(rewritten) +
                                               " model path(s) rewritten");
    return true;
}

static bool is_model_file(const std::string &name)
{
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) {
        return false;
    }
    std::string ext = name.substr(dot + 1);
    for (char &c : ext) {
        c = (char)tolower((unsigned char)c);
    }
    return ext == "tfl" || ext == "tflite";
}

// What a seed would copy: models (*.tfl, *.tflite) are not copied, because config.ini's Model
// lines are rewritten to /ro/models and the models stay on the card.
struct SeedPlan {
    int files = 0;
    int dirs = 0;
    int models_skipped = 0;
    int wlan_skipped = 0;      // wlan.ini (and copies) found in the seed and not copied
    size_t bytes = 0;
    size_t flash_needed = 0;   // conservative estimate of LittleFS space used by the copy
};

static const size_t LFS_BLOCK = 4096;

static void plan_tree(const std::string &from_dir, SeedPlan *plan)
{
    DIR *dir = opendir(from_dir.c_str());
    if (!dir) {
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != nullptr) {
        std::string name = ent->d_name;
        if (name == "." || name == "..") {
            continue;
        }
        if (isWlanSecretFile(name.c_str())) {
            ++plan->wlan_skipped;   // never seeded: see copy_tree()
            continue;
        }
        std::string src = from_dir + "/" + name;
        struct stat st;
        if (stat(src.c_str(), &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            ++plan->dirs;
            plan->flash_needed += 2 * LFS_BLOCK;   // a directory's metadata pair
            plan_tree(src, plan);
        } else if (is_model_file(name)) {
            ++plan->models_skipped;
        } else {
            ++plan->files;
            plan->bytes += (size_t)st.st_size;
            // Round each file up to whole blocks, plus one block of metadata/slack per file.
            plan->flash_needed += ((size_t)st.st_size + LFS_BLOCK - 1) / LFS_BLOCK * LFS_BLOCK +
                                  LFS_BLOCK;
        }
    }
    closedir(dir);
}

// Copy every file under from_dir into to_dir, recursively, skipping models. config.ini at the
// top level is skipped here and copied last by the caller.
static int copy_tree(const std::string &from_dir, const std::string &to_dir, bool top,
                     bool *all_ok)
{
    DIR *dir = opendir(from_dir.c_str());
    if (!dir) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Seed: cannot open directory " + from_dir);
        *all_ok = false;
        return 0;
    }
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != nullptr) {
        std::string name = ent->d_name;
        if (name == "." || name == "..") {
            continue;
        }
        if (top && name == "config.ini") {
            continue;
        }
        // WiFi settings are never seeded: the seed is on the read-only card partition, so a
        // wlan.ini there could never be deleted, and the WiFi work imports a card wlan.ini only
        // after it connected (from /sdcard/wlan.ini on partition 2, then deletes it there).
        if (isWlanSecretFile(name.c_str())) {
            continue;
        }
        std::string src = from_dir + "/" + name;
        std::string dst = to_dir + "/" + name;
        if (is_dir(src)) {
            if (ensure_dir(dst)) {
                count += copy_tree(src, dst, false, all_ok);
            } else {
                *all_ok = false;
            }
        } else if (is_model_file(name)) {
            continue;   // models are used from /ro/models on the card
        } else if (copy_file(src, dst)) {
            ++count;
        } else {
            *all_ok = false;
        }
    }
    closedir(dir);
    return count;
}

// ---------------------------------------------------------------------------
// Seeding

// A failed seed leaves this marker, so that it is not retried on every boot (each retry would
// rewrite up to the whole settings partition). It records which seed failed (file count and
// size) and how many attempts were made; a different seed on the card is tried afresh.
static const char SEED_MARKER[] = STORAGE_SETTINGS_MOUNT "/seed_failed.txt";
static const int SEED_MAX_ATTEMPTS = 2;   // one retry, e.g. after a power cut mid-copy

static int read_seed_marker(const std::string &signature)
{
    FILE *f = fopen(SEED_MARKER, "r");
    if (!f) {
        return 0;
    }
    char line[128] = {};
    int attempts = 0;
    if (fgets(line, sizeof(line), f)) {
        char sig[96] = {};
        if (sscanf(line, "sig=%95s attempts=%d", sig, &attempts) != 2 || signature != sig) {
            attempts = 0;   // another seed: try it
        }
    }
    fclose(f);
    return attempts;
}

static void write_seed_marker(const std::string &signature, int attempts, const std::string &seed_dir)
{
    FILE *f = fopen(SEED_MARKER, "w");
    if (!f) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Seed: cannot write " + std::string(SEED_MARKER));
        return;
    }
    fprintf(f, "sig=%s attempts=%d\n", signature.c_str(), attempts);
    fprintf(f, "# Settings seeding from %s failed. Delete this file to retry.\n", seed_dir.c_str());
    fclose(f);
}

void settings_fs_seed_from_card(void)
{
    if (!s_mounted) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Seed: settings partition not mounted, skipped");
        return;
    }
    const std::string config_ini = std::string(STORAGE_SETTINGS_MOUNT) + "/config.ini";
    if (path_exists(config_ini)) {
        if (path_exists(SEED_MARKER)) {
            unlink(SEED_MARKER);   // configured since (e.g. config.ini uploaded by hand)
        }
        return;   // already seeded (or configured by the user)
    }
    // Prepared card: config_seed/ on partition 1. Stock (unprepared) card: its config/ folder,
    // read through partition 1 (read only), so that an old card still gives WiFi + API + MQTT.
    std::string seed_dir;
    if (is_dir(STORAGE_SEED_DIR)) {
        seed_dir = STORAGE_SEED_DIR;
    } else if (settings_fs_legacy_card() && path_exists(STORAGE_LEGACY_CONFIG_DIR "/config.ini")) {
        seed_dir = STORAGE_LEGACY_CONFIG_DIR;
        LogFile.WriteToFile(ESP_LOG_WARN, TAG,
                            "Stock (unprepared) card: seeding the settings from its " STORAGE_LEGACY_CONFIG_DIR
                            " (read only). Re-prepare the card with tools/sdcard/prepare_sdcard.py for the "
                            "flow and the web pages (docs/FLASHING.md).");
    } else {
        LogFile.WriteToFile(
            ESP_LOG_ERROR, TAG,
            "No " + config_ini + " in flash and no seed directory " STORAGE_SEED_DIR
            " on the card: the device runs UNCONFIGURED. WiFi (wlan.ini), the API and /capture "
            "still work and no setup access point is started while WiFi settings exist; the flow "
            "(scheduled capture + AI reading) does not start until config.ini is in flash. "
            "Re-prepare the card with tools/sdcard/prepare_sdcard.py (it copies an old card's "
            "config/ into config_seed/), or upload config.ini to /config/ and reboot. See "
            "docs/FLASHING.md.");
        return;
    }

    SeedPlan plan;
    plan_tree(seed_dir, &plan);
    const std::string signature =
        std::to_string(plan.files) + "/" + std::to_string(plan.bytes);

    int attempts = read_seed_marker(signature);
    if (attempts >= SEED_MAX_ATTEMPTS) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG,
                            "Seed: skipped, " + std::to_string(attempts) +
                                " earlier attempt(s) with this seed failed. Fix the card's " + seed_dir +
                                " or delete " + std::string(SEED_MARKER) + " to retry.");
        return;
    }

    size_t total = 0, used = 0;
    if (esp_littlefs_info(STORAGE_SETTINGS_LABEL, &total, &used) != ESP_OK) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Seed: cannot read settings partition usage, skipped");
        return;
    }
    size_t free_bytes = total > used ? total - used : 0;
    const size_t reserve = 4 * LFS_BLOCK;   // room for config.ini edits and LittleFS itself
    if (plan.flash_needed + reserve > free_bytes) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG,
                            "Seed: " + seed_dir + " needs about " +
                                std::to_string((plan.flash_needed + reserve) / 1024) + " KiB, only " +
                                std::to_string(free_bytes / 1024) +
                                " KiB free in the settings partition: nothing copied. Remove "
                                "files from the seed (e.g. old reference images) and retry.");
        write_seed_marker(signature, SEED_MAX_ATTEMPTS, seed_dir);
        return;
    }

    LogFile.WriteToFile(ESP_LOG_WARN, TAG,
                        "No " + config_ini + ": seeding settings from " + seed_dir + " (" +
                            std::to_string(plan.files) + " file(s), " +
                            std::to_string(plan.bytes / 1024) + " KiB)");
    if (plan.wlan_skipped > 0) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG,
                            "Seed: wlan.ini in " + seed_dir + " not seeded (it is on the read-only card "
                            "partition, where its password can never be deleted). Re-prepare the card "
                            "with tools/sdcard, which puts wlan.ini on partition 2 (imported into flash "
                            "after a successful connection, then deleted there)");
    }
    if (plan.models_skipped > 0) {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG,
                            "Seed: " + std::to_string(plan.models_skipped) +
                                " model file(s) not copied; models are read from " STORAGE_MODELS_DIR);
    }
    // Written before copying, so that a crash or power cut mid-copy counts as an attempt.
    write_seed_marker(signature, attempts + 1, seed_dir);

    bool all_ok = true;
    int files = copy_tree(seed_dir, STORAGE_SETTINGS_MOUNT, true, &all_ok);

    const std::string seed_ini = seed_dir + "/config.ini";
    if (path_exists(seed_ini)) {
        if (copy_config_ini(seed_ini, config_ini)) {
            ++files;
        } else {
            all_ok = false;
        }
    } else {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Seed: " + seed_ini + " missing");
        all_ok = false;
    }

    if (all_ok) {
        unlink(SEED_MARKER);
    }
    LogFile.WriteToFile(all_ok ? ESP_LOG_INFO : ESP_LOG_ERROR, TAG,
                        "Seed: " + std::to_string(files) + " file(s) copied" +
                            (all_ok ? "" : ", with errors (see above); not retried more than " +
                                               std::to_string(SEED_MAX_ATTEMPTS) + " times"));
}

// ---------------------------------------------------------------------------
// Model lookup

std::string settings_fs_resolve_model(const std::string &configured_path)
{
    std::string rel = configured_path;
    std::string full;
    if (rel.compare(0, 8, "/sdcard/") == 0) {
        full = rel;
    } else {
        if (rel.empty() || rel[0] != '/') {
            rel = "/" + rel;
        }
        full = "/sdcard" + rel;
    }

    if (path_exists(full)) {
        return full;
    }

    std::string base = basename_of(full);
    if (!base.empty()) {
        std::string fallback = std::string(STORAGE_MODELS_DIR) + "/" + base;
        if (fallback != full && path_exists(fallback)) {
            // Warn once per configured path; this runs every round, for every model.
            static std::set<std::string> warned_for;
            if (warned_for.insert(full).second) {
                LogFile.WriteToFile(ESP_LOG_WARN, TAG,
                                    "Model " + full + " not found, using " + fallback +
                                        " (update Model in config.ini)");
            }
            return fallback;
        }
    }
    return full;   // missing: the caller reports the error
}

// ---------------------------------------------------------------------------
// Stock (unprepared) card

bool settings_fs_legacy_card(void)
{
    if (!sd_partitions_is_mounted(STORAGE_PART_RO)) {
        return false;
    }
    const storage_part_info_t *part2 = sd_partitions_info(STORAGE_PART_LOG);
    const storage_part_info_t *part3 = sd_partitions_info(STORAGE_PART_IMG);
    if ((part2 && part2->present) || (part3 && part3->present)) {
        return false;   // a prepared (three partition) card, even if a partition failed
    }
    return is_dir(STORAGE_LEGACY_CONFIG_DIR);
}

// Read-only FatFS view of card partition 1 at /sdcard, through sd_partitions' raw reads (which
// lock the card, range-check and bounce PSRAM buffers). sd_partitions has partition 1 mounted at
// /sdcard/ro too; two FatFS objects on one volume are safe here because neither ever writes.
static bool s_legacy_mounted = false;
static BYTE s_legacy_pdrv = FF_DRV_NOT_USED;
static FATFS *s_legacy_fs = nullptr;
static char s_legacy_drive[4] = {};

static DSTATUS legacy_status(BYTE pdrv)
{
    (void)pdrv;
    return sd_partitions_is_mounted(STORAGE_PART_RO) ? STA_PROTECT : STA_NOINIT;
}

static DSTATUS legacy_init(BYTE pdrv)
{
    return legacy_status(pdrv);
}

static DRESULT legacy_read(BYTE pdrv, BYTE *buff, uint32_t sector, unsigned count)
{
    (void)pdrv;
    esp_err_t err = sd_partitions_raw_read(STORAGE_PART_RO, sector, buff, count);
    if (err == ESP_ERR_INVALID_SIZE) {
        return RES_PARERR;
    }
    return err == ESP_OK ? RES_OK : RES_ERROR;
}

static DRESULT legacy_write(BYTE pdrv, const BYTE *buff, uint32_t sector, unsigned count)
{
    (void)pdrv;
    (void)buff;
    (void)sector;
    (void)count;
    return RES_WRPRT;
}

static DRESULT legacy_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    (void)pdrv;
    const storage_part_info_t *ro = sd_partitions_info(STORAGE_PART_RO);
    if (!ro || !sd_partitions_is_mounted(STORAGE_PART_RO)) {
        return RES_NOTRDY;
    }
    switch (cmd) {
    case CTRL_SYNC:
        return RES_OK;
    case GET_SECTOR_COUNT:
        *static_cast<DWORD *>(buff) = ro->sector_count;
        return RES_OK;
    case GET_SECTOR_SIZE:
        *static_cast<WORD *>(buff) = STORAGE_SECTOR_SIZE;
        return RES_OK;
    case GET_BLOCK_SIZE:
        return RES_ERROR;
#if FF_USE_TRIM
    case CTRL_TRIM:
        return RES_WRPRT;
#endif
    }
    return RES_PARERR;
}

static const ff_diskio_impl_t s_legacy_diskio = {
    .init = &legacy_init,
    .status = &legacy_status,
    .read = &legacy_read,
    .write = &legacy_write,
    .ioctl = &legacy_ioctl,
};

static void legacy_unmount(void)
{
    if (s_legacy_drive[0]) {
        f_mount(nullptr, s_legacy_drive, 0);
    }
    if (s_legacy_fs) {
        esp_vfs_fat_unregister_path(STORAGE_LOG_MOUNT);
        s_legacy_fs = nullptr;
    }
    if (s_legacy_pdrv != FF_DRV_NOT_USED) {
        ff_diskio_unregister(s_legacy_pdrv);
        s_legacy_pdrv = FF_DRV_NOT_USED;
    }
    s_legacy_drive[0] = 0;
    s_legacy_mounted = false;
}

bool settings_fs_mount_legacy_card(void)
{
    if (s_legacy_mounted) {
        return true;
    }
    // Only without the settings partition: with it, /sdcard/config is the flash, a stock card's
    // settings are seeded from /sdcard/ro/config instead, and a read-only /sdcard/wlan.ini would
    // be taken for a new card copy (tried first and never deletable) on every boot.
    if (settings_fs_partition_exists() || !settings_fs_legacy_card() ||
        sd_partitions_is_mounted(STORAGE_PART_LOG)) {
        return false;
    }

    BYTE pdrv = FF_DRV_NOT_USED;
    if (ff_diskio_get_drive(&pdrv) != ESP_OK || pdrv == FF_DRV_NOT_USED) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Stock card: no free FatFS drive for the read-only " STORAGE_LOG_MOUNT " mount");
        return false;
    }
    s_legacy_pdrv = pdrv;
    ff_diskio_register(pdrv, &s_legacy_diskio);
    s_legacy_drive[0] = (char)('0' + pdrv);
    s_legacy_drive[1] = ':';
    s_legacy_drive[2] = 0;

    esp_vfs_fat_conf_t conf = {};
    conf.base_path = STORAGE_LOG_MOUNT;
    conf.fat_drive = s_legacy_drive;
    conf.max_files = 4;
    esp_err_t err = esp_vfs_fat_register_cfg(&conf, &s_legacy_fs);
    if (err != ESP_OK) {
        s_legacy_fs = nullptr;
        legacy_unmount();
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string("Stock card: VFS register of " STORAGE_LOG_MOUNT " failed: ") +
                                                    esp_err_to_name(err));
        return false;
    }
    FRESULT fr = f_mount(s_legacy_fs, s_legacy_drive, 1);
    if (fr != FR_OK) {
        legacy_unmount();
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Stock card: read-only mount at " STORAGE_LOG_MOUNT " failed (FatFS error " +
                                                    std::to_string((int)fr) + ")");
        return false;
    }
    s_legacy_mounted = true;
    LogFile.WriteToFile(ESP_LOG_WARN, TAG,
                        "No settings partition and a stock card: card mounted read only at " STORAGE_LOG_MOUNT
                        " (upstream layout), so its wlan.ini and config/config.ini are used as they are. "
                        "Nothing is written to it. Flash this firmware over USB and prepare the card "
                        "with tools/sdcard (docs/FLASHING.md).");
    return true;
}

bool settings_fs_legacy_mounted(void)
{
    return s_legacy_mounted;
}
