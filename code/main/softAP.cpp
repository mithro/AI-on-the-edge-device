#ifdef ENABLE_SOFTAP
//if ENABLE_SOFTAP = disabled, set CONFIG_ESP_WIFI_SOFTAP_SUPPORT=n in sdkconfig.defaults to save 28k of flash
#include "../../include/defines.h"


#include "softAP.h"

/*  WiFi softAP Example
   This example code is in the Public Domain (or CC0 licensed, at your option.)
   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include <ctype.h>
#include <string.h>
#include <atomic>
#include <string>
#include <vector>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_attr.h"
#include "esp_timer.h"

#include "esp_log.h"
#include "nvs_flash.h"

#include "stdio.h"

#include "ClassLogFile.h"
#include "server_help.h"
#include "defines.h"
#include "Helper.h"
#include "statusled.h"
#include "server_ota.h"
#include "basic_auth.h"
#include "connect_wlan.h"
#include "read_wlanini.h"
#include "storage_paths.h"
#include "settings_fs.h"
#include "sd_partitions.h"

#include "lwip/err.h"
#include "lwip/sys.h"

/* The examples use WiFi configuration that you can set via project configuration menu.
   If you'd rather not, just change the below entries to strings with
   the config you want - ie #define EXAMPLE_WIFI_SSID "mywifissid"
*/

bool isConfigINI = false;
bool isWlanINI = false;
static bool apForUnconfirmed = false;   // Started again for unconfirmed WiFi settings in flash that got no IP in time
static std::atomic<bool> setupFormWritten(false);   // The WiFi settings form wrote new settings since this access point started
static std::atomic<uint32_t> lastRequestSec(0);     // esp_timer seconds of the last HTTP request to this access point's pages

static const char *TAG = "WIFI AP";


/* Request for the setup access point at the next boot (RequestSetupAPAfterReboot). RTC memory survives the software reset
 * (and panic / watchdog resets) but not a power cycle, where it holds random data: magic + its inverse make a false match
 * unlikely. Consumed (cleared) by CheckStartAPMode() */
#define SETUP_AP_REQUEST_MAGIC 0x53415052u      // "SAPR"
static RTC_NOINIT_ATTR uint32_t setupAPRequest[2];


static bool ConsumeSetupAPRequest(void)
{
    bool requested = (setupAPRequest[0] == SETUP_AP_REQUEST_MAGIC) && (setupAPRequest[1] == ~SETUP_AP_REQUEST_MAGIC);
    setupAPRequest[0] = 0;
    setupAPRequest[1] = 0;
    return requested;
}


bool SetupAPRequestPending(void)
{
    return (setupAPRequest[0] == SETUP_AP_REQUEST_MAGIC) && (setupAPRequest[1] == ~SETUP_AP_REQUEST_MAGIC);
}


void RequestSetupAPAfterReboot(void)
{
    setupAPRequest[0] = SETUP_AP_REQUEST_MAGIC;
    setupAPRequest[1] = ~SETUP_AP_REQUEST_MAGIC;
    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Rebooting into the setup access point (SSID \"" EXAMPLE_ESP_WIFI_SSID "\") for new WiFi settings. "
                                           "Without a request to its page for " + std::to_string(WLAN_SETUP_AP_RETRY_WINDOW_MS / 60000) +
                                           " minutes, and after " + std::to_string(WLAN_SETUP_AP_MAX_MS / 60000) +
                                           " minutes in any case, it reboots to try the WiFi settings in flash again");
    doReboot();     // Stops the flow, restarts in a few seconds
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}


/* For the setup page: <, >, &, " of a value shown in it */
static std::string HtmlEscape(const std::string &in)
{
    std::string out;
    for (size_t i = 0; i < in.length(); ++i) {
        switch (in[i]) {
            case '<':  out += "&lt;"; break;
            case '>':  out += "&gt;"; break;
            case '&':  out += "&amp;"; break;
            case '"':  out += "&quot;"; break;
            default:   out += in[i]; break;
        }
    }
    return out;
}


/* A request to this access point's web server: a person is using the setup page (keeps the access point up, see
 * CheckStartAPMode). Counted only with the access point's IP address as Host (or no Host): the access point runs no DNS
 * server, so a person types the IP address, while a phone's connectivity check, if one gets here at all, names its own
 * server. The time cap (WLAN_SETUP_AP_MAX_MS) holds either way. */
static void NoteSetupAPRequest(httpd_req_t *req)
{
    size_t len = httpd_req_get_hdr_value_len(req, "Host");
    if (len > 0) {
        char host[64];
        esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
        esp_netif_ip_info_t ap_ip;
        if ((len >= sizeof(host)) || (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) ||
            (ap == NULL) || (esp_netif_get_ip_info(ap, &ap_ip) != ESP_OK)) {
            return;
        }
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ap_ip.ip));
        size_t iplen = strlen(ip);
        if ((strncmp(host, ip, iplen) != 0) || ((host[iplen] != '\0') && (host[iplen] != ':'))) {
            return;
        }
    }
    lastRequestSec = (uint32_t)(esp_timer_get_time() / 1000000);
}


static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                                    int32_t event_id, void* event_data)
{
    if (event_id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t* event = (wifi_event_ap_staconnected_t*) event_data;
        ESP_LOGI(TAG, "station " MACSTR " join, AID=%d",
                 MAC2STR(event->mac), event->aid);
    } else if (event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t* event = (wifi_event_ap_stadisconnected_t*) event_data;
        ESP_LOGI(TAG, "station " MACSTR " leave, AID=%d",
                 MAC2STR(event->mac), event->aid);
    }
}


void wifi_init_softAP(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t retval = esp_event_loop_create_default();
    if (retval != ESP_ERR_INVALID_STATE) { // Already created by WlanDriverStaConfigStored()
        ESP_ERROR_CHECK(retval);
    }
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        NULL));

    wifi_config_t wifi_config = { };

    strcpy((char*)wifi_config.ap.ssid, (const char*) EXAMPLE_ESP_WIFI_SSID);
    strcpy((char*)wifi_config.ap.password, (const char*) EXAMPLE_ESP_WIFI_PASS);
    wifi_config.ap.channel = EXAMPLE_ESP_WIFI_CHANNEL;
    wifi_config.ap.max_connection = EXAMPLE_MAX_STA_CONN;
    wifi_config.ap.authmode = WIFI_AUTH_WPA_WPA2_PSK;

    if (strlen(EXAMPLE_ESP_WIFI_PASS) == 0) {
        wifi_config.ap.authmode = WIFI_AUTH_OPEN;
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

#ifdef __HIDE_PASSWORD
    ESP_LOGI(TAG, "started with SSID \"%s\", password: \"%s\", channel: %d. Connect to AP and open http://192.168.4.1",
             EXAMPLE_ESP_WIFI_SSID, (strlen(EXAMPLE_ESP_WIFI_PASS) == 0) ? "" : "XXXXXXXX", EXAMPLE_ESP_WIFI_CHANNEL);
#else
    ESP_LOGI(TAG, "started with SSID \"%s\", password: \"%s\", channel: %d. Connect to AP and open http://192.168.4.1",
             EXAMPLE_ESP_WIFI_SSID, EXAMPLE_ESP_WIFI_PASS, EXAMPLE_ESP_WIFI_CHANNEL);
#endif
}


void SendHTTPResponse(httpd_req_t *req)
{
    std::string message = "<h1>AI-on-the-edge - BASIC SETUP</h1><p>This is an access point with a minimal server to store the WiFi settings in the device's flash. ";
    message += "This mode is only started if there are no usable WiFi settings at all (no usable /config/wlan.ini in flash, no usable /wlan.ini on the sd-card, none stored by the WiFi driver), ";
    message += "or if WiFi settings that never connected (entered here, or copied from the sd-card's read-only partition) got no IP address within " +
               std::to_string(WLAN_UNCONFIRMED_AP_TIMEOUT_MS / 60000) + " minutes of a boot.<p>";
    message += "The setup is done in 2 steps: 1. store WLAN access information, 2. reboot (and connect to WLANs)<p>";
    message += "The sd-card content (web pages, models, initial configuration in config_seed/) is prepared on a PC with tools/sdcard/prepare_sdcard.py, ";
    message += "not here. Without config.ini the device joins the WLAN with the API running; upload config.ini to /config/ and reboot.<p><p>";
    httpd_resp_send_chunk(req, message.c_str(), strlen(message.c_str()));

    isWlanINI = WlanFileConfigUsable();    // A usable wlan.ini, not just a file (see CheckStartAPMode)

    // Upstream step "upload remote-setup.zip" (sd-card content): not offered, the web pages are on the read-only card
    // partition and ZIP updates are refused. Kept behind isConfigINI = false, which CheckStartAPMode() never leaves set.
    if (!isConfigINI)
    {
        message = "<h3>1. Upload initial configuration to sd-card</h3><p>";
        message += "The configuration file config.ini is missing and most propably the full configuration and html folder on the sd-card. ";
        message += "This is normal after the first flashing of the firmware and an empty sd-card. Please upload \"remote_setup.zip\", which contains a full inital configuration.<p>";
        message += "<input id=\"newfile\" type=\"file\"><br>";
        message += "<button class=\"button\" style=\"width:300px\" id=\"doUpdate\" type=\"button\" onclick=\"upload()\">Upload File</button><p>";
        message += "The upload might take up to 60s. After a succesfull upload the page will be updated.";
        httpd_resp_send_chunk(req, message.c_str(), strlen(message.c_str()));

        message = "<script language=\"JavaScript\">";
        message += "function upload() {";
        message += "var xhttp = new XMLHttpRequest();";
        message += "xhttp.onreadystatechange = function() {if (xhttp.readyState == 4) {if (xhttp.status == 200) {location.reload();}}};";
        message += "var filePath = document.getElementById(\"newfile\").value.split(/[\\\\/]/).pop();";
        message += "var file = document.getElementById(\"newfile\").files[0];";
        message += "if (!file.name.includes(\"remote-setup\")){if (!confirm(\"The zip file name should contain '...remote-setup...'. Are you sure that you have downloaded the correct file?\"))return;};";
        message += "var upload_path = \"/upload/firmware/\" + filePath; xhttp.open(\"POST\", upload_path, true); xhttp.send(file);document.reload();";
        message += "document.getElementById(\"doUpdate\").disabled = true;}";
        message += "</script>";
        httpd_resp_send_chunk(req, message.c_str(), strlen(message.c_str()));
        return;
    }
    if (apForUnconfirmed && !setupFormWritten) {
        struct wlan_config flashcfg;
        std::string ssid = (LoadWlanFromFile(WLAN_CONFIG_FILE, flashcfg, false) == 0) ? flashcfg.ssid : "";
        message = "<h3>WiFi settings did not connect</h3><p>The WiFi settings in flash (SSID \"" + HtmlEscape(ssid) + "\") never connected and got no IP address within " +
                  std::to_string(WLAN_UNCONFIRMED_AP_TIMEOUT_MS / 60000) + " minutes of the last boot. Enter corrected settings below, or reboot to try them again. ";
        message += "Without a request to this page for " + std::to_string(WLAN_SETUP_AP_RETRY_WINDOW_MS / 60000) +
                   " minutes, and " + std::to_string(WLAN_SETUP_AP_MAX_MS / 60000) + " minutes after it started in any case, this access point "
                   "reboots to try the WiFi settings in flash again. After new settings are written it reboots to try them " +
                   std::to_string(WLAN_SETUP_AP_SAVED_REBOOT_MS / 60000) + " minutes after the last request.<p>";
        httpd_resp_send_chunk(req, message.c_str(), strlen(message.c_str()));
    }

    if (!isWlanINI || (apForUnconfirmed && !setupFormWritten))
    {
        message = "<h3>1. WLAN access credentials</h3><p>";
        message += "<table>";
        message += "<tr><td>WLAN-SSID</td><td><input type=\"text\" name=\"ssid\" id=\"ssid\"></td><td>SSID of the WLAN</td></tr>";
        message += "<tr><td>WLAN-Password</td><td><input type=\"text\" name=\"password\" id=\"password\"></td><td>8 to 63 characters, or 64 hex digits, or empty for an open WLAN. ATTENTION: the password will not be encrypted during the sending.</td><tr>";
        message += "</table><p>";
        message += "<h4>ATTENTION:<h4>Be sure about the WLAN settings. They are stored in flash (/config/wlan.ini). Until they have connected once (got an IP address), this access point starts again if they get no IP address within " +
                   std::to_string(WLAN_UNCONFIRMED_AP_TIMEOUT_MS / 60000) + " minutes of a boot. Once they have connected, it never starts again for them (a router outage only delays the connection): ";
        message += "then put a corrected \"wlan.ini\" at the top of the sd-card's partition 2 (it is tried first), or erase the settings partition over USB (docs/FLASHING.md).<p>";
        httpd_resp_send_chunk(req, message.c_str(), strlen(message.c_str()));

//        message = "</tr><tr><td> Hostname</td><td><input type=\"text\" name=\"hostname\" id=\"hostname\"></td><td></td>";
//        message += "</tr><tr><td>Fixed IP</td><td><input type=\"text\" name=\"ip\" id=\"ip\"></td><td>Leave emtpy if set by router (DHCP)</td></tr>";
//        message += "<tr><td>Gateway</td><td><input type=\"text\" name=\"gateway\" id=\"gateway\"></td><td>Leave emtpy if set by router (DHCP)</td></tr>";
//        message += "<tr><td>Netmask</td><td><input type=\"text\" name=\"netmask\" id=\"netmask\"></td><td>Leave emtpy if set by router (DHCP)</td>";
//        message += "</tr><tr><td>DNS</td><td><input type=\"text\" name=\"dns\" id=\"dns\"></td><td>Leave emtpy if set by router (DHCP)</td></tr>";
//        message += "<tr><td>RSSI Threshold</td><td><input type=\"number\" name=\"name\" id=\"threshold\" min=\"-100\"  max=\"0\" step=\"1\" value = \"0\"></td><td>WLAN Mesh Parameter: Threshold for RSSI value to check for start switching access point in a mesh system (if actual RSSI is lower). Possible values: -100 to 0, 0 = disabled - Value will be transfered to wlan.ini at next startup)</td></tr>";
//        httpd_resp_send_chunk(req, message.c_str(), strlen(message.c_str()));


        message = "<button class=\"button\" type=\"button\" onclick=\"wr()\">Write wlan.ini</button>";
        message += "<script language=\"JavaScript\">async function wr(){";
        message += "api = \"/config?\"+\"ssid=\"+encodeURIComponent(document.getElementById(\"ssid\").value)+\"&pwd=\"+encodeURIComponent(document.getElementById(\"password\").value);";
//        message += "api = \"/config?\"+\"ssid=\"+document.getElementById(\"ssid\").value+\"&pwd=\"+document.getElementById(\"password\").value+\"&hn=\"+document.getElementById(\"hostname\").value+\"&ip=\"+document.getElementById(\"ip\").value+\"&gw=\"+document.getElementById(\"gateway\").value+\"&nm=\"+document.getElementById(\"netmask\").value+\"&dns=\"+document.getElementById(\"dns\").value+\"&rssithreshold=\"+document.getElementById(\"threshold\").value;";
        message += "const r=await fetch(api);if(!r.ok){alert(await r.text());return;}";
        message += "await new Promise(resolve => setTimeout(resolve, 1000));location.reload();}</script>";
        httpd_resp_send_chunk(req, message.c_str(), strlen(message.c_str()));
        return;
    }

    message = "<h3>2. Reboot</h3><p>";
    message += "After triggering the reboot the ESP32 connects to your access point. Please find the IP in your router settings and access it with the new ip-address.<p>";
    message += "The first update and initialization process can take up to 3 minutes before you find it in the wlan. Error logs can be found on the console / serial logout.<p>Have fun!<p>";
    message += "<button class=\"button\" type=\"button\" onclick=\"rb()\")>Reboot to first setup.</button>";
    message += "<script language=\"JavaScript\">async function rb(){";
    message += "api = \"/reboot\";";
    message += "fetch(api);await new Promise(resolve => setTimeout(resolve, 1000));location.reload();}</script>";
    httpd_resp_send_chunk(req, message.c_str(), strlen(message.c_str()));
}


esp_err_t test_handler(httpd_req_t *req)
{
    NoteSetupAPRequest(req);
    SendHTTPResponse(req);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}


esp_err_t reboot_handlerAP(httpd_req_t *req)
{
    NoteSetupAPRequest(req);
#ifdef DEBUG_DETAIL_ON     
    LogFile.WriteHeapInfo("handler_ota_update - Start");    
#endif
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Trigger reboot due to firmware update.");
    doRebootOTA();
    return ESP_OK;
}


/* WPA password of the WiFi settings form: empty (open WLAN), 8 to 63 characters (passphrase) or exactly 64 hex digits
 * (pre-shared key). Stricter than the wlan.ini parser, which takes any length up to 63 characters (also 1 to 7, for
 * older setups) or exactly 64 hex digits (read_wlanini.cpp, WLAN_MAX_PASSWORD_LENGTH) */
static bool WlanSetupPasswordValid(const std::string &pwd)
{
    if (pwd.empty())
        return true;
    if ((pwd.length() >= 8) && (pwd.length() <= 63))
        return true;
    if (pwd.length() != 64)
        return false;
    for (size_t i = 0; i < pwd.length(); ++i) {
        if (!isxdigit((unsigned char)pwd[i]))
            return false;
    }
    return true;
}


esp_err_t config_ini_handler(httpd_req_t *req)
{
#ifdef DEBUG_DETAIL_ON     
    LogFile.WriteHeapInfo("handler_ota_update - Start");    
#endif

    NoteSetupAPRequest(req);
    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "config_ini_handler");
    std::vector<char> query(1024);      // Heap, not the small httpd stack: URL encoded values take up to 3 bytes per character
    std::vector<char> valuechar(256);
    std::string _task = "";
    std::string ssid = "";
    std::string pwd = "";
    std::string hn = "";    // hostname
    std::string ip = "";
    std::string gw = "";    // gateway
    std::string nm = "";    // netmask
    std::string dns = "";
    std::string rssithreshold = ""; //rssi threshold for WIFI roaming
    std::string text = "";
    bool badValue = false;  // Cut (too long) or holds a control character (would add lines to wlan.ini)

    // Never log the query or the values: they hold the WiFi password
    auto getValue = [&](const char *key, std::string &value) {
        esp_err_t result = httpd_query_key_value(query.data(), key, valuechar.data(), valuechar.size());
        if (result == ESP_OK) {
            value = UrlDecode(std::string(valuechar.data()));
            for (size_t i = 0; i < value.length(); ++i) {
                if (((unsigned char)value[i] < 0x20) || (value[i] == 0x7F))
                    badValue = true;
            }
        }
        else if (result == ESP_ERR_HTTPD_RESULT_TRUNC) {
            badValue = true;
        }
    };

    esp_err_t queryResult = httpd_req_get_url_query_str(req, query.data(), query.size());
    if (queryResult == ESP_OK)
    {
        getValue("ssid", ssid);
        getValue("pwd", pwd);
        getValue("hn", hn);
        getValue("ip", ip);
        getValue("gw", gw);
        getValue("nm", nm);
        getValue("dns", dns);
        getValue("rssithreshold", rssithreshold);
    }
    else if (queryResult == ESP_ERR_HTTPD_RESULT_TRUNC) {
        badValue = true;
    }

    if (badValue || (ssid.length() > 32) || (pwd.length() > 64) || (hn.length() > 63)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "config_ini_handler: WiFi settings refused (value too long or with a line break / control character)");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid value: too long, or with a line break or control character. "
                                                        "SSID: at most 32, password: at most 64, hostname: at most 63 characters");
        return ESP_FAIL;
    }

    // SSID is mandatory. WPA password: 8 to 63 characters (passphrase) or exactly 64 hex digits (key), or empty (open WLAN).
    // Anything else would be written, then refused by the wlan.ini parser or the WiFi driver at the next boot.
    if (ssid.empty()) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "config_ini_handler: WiFi settings refused (empty SSID)");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid value: the SSID is mandatory");
        return ESP_FAIL;
    }
    if (!WlanSetupPasswordValid(pwd)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "config_ini_handler: WiFi settings refused (password length / format)");  // Never log the password
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid password: 8 to 63 characters, or exactly 64 hex digits, "
                                                        "or empty for an open WLAN");
        return ESP_FAIL;
    }

    std::string content = "";

    text  = ";++++++++++++++++++++++++++++++++++\n";
    text += "; AI on the edge - WLAN configuration\n";
    text += "; ssid: Name of WLAN network (mandatory), e.g. \"WLAN-SSID\"\n";
    text += "; password: Password of WLAN network (mandatory), e.g. \"PASSWORD\"\n\n";
    content += text;
    
    if (ssid.length())
        ssid = "ssid = \"" + ssid + "\"\n";
    else
        ssid = "ssid = \"\"\n";
    content += ssid;

    if (pwd.length())
        pwd = "password = \"" + pwd + "\"\n";
    else
        pwd = "password = \"\"\n";
    content += pwd;

    text  = "\n;++++++++++++++++++++++++++++++++++\n";
    text += "; Hostname: Name of device in network\n";
    text += "; This parameter can be configured via WebUI configuration\n";
    text += "; Default: \"watermeter\", if nothing is configured\n\n";
    content += text;

    if (hn.length())
        hn = "hostname = \"" + hn + "\"\n";
    else
        hn = ";hostname = \"watermeter\"\n";
    content += hn;

    text  = "\n;++++++++++++++++++++++++++++++++++\n";
    text += "; Fixed IP: If you like to use fixed IP instead of DHCP (default), the following\n";
    text += "; parameters needs to be configured: ip, gateway, netmask are mandatory, dns optional\n\n";
    content += text;

    if (ip.length())
        ip = "ip = \"" + ip + "\"\n";
    else
        ip = ";ip = \"xxx.xxx.xxx.xxx\"\n";
    content += ip;

    if (gw.length())
        gw = "gateway = \"" + gw + "\"\n";
    else
        gw = ";gateway = \"xxx.xxx.xxx.xxx\"\n";
    content += gw;

    if (nm.length())
        nm = "netmask = \"" + nm + "\"\n";
    else
        nm = ";netmask = \"xxx.xxx.xxx.xxx\"\n";
    content += nm;

    text  = "\n;++++++++++++++++++++++++++++++++++\n";
    text += "; DNS server (optional, if no DNS is configured, gateway address will be used)\n\n";
    content += text;

    if (dns.length())
        dns = "dns = \"" + dns + "\"\n";
    else
        dns = ";dns = \"xxx.xxx.xxx.xxx\"\n";
    content += dns;

    text  = "\n;++++++++++++++++++++++++++++++++++\n";
    text += "; WIFI Roaming:\n";
    text += "; Network assisted roaming protocol is activated by default\n";
    text += "; AP / mesh system needs to support roaming protocol 802.11k/v\n";
    text += ";\n";
    text += "; Optional feature (usually not neccessary):\n";
    text += "; RSSI Threshold for client requested roaming query (RSSI < RSSIThreshold)\n";
    text += "; Note: This parameter can be configured via WebUI configuration\n";
    text += "; Default: 0 = Disable client requested roaming query\n\n";
    content += text;

    if (rssithreshold.length())
        rssithreshold = "RSSIThreshold = " + rssithreshold + "\n";
    else
        rssithreshold = "RSSIThreshold = 0\n";
    content += rssithreshold;

    // The access point only runs when there are no usable WiFi settings at all, or for unconfirmed ones that never connected
    // (no IP within WLAN_UNCONFIRMED_AP_TIMEOUT_MS), so no proven settings can be replaced by mistake: write the flash copy
    // (master, settings partition) directly, never a password onto the card. An existing flash copy that is not usable
    // (e.g. empty SSID) or not confirmed is replaced, keeping its HTTP credentials (WriteWlanSetupFile). The new flash copy
    // is marked unconfirmed until it gets an IP address (wlan_confirm.h).
    // Only without the settings partition (flash copy unavailable) fall back to the card copy on a usable card (partition 2
    // mounted, card not failed, card check passed: WlanCardCopyWritable), which is then used as is.
    // Both via temporary file + rename (no half written file).
    bool written = false;
    if (WlanFlashCopyAvailable()) {
        written = WriteWlanSetupFile(WLAN_CONFIG_FILE, content);
    }
    else if (WlanCardCopyWritable()) {
        // Writing work on the card (temporary file + rename): this task's card reads, part of the FatFS write,
        // may wait up to 30 s for a busy card instead of failing the write partway (sd_partitions.h). Only for
        // this write; the flash copy above needs no card.
        SdLongWaitScope long_wait;
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "config_ini_handler: settings partition (flash) not mounted, writing " WLAN_CONFIG_FILE_CARD);
        written = WriteWlanSetupFile(WLAN_CONFIG_FILE_CARD, content);
    }
    if (!written) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "config_ini_handler: Unable to write wlan.ini");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Unable to write wlan.ini (no settings partition in flash and no usable SD card?)");
        return ESP_FAIL;
    }

    setupFormWritten = true;    // The page now offers the reboot
    std::string zw = "ota without parameter - should not be the case!";
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_send(req, zw.c_str(), zw.length()); 

    ESP_LOGD(TAG, "end config.ini");

    return ESP_OK;
}


esp_err_t upload_post_handlerAP(httpd_req_t *req)
{
    NoteSetupAPRequest(req);
    printf("Start des Post Handlers\n");
    // No writes to a missing card or one that failed the card check (see docs-fork/wifi-in-flash.md):
    // then only the settings partition (flash) takes uploads.
    bool cardUsable = WlanCardCopyWritable();   // Card partition 2 mounted, card not failed and passed the card check (no write to a dying card)
    printf("Nach Start des Post Handlers\n");

    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "upload_post_handlerAP");
    char filepath[FILE_PATH_MAX];
    FILE *fd = NULL;

    const char *filename = get_path_from_uri(filepath, "/sdcard",
                                             req->uri + sizeof("/upload") - 1, sizeof(filepath));
    if (!filename) {
        httpd_resp_send_err(req, HTTPD_414_URI_TOO_LONG, "Filename too long");
        return ESP_FAIL;
    }

    printf("filepath: %s, filename: %s\n", filepath, filename);

    /* WiFi settings get written by the /config handler only (temporary file + rename) */
    if (isWlanSecretFile(filepath)) {
        ESP_LOGE(TAG, "Not allowed to upload wlan.ini: %s", filepath);
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Not allowed to upload wlan.ini, use the WiFi settings form");
        return ESP_FAIL;
    }

    if (strstr(filepath, "..") != NULL) {
        ESP_LOGE(TAG, "Not writing %s: \"..\" in the path", filepath);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid file name");
        return ESP_FAIL;
    }

    /* Same rules as the main file server: never the preallocated slot files, ALIGNPAD.SYS,
     * the read-only partition or a name FAT may resolve to another file (server_path_protected) */
    if (server_path_protected(filepath)) {
        ESP_LOGE(TAG, "Not writing protected path %s", filepath);
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Protected path: preallocated storage or read only partition");
        return ESP_FAIL;
    }

    if (!cardUsable && !(settings_fs_mounted() &&
                         (strncmp(filepath, STORAGE_SETTINGS_MOUNT "/", sizeof(STORAGE_SETTINGS_MOUNT "/") - 1) == 0))) {
        ESP_LOGE(TAG, "No usable SD card: not writing %s", filepath);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No usable SD card: only files in /config (flash) can be uploaded");
        return ESP_FAIL;
    }

    /* Writing work (folders, OTA staging into /sdcard/firmware, setup files): this task's card reads, part of
     * the FatFS write, may wait up to 30 s for a busy card instead of failing the write partway
     * (sd_partitions.h), as in server_file.cpp's upload_post_handler. Only after the path checks, while this
     * upload runs; httpd's readers keep the 1.5 s limit. */
    SdLongWaitScope long_wait;

    // /sdcard/config is the settings partition's mount point (flash): never made as a folder on the card
    if (cardUsable) {
        MakeDir("/sdcard/firmware");
        // html and demo are on the read-only card partition 1 now (STORAGE_HTML_DIR); not created here.
        // Logs are preallocated slot files (tools/sdcard), no log folder is made.
        MakeDir(STORAGE_IMG_TMP_DIR);   // setup work files: card partition 3
    }

    DeleteFile(std::string(filepath));

    fd = fopen(filepath, "w");
    if (!fd) {
        ESP_LOGE(TAG, "Failed to create file: %s", filepath);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to create file");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Receiving file: %s...", filename);

    char buf[1024];
    int received;

    int remaining = req->content_len;

    printf("remaining: %d\n", remaining);



    while (remaining > 0) {

        ESP_LOGI(TAG, "Remaining size: %d", remaining);
        if ((received = httpd_req_recv(req, buf, MIN(remaining, 1024))) <= 0) {
            if (received == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }

            fclose(fd);
            unlink(filepath);

            ESP_LOGE(TAG, "File reception failed!");
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to receive file");
            return ESP_FAIL;
        }

        if (received && (received != fwrite(buf, 1, received, fd))) {
            fclose(fd);
            unlink(filepath);

            ESP_LOGE(TAG, "File write failed!");
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to write file to storage");
            return ESP_FAIL;
        }

        remaining -= received;
    }
    fclose(fd);
    isConfigINI = true;

    // Only a firmware .bin is installed at the next boot (CheckUpdate, update.txt on card partition 2, usable card only).
    // Any other upload (e.g. config.ini into /config) is just stored.
    if (cardUsable && (toUpper(getFileType(std::string(filepath))) == "BIN")) {
        FILE* pfile = fopen("/sdcard/update.txt", "w");
        if (pfile != NULL) {
            std::string _s_zw= "/sdcard" + std::string(filename);
            bool ok = (fwrite(_s_zw.c_str(), 1, _s_zw.length(), pfile) == _s_zw.length());
            ok = (fclose(pfile) == 0) && ok;
            if (!ok) {
                LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to write /sdcard/update.txt: firmware not installed at reboot");
                DeleteFile("/sdcard/update.txt");
            }
        }
        else {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to create /sdcard/update.txt: firmware not installed at reboot");
        }
    }


    ESP_LOGI(TAG, "File reception complete");
    httpd_resp_set_hdr(req, "Location", "/test");
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/test");
    httpd_resp_send_chunk(req, NULL, 0);

    ESP_LOGI(TAG, "Update page send out");

    return ESP_OK;
}


httpd_handle_t start_webserverAP(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.uri_match_fn = httpd_uri_match_wildcard;
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        // Do something
    }

    httpd_uri_t reboot_handle = {
        .uri       = "/reboot",  // Match all URIs of type /path/to/file
        .method    = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(reboot_handlerAP),
        .user_ctx  = NULL    // Pass server data as context
    };
    httpd_register_uri_handler(server, &reboot_handle);

    httpd_uri_t config_ini_handle = {
        .uri       = "/config",  // Match all URIs of type /path/to/file
        .method    = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(config_ini_handler),
        .user_ctx  = NULL    // Pass server data as context
    };
    httpd_register_uri_handler(server, &config_ini_handle);

    /* URI handler for uploading files to server */
    httpd_uri_t file_uploadAP = {
        .uri       = "/upload/*",   // Match all URIs of type /upload/path/to/file
        .method    = HTTP_POST,
        .handler = APPLY_BASIC_AUTH_FILTER(upload_post_handlerAP),
        .user_ctx  = NULL    // Pass server data as context
    };
    httpd_register_uri_handler(server, &file_uploadAP);

    httpd_uri_t test_uri = {
        .uri      = "*",
        .method   = HTTP_GET,
        .handler = APPLY_BASIC_AUTH_FILTER(test_handler),
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &test_uri);

    return NULL;
}


/* Start the setup access point only if there are no usable WiFi settings at all: no usable wlan.ini in flash or on the
 * card (an empty file, an empty or too long SSID or a bad password counts as none: LoadWlanConfig would fail on it, and
 * without settings stored by the WiFi driver wifi_init_sta would stop the boot with no way back but the serial port),
 * none stored by the WiFi driver. The same rule with and without a card. A missing config.ini alone (with or without a card) does not start it: the device joins
 * WiFi with the API running and the flow not started, so a camera with working WiFi settings never gets stuck in the
 * access point (it would be unreachable remotely). config.ini goes into flash from the card's config_seed/
 * (tools/sdcard) or by upload to /config/.
 * Also started when the previous boot asked for it (RequestSetupAPAfterReboot: unconfirmed WiFi settings in flash got no
 * IP in time) and the flash settings are still unconfirmed. Confirmed settings never get here, whatever the router does.
 * Then it reboots to try the flash settings again after WLAN_SETUP_AP_RETRY_WINDOW_MS without an HTTP request to its pages,
 * and after WLAN_SETUP_AP_MAX_MS in any case (timed from requests, not from joined clients: a phone near the camera joins a
 * known open network by itself and would hold it here, even after the router is back).
 * Either way (also the access point for no usable WiFi settings at all, which has no time limit otherwise), once its form
 * saved new WiFi settings, it reboots to try them WLAN_SETUP_AP_SAVED_REBOOT_MS after the last request (or at the cap of
 * the one for unconfirmed settings, if that comes first). */
/* Out of line: its string temporaries must not stay in CheckStartAPMode's frame (main task, never returns with the AP) */
__attribute__((noinline)) static void LogMainTaskStack(void)
{
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Main task stack: " + std::to_string(uxTaskGetStackHighWaterMark(NULL)) + " of " +
                                           std::to_string(CONFIG_ESP_MAIN_TASK_STACK_SIZE) + " bytes never used");
}

void CheckStartAPMode()
{
    // The setup page never offers the upstream "upload sd-card content" step (see SendHTTPResponse)
    isConfigINI = true;
    bool retryRequested = ConsumeSetupAPRequest();
    {
        // Boot, main task (not httpd): WlanFileConfigUsable() first recovers the card's leftover wlan.ini.tmp / .bak
        // (renames and deletes on card partition 2), so its reads may wait like a write (see sd_partitions.h)
        SdLongWaitScope long_wait;
        isWlanINI = WlanFileConfigUsable();
    }

    if (retryRequested) {
        if (WlanFlashCopyUnconfirmed()) {
            apForUnconfirmed = true;
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Unconfirmed WiFi settings in flash got no IP address in time at the last boot: "
                                                   "starting the setup access point for new ones");
        }
        else {
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Setup access point asked for at the last boot, but the WiFi settings in flash are "
                                                   "no longer unconfirmed: not started");
        }
    }

    if (!FileExists(CONFIG_FILE))
        ESP_LOGW(TAG, "config.ini not found: not a reason for the access point (flow is not started)");

    if (!isWlanINI) {
        bool anyFile = (WlanFlashCopyAvailable() && FileExists(WLAN_CONFIG_FILE)) ||
                       (WlanCardCopyAccessible() && FileExists(WLAN_CONFIG_FILE_CARD));
        const char *what = anyFile ? "wlan.ini not usable (empty, no SSID or a bad password)" : "wlan.ini not found";
        if (WlanDriverStaConfigStored()) {  // needs WiFi driver init + deinit
            ESP_LOGW(TAG, "%s, WiFi settings stored by the WiFi driver available", what);
            isWlanINI = true;
        }
        else {
            ESP_LOGW(TAG, "%s and no WiFi settings stored by the WiFi driver!", what);
        }
    }

    if (!isWlanINI || apForUnconfirmed)
    {
        ESP_LOGI(TAG, "Starting access point for remote configuration");
        StatusLED(AP_OR_OTA, 2, true);
        wifi_init_softAP();
        start_webserverAP();
        const uint32_t startSec = (uint32_t)(esp_timer_get_time() / 1000000);
        lastRequestSec = startSec;
        bool stackLogged = false;
        while(1) { // wait until reboot within task_do_Update_ZIP
            vTaskDelay(1000 / portTICK_PERIOD_MS);
            if (!stackLogged) {     // Main task stack headroom with the access point up (this loop never returns), for the bench
                stackLogged = true;
                LogMainTaskStack();
            }
            const uint32_t lastSec = lastRequestSec.load();     // Before the time: a request in between cannot make it later than nowSec
            const uint32_t nowSec = (uint32_t)(esp_timer_get_time() / 1000000);
            const uint32_t idleSec = nowSec - lastSec;
            const uint32_t upSec = nowSec - startSec;

            if (setupFormWritten && (idleSec >= WLAN_SETUP_AP_SAVED_REBOOT_MS / 1000)) {
                // The page offers a reboot; if nobody presses it, try the new settings anyway
                LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Setup access point: new WiFi settings written, no request for " +
                                                       std::to_string(WLAN_SETUP_AP_SAVED_REBOOT_MS / 60000) +
                                                       " minutes: rebooting to try them");
                doRebootOTA();
            }
            if (!apForUnconfirmed)
                continue;   // No usable WiFi settings at all: nothing to try, open until the form (as upstream)

            /* Started for unconfirmed settings: they may be right and the router was only down. Reboot to try them (or new
             * ones from the form) again once the page got no request for the window, and after the cap in any case */
            if (idleSec >= WLAN_SETUP_AP_RETRY_WINDOW_MS / 1000) {
                LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Setup access point: no request for " + std::to_string(WLAN_SETUP_AP_RETRY_WINDOW_MS / 60000) +
                                                       " minutes, rebooting to try the WiFi settings in flash again");
                doRebootOTA();
            }
            if (upSec >= WLAN_SETUP_AP_MAX_MS / 1000) {
                LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Setup access point: up for " + std::to_string(WLAN_SETUP_AP_MAX_MS / 60000) +
                                                       " minutes, rebooting to try the WiFi settings in flash again");
                doRebootOTA();
            }
        }
    }
}

#endif //#ifdef ENABLE_SOFTAP
