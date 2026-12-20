// LittleFS settings partition in ESP32 flash. See STORAGE_DESIGN.md, "Settings partition".
#include "settings_fs.h"
#include "storage_paths.h"

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <new>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_littlefs.h"
#include "esp_log.h"

#include "ClassLogFile.h"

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

bool settings_fs_init(void)
{
    if (s_mounted) {
        return true;
    }

    // First try without formatting, so that a format can be reported loudly.
    esp_err_t err = register_littlefs(false);
    if (err == ESP_FAIL) {
        // ESP_FAIL is "mount failed": empty (new partition table) or corrupted filesystem.
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG,
                            "Settings partition '" STORAGE_SETTINGS_LABEL "' failed to mount: "
                            "FORMATTING IT NOW. All settings in flash are lost; they will be "
                            "seeded again from the card (" STORAGE_SEED_DIR ") if present.");
        err = register_littlefs(true);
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

// Copy every file under from_dir into to_dir, recursively. config.ini at the top level is
// skipped here and copied last by the caller.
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
        std::string src = from_dir + "/" + name;
        std::string dst = to_dir + "/" + name;
        if (is_dir(src)) {
            if (ensure_dir(dst)) {
                count += copy_tree(src, dst, false, all_ok);
            } else {
                *all_ok = false;
            }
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

void settings_fs_seed_from_card(void)
{
    if (!s_mounted) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Seed: settings partition not mounted, skipped");
        return;
    }
    const std::string config_ini = std::string(STORAGE_SETTINGS_MOUNT) + "/config.ini";
    if (path_exists(config_ini)) {
        return;   // already seeded (or configured by the user)
    }
    if (!is_dir(STORAGE_SEED_DIR)) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG,
                            "No " + config_ini + " and no seed directory " STORAGE_SEED_DIR
                            " on the card: device runs unconfigured");
        return;
    }

    LogFile.WriteToFile(ESP_LOG_WARN, TAG,
                        "No " + config_ini + ": seeding settings from " STORAGE_SEED_DIR);
    bool all_ok = true;
    int files = copy_tree(STORAGE_SEED_DIR, STORAGE_SETTINGS_MOUNT, true, &all_ok);

    const std::string seed_ini = std::string(STORAGE_SEED_DIR) + "/config.ini";
    if (path_exists(seed_ini)) {
        if (copy_config_ini(seed_ini, config_ini)) {
            ++files;
        } else {
            all_ok = false;
        }
    } else {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Seed: " + seed_ini + " missing");
    }

    LogFile.WriteToFile(all_ok ? ESP_LOG_INFO : ESP_LOG_ERROR, TAG,
                        "Seed: " + std::to_string(files) + " file(s) copied" +
                            (all_ok ? "" : ", with errors (see above)"));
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
            // Warn once per configured path; this runs every round.
            static std::string warned_for;
            if (warned_for != full) {
                warned_for = full;
                LogFile.WriteToFile(ESP_LOG_WARN, TAG,
                                    "Model " + full + " not found, using " + fallback +
                                        " (update Model in config.ini)");
            }
            return fallback;
        }
    }
    return full;   // missing: the caller reports the error
}
