// Paths the web must not write, truncate or delete (see server_path.h).
// No ESP-IDF dependencies: also built by the host tests (test/host).
#include "server_path.h"

#include <ctype.h>
#include <stddef.h>
#include <string.h>
#include <string>
#include <vector>

#include "wlan_secret_path.h"   // isWlanSecretFile(): the WiFi / HTTP passwords
#include "storage_service.h"    // storage_path_protected(): the slot / read-only rules
#include "storage_paths.h"      // the mount points


// ---- Protected paths (see server_help.h) ----

// Splits vfs_path into components as FAT / LittleFS resolve them: empty components (double
// slashes) skipped, leading spaces and trailing dots / spaces of a name dropped, ASCII lower-cased.
// False if the path is ambiguous (may resolve to another file than it reads): a component that
// is "." or ".." (or only dots / spaces), a '~' (FAT 8.3 short name such as MANIFE~1.TXT), a
// '\\' (a separator for FAT), a control character, or a byte >= 0x80 (FAT case-folds some of
// those to ASCII letters).
static bool path_components(const char *vfs_path, std::vector<std::string> &out)
{
    out.clear();
    if (vfs_path == NULL) {
        return false;
    }
    std::string comp;
    bool raw_nonempty = false;
    for (const char *p = vfs_path; ; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '/' || c == '\0') {
            if (raw_nonempty) {
                size_t b = comp.find_first_not_of(' ');
                size_t e = comp.find_last_not_of(". ");
                if (b == std::string::npos || e == std::string::npos || e < b) {
                    return false;   // ".", "..", " . " and the like
                }
                out.push_back(comp.substr(b, e - b + 1));
            }
            comp.clear();
            raw_nonempty = false;
            if (c == '\0') {
                return true;
            }
            continue;
        }
        if (c < 0x20 || c >= 0x80 || c == '\\' || c == '~') {
            return false;
        }
        comp += (char)tolower(c);
        raw_nonempty = true;
    }
}

// A path as path_components() resolves it, joined again ("/a/b"), or "" if ambiguous
static std::string normalised_path(const char *vfs_path)
{
    std::vector<std::string> comps;
    if (!path_components(vfs_path, comps)) {
        return std::string();
    }
    std::string out;
    for (const auto &c : comps) {
        out += '/';
        out += c;
    }
    return out.empty() ? std::string("/") : out;
}

// /sdcard/img/tmp/... (at least one name below tmp)
static bool is_img_tmp_file(const std::vector<std::string> &comps)
{
    return comps.size() >= 4 && comps[0] == "sdcard" && comps[1] == "img" && comps[2] == "tmp";
}

bool server_path_protected(const char *vfs_path)
{
    // HTTP-specific checks first: the WiFi / HTTP passwords, and names FAT may resolve to another
    // file than they read (so the rules below cannot be dodged by "LOG.", "MANIFE~1.TXT", ...).
    if (vfs_path == NULL || isWlanSecretFile(vfs_path)) {
        return true;
    }
    const std::string normalised = normalised_path(vfs_path);
    if (normalised.empty()) {
        return true;   // ambiguous: refuse
    }
    // The slot / read-only rules live in one place: storage_path_protected() (storage_service).
    // It is given the path as the file systems resolve it (normalised components).
    return storage_path_protected(normalised.c_str());
}

bool server_path_in_img_tmp(const char *vfs_path)
{
    std::vector<std::string> comps;
    return !server_path_protected(vfs_path) && path_components(vfs_path, comps) && is_img_tmp_file(comps);
}

// The folders server_path_rmdir_refused() keeps, normalised once (first call)
static const std::vector<std::string> &rmdir_keep_paths(void)
{
    // Folders the firmware needs that server_path_protected() leaves writable (refused with 403
    // even when empty: removing one breaks a feature until the next boot). The mount roots
    // /sdcard, /sdcard/ro and /sdcard/img are protected already; they are listed again here so
    // that this list stays complete if those rules ever change.
    static const char *const kKeep[] = {
        STORAGE_LOG_MOUNT,        // /sdcard          card partition 2 (root)
        STORAGE_RO_MOUNT,         // /sdcard/ro       card partition 1
        STORAGE_IMG_MOUNT,        // /sdcard/img      card partition 3
        STORAGE_SETTINGS_MOUNT,   // /sdcard/config   settings LittleFS (flash)
        STORAGE_IMG_TMP_DIR,      // /sdcard/img/tmp  setup work folder
        STORAGE_LOG_MOUNT "/log", // /sdcard/log      text slots
        // Created at boot only (main.cpp), often empty
        STORAGE_LOG_MOUNT "/firmware",        // /sdcard/firmware      /ota upload staging (boot check
                                              //                       SDCardCheckFolderFilePresence)
        STORAGE_SETTINGS_MOUNT "/certs",      // /sdcard/config/certs  MQTT certificates
    };
    static const std::vector<std::string> keep = [] {
        std::vector<std::string> v;
        v.reserve(sizeof(kKeep) / sizeof(kKeep[0]));
        for (const char *k : kKeep) {
            v.push_back(normalised_path(k));
        }
        return v;
    }();
    return keep;
}

bool server_path_rmdir_refused(const char *vfs_path)
{
    if (server_path_protected(vfs_path)) {
        return true;   // also NULL and ambiguous paths
    }
    const std::string path = normalised_path(vfs_path);
    if (path.empty()) {
        return true;
    }
    for (const std::string &keep : rmdir_keep_paths()) {
        if (path == keep) {
            return true;
        }
    }
    return false;
}

// True if name (one file or folder name of a listing) can be put into a link / form action URL
// path as is: only ASCII letters, digits and . _ - + = , ; ( ) ! @ $ ~ : (an allowlist, so that
// nothing new can slip through), and not NULL or empty.
bool server_path_name_safe_for_form(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return false;
    }
    for (const char *p = name; *p != '\0'; p++) {
        const unsigned char c = (unsigned char)*p;
        const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!alnum && strchr("._-+=,;()!@$~:", c) == NULL) {
            return false;
        }
    }
    return true;
}

std::string server_path_html_escape(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        switch (c) {
            case '&':  out += "&amp;";  break;
            case '<':  out += "&lt;";   break;
            case '>':  out += "&gt;";   break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&#39;";  break;
            default:   out += c;        break;
        }
    }
    return out;
}

// /sdcard/<a>/<b>/... (comps already normalised: lower case)
static bool under(const std::vector<std::string> &comps, const char *a, const char *b = nullptr)
{
    if (comps.size() < 2 || comps[0] != "sdcard" || comps[1] != a) {
        return false;
    }
    return (b == nullptr) || (comps.size() >= 3 && comps[2] == b);
}

bool server_path_read_refused(const char *vfs_path)
{
    if (vfs_path == NULL || isWlanSecretFile(vfs_path)) {
        return true;
    }
    std::vector<std::string> comps;
    if (!path_components(vfs_path, comps)) {
        return true;   // ambiguous: may resolve to a refused file
    }
    return under(comps, "ro", "config_seed") || under(comps, "ro", "config");
}

bool server_path_read_sensitive(const char *vfs_path)
{
    if (server_path_read_refused(vfs_path)) {
        return true;
    }
    std::vector<std::string> comps;
    if (!path_components(vfs_path, comps)) {
        return true;
    }
    return under(comps, "config");
}


// ---- /editflow?task=copy and ?task=cutref (see server_path.h) ----

static bool starts_with(const std::string &s, const char *prefix)
{
    return s.compare(0, strlen(prefix), prefix) == 0;
}

static bool ends_with_ci(const std::string &s, const char *suffix)
{
    const size_t n = strlen(suffix);
    if (s.size() < n) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)s[s.size() - n + i]) != tolower((unsigned char)suffix[i])) {
            return false;
        }
    }
    return true;
}

// Written as the handler opens it: exact prefix, no "//" (another mount point or folder than it reads)
static bool written_under(const char *vfs_path, const char *prefix)
{
    if (vfs_path == NULL) {
        return false;
    }
    const std::string raw(vfs_path);
    return starts_with(raw, prefix) && raw.size() > strlen(prefix) && raw.find("//") == std::string::npos;
}

// A file in /sdcard/img/tmp, written as such
static bool editflow_img_tmp(const char *vfs_path)
{
    return written_under(vfs_path, "/sdcard/img/tmp/") && server_path_in_img_tmp(vfs_path);
}

bool server_path_config_jpg(const char *vfs_path)
{
    static const char prefix[] = "/sdcard/config/";
    if (!written_under(vfs_path, prefix) || server_path_protected(vfs_path)) {
        return false;
    }
    const std::string name = std::string(vfs_path).substr(sizeof(prefix) - 1);
    return name.find('/') == std::string::npos && name.size() > 4 && name[0] != '.' && name[0] != ' ' &&
           ends_with_ci(name, ".jpg");
}

// A target of copy: not protected, and a file in /sdcard/img/tmp or a plain *.jpg in /sdcard/config
static bool editflow_copy_target_ok(const char *vfs_path)
{
    return vfs_path != NULL && !server_path_protected(vfs_path) &&
           (editflow_img_tmp(vfs_path) || server_path_config_jpg(vfs_path));
}

server_path_copy_kind server_path_editflow_copy(const char *in, const char *out)
{
    if (in == NULL || out == NULL) {
        return SERVER_PATH_COPY_REFUSED;
    }
    if (strcmp(in, SERVER_PATH_CONFIG_INI_NEW) == 0 && strcmp(out, SERVER_PATH_CONFIG_INI) == 0) {
        return SERVER_PATH_COPY_CONFIG_INI;
    }
    if (editflow_img_tmp(in) && editflow_copy_target_ok(out)) {
        return SERVER_PATH_COPY_CARD;
    }
    return SERVER_PATH_COPY_REFUSED;
}

bool server_path_editflow_cutref(const char *in, const char *out, const char *out2)
{
    // Cuts only into the setup work folder: the page copies the markers into /config afterwards (copy task)
    // (editflow_img_tmp: not protected either, see server_path_in_img_tmp)
    return (editflow_img_tmp(in) || server_path_config_jpg(in)) && editflow_img_tmp(out) && editflow_img_tmp(out2);
}
