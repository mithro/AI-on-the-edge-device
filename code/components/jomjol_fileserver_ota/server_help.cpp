#include "server_help.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <sys/param.h>
#include <sys/unistd.h>
#include <sys/stat.h>

#ifdef __cplusplus
extern "C" {
#endif
#include <dirent.h>
#ifdef __cplusplus
}
#endif

#include "esp_err.h"
#include "esp_log.h"
#include "Helper.h"
#include "esp_http_server.h"
#include "sd_partitions.h"
#include "storage_paths.h"
#include "storage_service.h"   // storage_path_protected(), once it exists (STORAGE_HAVE_PATH_PROTECTED)
#include "../../include/defines.h"

static const char *TAG = "SERVER HELP";

char scratch[SERVER_HELPER_SCRATCH_BUFSIZE];

bool endsWith(std::string const &str, std::string const &suffix) 
{
    if (str.length() < suffix.length()) {
        return false;
    }
    return str.compare(str.length() - suffix.length(), suffix.length(), suffix) == 0;
}

esp_err_t send_file(httpd_req_t *req, std::string filename)
{
    std::string _filename_old = filename;
    struct stat file_stat;
    bool _gz_file_exists = false;

    // Never serve the WiFi settings (passwords), whatever handler built the path
    if (isWlanSecretFile(filename.c_str())) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, get404());
        return ESP_FAIL;
    }

    ESP_LOGD(TAG, "old filename: %s", filename.c_str());
    std::string _filename_temp = std::string(filename) + ".gz";

    // Checks whether the file is available as .gz
    if (stat(_filename_temp.c_str(), &file_stat) == 0) {
        filename = _filename_temp;

        ESP_LOGD(TAG, "new filename: %s", filename.c_str());
        _gz_file_exists = true;
    }

    FILE *fd = fopen(filename.c_str(), "r");
    if (!fd)  {
        ESP_LOGE(TAG, "Failed to read file: %s", filename.c_str());
		
        /* Respond with 404 Error */
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, get404());
        return ESP_FAIL;
    }

    ESP_LOGD(TAG, "Sending file: %s ...", filename.c_str());

    /* For all files with the following file extention tell the webbrowser to cache them for 12h */
    if (endsWith(filename, ".html") ||
        endsWith(filename, ".htm") ||
        endsWith(filename, ".xml") ||
        endsWith(filename, ".css") ||
        endsWith(filename, ".js") ||
        endsWith(filename, ".map") ||
        endsWith(filename, ".jpg") ||
        endsWith(filename, ".jpeg") ||
        endsWith(filename, ".ico") ||
        endsWith(filename, ".png") ||
        endsWith(filename, ".gif") ||
        // endsWith(filename, ".zip") ||
        endsWith(filename, ".gz"))	{
        if (filename == STORAGE_HTML_DIR "/setup.html") {
            httpd_resp_set_hdr(req, "Clear-Site-Data", "\"*\"");
            set_content_type_from_file(req, filename.c_str());
        }
        else if (_gz_file_exists) {
            httpd_resp_set_hdr(req, "Cache-Control", "max-age=43200");
            httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
            set_content_type_from_file(req, _filename_old.c_str());
        }
        else {
            httpd_resp_set_hdr(req, "Cache-Control", "max-age=43200");
            set_content_type_from_file(req, filename.c_str());
        }
    }
    else {
        set_content_type_from_file(req, filename.c_str());
    }

    /* Retrieve the pointer to scratch buffer for temporary storage */
    char *chunk = scratch;
    size_t chunksize;
	
    do  {
        /* Read file in chunks into the scratch buffer */
        chunksize = fread(chunk, 1, SERVER_HELPER_SCRATCH_BUFSIZE, fd);

        /* Send the buffer contents as HTTP response chunk */
        if (httpd_resp_send_chunk(req, chunk, chunksize) != ESP_OK)  {
            fclose(fd);
            ESP_LOGE(TAG, "File sending failed!");
			
            /* Abort sending file */
            httpd_resp_sendstr_chunk(req, NULL);
			
            /* Respond with 500 Internal Server Error */
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to send file");
			
            return ESP_FAIL;
        }

        /* Keep looping till the whole file is sent */
    } while (chunksize != 0);

    /* Close file after sending complete */
    fclose(fd);
    ESP_LOGD(TAG, "File sending complete");
	
    return ESP_OK;    
}

/* Copies the full path into destination buffer and returns
 * pointer to path (skipping the preceding base path) */
const char* get_path_from_uri(char *dest, const char *base_path, const char *uri, size_t destsize)
{
    const size_t base_pathlen = strlen(base_path);
    size_t pathlen = strlen(uri);

    const char *quest = strchr(uri, '?');
    if (quest) {
        pathlen = MIN(pathlen, quest - uri);
    }
    const char *hash = strchr(uri, '#');
    if (hash) {
        pathlen = MIN(pathlen, hash - uri);
    }

    if (base_pathlen + pathlen + 1 > destsize) {
        /* Full path string won't fit into destination buffer */
        return NULL;
    }

    /* Construct full path (base + path) */
    strcpy(dest, base_path);
    strlcpy(dest + base_pathlen, uri, pathlen + 1);

    /* Return pointer to path, skipping the base */
    return dest + base_pathlen;
}

/* Set HTTP response content type according to file extension */
esp_err_t set_content_type_from_file(httpd_req_t *req, const char *filename)
{
    if (IS_FILE_EXT(filename, ".pdf")) {
        return httpd_resp_set_type(req, "application/x-pdf");
    }
    else if (IS_FILE_EXT(filename, ".htm")) {
        return httpd_resp_set_type(req, "text/html");
    }
    else if (IS_FILE_EXT(filename, ".html")) {
        return httpd_resp_set_type(req, "text/html");
    }
    else if (IS_FILE_EXT(filename, ".jpeg")) {
        return httpd_resp_set_type(req, "image/jpeg");
    }
    else if (IS_FILE_EXT(filename, ".jpg")) {
        return httpd_resp_set_type(req, "image/jpeg");
    }
    else if (IS_FILE_EXT(filename, ".gif")) {
        return httpd_resp_set_type(req, "image/gif");
    }
    else if (IS_FILE_EXT(filename, ".png")) {
        return httpd_resp_set_type(req, "image/png");
    }
    else if (IS_FILE_EXT(filename, ".ico")) {
        return httpd_resp_set_type(req, "image/x-icon");
    }
    else if (IS_FILE_EXT(filename, ".js")) {
        return httpd_resp_set_type(req, "application/javascript");
    }
    else if (IS_FILE_EXT(filename, ".css")) {
        return httpd_resp_set_type(req, "text/css");
    }
    else if (IS_FILE_EXT(filename, ".xml")) {
        return httpd_resp_set_type(req, "text/xml");
    }
    else if (IS_FILE_EXT(filename, ".zip")) {
        return httpd_resp_set_type(req, "application/x-zip");
    }
    else if (IS_FILE_EXT(filename, ".gz")) {
        return httpd_resp_set_type(req, "application/x-gzip");
    }

    /* This is a limited set only */
    /* For any other type always set as plain text */
    return httpd_resp_set_type(req, "text/plain");
}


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

static bool has_component(const std::vector<std::string> &comps, const char *name)
{
    for (const auto &c : comps) {
        if (c == name) {
            return true;
        }
    }
    return false;
}

// /sdcard/img/tmp/... (at least one name below tmp)
static bool is_img_tmp_file(const std::vector<std::string> &comps)
{
    return comps.size() >= 4 && comps[0] == "sdcard" && comps[1] == "img" && comps[2] == "tmp";
}

bool server_path_protected(const char *vfs_path)
{
    if (vfs_path == NULL || isWlanSecretFile(vfs_path)) {
        return true;
    }
#ifdef STORAGE_HAVE_PATH_PROTECTED
    if (storage_path_protected(vfs_path)) {
        return true;
    }
#endif
    std::vector<std::string> comps;
    if (!path_components(vfs_path, comps)) {
        return true;   // ambiguous: refuse
    }
    if (comps.empty() || comps[0] != "sdcard") {
        return false;  // not a card path (the rules below are about the card)
    }
    if (has_component(comps, "alignpad.sys")) {
        return true;
    }
    if (comps.size() < 2) {
        return false;  // /sdcard itself (partition 2 root: its files are checked one by one)
    }
    const std::string &top = comps[1];
    if (top == "log" || top == "ro") {
        return true;
    }
    if (top == "img") {
        // /sdcard/img/tmp itself and below are normal files; everything else is the image rings,
        // the manifest and partition 3's root.
        return !(comps.size() >= 3 && comps[2] == "tmp");
    }
    return false;
}

bool server_path_in_img_tmp(const char *vfs_path)
{
    std::vector<std::string> comps;
    return !server_path_protected(vfs_path) && path_components(vfs_path, comps) && is_img_tmp_file(comps);
}


static const char STORAGE_PAGE_HEAD[] =
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
    "<title>AI on the Edge: storage unavailable</title></head>"
    "<body style=\"font-family: arial, sans-serif\"><h1>AI on the Edge Device</h1>"
    "<p><b>The web pages are not available because SD card storage is missing.</b></p><ul>";

static const char STORAGE_PAGE_TAIL[] =
    "</ul><p>The camera and the API still work:</p><ul>"
    "<li><a href=\"/sysinfo\">/sysinfo</a> (system information)</li>"
    "<li><a href=\"/capture\">/capture</a> (camera image, no card needed)</li>"
    "<li><a href=\"/json\">/json</a> (last reading; only while the flow runs)</li>"
    "<li><a href=\"/api/v1/storage\">/api/v1/storage</a> (card and partition state)</li>"
    "<li><a href=\"/api/v1/log/recent\">/api/v1/log/recent</a> (recent log lines, kept in RAM)</li>"
    "<li><a href=\"/api/v1/log?kind=message&amp;tail=81920\">/api/v1/log?kind=message</a> "
    "(today's log on the card: needs a usable card with partition 2)</li>"
    "</ul><p>Firmware update without a card: POST the firmware .bin to /ota_direct, e.g. "
    "<code>curl -H \"Content-Type: application/octet-stream\" --data-binary @firmware.bin "
    "http://&lt;host&gt;/ota_direct</code></p>"
    "<p>Prepare or replace the card on a PC with tools/sdcard, then "
    "<a href=\"/reboot\">reboot</a>.</p></body></html>";

esp_err_t send_storage_unavailable_page(httpd_req_t *req)
{
    static const char *const names[STORAGE_PART_COUNT] = {
        "Partition 1 (read only: web pages, models)",
        "Partition 2 (logs and text)",
        "Partition 3 (images)",
    };

    std::string items;
    if (!sd_partitions_card_present()) {
        char buf[64];
        snprintf(buf, sizeof(buf), "<li>No SD card found (error 0x%x)</li>", (unsigned)sd_partitions_init_error());
        items += buf;
    }
    else if (sd_partitions_card_failed()) {
        items += "<li>The SD card stopped answering while running and was switched off "
                 "(repeated timeouts). Replace or reseat the card, then reboot.</li>";
    }
    else {
        for (int i = 0; i < STORAGE_PART_COUNT; i++) {
            storage_part_t part = (storage_part_t)i;
            const storage_part_info_t *info = sd_partitions_info(part);
            const char *state = sd_partitions_is_mounted(part) ? "mounted" :
                                (info && info->present ? "present but not mounted" : "missing");
            items += std::string("<li>") + names[i] + " at " + sd_partitions_mount_point(part) + ": " + state + "</li>";
        }
    }

    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, STORAGE_PAGE_HEAD);
    httpd_resp_sendstr_chunk(req, items.c_str());
    httpd_resp_sendstr_chunk(req, STORAGE_PAGE_TAIL);
    return httpd_resp_sendstr_chunk(req, NULL);
}
