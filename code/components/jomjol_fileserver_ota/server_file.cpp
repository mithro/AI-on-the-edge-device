/* HTTP File Server Example

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include "server_file.h"

#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>
#include <sys/param.h>
#include <sys/unistd.h>
#include <sys/stat.h>
#include <errno.h>

#ifdef __cplusplus
extern "C" {
#endif
#include <dirent.h>
#ifdef __cplusplus
}
#endif

#include "esp_err.h"
#include "esp_log.h"

#include "esp_vfs.h"
#include <esp_spiffs.h>
#include "esp_http_server.h"

#include "../../include/defines.h"
#include "ClassLogFile.h"

#include "MainFlowControl.h"

#include "server_help.h"
#include "md5.h"
#ifdef ENABLE_MQTT
    #include "interface_mqtt.h"
#endif //ENABLE_MQTT
#include "server_GPIO.h"

#include "Helper.h"
#include "miniz.h"
#include "basic_auth.h"
#include "sd_partitions.h"
#include "settings_fs.h"
#include "storage_paths.h"
#include "storage_service.h"
#include "server_log_api.h"
#include "img_tmp.h"

static const char *TAG = "OTA FILE";

struct file_server_data {
    /* Base path of file storage */
    char base_path[ESP_VFS_PATH_MAX + 1];

    /* Scratch buffer for temporary storage during file transfer */
    char scratch[SERVER_FILER_SCRATCH_BUFSIZE];
};

#include <iostream>
#include <sys/types.h>
#include <dirent.h>

using namespace std;

string SUFFIX_ZW = "_tmp";

static esp_err_t send_logfile(httpd_req_t *req, bool send_full_file);
static esp_err_t send_datafile(httpd_req_t *req, bool send_full_file);

esp_err_t get_numbers_file_handler(httpd_req_t *req)
{
    std::string ret = flowctrl.getNumbersName();

//    ESP_LOGI(TAG, "Result get_numbers_file_handler: %s", ret.c_str());

    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_type(req, "text/plain");

    httpd_resp_sendstr_chunk(req, ret.c_str());
    httpd_resp_sendstr_chunk(req, NULL);

    return ESP_OK;
}

esp_err_t get_data_file_handler(httpd_req_t *req)
{
    // fork (storage split): the data CSV is a ring of preallocated day slots on card partition 2.
    // The list keeps upstream's file names (data_YYYY-MM-DD.csv, tab separated) so the pages
    // can still pick a day; the day is read with GET /api/v1/log?kind=data&day=YYYY-MM-DD.
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_type(req, "text/plain");

    std::vector<long> days;
    if (storage_text_available("data") && storage_text_days("data", days)) {
        for (long day : days) {
            std::string name = "data_" + storage_day_format(day) + ".csv\t";
            httpd_resp_sendstr_chunk(req, name.c_str());
        }
    }

    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

esp_err_t get_tflite_file_handler(httpd_req_t *req)
{
    // Models are in the settings partition (/config, uploads) and on the card's read only
    // partition (/ro/models). Paths are returned relative to /sdcard, as config.ini uses them.
    // The relative names are the absolute paths minus the leading "/sdcard".
    static const char *const dirs[][2] = {
        {STORAGE_SETTINGS_MOUNT, STORAGE_SETTINGS_MOUNT + sizeof(STORAGE_LOG_MOUNT) - 1},
        {STORAGE_MODELS_DIR, STORAGE_MODELS_DIR + sizeof(STORAGE_LOG_MOUNT) - 1},
    };

    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_type(req, "text/plain");

    for (const auto &d : dirs) {
        ESP_LOGD(TAG, "Suche TFLITE in %s", d[0]);

        DIR *dir = opendir(d[0]);
        if (dir == NULL) {
            continue;   // partition missing or not mounted
        }

        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL)
        {
            std::string _filename = std::string(entry->d_name);
            ESP_LOGD(TAG, "File: %s", _filename.c_str());

            // ignore all files with starting dot (hidden files)
            if (_filename.rfind(".", 0) == 0) {
                continue;
            }

            std::string _fileext = _filename;
            size_t pos = _fileext.find_last_of(".");
            if (pos != std::string::npos)
                _fileext = _fileext.erase(0, pos + 1);

            ESP_LOGD(TAG, " Extension: %s", _fileext.c_str());

            if ((_fileext == "tfl") || (_fileext == "tflite"))
            {
                _filename = std::string(d[1]) + "/" + _filename + "\t";
                httpd_resp_sendstr_chunk(req, _filename.c_str());
            }
        }
        closedir(dir);
    }

    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

/* One row of the file server listing. The server does not URL-decode paths (get_path_from_uri() in
 * server_help.cpp), so a percent-encoded link to a name with other characters would not find the
 * file: only a name that passes server_path_name_safe_for_form() (an allowlist of ASCII letters,
 * digits and . _ - + = , ; ( ) ! @ $ ~ :, none of which changes or breaks the URL path or the
 * quoted attribute) gets a link and a Delete button, with the name as is. Any other name is shown
 * as HTML-escaped text, with no link and no Delete button; open or delete it another way.
 * uripath (the folder, as the request gave it) is HTML-escaped in both attributes. */
static void send_dir_row(httpd_req_t *req, const char *uripath, const char *name, bool is_dir,
                         const char *entrytype, const char *entrysize, bool deletable)
{
    const bool name_safe = server_path_name_safe_for_form(name);
    const std::string uripath_html = server_path_html_escape(uripath);
    const std::string name_html = server_path_html_escape(name);

    httpd_resp_sendstr_chunk(req, "<tr><td>");
    if (name_safe) {
        httpd_resp_sendstr_chunk(req, "<a href=\"/fileserver");
        httpd_resp_sendstr_chunk(req, uripath_html.c_str());
        httpd_resp_sendstr_chunk(req, name_html.c_str());
        if (is_dir) {
            httpd_resp_sendstr_chunk(req, "/");
        }
        httpd_resp_sendstr_chunk(req, "\">");
        httpd_resp_sendstr_chunk(req, name_html.c_str());
        httpd_resp_sendstr_chunk(req, "</a>");
    } else {
        httpd_resp_sendstr_chunk(req, name_html.c_str());
    }
    httpd_resp_sendstr_chunk(req, "</td><td>");
    httpd_resp_sendstr_chunk(req, entrytype);
    httpd_resp_sendstr_chunk(req, "</td><td>");
    httpd_resp_sendstr_chunk(req, entrysize);
    if (deletable && name_safe) {
        httpd_resp_sendstr_chunk(req, "</td><td>");
        httpd_resp_sendstr_chunk(req, "<form method=\"post\" action=\"/delete");
        httpd_resp_sendstr_chunk(req, uripath_html.c_str());
        httpd_resp_sendstr_chunk(req, name_html.c_str());
        httpd_resp_sendstr_chunk(req, "\"><button type=\"submit\">Delete</button></form>");
    }
    httpd_resp_sendstr_chunk(req, "</td></tr>\n");
}

/* File systems mounted below the file server root (/sdcard is card partition 2). readdir()
 * on partition 2 does not show them, so the root listing adds them as directories. */
struct sub_mount_t {
    const char *name;   // directory name below /sdcard
    bool (*mounted)(void);
};
static bool sub_mount_ro(void) { return sd_partitions_is_mounted(STORAGE_PART_RO); }
static bool sub_mount_img(void) { return sd_partitions_is_mounted(STORAGE_PART_IMG); }
static const sub_mount_t s_sub_mounts[] = {
    {STORAGE_SETTINGS_MOUNT + sizeof(STORAGE_LOG_MOUNT), settings_fs_mounted},   // "config" (LittleFS, flash)
    {STORAGE_RO_MOUNT + sizeof(STORAGE_LOG_MOUNT), sub_mount_ro},                // "ro" (card partition 1)
    {STORAGE_IMG_MOUNT + sizeof(STORAGE_LOG_MOUNT), sub_mount_img},              // "img" (card partition 3)
};

static bool is_sub_mount_name(const char *name)
{
    for (const auto &m : s_sub_mounts) {
        if (strcmp(m.name, name) == 0) {
            return true;
        }
    }
    return false;
}

/* Send HTTP response with a run-time generated html consisting of
 * a list of all files and folders under the requested path.
 * In case of SPIFFS this returns empty list when path is any
 * string other than '/', since SPIFFS doesn't support directories */
static esp_err_t http_resp_dir_html(httpd_req_t *req, const char *dirpath, const char *uripath, bool readonly, bool sensitive)
{
    char entrypath[FILE_PATH_MAX];
    char entrysize[16];
    const char *entrytype;

    struct dirent *entry;
    struct stat entry_stat;

    char dirpath_corrected[FILE_PATH_MAX];
    strcpy(dirpath_corrected, dirpath);

    file_server_data *server_data = (file_server_data *)req->user_ctx;

    if ((strlen(dirpath_corrected) - 1) > strlen(server_data->base_path)) {
        // if dirpath is not mountpoint, the last "\" needs to be removed
        dirpath_corrected[strlen(dirpath_corrected) - 1] = '\0';
    }

    // The root "/sdcard/" lists card partition 2 plus the file systems mounted below it.
    // It is listed even when partition 2 is missing, as long as one of those is mounted.
    const bool is_root = strlen(dirpath) == strlen(server_data->base_path) + 1;
    bool any_sub_mount = false;
    if (is_root) {
        for (const auto &m : s_sub_mounts) {
            any_sub_mount = any_sub_mount || m.mounted();
        }
    }

    DIR *pdir = NULL;
    if (!is_root || sd_partitions_is_mounted(STORAGE_PART_LOG)) {
        pdir = opendir(dirpath_corrected);
    }

    const size_t dirpath_len = strlen(dirpath);
    ESP_LOGD(TAG, "Dirpath: <%s>, Pathlength: %d", dirpath, dirpath_len);

    // Retrieve the base path of file storage to construct the full path
    strlcpy(entrypath, dirpath, sizeof(entrypath));
    ESP_LOGD(TAG, "entrypath: <%s>", entrypath);

    if (!pdir && !any_sub_mount && is_root && !sd_partitions_is_mounted(STORAGE_PART_LOG)) {
        return send_storage_unavailable_page(req);   // nothing at all to list
    }
    if (!pdir && !any_sub_mount) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to stat dir: " + std::string(dirpath) + "!");
        // Respond with 404 Not Found
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, get404());
        return ESP_FAIL;
    }

    if (!sensitive) {   // never let a page on another site read a sensitive listing (server_path_read_sensitive)
        httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    }

    // Send HTML file header
    httpd_resp_sendstr_chunk(req, "<!DOCTYPE html><html lang=\"en\" xml:lang=\"en\"><head>");
    httpd_resp_sendstr_chunk(req, "<link href=\"/file_server.css\" rel=\"stylesheet\">");
    httpd_resp_sendstr_chunk(req, "<link href=\"/firework.css\" rel=\"stylesheet\">");
    httpd_resp_sendstr_chunk(req, "<script type=\"text/javascript\" src=\"/jquery-3.6.0.min.js\"></script>");
    httpd_resp_sendstr_chunk(req, "<script type=\"text/javascript\" src=\"/firework.js\"></script></head>");

    httpd_resp_sendstr_chunk(req, "<body>");

    httpd_resp_sendstr_chunk(req, "<table class=\"fixed\" border=\"0\" width=100% style=\"font-family: arial\">");
    httpd_resp_sendstr_chunk(req, "<tr><td style=\"vertical-align: top;width: 300px;\"><h2>Fileserver</h2></td>"
                                  "<td rowspan=\"2\"><table border=\"0\" style=\"width:100%\"><tr><td style=\"width:80px\">"
                                  "<label for=\"newfile\">Source</label></td><td colspan=\"2\">"
                                  "<input id=\"newfile\" type=\"file\" onchange=\"setpath()\" style=\"width:100%;\"></td></tr>"
                                  "<tr><td><label for=\"filepath\">Destination</label></td><td>"
                                  "<input id=\"filepath\" type=\"text\" style=\"width:94%;\"></td><td>"
                                  "<button id=\"upload\" type=\"button\" class=\"button\" onclick=\"upload()\">Upload</button></td></tr>"
                                  "</table></td></tr><tr></tr><tr><td colspan=\"2\">"
                                  "<button style=\"font-size:16px; padding: 5px 10px\" id=\"dirup\" type=\"button\" onclick=\"dirup()\""
                                  "disabled>&#129145; Directory up</button><span style=\"padding-left:15px\" id=\"currentpath\">"
                                  "</span></td></tr>");
    httpd_resp_sendstr_chunk(req, "</table>");
    if (readonly) {
        httpd_resp_sendstr_chunk(req, "<p style=\"font-family: arial\">Read only here: card partition 1, or "
                                      "preallocated log / image slots that the firmware writes directly "
                                      "(deleting or replacing them would corrupt the card). Files can be "
                                      "downloaded.</p>");
    }

    httpd_resp_sendstr_chunk(req, "<script type=\"text/javascript\" src=\"/file_server.js\"></script>");
    httpd_resp_sendstr_chunk(req, "<script type=\"text/javascript\">initFileServer();</script>");

    // "DELETE ALL!" form action. dirpath comes from the request URI (not URL-decoded, see
    // send_dir_row()), so it is HTML-escaped before it goes into the quoted attribute.
    std::string _zw = std::string(dirpath);
    _zw = _zw.substr(8, _zw.length() - 8);
    _zw = "/delete/" + server_path_html_escape(_zw) + "?task=deldircontent";

    // Send file-list table definition and column labels
    httpd_resp_sendstr_chunk(req, "<table id=\"files_table\">"
                                  "<col width=\"800px\"><col width=\"300px\"><col width=\"300px\"><col width=\"100px\">"
                                  "<thead><tr><th>Name</th><th>Type</th><th>Size</th>");

    if (!readonly) {
        httpd_resp_sendstr_chunk(req, "<th><form method=\"post\" action=\"");
        httpd_resp_sendstr_chunk(req, _zw.c_str());
        httpd_resp_sendstr_chunk(req, "\"><button type=\"submit\">DELETE ALL!</button></form></th></tr>");
    }

    httpd_resp_sendstr_chunk(req, "</thead><tbody>\n");

    if (is_root) {
        for (const auto &m : s_sub_mounts) {
            if (m.mounted()) {
                send_dir_row(req, uripath, m.name, true, "directory (mount)", "-", false);
            }
        }
    }

    // Iterate over all files / folders and fetch their names and sizes
    while (pdir && (entry = readdir(pdir)) != NULL) {
        // wlan.ini (and its copies, any case, any folder) is never listed or served
        if (isWlanSecretFile(entry->d_name)) {
            continue;
        }
        if (is_root && is_sub_mount_name(entry->d_name)) {
            continue;   // hidden behind the mount of the same name, listed above
        }
        entrytype = (entry->d_type == DT_DIR ? "directory" : "file");

        strlcpy(entrypath + dirpath_len, entry->d_name, sizeof(entrypath) - dirpath_len);
        ESP_LOGD(TAG, "Entrypath: %s", entrypath);
        // Never served, so not listed either: ro/config_seed/ (old passwords and keys that can never be
        // deleted from the read-only partition), names that may resolve to another file (server_path_read_refused)
        if (server_path_read_refused(entrypath)) {
            continue;
        }

        if (stat(entrypath, &entry_stat) == -1) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to stat " + std::string(entrytype) + ": " + std::string(entry->d_name));
            continue;
        }

        if (entry->d_type == DT_DIR) {
            strcpy(entrysize, "-");
        }
        else {
            if (entry_stat.st_size >= 1024) {
                sprintf(entrysize, "%ld KiB", entry_stat.st_size / 1024); // kBytes
            }
            else {
                sprintf(entrysize, "%ld B", entry_stat.st_size); // Bytes
            }
        }

        ESP_LOGD(TAG, "Found %s: %s (%s bytes)", entrytype, entry->d_name, entrysize);

        // No delete button for protected entries (slot files, manifests, ALIGNPAD.SYS, ...) or for
        // folders the firmware needs (server_path_rmdir_refused): the delete handler refuses them anyway.
        // A folder's button removes it only when it is empty (409 "Folder is not empty" otherwise, or
        // "Folder is not empty, in use or read only" on FatFs; it is emptied with DELETE ALL! inside it).
        // send_dir_row() also leaves the button out for a name outside its allowlist.
        const bool is_dir = (entry->d_type == DT_DIR);
        send_dir_row(req, uripath, entry->d_name, is_dir, entrytype, entrysize,
                     !readonly && (is_dir ? !server_path_rmdir_refused(entrypath) : !server_path_protected(entrypath)));
    }

    if (pdir) {
        closedir(pdir);
    }

    // Finish the file list table
    httpd_resp_sendstr_chunk(req, "</tbody></table>");

    // Send remaining chunk of HTML file to complete it
    httpd_resp_sendstr_chunk(req, "</body></html>");

    // Send empty chunk to signal HTTP response completion
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static esp_err_t logfileact_get_full_handler(httpd_req_t *req) {
    return send_logfile(req, true);
}

static esp_err_t logfileact_get_last_part_handler(httpd_req_t *req) {
    return send_logfile(req, false);
}

static esp_err_t datafileact_get_full_handler(httpd_req_t *req) {
    return send_datafile(req, true);
}

static esp_err_t datafileact_get_last_part_handler(httpd_req_t *req) {
    return send_datafile(req, false);
}

// fork (storage split): today's data CSV / message log from the preallocated slots (card
// partition 2), streamed through a fixed buffer. Same responses as GET /api/v1/log; the last-part
// variants send about the last LOGFILE_LAST_PART_BYTES, starting at a line boundary.
static esp_err_t send_datafile(httpd_req_t *req, bool send_full_file)
{
    return log_api_send_day(req, "data", LONG_MIN, UINT64_MAX,
                            send_full_file ? 0 : (uint64_t)LOGFILE_LAST_PART_BYTES);
}

static esp_err_t send_logfile(httpd_req_t *req, bool send_full_file)
{
    return log_api_send_day(req, "message", LONG_MIN, UINT64_MAX,
                            send_full_file ? 0 : (uint64_t)LOGFILE_LAST_PART_BYTES);
}

/* Handler to download a file kept on the server */
static esp_err_t download_get_handler(httpd_req_t *req)
{
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "download_get_handler");
    char filepath[FILE_PATH_MAX];
    FILE *fd = NULL;
    struct stat file_stat;
    ESP_LOGD(TAG, "uri: %s", req->uri);

    const char *filename = get_path_from_uri(filepath, ((struct file_server_data *)req->user_ctx)->base_path,
                                             req->uri  + sizeof("/fileserver") - 1, sizeof(filepath));    

    ESP_LOGD(TAG, "uri: %s, filename: %s, filepath: %s", req->uri, filename, filepath);

//    filename = get_path_from_uri(filepath, ((struct file_server_data *)req->user_ctx)->base_path,
//                                             req->uri, sizeof(filepath));

    if (!filename) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Filename is too long");
        /* Respond with 414 Error */
        httpd_resp_send_err(req, HTTPD_414_URI_TOO_LONG, "Filename too long");
        return ESP_FAIL;
    }

    /* config.ini (MQTT password, InfluxDB token), certificate keys and the paths below: only for a Host header
     * that names this device or with valid basic auth credentials (DNS rebinding: a page on another site whose
     * name resolves to the camera's IP must not read them), and never with "Access-Control-Allow-Origin: *". */
    const bool sensitive = server_path_read_sensitive(filepath);
    if (sensitive && !basic_auth_host_ok(req)) {
        return basic_auth_send_host_rejected(req);
    }
    /* Never served or listed: wlan.ini (404 as if missing), the read-only partition's config_seed/ (it can hold an
     * old config.ini and certificate keys that can never be deleted there), a stock card's config/ on partition 1,
     * and names that may resolve to another file than they read */
    if (server_path_read_refused(filepath)) {
        if (isWlanSecretFile(filepath)) {
            httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, get404());
            return ESP_FAIL;
        }
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Refused to serve " + std::string(filepath));
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Not served: settings seed on the read-only card partition, or an ambiguous file name");
        return ESP_FAIL;
    }

    /* Card partition of this path not mounted (no card, missing partition): serve the
     * built-in page instead of a bare 404, so a human sees what is wrong. */
    storage_part_t part;
    const bool on_card = sd_partitions_path_part(filepath, &part);
    const bool is_root = strcmp(filename, "/") == 0;   // listed with the mounts below it
    if (on_card && !sd_partitions_is_mounted(part) && !is_root) {
        return send_storage_unavailable_page(req);
    }

    /* If name has trailing '/', respond with directory contents */
    if (filename[strlen(filename) - 1] == '/') {
        // Partition 1 is write protected; the slot folders must not be changed through FatFS
        // (see server_path_protected): list them without delete buttons.
        bool readonly = (on_card && part == STORAGE_PART_RO) || server_path_protected(filepath);
        size_t buf_len = httpd_req_get_url_query_len(req) + 1;
        if (buf_len > 1) {
            char buf[buf_len];
            if (httpd_req_get_url_query_str(req, buf, buf_len) == ESP_OK) {
                ESP_LOGI(TAG, "Found URL query => %s", buf);
                char param[32];
                /* Get value of expected key from query string */
                if (httpd_query_key_value(buf, "readonly", param, sizeof(param)) == ESP_OK) {
                    ESP_LOGI(TAG, "Found URL query parameter => readonly=%s", param);
                    readonly = readonly || (strcmp(param,"true") == 0);
                }
            }
        }

        ESP_LOGD(TAG, "uri: %s, filename: %s, filepath: %s", req->uri, filename, filepath);
        return http_resp_dir_html(req, filepath, filename, readonly, sensitive);
    }

    // wlan.ini (and its copies) is never served: isWlanSecretFile() checks every component of the
    // path case-insensitively (also "..", "//", FAT short names, trailing dots). The URI is not
    // URL-decoded, so "%2F" or "%2E" stay literal characters of a file name.
    if (isWlanSecretFile(filepath) || (stat(filepath, &file_stat) == -1)) {

        /* If file not present on SPIFFS check if URI
         * corresponds to one of the hardcoded paths */
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to stat file: " + std::string(filepath) + "!");
        /* Respond with 404 Not Found */
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, get404());
        return ESP_FAIL;
    }

    fd = fopen(filepath, "r");
    if (!fd) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to read file: " + std::string(filepath) + "!");
        /* Respond with 404 Error */
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, get404());
        return ESP_FAIL;
    }

    if (!sensitive) {   // never let a page on another site read config.ini or a key (server_path_read_sensitive)
        httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    }

    ESP_LOGD(TAG, "Sending file: %s (%ld bytes)...", filename, file_stat.st_size);
    set_content_type_from_file(req, filename);

    /* Retrieve the pointer to scratch buffer for temporary storage */
    char *chunk = ((struct file_server_data *)req->user_ctx)->scratch;
    size_t chunksize;
    do {
        /* Read file in chunks into the scratch buffer */
        chunksize = fread(chunk, 1, SERVER_FILER_SCRATCH_BUFSIZE, fd);

        /* Send buffer contents as HTTP chunk. If empty this functions as a
         * last-chunk message, signaling end-of-response, to the HTTP client.
         * See RFC 2616, section 3.6.1 for details on Chunked Transfer Encoding. */
        if (httpd_resp_send_chunk(req, chunk, chunksize) != ESP_OK) {
            fclose(fd);
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "File sending failed!");
            /* Abort sending file */
            httpd_resp_sendstr_chunk(req, NULL);
            /* Respond with 500 Internal Server Error */
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to send file!");
            return ESP_FAIL;
        }

        /* Keep looping till the whole file is sent */
    } while (chunksize != 0);

    /* Close file after sending complete */
    fclose(fd);
    ESP_LOGD(TAG, "File successfully sent");

    return ESP_OK;
}

/* Handler to upload a file onto the server */
static esp_err_t upload_post_handler(httpd_req_t *req)
{
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "upload_post_handler");
    char filepath[FILE_PATH_MAX];
    FILE *fd = NULL;
    struct stat file_stat;

    ESP_LOGI(TAG, "uri: %s", req->uri);

    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    /* Skip leading "/upload" from URI to get filename */
    /* Note sizeof() counts NULL termination hence the -1 */
    const char *filename = get_path_from_uri(filepath, ((struct file_server_data *)req->user_ctx)->base_path,
                                             req->uri + sizeof("/upload") - 1, sizeof(filepath));
    if (!filename) {
        /* Respond with 413 Error */
        httpd_resp_send_err(req, HTTPD_414_URI_TOO_LONG, "Filename too long");
        return ESP_FAIL;
    }

    /* Filename cannot have a trailing '/' */
    if (filename[strlen(filename) - 1] == '/') {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Invalid filename: " + string(filename));
        /* Respond with 400 Bad Request */
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
        return ESP_FAIL;
    }

    /* WiFi settings files (WiFi + HTTP passwords) and the preallocated storage (slot folders,
     * manifests, ALIGNPAD.SYS, partition 1) can't be written through the file server */
    if (server_path_protected(filepath)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Not allowed to upload protected file: " + string(filename));
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, isWlanSecretFile(filepath) ? "Not allowed to upload wlan.ini" :
                            "Protected path: preallocated storage or read only partition");
        return ESP_FAIL;
    }

    if (stat(filepath, &file_stat) == 0) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "File already exists: " + string(filepath));
        /* Respond with 400 Bad Request */
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "File already exists");
        return ESP_FAIL;
    }

    /* File cannot be larger than a limit */
    if (req->content_len > MAX_FILE_SIZE) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "File too large: " + to_string(req->content_len) + " bytes");
        /* Respond with 400 Bad Request */
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "File size must be less than "
                            MAX_FILE_SIZE_STR "!");
        /* Return failure to close underlying connection else the
         * incoming file content will keep the socket busy */
        return ESP_FAIL;
    }

    /* Writing work (OTA staging into /sdcard/firmware, setup files): this task's card reads, part of
     * the FatFS write, may wait up to 30 s for a busy card instead of failing the write partway
     * (sd_partitions.h). Only while this upload runs; httpd's readers keep the 1.5 s limit. */
    SdLongWaitScope long_wait;
    storage_img_tmp_prepare_for(filepath);   // setup pages upload into /img/tmp (made on demand)
    fd = fopen(filepath, "w");
    if (!fd) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to create file: " + string(filepath));
        /* Respond with 500 Internal Server Error */
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to create file");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Receiving file: %s...", filename);

    /* Retrieve the pointer to scratch buffer for temporary storage */
    char *buf = ((struct file_server_data *)req->user_ctx)->scratch;
    int received;

    /* Content length of the request gives
     * the size of the file being uploaded */
    int remaining = req->content_len;

    while (remaining > 0) {

        ESP_LOGI(TAG, "Remaining size: %d", remaining);
        /* Receive the file part by part into a buffer */
        if ((received = httpd_req_recv(req, buf, MIN(remaining, SERVER_FILER_SCRATCH_BUFSIZE))) <= 0) {
            if (received == HTTPD_SOCK_ERR_TIMEOUT) {
                /* Retry if timeout occurred */
                continue;
            }

            /* In case of unrecoverable error,
             * close and delete the unfinished file*/
            fclose(fd);
            unlink(filepath);

            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "File reception failed!");
            /* Respond with 500 Internal Server Error */
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to receive file");
            return ESP_FAIL;
        }

        /* Write buffer content to file on storage */
        if (received && (received != fwrite(buf, 1, received, fd))) {
            /* Couldn't write everything to file!
             * Storage may be full? */
            fclose(fd);
            unlink(filepath);

            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "File write failed!");
            /* Respond with 500 Internal Server Error */
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to write file to storage");
            return ESP_FAIL;
        }

        /* Keep track of remaining size of
         * the file left to be uploaded */
        remaining -= received;
    }

    /* Close file upon upload completion */
    fclose(fd);
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "File saved: " + string(filename));
    ESP_LOGI(TAG, "File reception completed");

    string s = req->uri;
    if (isInString(s, "?md5")) {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Calculate and return MD5 sum...");
        
        fd = fopen(filepath, "r");
        if (!fd) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to open file for reading: " + string(filepath));
            /* Respond with 500 Internal Server Error */
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to open file for reading");
            return ESP_FAIL;
        }

        uint8_t result[16];
        string md5hex = "";
        string response = "{\"md5\":";
        char hex[3];

        md5File(fd, result);
        fclose(fd);

        for (int i = 0; i < sizeof(result); i++) {
            snprintf(hex, sizeof(hex), "%02x", result[i]);
            md5hex.append(hex);
        }

        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "MD5 of " + string(filepath) + ": " + md5hex);
        response.append("\"" + md5hex + "\"");
        response.append("}");

        httpd_resp_sendstr(req, response.c_str());
    }
    else {  // Return file server page
        std::string directory = std::string(filepath);
        size_t zw = directory.find("/");
        size_t found = zw;
        while (zw != std::string::npos)
        {
            zw = directory.find("/", found+1);  
            if (zw != std::string::npos)
                found = zw;
        }

        int start_fn = strlen(((struct file_server_data *)req->user_ctx)->base_path);
        ESP_LOGD(TAG, "Directory: %s, start_fn: %d, found: %d", directory.c_str(), start_fn, found);
        directory = directory.substr(start_fn, found - start_fn + 1);
        directory = "/fileserver" + directory;
    //    ESP_LOGD(TAG, "Directory danach 2: %s", directory.c_str());

        /* Redirect onto root to see the updated file list */
        if (strcmp(filename, "/config/config.ini") == 0 ||
            strcmp(filename, "/config/config.ini.new") == 0 || // temporary upload of SaveConfigTextToServer()
            strcmp(filename, "/config/ref0.jpg") == 0 ||
            strcmp(filename, "/config/ref0_org.jpg") == 0 ||
            strcmp(filename, "/config/ref1.jpg") == 0 ||
            strcmp(filename, "/config/ref1_org.jpg") == 0 ||
            strcmp(filename, "/config/reference.jpg") == 0 ||
            strcmp(filename, "/img/tmp/ref0.jpg") == 0 ||
            strcmp(filename, "/img/tmp/ref0_org.jpg") == 0 ||
            strcmp(filename, "/img/tmp/ref1.jpg") == 0 ||
            strcmp(filename, "/img/tmp/ref1_org.jpg") == 0 ||
            strcmp(filename, "/img/tmp/reference.jpg") == 0 ) 
        { 
            httpd_resp_set_status(req, HTTPD_200); // Avoid reloading of folder content
        }
        else {
            httpd_resp_set_status(req, "303 See Other"); // Reload folder content after upload
        }

        httpd_resp_set_hdr(req, "Location", directory.c_str());
        httpd_resp_sendstr(req, "File uploaded successfully");
    }

    return ESP_OK;
}

/* Handler to delete a file from the server */
static esp_err_t delete_post_handler(httpd_req_t *req)
{
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "delete_post_handler");
    SdLongWaitScope long_wait;   // writing work (FatFS unlink), see upload_post_handler
    char filepath[FILE_PATH_MAX];
    struct stat file_stat;

//////////////////////////////////////////////////////////////
    char _query[200];
    char _valuechar[30];    
    std::string fn = "/sdcard/firmware/";
    std::string _task;
    std::string directory;
    std::string zw; 

    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (httpd_req_get_url_query_str(req, _query, 200) == ESP_OK)
    {
        ESP_LOGD(TAG, "Query: %s", _query);
        
        if (httpd_query_key_value(_query, "task", _valuechar, 30) == ESP_OK)
        {
            LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "task is found: " + string(_valuechar));
            _task = std::string(_valuechar);
        }
    }

    if (_task.compare("deldircontent") == 0)
    {
        /* Skip leading "/delete" from URI to get filename */
        /* Note sizeof() counts NULL termination hence the -1 */
        const char *filename = get_path_from_uri(filepath, ((struct file_server_data *)req->user_ctx)->base_path,
                                                req->uri  + sizeof("/delete") - 1, sizeof(filepath));
        if (!filename) {
            /* Respond with 414 Error */
            httpd_resp_send_err(req, HTTPD_414_URI_TOO_LONG, "Filename too long");
            return ESP_FAIL;
        }
        zw = std::string(filename);
        if (zw.empty() || zw.back() != '/') {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Directory name must end with '/'");
            return ESP_FAIL;
        }
        zw = zw.substr(0, zw.length()-1);
        directory = "/fileserver" + zw + "/";
        zw = "/sdcard" + zw;
        ESP_LOGD(TAG, "Directory to delete: %s", zw.c_str());

        /* The slot folders (and partition 1) are never emptied: their files are preallocated and
         * written directly, so deleting them would corrupt the card. */
        if (server_path_protected(filepath)) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Not allowed to delete the content of protected folder: " + zw);
            httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Protected folder: preallocated storage or read only partition");
            return ESP_FAIL;
        }

        delete_all_in_directory(zw);
//        directory = std::string(filepath);
//        directory = "/fileserver" + directory;
        ESP_LOGD(TAG, "Location after delete directory content: %s", directory.c_str());
        /* Redirect onto root to see the updated file list */
//        httpd_resp_set_status(req, "303 See Other");
//        httpd_resp_set_hdr(req, "Location", directory.c_str());
//        httpd_resp_sendstr(req, "File deleted successfully");
//        return ESP_OK;        
    }
    else
    {
        /* Skip leading "/delete" from URI to get filename */
        /* Note sizeof() counts NULL termination hence the -1 */
        const char *filename = get_path_from_uri(filepath, ((struct file_server_data *)req->user_ctx)->base_path,
                                                req->uri  + sizeof("/delete") - 1, sizeof(filepath));
        if (!filename) {
            /* Respond with 500 Internal Server Error */
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Filename too long");
            return ESP_FAIL;
        }

        /* Filename cannot have a trailing '/' */
        if (filename[strlen(filename) - 1] == '/') {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Invalid filename: " + string(filename));
            /* Respond with 400 Bad Request */
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
            return ESP_FAIL;
        }

        /* wlan.ini (any folder, any case) and the preallocated storage (slot files, manifests,
         * ALIGNPAD.SYS, partition 1): unlinking a slot frees clusters the writers keep writing to */
        if (server_path_protected(filepath)) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to delete protected file : " + string(filename));
            httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, isWlanSecretFile(filepath) ? "Not allowed to delete wlan.ini" :
                                "Protected path: preallocated storage or read only partition");
            return ESP_FAIL;
        }

        if (stat(filepath, &file_stat) == -1) {
            int err = errno;
            /* ENOTDIR (a path component is a file), EINVAL (a name the file system refuses;
             * LittleFS also maps errors it does not know to EINVAL) and ENAMETOOLONG (a name too
             * long for the file system): no such file either */
            if (err != ENOENT && err != ENOTDIR && err != EINVAL && err != ENAMETOOLONG) {
                LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to delete file (stat errno " +
                                    std::to_string(err) + "): " + string(filename));
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to delete file");
                return ESP_FAIL;
            }
            /* Nothing to delete: say so (404) instead of "File successfully deleted". The pages'
             * FileDeleteOnServer() (readconfigcommon.js) treats this 404 as fine, e.g. the delete
             * of a leftover config.ini.new or /img/tmp staging file before a save. */
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "File does not exist: " + string(filename));
            httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File does not exist");
            return ESP_OK;
        }

        if (S_ISDIR(file_stat.st_mode)) {
            /* An empty folder is removed (as stock did through FatFs f_unlink); a folder with files is
             * emptied first with "DELETE ALL!" (task=deldircontent) inside it. Mount roots and the
             * folders the firmware needs (/sdcard/config, /sdcard/img/tmp, /sdcard/firmware, ...)
             * are never removed (server_path_rmdir_refused; the slot folders are protected above). */
            if (server_path_rmdir_refused(filepath)) {
                LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Not allowed to delete folder: " + string(filename));
                httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Protected folder: mount point or needed by the firmware");
                return ESP_FAIL;
            }
            if (rmdir(filepath) != 0) {
                int err = errno;
                if (err == ENOENT) {  /* gone between stat() and rmdir() */
                    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Folder does not exist: " + string(filename));
                    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File does not exist");
                    return ESP_OK;
                }
                /* Not empty: LittleFS LFS_ERR_NOTEMPTY -> ENOTEMPTY; EEXIST is the POSIX alternative */
                if (err == ENOTEMPTY || err == EEXIST) {
                    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Folder is not empty (errno " + std::to_string(err) +
                                        "): " + string(filename));
                    httpd_resp_send_custom_err(req, "409 Conflict", "Folder is not empty");
                    return ESP_FAIL;
                }
                /* FatFs maps FR_DENIED (not empty), FR_WRITE_PROTECTED and FR_LOCKED (open) all to
                 * EACCES: it cannot tell which */
                if (err == EACCES) {
                    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Folder is not empty, in use or read only (errno " +
                                        std::to_string(err) + "): " + string(filename));
                    httpd_resp_send_custom_err(req, "409 Conflict", "Folder is not empty, in use or read only");
                    return ESP_FAIL;
                }
                LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to delete folder (errno " +
                                    std::to_string(err) + "): " + string(filename));
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to delete folder");
                return ESP_FAIL;
            }
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Folder deleted: " + string(filename));
        }
        else {
            /* Delete file */
            if (unlink(filepath) != 0) {
                int err = errno;
                if (err == ENOENT) {  /* gone between stat() and unlink() */
                    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "File does not exist: " + string(filename));
                    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File does not exist");
                    return ESP_OK;
                }
                LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to delete file (errno " +
                                    std::to_string(err) + "): " + string(filename));
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to delete file");
                return ESP_FAIL;
            }
            LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "File deleted: " + string(filename));
        }
        ESP_LOGI(TAG, "File deletion completed");

        directory = std::string(filepath);
        size_t zw = directory.find("/");
        size_t found = zw;
        while (zw != std::string::npos)
        {
            zw = directory.find("/", found+1);  
            if (zw != std::string::npos)
                found = zw;
        }

        int start_fn = strlen(((struct file_server_data *)req->user_ctx)->base_path);
        ESP_LOGD(TAG, "Directory: %s, start_fn: %d, found: %d", directory.c_str(), start_fn, found);
        directory = directory.substr(start_fn, found - start_fn + 1);
        directory = "/fileserver" + directory;
        ESP_LOGD(TAG, "Directory danach 4: %s", directory.c_str());
    
        //////////////////////////////////////////////////////////////

        /* Redirect onto root to see the updated file list */
        if (strcmp(filename, "/config/config.ini") == 0 ||
            strcmp(filename, "/config/config.ini.new") == 0 || // temporary upload of SaveConfigTextToServer()
            strcmp(filename, "/config/ref0.jpg") == 0 ||
            strcmp(filename, "/config/ref0_org.jpg") == 0 ||
            strcmp(filename, "/config/ref1.jpg") == 0 ||
            strcmp(filename, "/config/ref1_org.jpg") == 0 ||
            strcmp(filename, "/config/reference.jpg") == 0 ||
            strcmp(filename, "/img/tmp/ref0.jpg") == 0 ||
            strcmp(filename, "/img/tmp/ref0_org.jpg") == 0 ||
            strcmp(filename, "/img/tmp/ref1.jpg") == 0 ||
            strcmp(filename, "/img/tmp/ref1_org.jpg") == 0 ||
            strcmp(filename, "/img/tmp/reference.jpg") == 0 ) 
        { 
            httpd_resp_set_status(req, HTTPD_200); // Avoid reloading of folder content
        }
        else {
            httpd_resp_set_status(req, "303 See Other"); // Reload folder content after upload
        }
    }

    httpd_resp_set_hdr(req, "Location", directory.c_str());
    httpd_resp_sendstr(req, "File successfully deleted");
    return ESP_OK;
}

void delete_all_in_directory(std::string _directory)
{
    SdLongWaitScope long_wait;   // writing work (OTA staging folder), see upload_post_handler
    struct dirent *entry;
    std::string filename;

    /* Never in the preallocated slot folders or partition 1 (see server_path_protected) */
    if (server_path_protected((_directory + "/").c_str())) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Not deleting the content of protected folder: " + _directory);
        return;
    }

    DIR *dir = opendir(_directory.c_str());
    if (!dir) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to stat dir: " + _directory);
        return;
    }

    /* Iterate over all files / folders and fetch their names and sizes */
    while ((entry = readdir(dir)) != NULL) {
        if (!(entry->d_type == DT_DIR)){
            filename = _directory + "/" + std::string(entry->d_name);
            // wlan.ini (and copies), ALIGNPAD.SYS, manifests and slot files are kept
            if (!isWlanSecretFile(entry->d_name) && !server_path_protected(filename.c_str())) {
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Deleting file: " + filename);
                /* Delete file */
                unlink(filename.c_str());
            }
        };
    }
    closedir(dir);
}

std::string unzip_new(std::string _in_zip_file, std::string _html_tmp, std::string _html_final, std::string _target_bin, std::string _main, bool _initial_setup)
{
    SdLongWaitScope long_wait;   // writing work (OTA update), see upload_post_handler
    int i, sort_iter;
    mz_bool status;
    size_t uncomp_size;
    mz_zip_archive zip_archive;
    void* p;
    char archive_filename[64];
    std::string zw, ret = "";
    std::string directory = "";

    ESP_LOGD(TAG, "miniz.c version: %s", MZ_VERSION);
    ESP_LOGD(TAG, "Zipfile: %s", _in_zip_file.c_str());

    // Now try to open the archive.
    memset(&zip_archive, 0, sizeof(zip_archive));
    status = mz_zip_reader_init_file(&zip_archive, _in_zip_file.c_str(), 0);
    if (!status)
    {
        ESP_LOGD(TAG, "mz_zip_reader_init_file() failed!");
        return ret;
    }

    // Get and print information about each file in the archive.
    int numberoffiles = (int)mz_zip_reader_get_num_files(&zip_archive);
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Files to be extracted: " + to_string(numberoffiles));

    sort_iter = 0;
    {
        memset(&zip_archive, 0, sizeof(zip_archive));
        status = mz_zip_reader_init_file(&zip_archive, _in_zip_file.c_str(), sort_iter ? MZ_ZIP_FLAG_DO_NOT_SORT_CENTRAL_DIRECTORY : 0);
        if (!status)
        {
            ESP_LOGD(TAG, "mz_zip_reader_init_file() failed!");
            return ret;
        }

        for (i = 0; i < numberoffiles; i++)
        {
            mz_zip_archive_file_stat file_stat;
            mz_zip_reader_file_stat(&zip_archive, i, &file_stat);
            /* WiFi settings (passwords) never come from a ZIP: they would bypass the try-then-import rule of
             * wlan.ini (SD card copy imported into flash only after it connected) and the flash master copy's
             * safe write. config/wlan.ini and config-initial/wlan.ini would land straight on the flash copy. */
            size_t nameLen = strlen(file_stat.m_filename);
            if (isWlanSecretFile(file_stat.m_filename) || (nameLen >= sizeof(archive_filename))) {
                LogFile.WriteToFile(ESP_LOG_WARN, TAG, std::string("ZIP: skipping ") +
                                    (isWlanSecretFile(file_stat.m_filename) ? "WiFi settings file (wlan.ini is never taken from a ZIP)"
                                                                            : "entry with a too long name") +
                                    ": " + file_stat.m_filename);
                continue;
            }
            memcpy(archive_filename, file_stat.m_filename, nameLen + 1);

            if (!file_stat.m_is_directory) {
            // Try to extract all the files to the heap.
            p = mz_zip_reader_extract_file_to_heap(&zip_archive, archive_filename, &uncomp_size, 0);
                if (!p)
                {
                    LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "mz_zip_reader_extract_file_to_heap() failed on file " + string(archive_filename));
                    mz_zip_reader_end(&zip_archive);
                    return ret;
                }
            
                // Save to File.
                zw = std::string(archive_filename);
                ESP_LOGD(TAG, "Rohfilename: %s", zw.c_str());

                if (toUpper(zw) == "FIRMWARE.BIN")
                {
                    zw = _target_bin + zw;
                    ret = zw;
                }
                else
                {
                    std::string _dir = getDirectory(zw);
                    if ((_dir == "config-initial") && !_initial_setup)
                    {
                        mz_free(p);
                        continue;
                    }
                    else
                    {
                        _dir = "config";
                        std::string _s1 = "config-initial";
                        FindReplace(zw, _s1, _dir);
                    }

                    if (_dir.length() > 0)
                    {
                        zw = _main + zw;
                    }
                    else
                    {
                        zw = _html_tmp + zw;
                    }

                }

                // files in the html folder shall be redirected to the temporary html folder
                if (zw.find(_html_final) == 0) {
                    FindReplace(zw, _html_final, _html_tmp);
                }
            
                if (isWlanSecretFile(zw.c_str())) {    // Target path (e.g. after config-initial -> config)
                    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "ZIP: skipping " + zw + " (wlan.ini is never taken from a ZIP)");
                    mz_free(p);
                    continue;
                }

                string filename_zw = zw + SUFFIX_ZW;

                ESP_LOGI(TAG, "File to extract: %s, Temp. Filename: %s", zw.c_str(), filename_zw.c_str());

                std::string folder = filename_zw.substr(0, filename_zw.find_last_of('/'));
                MakeDir(folder);

                // extrahieren in zwischendatei
                DeleteFile(filename_zw);

                FILE* fpTargetFile = fopen(filename_zw.c_str(), "wb");
                uint writtenbytes = 0;
                if (fpTargetFile != NULL) {
                    writtenbytes = fwrite(p, 1, (uint)uncomp_size, fpTargetFile);
                    if (fclose(fpTargetFile) != 0)
                        writtenbytes = 0;
                }
                
                bool isokay = true;

                if (writtenbytes == (uint)uncomp_size)
                {
                    isokay = true;
                }
                else
                {
                    isokay = false;
                    LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "ERROR in writting extracted file (function fwrite) extracted file \"" +
                            string(archive_filename) + "\", size " + to_string(uncomp_size));
                }

                DeleteFile(zw);
                if (!isokay)
                    LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "ERROR in fwrite \"" + string(archive_filename) + "\", size " + to_string(uncomp_size));
                isokay = isokay && RenameFile(filename_zw, zw);
                if (!isokay)
                    LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "ERROR in Rename \"" + filename_zw + "\" to \"" + zw);

                if (isokay)
                    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Successfully extracted file \"" + string(archive_filename) + "\", size " + to_string(uncomp_size));
                else
                {
                    LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "ERROR in extracting file \"" + string(archive_filename) + "\", size " + to_string(uncomp_size));
                    ret = "ERROR";
                }
                mz_free(p);
            }
        }

        // Close the archive, freeing any resources it was using
        mz_zip_reader_end(&zip_archive);
    }

    ESP_LOGD(TAG, "Success.");
    return ret;
}

void unzip(std::string _in_zip_file, std::string _target_directory){
    SdLongWaitScope long_wait;   // writing work (OTA update), see upload_post_handler
    int i, sort_iter;
    mz_bool status;
    size_t uncomp_size;
    mz_zip_archive zip_archive;
    void* p;
    char archive_filename[64];
    std::string zw;
//    static const char* s_Test_archive_filename = "testhtml.zip";

    ESP_LOGD(TAG, "miniz.c version: %s", MZ_VERSION);
    ESP_LOGD(TAG, "Zipfile: %s", _in_zip_file.c_str());
    ESP_LOGD(TAG, "Target Dir: %s", _target_directory.c_str());

    // Now try to open the archive.
    memset(&zip_archive, 0, sizeof(zip_archive));
    status = mz_zip_reader_init_file(&zip_archive, _in_zip_file.c_str(), 0);
    if (!status)
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "mz_zip_reader_init_file() failed!");
        return;
    }

    // Get and print information about each file in the archive.
    int numberoffiles = (int)mz_zip_reader_get_num_files(&zip_archive);
    for (sort_iter = 0; sort_iter < 2; sort_iter++)
    {
        memset(&zip_archive, 0, sizeof(zip_archive));
        status = mz_zip_reader_init_file(&zip_archive, _in_zip_file.c_str(), sort_iter ? MZ_ZIP_FLAG_DO_NOT_SORT_CENTRAL_DIRECTORY : 0);
        if (!status)
        {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "mz_zip_reader_init_file() failed!");
            return;
        }

        for (i = 0; i < numberoffiles; i++)
        {
            mz_zip_archive_file_stat file_stat;
            mz_zip_reader_file_stat(&zip_archive, i, &file_stat);
            /* WiFi settings (passwords) never come from a ZIP (see unzip_new) */
            size_t nameLen = strlen(file_stat.m_filename);
            zw = _target_directory + std::string(file_stat.m_filename);
            if (isWlanSecretFile(file_stat.m_filename) || isWlanSecretFile(zw.c_str()) || (nameLen >= sizeof(archive_filename))) {
                LogFile.WriteToFile(ESP_LOG_WARN, TAG, "ZIP: skipping " + zw + " (wlan.ini is never taken from a ZIP, or name too long)");
                continue;
            }
            memcpy(archive_filename, file_stat.m_filename, nameLen + 1);

            // Try to extract all the files to the heap.
            p = mz_zip_reader_extract_file_to_heap(&zip_archive, archive_filename, &uncomp_size, 0);
            if (!p)
            {
                LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "mz_zip_reader_extract_file_to_heap() failed!");
                mz_zip_reader_end(&zip_archive);
                return;
            }

            // Save to File.
            zw = std::string(archive_filename);
            zw = _target_directory + zw;
            ESP_LOGD(TAG, "File to extract: %s", zw.c_str());
            FILE* fpTargetFile = fopen(zw.c_str(), "wb");
            if (fpTargetFile == NULL) {
                LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "ZIP: unable to create " + zw);
                mz_free(p);
                continue;
            }
            fwrite(p, 1, (uint)uncomp_size, fpTargetFile);
            fclose(fpTargetFile);

            ESP_LOGD(TAG, "Successfully extracted file \"%s\", size %u", archive_filename, (uint)uncomp_size);
            //            ESP_LOGD(TAG, "File data: \"%s\"", (const char*)p);

            // We're done.
            mz_free(p);
        }

        // Close the archive, freeing any resources it was using
        mz_zip_reader_end(&zip_archive);
    }

    ESP_LOGD(TAG, "Success.");
}

void register_server_file_uri(httpd_handle_t server, const char *base_path)
{
    static struct file_server_data *server_data = NULL;

    /* Validate file storage base path */
    if (!base_path) {
//    if (!base_path || strcmp(base_path, "/spiffs") != 0) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "File server base_path not set");
//        return ESP_ERR_INVALID_ARG;
    }

    if (server_data) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "File server already started");
//        return ESP_ERR_INVALID_STATE;
    }

    /* Allocate memory for server data */
    server_data = (file_server_data *) calloc(1, sizeof(struct file_server_data));
    if (!server_data) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to allocate memory for server data");
//        return ESP_ERR_NO_MEM;
    }
    strlcpy(server_data->base_path, base_path,
            sizeof(server_data->base_path));

    /* URI handler for getting uploaded files */
//    char zw[sizeof(serverprefix)+1];
//    strcpy(zw, serverprefix);
//    zw[strlen(serverprefix)] = '*';
//    zw[strlen(serverprefix)+1] = '\0';    
//    ESP_LOGD(TAG, "zw: %s", zw);
    httpd_uri_t file_download = {
        .uri       = "/fileserver*",  // Match all URIs of type /path/to/file
        .method    = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(download_get_handler),
        .user_ctx  = server_data    // Pass server data as context
    };
    httpd_register_uri_handler(server, &file_download);

    httpd_uri_t file_datafileact = {
        .uri       = "/datafileact",  // Match all URIs of type /path/to/file
        .method    = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(datafileact_get_full_handler),
        .user_ctx  = server_data    // Pass server data as context
    };
    httpd_register_uri_handler(server, &file_datafileact);

    httpd_uri_t file_datafile_last_part_handle = {
        .uri       = "/data",  // Match all URIs of type /path/to/file
        .method    = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(datafileact_get_last_part_handler),
        .user_ctx  = server_data    // Pass server data as context
    };
    httpd_register_uri_handler(server, &file_datafile_last_part_handle);

    httpd_uri_t file_logfileact = {
        .uri       = "/logfileact",  // Match all URIs of type /path/to/file
        .method    = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(logfileact_get_full_handler),
        .user_ctx  = server_data    // Pass server data as context
    };
    httpd_register_uri_handler(server, &file_logfileact);

    httpd_uri_t file_logfile_last_part_handle = {
        .uri       = "/log",  // Match all URIs of type /path/to/file
        .method    = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(logfileact_get_last_part_handler),
        .user_ctx  = server_data    // Pass server data as context
    };
    httpd_register_uri_handler(server, &file_logfile_last_part_handle);

    /* URI handler for uploading files to server */
    httpd_uri_t file_upload = {
        .uri       = "/upload/*",   // Match all URIs of type /upload/path/to/file
        .method    = HTTP_POST,
        .handler = APPLY_BASIC_AUTH_FILTER(upload_post_handler),
        .user_ctx  = server_data    // Pass server data as context
    };
    httpd_register_uri_handler(server, &file_upload);

    /* URI handler for deleting files from server */
    httpd_uri_t file_delete = {
        .uri       = "/delete/*",   // Match all URIs of type /delete/path/to/file
        .method    = HTTP_POST,
        .handler = APPLY_BASIC_AUTH_FILTER(delete_post_handler),
        .user_ctx  = server_data    // Pass server data as context
    };
    httpd_register_uri_handler(server, &file_delete);
}
