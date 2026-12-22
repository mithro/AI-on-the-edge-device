#include "server_main.h"
#include "syslog.h"

#include <string>
#include <cstring>

#include "server_help.h"
#include "ClassLogFile.h"

#include "time_sntp.h"

#include "connect_wlan.h"
#include "read_wlanini.h"

#include "version.h"

#include "esp_wifi.h"
#include <netdb.h>

#include "MainFlowControl.h"
#include "esp_log.h"
#include "basic_auth.h"
#include "esp_chip_info.h"

#include <stdio.h>

#include "Helper.h"
#include "sd_partitions.h"
#include "settings_fs.h"
#include "storage_paths.h"
#include "storage_service.h"
#include "server_log_api.h"
#include "server_images.h"   // int-B: /api/v1/images, /api/v1/image
#include "server_diag.h"     // bench diagnostics: /api/v1/tasks, /api/v1/diag

httpd_handle_t server = NULL;   
std::string starttime = "";

static const char *TAG = "MAIN SERVER";

/* An HTTP GET handler */
esp_err_t info_get_handler(httpd_req_t *req)
{
#ifdef DEBUG_DETAIL_ON      
    LogFile.WriteHeapInfo("info_get_handler - Start");    
#endif

    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "info_get_handler");    
    char _query[200];
    char _valuechar[30];    
    std::string _task;

    if (httpd_req_get_url_query_str(req, _query, 200) != ESP_OK)
    {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid query string");
    }

    ESP_LOGD(TAG, "Query: %s", _query);

    if (httpd_query_key_value(_query, "type", _valuechar, 30) != ESP_OK)
    {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing or invalid 'type' query parameter (too long value?)");
    }

    ESP_LOGD(TAG, "type is found: %s", _valuechar);
    _task = std::string(_valuechar);

    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (_task.compare("GitBranch") == 0)
    {
        httpd_resp_sendstr(req, libfive_git_branch());
        return ESP_OK;        
    }
    else if (_task.compare("GitTag") == 0)
    {
        httpd_resp_sendstr(req, libfive_git_version());
        return ESP_OK;        
    }
    else if (_task.compare("GitRevision") == 0)
    {
        httpd_resp_sendstr(req, libfive_git_revision());
        return ESP_OK;        
    }
    else if (_task.compare("BuildTime") == 0)
    {
        httpd_resp_sendstr(req, build_time());
        return ESP_OK;        
    }
    else if (_task.compare("FirmwareVersion") == 0)
    {
        httpd_resp_sendstr(req, getFwVersion().c_str());
        return ESP_OK;        
    }
    else if (_task.compare("HTMLVersion") == 0)
    {
        httpd_resp_sendstr(req, getHTMLversion().c_str());
        return ESP_OK;        
    }
    else if (_task.compare("Hostname") == 0)
    {
        std::string zw;
        zw = getHostname();
        httpd_resp_sendstr(req, zw.c_str());
        return ESP_OK;        
    }
    else if (_task.compare("IP") == 0)
    {
        std::string zw;
        zw = getIPAddress();
        httpd_resp_sendstr(req, zw.c_str());
        return ESP_OK;        
    }
    else if (_task.compare("SSID") == 0)
    {
        std::string zw;
        zw = getSSID();
        httpd_resp_sendstr(req, zw.c_str());
        return ESP_OK;        
    }
    else if (_task.compare("FlowStatus") == 0)
    {
        std::string zw;
        zw = std::string("FlowStatus");
        httpd_resp_sendstr(req, zw.c_str());
        return ESP_OK;        
    }
    else if (_task.compare("Round") == 0)
    {
        char formated[10] = "";    
        snprintf(formated, sizeof(formated), "%d", getCountFlowRounds());
        httpd_resp_sendstr(req, formated);
        return ESP_OK;        
    }
    else if (_task.compare("SDCardPartitionSize") == 0)
    {
        std::string zw;
        zw = getSDCardPartitionSize();
        httpd_resp_sendstr(req, zw.c_str());
        return ESP_OK;        
    }
    else if (_task.compare("SDCardFreePartitionSpace") == 0)
    {
        std::string zw;
        zw = getSDCardFreePartitionSpace();
        httpd_resp_sendstr(req, zw.c_str());
        return ESP_OK;        
    }
    else if (_task.compare("SDCardPartitionAllocationSize") == 0)
    {
        std::string zw;
        zw = getSDCardPartitionAllocationSize();
        httpd_resp_sendstr(req, zw.c_str());
        return ESP_OK;        
    }
    else if (_task.compare("SDCardManufacturer") == 0)
    {
        std::string zw;
        zw = getSDCardManufacturer(); 
        httpd_resp_sendstr(req, zw.c_str());
        return ESP_OK;        
    }
    else if (_task.compare("SDCardName") == 0)
    {
        std::string zw;
        zw = getSDCardName(); 
        httpd_resp_sendstr(req, zw.c_str());
        return ESP_OK;        
    }
    else if (_task.compare("SDCardCapacity") == 0)
    {
        std::string zw;
        zw = getSDCardCapacity();
        httpd_resp_sendstr(req, zw.c_str());
        return ESP_OK;        
    }
    else if (_task.compare("SDCardSectorSize") == 0)
    {
        std::string zw;
        zw = getSDCardSectorSize();
        httpd_resp_sendstr(req, zw.c_str());
        return ESP_OK;        
    }
    else if (_task.compare("ChipCores") == 0)
    {
        esp_chip_info_t chipInfo;
        esp_chip_info(&chipInfo);
        httpd_resp_sendstr(req, to_string(chipInfo.cores).c_str());
        return ESP_OK;        
    }
    else if (_task.compare("ChipRevision") == 0)
    {
        esp_chip_info_t chipInfo;
        esp_chip_info(&chipInfo);
        httpd_resp_sendstr(req, to_string(chipInfo.revision).c_str());
        return ESP_OK;        
    }
    else if (_task.compare("ChipFeatures") == 0)
    {
        esp_chip_info_t chipInfo;
        esp_chip_info(&chipInfo);
        httpd_resp_sendstr(req, to_string(chipInfo.features).c_str());
        return ESP_OK;      
    }
    else
    {
        char formatted[256];
        snprintf(formatted, sizeof(formatted), "Unknown value for parameter info 'type': '%s'\n", _task.c_str());
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, formatted);
    }

    return ESP_OK;
}


esp_err_t starttime_get_handler(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    
    httpd_resp_send(req, starttime.c_str(), starttime.length()); 

    return ESP_OK;
}


esp_err_t hello_main_handler(httpd_req_t *req)
{
#ifdef DEBUG_DETAIL_ON      
    LogFile.WriteHeapInfo("hello_main_handler - Start");
#endif

    char filepath[50];
    ESP_LOGD(TAG, "uri: %s\n", req->uri);
    int _pos;
    esp_err_t res;

    // Web pages are on card partition 1 (read only). Without it, serve the built-in page.
    if (!sd_partitions_is_mounted(STORAGE_PART_RO)) {
        return send_storage_unavailable_page(req);
    }

    char *base_path = (char*) req->user_ctx;
    std::string filetosend(STORAGE_HTML_DIR);

    const char *filename = get_path_from_uri(filepath, base_path,
                                             req->uri - 1, sizeof(filepath));    
    ESP_LOGD(TAG, "1 uri: %s, filename: %s, filepath: %s", req->uri, filename, filepath);

    if ((strcmp(req->uri, "/") == 0))
    {
        {
            filetosend = filetosend + "/index.html";
        }
    }
    else
    {
        filetosend = filetosend + std::string(req->uri);
        _pos = filetosend.find("?");
        if (_pos > -1){
            filetosend = filetosend.substr(0, _pos);
        }
    }

    if (filetosend == STORAGE_HTML_DIR "/index.html") {
        if (isSetSystemStatusFlag(SYSTEM_STATUS_PSRAM_BAD) || // Initialization failed with crritical errors!
            isSetSystemStatusFlag(SYSTEM_STATUS_CAM_BAD) ||
            isSetSystemStatusFlag(SYSTEM_STATUS_SDCARD_CHECK_BAD) ||
            isSetSystemStatusFlag(SYSTEM_STATUS_FOLDER_CHECK_BAD) ||
            isSetSystemStatusFlag(SYSTEM_STATUS_SDCARD_MISSING)) 
        {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "We have a critical error, not serving main page!");

            char buf[20];
            std::string message = "<h1>AI on the Edge Device</h1><b>We have one or more critical errors:</b><br>";

            for (int i = 0; i < 32; i++) {
                if (isSetSystemStatusFlag((SystemStatusFlag_t)(1<<i))) {
                    snprintf(buf, sizeof(buf), "0x%08X", 1<<i);
                    message += std::string(buf) + "<br>";
                }
            }

            if (isSetSystemStatusFlag(SYSTEM_STATUS_SDCARD_MISSING) || isSetSystemStatusFlag(SYSTEM_STATUS_SDCARD_CHECK_BAD)) {
                if (isSetSystemStatusFlag(SYSTEM_STATUS_SDCARD_MISSING)) {
                    message += "<br><b>SD card missing or unreadable</b> (API endpoints still work)<br>";
                }
                else {
                    message += "<br><b>SD card failed the card check (a partition is missing or unreadable)</b> (API endpoints still work)<br>";
                }
                // /ota stages the update on the card and the log viewer reads the card: only offer what works
                // without a usable card. Card state and the recent log lines (RAM) are in the API.
                message += "<br>Card and partition state: <a href=\"/api/v1/storage\">/api/v1/storage</a>, "
                           "recent log lines: <a href=\"/api/v1/log/recent\">/api/v1/log/recent</a> "
                           "(the day logs on the card, /api/v1/log, need a usable card)";
                message += "<br>Please check <a href=\"https://jomjol.github.io/AI-on-the-edge-device-docs/Error-Codes\" target=_blank>jomjol.github.io/AI-on-the-edge-device-docs/Error-Codes</a> for more information!";
                message += "<br>Firmware update without SD card: POST the firmware .bin to /ota_direct, e.g. curl -H \"Content-Type: application/octet-stream\" --data-binary @firmware.bin http://&lt;host&gt;/ota_direct";
                message += "<br><br><button onclick=\"window.location.href='/reboot';\">Reboot</button>";
            }
            else {
                message += "<br>Please check logs with log viewer and/or <a href=\"https://jomjol.github.io/AI-on-the-edge-device-docs/Error-Codes\" target=_blank>jomjol.github.io/AI-on-the-edge-device-docs/Error-Codes</a> for more information!";
                message += "<br><br><button onclick=\"window.location.href='/reboot';\">Reboot</button>";
                message += "&nbsp;<button onclick=\"window.open('/ota_page.html');\">OTA Update</button>";
                message += "&nbsp;<button onclick=\"window.open('/log.html');\">Log Viewer</button>";
                message += "&nbsp;<button onclick=\"window.open('/info.html');\">Show System Info</button>";
            }
            httpd_resp_send(req, message.c_str(), message.length());
            return ESP_OK;
        }
        else if (isSetupModusActive()) {
            ESP_LOGD(TAG, "System is in setup mode --> index.html --> setup.html");
            filetosend = STORAGE_HTML_DIR "/setup.html";
        }
    }

    ESP_LOGD(TAG, "Filename: %s", filename);
    
    ESP_LOGD(TAG, "File requested: %s", filetosend.c_str());

    if (!filename) {
        ESP_LOGE(TAG, "Filename is too long");
        /* Respond with 414 Error */
        httpd_resp_send_err(req, HTTPD_414_URI_TOO_LONG, "Filename too long");
        return ESP_FAIL;
    }

    res = send_file(req, filetosend);
    /* Respond with an empty chunk to signal HTTP response completion */
    httpd_resp_send_chunk(req, NULL, 0);

    if (res != ESP_OK)
        return res;

    /* Respond with an empty chunk to signal HTTP response completion */
//    httpd_resp_sendstr(req, "");
//    httpd_resp_send_chunk(req, NULL, 0);

#ifdef DEBUG_DETAIL_ON      
    LogFile.WriteHeapInfo("hello_main_handler - Stop");   
#endif

    return ESP_OK;
}


esp_err_t img_tmp_handler(httpd_req_t *req)
{
    char filepath[50];
    ESP_LOGD(TAG, "uri: %s", req->uri);

    char *base_path = (char*) req->user_ctx;
    std::string filetosend(base_path);

    const char *filename = get_path_from_uri(filepath, base_path,
                                             req->uri  + sizeof("/img_tmp/") - 1, sizeof(filepath));    
    if (!filename || strstr(filename, "..")) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid file name");
        return ESP_FAIL;
    }
    ESP_LOGD(TAG, "1 uri: %s, filename: %s, filepath: %s", req->uri, filename, filepath);

    // URL /img_tmp/<name> -> STORAGE_IMG_TMP_DIR (card partition 3); upstream used /sdcard/img_tmp.
    filetosend = std::string(STORAGE_IMG_TMP_DIR "/") + std::string(filename);
    ESP_LOGD(TAG, "File to upload: %s", filetosend.c_str());

    esp_err_t res = send_file(req, filetosend); 
    if (res != ESP_OK)
        return res;

    /* Respond with an empty chunk to signal HTTP response completion */
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}


esp_err_t img_tmp_virtual_handler(httpd_req_t *req)
{
    #ifdef DEBUG_DETAIL_ON      
        LogFile.WriteHeapInfo("img_tmp_virtual_handler - Start");  
    #endif

    char filepath[50];

    ESP_LOGD(TAG, "uri: %s", req->uri);

    char *base_path = (char*) req->user_ctx;
    std::string filetosend(base_path);

    const char *filename = get_path_from_uri(filepath, base_path,
                                             req->uri  + sizeof("/img_tmp/") - 1, sizeof(filepath));    
    if (!filename) {
        httpd_resp_send_err(req, HTTPD_414_URI_TOO_LONG, "File name too long");
        return ESP_FAIL;
    }
    ESP_LOGD(TAG, "1 uri: %s, filename: %s, filepath: %s", req->uri, filename, filepath);

    filetosend = std::string(filename);
    ESP_LOGD(TAG, "File to upload: %s", filetosend.c_str());

    // Serve raw.jpg
    if (filetosend == "raw.jpg")
        return GetRawJPG(req); 

    // Serve alg.jpg, alg_roi.jpg or digit and analog ROIs
    if (ESP_OK == GetJPG(filetosend, req))
        return ESP_OK;

    #ifdef DEBUG_DETAIL_ON      
        LogFile.WriteHeapInfo("img_tmp_virtual_handler - Done");   
    #endif

    // File was not served already --> serve with img_tmp_handler
    return img_tmp_handler(req);
}


static volatile bool s_wlan_secret_on_ro_card = false;

void set_wlan_secret_on_readonly_card(bool present)
{
    s_wlan_secret_on_ro_card = present;
}

bool wlan_secret_on_readonly_card(void)
{
    return s_wlan_secret_on_ro_card;
}


esp_err_t sysinfo_handler(httpd_req_t *req)
{
    std::string zw;
    std::string cputemp = std::to_string((int)temperatureRead());
    std::string gitversion = libfive_git_version();
    std::string buildtime = build_time();
    std::string gitbranch = libfive_git_branch();
    std::string gittag = libfive_git_version();
    std::string gitrevision = libfive_git_revision();
    std::string htmlversion = getHTMLversion();
    char freeheapmem[11];
    sprintf(freeheapmem, "%lu", (long) getESPHeapSize());
    
    zw = string("[{") + 
        "\"firmware\": \"" + gitversion + "\"," +
        "\"buildtime\": \"" + buildtime + "\"," +
        "\"gitbranch\": \"" + gitbranch + "\"," +
        "\"gittag\": \"" + gittag + "\"," +
        "\"gitrevision\": \"" + gitrevision + "\"," +
        "\"html\": \"" + htmlversion + "\"," +
        "\"cputemp\": \"" + cputemp + "\"," +
        "\"hostname\": \"" + getHostname() + "\"," +
        "\"IPv4\": \"" + getIPAddress() + "\"," +
        "\"freeHeapMem\": \"" + freeheapmem + "\"," +
        "\"wlan_secret_on_readonly_card\": " + (wlan_secret_on_readonly_card() ? "true" : "false") +
        "}]";

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, zw.c_str(), zw.length());

    return ESP_OK;
}


static void json_bool(std::string &out, const char *key, bool value)
{
    out += std::string("\"") + key + "\":" + (value ? "true" : "false");
}

static void json_u64(std::string &out, const char *key, uint64_t value)
{
    out += std::string("\"") + key + "\":" + std::to_string(value);
}

// "key":"value" with value escaped for JSON. '"' and '\\' are escaped; control characters
// and bytes outside printable ASCII (the card name comes from the card's CID register and may
// hold anything) become '?', so the output is always valid JSON and valid UTF-8.
static void json_str(std::string &out, const char *key, const std::string &value)
{
    out += std::string("\"") + key + "\":\"";
    for (unsigned char c : value) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += (char)c;
        } else if (c < 0x20 || c > 0x7E) {
            out += '?';
        } else {
            out += (char)c;
        }
    }
    out += "\"";
}

// GET /api/v1/storage: card and partition state. Never touches the card (state only).
esp_err_t storage_api_handler(httpd_req_t *req)
{
    static const char *const names[STORAGE_PART_COUNT] = {"ro", "log", "img"};
    char hex[16];
    std::string out = "{";

    json_bool(out, "card_present", sd_partitions_card_present());
    out += ",";
    // true once the card stopped answering at runtime (all card access off until reboot)
    json_bool(out, "card_failed", sd_partitions_card_failed());
    snprintf(hex, sizeof(hex), "0x%x", (unsigned)sd_partitions_init_error());
    out += ",";
    json_str(out, "card_error", hex);
    if (sd_partitions_card_present()) {
        out += ",";
        json_str(out, "card_name", getSDCardName());
        out += ",\"card_capacity_mb\":" + getSDCardCapacity();
    }
    out += ",";
    // A wlan.ini (WiFi + HTTP passwords) on the read-only card partition 1 (checked at boot): re-prepare the card
    json_bool(out, "wlan_secret_on_readonly_card", wlan_secret_on_readonly_card());
    out += ",\"settings\":{";
    json_bool(out, "mounted", settings_fs_mounted());
    out += ",";
    json_str(out, "mount", STORAGE_SETTINGS_MOUNT);
    out += "}";

    out += ",\"partitions\":[";
    for (int i = 0; i < STORAGE_PART_COUNT; i++) {
        storage_part_t part = (storage_part_t)i;
        const storage_part_info_t *info = sd_partitions_info(part);
        if (i > 0) {
            out += ",";
        }
        out += "{\"index\":" + std::to_string(i + 1) + ",";
        json_str(out, "name", names[i]);
        out += ",";
        json_str(out, "mount", sd_partitions_mount_point(part));
        out += ",";
        json_bool(out, "read_only", part == STORAGE_PART_RO);
        out += ",";
        json_bool(out, "present", info && info->present);
        out += ",";
        json_bool(out, "mounted", sd_partitions_is_mounted(part));
        out += ",";
        json_u64(out, "first_lba", info ? info->first_lba : 0);
        out += ",";
        json_u64(out, "sector_count", info ? info->sector_count : 0);
        out += ",";
        json_u64(out, "size", info ? (uint64_t)info->sector_count * STORAGE_SECTOR_SIZE : 0);
        out += "}";
    }
    out += "]";

    out += ",\"writers\":";
    storage_service_stats_json(out);   // preallocated text logs and image stores
    out += "}";

    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out.c_str(), out.length());
}


// GET /api/v1/wifi: WiFi link and driver diagnostics (RSSI, channel, phy mode, power save, bandwidth, country, power
// management, counters of WiFi driver configuration calls since boot, heap, uptime). No secrets (no SSID, password or
// BSSID). Works with no card.
// GET /api/v1/wifi?ps=none|min|max: first sets the station power save mode (WIFI_PS_NONE / _MIN_MODEM / _MAX_MODEM)
// until reboot (not persisted), for A/B tests without a rebuild; the answer shows the new mode. A state change: with
// basic auth off the Host header must name this device (basic_auth_host_ok(), as /reboot). Other values: 400.
esp_err_t wifi_api_handler(httpd_req_t *req)
{
    size_t queryLen = httpd_req_get_url_query_len(req);
    if (queryLen > 0) {
        std::string query(queryLen + 1, '\0');
        char ps[8];
        if (httpd_req_get_url_query_str(req, &query[0], query.size()) != ESP_OK) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid query string");
        }
        esp_err_t found = httpd_query_key_value(query.c_str(), "ps", ps, sizeof(ps));
        if (found != ESP_ERR_NOT_FOUND) {
            if (!basic_auth_host_ok(req)) {
                return basic_auth_send_host_rejected(req);
            }
            if (found != ESP_OK) {
                return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid 'ps' value: none, min or max");
            }
            esp_err_t err = WlanSetPowerSave(ps);
            if (err == ESP_ERR_INVALID_ARG) {
                return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid 'ps' value: none, min or max");
            }
            if (err != ESP_OK) {
                std::string msg = std::string("WiFi power save not changed: ") + esp_err_to_name(err) + "\n";
                httpd_resp_set_status(req, (err == ESP_ERR_INVALID_STATE) ? "503 Service Unavailable" : "500 Internal Server Error");
                httpd_resp_set_type(req, HTTPD_TYPE_TEXT);
                httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
                return httpd_resp_send(req, msg.c_str(), msg.length());
            }
        }
    }

    std::string out = WlanDiagJson();
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out.c_str(), out.length());
}


// Register a URI handler and log a failure (e.g. no free slot left: raise max_uri_handlers in start_webserver)
static void registerMainUriHandler(httpd_handle_t server, const httpd_uri_t *uri_handler)
{
    esp_err_t err = httpd_register_uri_handler(server, uri_handler);
    if (err != ESP_OK) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string("Failed to register URI handler ") + uri_handler->uri +
                            ": " + esp_err_to_name(err));
    }
}


void register_server_main_uri(httpd_handle_t server, const char *base_path)
{
    register_syslog_uri(server); // GET /api/v1/log/recent (RAM log ring, works with no card)
    register_log_api_uri(server); // GET /api/v1/log, /api/v1/log/days (card text slots, 503 with no card)

    httpd_uri_t storage_api_handle = {
        .uri       = "/api/v1/storage",
        .method    = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(storage_api_handler),
        .user_ctx  = NULL
    };
    registerMainUriHandler(server, &storage_api_handle);

    httpd_uri_t wifi_api_handle = {
        .uri       = "/api/v1/wifi",
        .method    = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(wifi_api_handler),
        .user_ctx  = NULL
    };
    registerMainUriHandler(server, &wifi_api_handle);

    register_server_diag_uri(server);   // GET /api/v1/tasks, GET /api/v1/diag (bench diagnostics)

    httpd_uri_t info_get_handle = {
        .uri       = "/info",  // Match all URIs of type /path/to/file
        .method    = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(info_get_handler),
        .user_ctx  = (void*) base_path    // Pass server data as context
    };
    registerMainUriHandler(server, &info_get_handle);

    httpd_uri_t sysinfo_handle = {
        .uri       = "/sysinfo",  // Match all URIs of type /path/to/file
        .method    = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(sysinfo_handler),
        .user_ctx  = (void*) base_path    // Pass server data as context
    };
    registerMainUriHandler(server, &sysinfo_handle);

    httpd_uri_t starttime_tmp_handle = {
        .uri       = "/starttime",  // Match all URIs of type /path/to/file
        .method    = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(starttime_get_handler),
        .user_ctx  = NULL    // Pass server data as context
    };
    registerMainUriHandler(server, &starttime_tmp_handle);

    // ---- int-B: saved round images (card partition 3 rings) -- 2 handlers ----
    register_server_images_uri(server);   // GET /api/v1/images, GET /api/v1/image
    // ---- end int-B ----

    httpd_uri_t img_tmp_handle = {
        .uri       = "/img_tmp/*",  // Match all URIs of type /path/to/file
        .method    = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(img_tmp_virtual_handler),
        .user_ctx  = (void*) base_path    // Pass server data as context
    };
    registerMainUriHandler(server, &img_tmp_handle);

    httpd_uri_t main_rest_handle = {
        .uri       = "/*",  // Match all URIs of type /path/to/file
        .method    = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(hello_main_handler),
        .user_ctx  = (void*) base_path    // Pass server data as context
    };
    registerMainUriHandler(server, &main_rest_handle);

}


httpd_handle_t start_webserver(void)
{
    httpd_handle_t server = NULL;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();

    config.task_priority = tskIDLE_PRIORITY+3; // previously -> 2022-12-11: tskIDLE_PRIORITY+1; 2021-09-24: tskIDLE_PRIORITY+5
    config.stack_size = 12288; // previously -> 2023-01-02: 32768
    config.core_id = 1; // previously -> 2023-01-02: 0, 2022-12-11: tskNO_AFFINITY;
    config.server_port = 80;
    config.ctrl_port = 32768;
    config.max_open_sockets = 5; //20210921 --> previously 7   
    // URI handlers on this server (recounted 21 Dec 2026 after the WiFi + storage merges, by the
    // httpd_register_uri_handler calls; all are registered with or without a card):
    //   server_camera.cpp   5  /lighton /lightoff /capture /capture_with_flashlight /save
    //   MainFlowControl     20 /doinit ... /metrics
    //   server_file.cpp     7  /fileserver* /datafileact /data /logfileact /log /upload/* /delete/*
    //   server_ota.cpp      3  /ota /reboot /ota_direct
    //   server_mqtt.cpp     1  /mqtt_publish_discovery (only with ENABLE_MQTT)
    //   server_GPIO.cpp     1  /GPIO
    //   syslog.cpp          2  /api/v1/log/recent /api/v1/log/stats
    //   server_log_api.cpp  2  /api/v1/log /api/v1/log/days
    //   server_images.cpp   2  /api/v1/images /api/v1/image
    //   server_main.cpp     5  /api/v1/storage /api/v1/wifi /info /sysinfo /starttime
    //   server_diag.cpp     2  /api/v1/tasks /api/v1/diag (bench diagnostics)
    //                       2  /img_tmp/* and the "/*" catch-all, registered last
    // = 52 of 58: 6 spare (keep at least 4). If the table is full, the handlers registered last
    // are dropped ("/*" first); every failure in register_server_main_uri() is logged.
    // softAP.cpp runs its own httpd instance with its own handlers (not counted here).
    // Memory usage in bytes: about 6 * max_uri_handlers.
    config.max_uri_handlers = 58;
    config.max_resp_headers = 8;                        
    config.backlog_conn = 5;                        
    config.lru_purge_enable = true; // this cuts old connections if new ones are needed.               
    config.recv_wait_timeout = 5; // default: 5 20210924 --> previously 30              
    config.send_wait_timeout = 5; // default: 5 20210924 --> previously 30                    
    config.global_user_ctx = NULL;                        
    config.global_user_ctx_free_fn = NULL;                
    config.global_transport_ctx = NULL;                   
    config.global_transport_ctx_free_fn = NULL;           
    config.open_fn = NULL;                                
    config.close_fn = NULL;     
//    config.uri_match_fn = NULL;                            
    config.uri_match_fn = httpd_uri_match_wildcard;

    starttime = getCurrentTimeString("%Y%m%d-%H%M%S");

    // Start the httpd server
    ESP_LOGI(TAG, "Starting server on port: '%d'", config.server_port);
    if (httpd_start(&server, &config) == ESP_OK) {
        // Set URI handlers
        ESP_LOGI(TAG, "Registering URI handlers");
        return server;
    }

    ESP_LOGI(TAG, "Error starting server!");
    return NULL;
}


void stop_webserver(httpd_handle_t server)
{
    httpd_stop(server);
}


void disconnect_handler(void* arg, esp_event_base_t event_base, 
                               int32_t event_id, void* event_data)
{
    httpd_handle_t* server = (httpd_handle_t*) arg;
    if (*server) {
        ESP_LOGI(TAG, "Stopping webserver");
        stop_webserver(*server);
        *server = NULL;
    }
}


void connect_handler(void* arg, esp_event_base_t event_base, 
                            int32_t event_id, void* event_data)
{
    httpd_handle_t* server = (httpd_handle_t*) arg;
    if (*server == NULL) {
        ESP_LOGI(TAG, "Starting webserver");
        *server = start_webserver();
    }
}
