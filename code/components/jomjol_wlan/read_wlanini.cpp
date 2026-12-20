#include "read_wlanini.h"

#include "Helper.h"

#include "connect_wlan.h"

#include <fstream>
#include <string>
#include <vector>
#include <sstream>
#include <iostream>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <algorithm>
#include "esp_log.h"
#include "ClassLogFile.h"
#include "../../include/defines.h"

static const char *TAG = "WLANINI";


struct wlan_config wlan_config = {};
std::recursive_mutex wlanConfigMutex;
std::atomic<WlanConfigSource> wlanConfigSource(WLAN_CONFIG_SOURCE_NONE);

/* Serializes reading / writing of the WiFi settings files (flash copy, SD card copy) */
static std::recursive_mutex wlanFileMutex;


std::vector<string> ZerlegeZeileWLAN(std::string input, std::string _delimiter = "")
{
	std::vector<string> Output;
	std::string delimiter = " =,";
    if (_delimiter.length() > 0){
        delimiter = _delimiter;
    }

	input = trim(input, delimiter);
	size_t pos = findDelimiterPos(input, delimiter);
	std::string token;
    if (pos != std::string::npos)           // splitted only up to first equal sign !!! Special case for WLAN.ini
    {
		token = input.substr(0, pos);
		token = trim(token, delimiter);
		Output.push_back(token);
		input.erase(0, pos + 1);
		input = trim(input, delimiter);
	}
	Output.push_back(input);

	return Output;
}


static std::string StripQuotes(std::string value)
{
    if ((value.length() >= 2) && (value[0] == '"') && (value[value.length()-1] == '"')) {
        value = value.substr(1, value.length()-2);
    }
    return value;
}


/* Parse a wlan.ini file into cfg, starting from the defaults.
 * Returns 0 if usable, -1 if not readable or empty (cfg untouched), -2 if the SSID is empty (cfg holds what was parsed).
 * verbose: log the settings (never the passwords) and errors */
static int ParseWlanFile(std::string fn, struct wlan_config &cfg, bool verbose)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    struct wlan_config parsed;     // Defaults
    std::string tmp = "";
    std::vector<string> splitted;

    fn = FormatFileName(fn);
    FILE* pFile = fopen(fn.c_str(), "r");
    if (pFile == NULL) {
        if (verbose)
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to open file " + fn + " (read)");
        return -1;
    }

    ESP_LOGD(TAG, "ParseWlanFile: %s opened", fn.c_str());

    char zw[256];
    bool gotLine = false;
    while (fgets(zw, sizeof(zw), pFile) != NULL)   // Stops at the end of the file and on read errors
    {
        gotLine = true;
        std::string line = std::string(zw);

        if ((line[0] == ';') || (line.find('=') == std::string::npos))  // Skip comments (lines which start with ';') and lines without a value
            continue;

        splitted = ZerlegeZeileWLAN(line, "=");
        if (splitted.size() < 2)
            continue;
        splitted[0] = toUpper(trim(splitted[0], " "));

        if (splitted[0] == "SSID") {
            tmp = StripQuotes(trim(splitted[1]));
            parsed.ssid = tmp;
            if (verbose)
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "SSID: " + parsed.ssid);
        }
        else if (splitted[0] == "PASSWORD") {
            parsed.password = StripQuotes(splitted[1]);
            if (verbose) {
                #ifndef __HIDE_PASSWORD
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Password: " + parsed.password);
                #else
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Password: XXXXXXXX");
                #endif
            }
        }
        else if (splitted[0] == "HOSTNAME") {
            parsed.hostname = StripQuotes(trim(splitted[1]));
            if (verbose)
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Hostname: " + parsed.hostname);
        }
        else if (splitted[0] == "IP") {
            parsed.ipaddress = StripQuotes(splitted[1]);
            if (verbose)
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "IP-Address: " + parsed.ipaddress);
        }
        else if (splitted[0] == "GATEWAY") {
            parsed.gateway = StripQuotes(splitted[1]);
            if (verbose)
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Gateway: " + parsed.gateway);
        }
        else if (splitted[0] == "NETMASK") {
            parsed.netmask = StripQuotes(splitted[1]);
            if (verbose)
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Netmask: " + parsed.netmask);
        }
        else if (splitted[0] == "DNS") {
            parsed.dns = StripQuotes(splitted[1]);
            if (verbose)
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "DNS: " + parsed.dns);
        }
        else if (splitted[0] == "HTTP_USERNAME") {
            parsed.http_username = StripQuotes(splitted[1]);
            parsed.http_keys_present = true;
            if (verbose)
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "HTTP_USERNAME: " + parsed.http_username);
        }
        else if (splitted[0] == "HTTP_PASSWORD") {
            parsed.http_password = StripQuotes(splitted[1]);
            parsed.http_keys_present = true;
            if (verbose) {
                #ifndef __HIDE_PASSWORD
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "HTTP_PASSWORD: " + parsed.http_password);
                #else
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "HTTP_PASSWORD: XXXXXXXX");
                #endif
            }
        }
        #if (defined WLAN_USE_ROAMING_BY_SCANNING || (defined WLAN_USE_MESH_ROAMING && defined WLAN_USE_MESH_ROAMING_ACTIVATE_CLIENT_TRIGGERED_QUERIES))
        else if (splitted[0] == "RSSITHRESHOLD") {
            parsed.rssi_threshold = atoi(StripQuotes(trim(splitted[1])).c_str());
            if (verbose)
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "RSSIThreshold: " + std::to_string(parsed.rssi_threshold));
        }
        #endif
    }
    bool readError = (ferror(pFile) != 0);
    fclose(pFile);

    if (!gotLine || readError) {
        if (verbose)
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "File " + fn + " opened, but empty or content not readable");
        return -1;
    }

    cfg = parsed;

    /* Check if SSID is empty (mandatory parameter) */
    if (parsed.ssid.empty()) {
        if (verbose)
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "SSID empty in " + fn);
        return -2;
    }

    /* Check if password is empty (mandatory parameter) */
    /* Disabled see issue #2393
    if (parsed.password.empty()) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Password empty. Device init aborted!");
        return -2;
    }
    */

    return 0;
}


/* Load a wlan.ini file into _cfg, only if it is usable (0). Returns 0, -1 (not readable / empty) or -2 (SSID empty) */
int LoadWlanFromFile(std::string fn, struct wlan_config &_cfg, bool verbose)
{
    struct wlan_config cfg;
    int status = ParseWlanFile(fn, cfg, verbose);
    if (status == 0)
        _cfg = cfg;
    return status;
}


int LoadWlanFromFile(std::string fn)
{
    struct wlan_config cfg;
    int status = LoadWlanFromFile(fn, cfg);
    if (status == 0) {
        std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
        wlan_config = cfg;
    }
    return status;
}


/* Key of a wlan.ini line in upper case, "" if the line has no '='. A leading ';' (commented out) stays part of the key. */
static std::string WlanLineKey(const std::string &line)
{
    size_t pos = line.find('=');
    if (pos == std::string::npos)
        return "";

    std::string key = line.substr(0, pos);
    size_t first = key.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return "";
    size_t last = key.find_last_not_of(" \t\r\n");
    return toUpper(key.substr(first, last - first + 1));
}


/* Read the lines of a text file. Returns false if it is not readable */
static bool ReadFileLines(const std::string &fn, std::vector<std::string> &lines)
{
    FILE* pFile = fopen(fn.c_str(), "r");
    if (pFile == NULL)
        return false;

    lines.clear();
    char zw[256];
    while (fgets(zw, sizeof(zw), pFile) != NULL) {
        lines.push_back(std::string(zw));
    }
    bool ok = (ferror(pFile) == 0);
    fclose(pFile);
    return ok;
}


static bool ReadFileToString(const std::string &fn, std::string &content)
{
    FILE* pFile = fopen(fn.c_str(), "r");
    if (pFile == NULL)
        return false;

    content.clear();
    char buf[128];
    size_t len;
    while ((len = fread(buf, 1, sizeof(buf), pFile)) > 0) {
        content.append(buf, len);
    }
    bool ok = (ferror(pFile) == 0);
    fclose(pFile);
    return ok;
}


/* WriteWlanFileSafely() replaces fn like this:
 *   1. write fn.tmp completely and sync it
 *   2. rename fn.tmp -> fn (works on LittleFS; FAT does not rename onto an existing file, then:)
 *   3. rename fn -> fn.bak, rename fn.tmp -> fn, remove fn.bak
 * A power cut can leave these states, RecoverWlanFile() repairs them:
 *   - fn missing, fn.bak present: fn.tmp (if present) is complete (step 3 starts only after step 1) -> fn.tmp becomes fn,
 *     else fn.bak becomes fn again
 *   - fn missing, no fn.bak: fn.tmp may be incomplete (fn did not exist before) -> remove it; whoever wrote it writes it again
 *     (SD card import at next boot, hostname / RSSI threshold change at next flow start)
 *   - fn present: leftover fn.tmp / fn.bak are outdated -> remove them */
static void RecoverWlanFile(const std::string &fn)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    std::string tmpfn = fn + ".tmp";
    std::string bakfn = fn + ".bak";

    if (FileExists(fn)) {
        if (FileExists(tmpfn))
            unlink(tmpfn.c_str());
        if (FileExists(bakfn))
            unlink(bakfn.c_str());
        return;
    }

    if (FileExists(bakfn)) {
        if (FileExists(tmpfn) && (rename(tmpfn.c_str(), fn.c_str()) == 0)) {
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Completed interrupted write of " + fn);
            unlink(bakfn.c_str());
        }
        else if (rename(bakfn.c_str(), fn.c_str()) == 0) {
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Restored " + fn + " after an interrupted write");
        }
        else {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to restore " + fn + " after an interrupted write");
        }
        return;
    }

    if (FileExists(tmpfn)) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Removing incomplete " + tmpfn);
        unlink(tmpfn.c_str());
    }
}


/* Write a WiFi settings file without leaving a half written or missing file behind (see RecoverWlanFile) */
bool WriteWlanFileSafely(const std::string &fn, const std::string &content)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    std::string tmpfn = fn + ".tmp";
    std::string bakfn = fn + ".bak";

    RecoverWlanFile(fn);

    FILE* pFile = fopen(tmpfn.c_str(), "w");
    if (pFile == NULL) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to open file " + tmpfn + " (write)");
        return false;
    }

    bool ok = (fwrite(content.data(), 1, content.size(), pFile) == content.size());
    ok = (fflush(pFile) == 0) && ok;
    ok = (fsync(fileno(pFile)) == 0) && ok;
    ok = (fclose(pFile) == 0) && ok;
    if (!ok) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to write file " + tmpfn);
        unlink(tmpfn.c_str());
        return false;
    }

    if (rename(tmpfn.c_str(), fn.c_str()) == 0)
        return true;

    if (!FileExists(fn)) {  // Not the "target exists" case of FAT
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to rename " + tmpfn + " to " + fn + ": " + std::string(strerror(errno)));
        unlink(tmpfn.c_str());
        return false;
    }

    /* FAT does not rename onto an existing file: move the old file aside first, it stays until the new one is in place */
    if (rename(fn.c_str(), bakfn.c_str()) != 0) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to rename " + fn + " to " + bakfn + ": " + std::string(strerror(errno)));
        unlink(tmpfn.c_str());
        return false;
    }

    if (rename(tmpfn.c_str(), fn.c_str()) != 0) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to rename " + tmpfn + " to " + fn + ": " + std::string(strerror(errno)));
        if (rename(bakfn.c_str(), fn.c_str()) == 0) {    // Put the old file back; fn.tmp is removed by the next RecoverWlanFile()
            unlink(tmpfn.c_str());
        }
        else {                                          // Keep fn.tmp and fn.bak: RecoverWlanFile() completes the write
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to rename " + bakfn + " back to " + fn);
        }
        return false;
    }

    unlink(bakfn.c_str());
    return true;
}


/* The (uncommented) http_username / http_password lines of a wlan.ini file */
static std::string ReadHttpCredentialLines(const std::string &fn)
{
    std::vector<std::string> lines;
    std::string result;

    if (!ReadFileLines(fn, lines))
        return result;

    for (size_t i = 0; i < lines.size(); ++i) {
        std::string key = WlanLineKey(lines[i]);
        if ((key == "HTTP_USERNAME") || (key == "HTTP_PASSWORD")) {
            result += lines[i];
            if (result[result.length() - 1] != '\n')
                result += "\n";
        }
    }
    return result;
}


/* Load the WiFi settings into wlan_config and set wlanConfigSource:
 * wlan.ini on the SD card first (import candidate, see ImportWlanCardFile), else the flash copy.
 * Returns 0 if loaded, -1 if no readable file, -2 if a file was found but its SSID is empty.
 * With -1/-2, wifi_init_sta() can still fall back to the settings stored by the WiFi driver. */
int LoadWlanConfig(void)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    int retval = -1;
    wlanConfigSource = WLAN_CONFIG_SOURCE_NONE;

    RecoverWlanFile(WLAN_CONFIG_FILE_CARD);
    RecoverWlanFile(WLAN_CONFIG_FILE);

    if (FileExists(WLAN_CONFIG_FILE_CARD)) {
        struct wlan_config cfg;
        int status = LoadWlanFromFile(WLAN_CONFIG_FILE_CARD, cfg);
        if (status == 0) {
            /* The SD card file has no HTTP credentials: keep the ones of the flash copy (the import keeps them too) */
            struct wlan_config flashcfg;
            if (!cfg.http_keys_present && FileExists(WLAN_CONFIG_FILE) &&
                (ParseWlanFile(WLAN_CONFIG_FILE, flashcfg, false) != -1) && flashcfg.http_keys_present) {
                cfg.http_username = flashcfg.http_username;
                cfg.http_password = flashcfg.http_password;
                cfg.http_keys_present = true;
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "No HTTP credentials in " WLAN_CONFIG_FILE_CARD ", using the ones of " WLAN_CONFIG_FILE);
            }

            {
                std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
                wlan_config = cfg;
            }
            wlanConfigSource = WLAN_CONFIG_SOURCE_CARD;
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Using WiFi settings from SD card (" WLAN_CONFIG_FILE_CARD
                                                   "), they get imported into flash after a successful connection");
            return 0;
        }
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "WiFi settings on SD card (" WLAN_CONFIG_FILE_CARD ") not usable, ignoring them");
        if (status == -2)
            retval = -2;
    }

    if (FileExists(WLAN_CONFIG_FILE)) {
        int status = LoadWlanFromFile(WLAN_CONFIG_FILE);
        if (status == 0) {
            wlanConfigSource = WLAN_CONFIG_SOURCE_FLASH;
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Using WiFi settings from flash (" WLAN_CONFIG_FILE ")");
            return 0;
        }
        if (status == -2)
            retval = -2;
    }

    return retval;
}


/* Copy the WiFi settings from the SD card into flash, then rename the SD card copy.
 * Call only after the SD card settings got an IP address.
 * If the SD card file has no HTTP credentials, the ones of the old flash copy are kept (appended). */
bool ImportWlanCardFile(void)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);

    RecoverWlanFile(WLAN_CONFIG_FILE_CARD);
    RecoverWlanFile(WLAN_CONFIG_FILE);

    std::string content;
    if (!ReadFileToString(WLAN_CONFIG_FILE_CARD, content) || content.empty()) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings import: Unable to read " WLAN_CONFIG_FILE_CARD);
        return false;
    }

    struct wlan_config cardcfg;
    if ((ParseWlanFile(WLAN_CONFIG_FILE_CARD, cardcfg, false) != -1) && !cardcfg.http_keys_present && FileExists(WLAN_CONFIG_FILE)) {
        std::string httpLines = ReadHttpCredentialLines(WLAN_CONFIG_FILE);
        if (!httpLines.empty()) {
            if (content[content.length() - 1] != '\n')
                content += "\n";
            content += "\n;++++++++++++++++++++++++++++++++++\n"
                       "; HTTP credentials kept from the previous WiFi settings (the imported file had none)\n";
            content += httpLines;
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "WiFi settings import: " WLAN_CONFIG_FILE_CARD " has no HTTP credentials, "
                                                   "keeping the ones of " WLAN_CONFIG_FILE);
        }
    }

    std::string check;
    if (ReadFileToString(WLAN_CONFIG_FILE, check) && (check == content)) {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "WiFi settings import: " WLAN_CONFIG_FILE " already holds these settings");
    }
    else {
        if (!WriteWlanFileSafely(WLAN_CONFIG_FILE, content)) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings import: Unable to write " WLAN_CONFIG_FILE);
            return false;
        }

        if (!ReadFileToString(WLAN_CONFIG_FILE, check) || (check != content)) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings import: " WLAN_CONFIG_FILE " differs after writing, SD card copy left as is");
            return false;
        }
    }

    wlanConfigSource = WLAN_CONFIG_SOURCE_FLASH;    // The flash copy holds the active settings now

    unlink(WLAN_CONFIG_FILE_IMPORTED); // Remove an older import, if any
    if (rename(WLAN_CONFIG_FILE_CARD, WLAN_CONFIG_FILE_IMPORTED) != 0) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings import: Copied into flash, but unable to rename "
                                                WLAN_CONFIG_FILE_CARD " to " WLAN_CONFIG_FILE_IMPORTED " (checked again at next boot)");
        return false;
    }

    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "WiFi settings imported from SD card into flash (" WLAN_CONFIG_FILE "), SD card copy renamed to "
                                           WLAN_CONFIG_FILE_IMPORTED);
    return true;
}


/* Text of a new wlan.ini file holding the settings of cfg (static IP only if ip, gateway and netmask are set) */
static std::string BuildWlanFileContent(const struct wlan_config &cfg)
{
    std::string text;

    text  = ";++++++++++++++++++++++++++++++++++\n";
    text += "; AI on the edge - WLAN configuration\n";
    text += "; Created by the device from the WiFi settings in use\n";
    text += ";++++++++++++++++++++++++++++++++++\n\n";
    text += "ssid = \"" + cfg.ssid + "\"\n";
    text += "password = \"" + cfg.password + "\"\n";
    text += "\nhostname = \"" + cfg.hostname + "\"\n";

    if (!cfg.ipaddress.empty() && !cfg.gateway.empty() && !cfg.netmask.empty()) {
        text += "\nip = \"" + cfg.ipaddress + "\"\n";
        text += "gateway = \"" + cfg.gateway + "\"\n";
        text += "netmask = \"" + cfg.netmask + "\"\n";
        if (!cfg.dns.empty())
            text += "dns = \"" + cfg.dns + "\"\n";
    }

    if (!cfg.http_username.empty() || !cfg.http_password.empty()) {
        text += "\nhttp_username = \"" + cfg.http_username + "\"\n";
        text += "http_password = \"" + cfg.http_password + "\"\n";
    }

    text += "\nRSSIThreshold = " + std::to_string(cfg.rssi_threshold) + "\n";
    return text;
}


/* Rewrite fn: lines whose key is in replaceKeys become newLine, lines whose key is in dropKeys are removed.
 * If no line matched replaceKeys, append headerIfMissing + newLine. */
static bool RewriteWlanFile(const std::string &fn, const std::vector<std::string> &replaceKeys, const std::vector<std::string> &dropKeys,
                            const std::string &newLine, const std::string &headerIfMissing)
{
    std::vector<std::string> lines;
    if (!ReadFileLines(fn, lines) || lines.empty()) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to read " + fn + ", or it is empty");
        return false;
    }

    std::string content;
    bool found = false;
    for (size_t i = 0; i < lines.size(); ++i) {
        std::string key = WlanLineKey(lines[i]);
        if (!key.empty() && (std::find(dropKeys.begin(), dropKeys.end(), key) != dropKeys.end()))
            continue;
        if (!key.empty() && (std::find(replaceKeys.begin(), replaceKeys.end(), key) != replaceKeys.end())) {
            content += newLine;
            found = true;
            continue;
        }
        content += lines[i];
    }

    if (!found) {
        if (!content.empty() && (content[content.length() - 1] != '\n'))
            content += "\n";
        content += headerIfMissing + newLine;
    }

    return WriteWlanFileSafely(fn, content);
}


enum WlanSetting {
    WLAN_SETTING_HOSTNAME,
    WLAN_SETTING_RSSI_THRESHOLD
};


/* Value of the setting in cfg equals the new value? */
static bool WlanSettingEquals(const struct wlan_config &cfg, WlanSetting setting, const std::string &hostname, int rssi)
{
    if (setting == WLAN_SETTING_HOSTNAME)
        return cfg.hostname == hostname;
    return cfg.rssi_threshold == rssi;
}


/* Change the setting in an existing wlan.ini file, compared with the value parsed from that file.
 * Returns 1 if the file got changed, 0 if it already has the value, -1 on errors */
static int ChangeWlanFileSetting(const std::string &fn, WlanSetting setting, const std::string &hostname, int rssi)
{
    struct wlan_config filecfg;
    if (ParseWlanFile(fn, filecfg, false) == -1) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to read " + fn);
        return -1;
    }

    if (WlanSettingEquals(filecfg, setting, hostname, rssi))
        return 0;

    bool ok;
    if (setting == WLAN_SETTING_HOSTNAME) {
        std::string header  = "\n;++++++++++++++++++++++++++++++++++\n";
        header += "; Hostname: Name of device in network\n";
        header += "; This parameter can be configured via WebUI configuration\n";
        header += "; Default: \"watermeter\", if nothing is configured\n\n";
        ok = RewriteWlanFile(fn, {"HOSTNAME", ";HOSTNAME"}, {}, "hostname = \"" + hostname + "\"\n", header);
    }
    else {
        std::string header  = "\n;++++++++++++++++++++++++++++++++++\n";
        header += "; WIFI Roaming:\n";
        header += "; Network assisted roaming protocol is activated by default\n";
        header += "; AP / mesh system needs to support roaming protocol 802.11k/v\n";
        header += ";\n";
        header += "; Optional feature (usually not neccessary):\n";
        header += "; RSSI Threshold for client requested roaming query (RSSI < RSSIThreshold)\n";
        header += "; Note: This parameter can be configured via WebUI configuration\n";
        header += "; Default: 0 = Disable client requested roaming query\n\n";
        /* Workaround to eliminate line with typo "RSSIThreashold" or "rssi" if existing */
        ok = RewriteWlanFile(fn, {"RSSITHRESHOLD", ";RSSITHRESHOLD"}, {"RSSITHREASHOLD", ";RSSITHREASHOLD", "RSSI", ";RSSI"},
                             "RSSIThreshold = " + std::to_string(rssi) + "\n", header);
    }

    return ok ? 1 : -1;
}


/* Web UI change of a WiFi setting (from config.ini at flow start). fn: the flash copy (WLAN_CONFIG_FILE).
 * The new value is compared with the file that holds the active settings, not with the settings in memory,
 * so a value that can't take effect this way never causes a reboot loop.
 * Returns true only if a reboot is needed: a file changed that the next boot loads (flash copy in use). */
static bool ChangeWlanSetting(std::string fn, WlanSetting setting, const std::string &hostname, int rssi, const std::string &name)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    fn = FormatFileName(fn);
    RecoverWlanFile(fn);

    WlanConfigSource source = wlanConfigSource;

    if (source == WLAN_CONFIG_SOURCE_CARD) {
        /* SD card settings not imported yet: change the SD card copy, the import carries the change into flash.
         * Change the flash copy too (used if the SD card settings fail). No reboot: the SD card settings are on trial */
        RecoverWlanFile(WLAN_CONFIG_FILE_CARD);
        int result = ChangeWlanFileSetting(WLAN_CONFIG_FILE_CARD, setting, hostname, rssi);
        if (FileExists(fn) && (ChangeWlanFileSetting(fn, setting, hostname, rssi) == 1))
            result = 1;
        if (result == 1)
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "New " + name + " written to " WLAN_CONFIG_FILE_CARD ", active after the next reboot");
        return false;
    }

    if (FileExists(fn)) {
        int result = ChangeWlanFileSetting(fn, setting, hostname, rssi);
        if (result != 1)
            return false;
        if (source == WLAN_CONFIG_SOURCE_FLASH)
            return true;
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "New " + name + " written to " + fn + ", but this file is not in use (no usable SSID)");
        return false;
    }

    /* No flash copy yet: the settings come from the WiFi driver. Create the flash copy from the active settings,
     * it becomes the master copy and gets loaded at the next boot */
    if (source != WLAN_CONFIG_SOURCE_DRIVER)
        return false;

    struct wlan_config cfg;
    {
        std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
        cfg = wlan_config;
    }
    if (WlanSettingEquals(cfg, setting, hostname, rssi))
        return false;

    if (setting == WLAN_SETTING_HOSTNAME)
        cfg.hostname = hostname;
    else
        cfg.rssi_threshold = rssi;

    if (!WriteWlanFileSafely(fn, BuildWlanFileContent(cfg))) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to create " + fn + " for the new " + name);
        return false;
    }

    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Created " + fn + " from the WiFi settings stored by the WiFi driver, with the new " + name);
    return true;
}


bool ChangeHostName(std::string fn, std::string _newhostname)
{
    return ChangeWlanSetting(fn, WLAN_SETTING_HOSTNAME, _newhostname, 0, "hostname");
}


#if (defined WLAN_USE_ROAMING_BY_SCANNING || (defined WLAN_USE_MESH_ROAMING && defined WLAN_USE_MESH_ROAMING_ACTIVATE_CLIENT_TRIGGERED_QUERIES))
bool ChangeRSSIThreshold(std::string fn, int _newrssithreshold)
{
    return ChangeWlanSetting(fn, WLAN_SETTING_RSSI_THRESHOLD, "", _newrssithreshold, "RSSI threshold");
}
#endif
