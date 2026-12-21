#include "read_wlanini.h"
#include "wlan_confirm.h"

#include "Helper.h"

#include "connect_wlan.h"

#include <fstream>
#include <string>
#include <vector>
#include <memory>
#include <sstream>
#include <iostream>
#include <string.h>
#include <ctype.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <algorithm>
#include <stdint.h>
#include "esp_log.h"
#include "esp_attr.h"
#include "ClassLogFile.h"
#include "settings_fs.h"
#include "sd_partitions.h"
#include "../../include/defines.h"

static const char *TAG = "WLANINI";


struct wlan_config wlan_config = {};
std::recursive_mutex wlanConfigMutex;
std::atomic<WlanConfigSource> wlanConfigSource(WLAN_CONFIG_SOURCE_NONE);
std::atomic<bool> wlanFlashCopyUnconfirmed(false);

/* Serializes reading / writing of the WiFi settings files (flash copy, SD card copy) */
static std::recursive_mutex wlanFileMutex;


/* The flash copy (WLAN_CONFIG_FILE) lives in the LittleFS settings partition mounted at /sdcard/config. If that
 * partition is not mounted, the same path resolves to card partition 2 (VFS longest prefix match), so a "flash copy"
 * would really be a file on the removable card. Then the flash copy is treated as unavailable: not read, not written,
 * and the card copy is not imported (nor deleted). */
bool WlanFlashCopyAvailable(void)
{
    return settings_fs_mounted();
}


/* fn is the flash copy or one of its temporary files (.tmp, .bak) while the settings partition is not mounted */
static bool WlanFlashPathBlocked(const std::string &fn)
{
    static const std::string flash = WLAN_CONFIG_FILE;
    if (WlanFlashCopyAvailable() || (FormatFileName(fn).compare(0, flash.length(), flash) != 0))
        return false;
    ESP_LOGW(TAG, "Settings partition not mounted: %s not used", fn.c_str());
    return true;
}


/* The SD card copy (WLAN_CONFIG_FILE_CARD, its .tmp / .bak) may be read and deleted: card partition 2 is mounted and
 * the card did not stop answering, or a stock card is mounted read only at /sdcard (settings_fs_mount_legacy_card;
 * writes to it fail at once). Never touches the card (state flags only), so a dying card never blocks the caller. */
bool WlanCardCopyAccessible(void)
{
    if (sd_partitions_card_failed())
        return false;
    return sd_partitions_is_mounted(STORAGE_PART_LOG) || settings_fs_legacy_mounted();
}


/* The SD card copy may be created or rewritten (optional writes: setup access point, hostname / RSSI threshold
 * changes): accessible, on card partition 2, and the card passed the boot card check (no SDCARD_CHECK_BAD, e.g.
 * read errors of a dying card). Deleting it (no password left on the card) only needs WlanCardCopyAccessible(). */
bool WlanCardCopyWritable(void)
{
    return WlanCardCopyAccessible() && sd_partitions_is_mounted(STORAGE_PART_LOG) &&
           !isSetSystemStatusFlag(SYSTEM_STATUS_SDCARD_MISSING) && !isSetSystemStatusFlag(SYSTEM_STATUS_SDCARD_CHECK_BAD);
}


/* fn is the SD card copy or one of its temporary files (.tmp, .bak) */
static bool WlanIsCardPath(const std::string &fn)
{
    static const std::string card = WLAN_CONFIG_FILE_CARD;
    return FormatFileName(fn).compare(0, card.length(), card) == 0;
}


/* fn is the SD card copy (or a temporary file of it) and the card can't be used for it: not read, not written */
static bool WlanCardPathBlocked(const std::string &fn)
{
    if (!WlanIsCardPath(fn) || WlanCardCopyAccessible())
        return false;
    ESP_LOGW(TAG, "SD card partition 2 not usable: %s not used", fn.c_str());
    return true;
}


/* Delete a WiFi settings file. On the SD card (FAT) unlink() only frees the clusters: the passwords would stay
 * readable with undelete tools. So a file on the card is first overwritten in place with zeros over its full
 * length (FAT writes to the clusters the file already has), flushed and synced, then deleted.
 * Note: the card's own wear levelling may still keep older copies of these sectors in its spare blocks, out of
 * reach of the firmware (docs-fork/wifi-in-flash.md). Files in flash (LittleFS) are only deleted.
 * Returns true if the file is gone. */
static bool RemoveWlanFile(const std::string &fn)
{
    if (WlanIsCardPath(fn) || sd_partitions_path_part(fn.c_str(), NULL)) {
        FILE* pFile = fopen(fn.c_str(), "r+");
        if (pFile != NULL) {
            bool ok = (fseek(pFile, 0, SEEK_END) == 0);
            long len = ok ? ftell(pFile) : -1;
            ok = ok && (len >= 0) && (fseek(pFile, 0, SEEK_SET) == 0);
            if (ok) {
                static const char zeros[128] = {};
                long left = len;
                while (ok && (left > 0)) {
                    size_t n = (size_t)std::min<long>(left, (long)sizeof(zeros));
                    ok = (fwrite(zeros, 1, n, pFile) == n);
                    left -= (long)n;
                }
                ok = (fflush(pFile) == 0) && ok;
                ok = (fsync(fileno(pFile)) == 0) && ok;
            }
            ok = (fclose(pFile) == 0) && ok;
            if (!ok)
                LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to overwrite " + fn + " before deleting it: deleted only");
        }
    }

    unlink(fn.c_str());
    return !FileExists(fn);
}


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


#define WLAN_MAX_LINE_LENGTH 1024     // Longer lines of a wlan.ini file are not used
#define WLAN_MAX_SSID_LENGTH 32
#define WLAN_MAX_PASSWORD_LENGTH 64     // 8..63 characters passphrase, or 64 hex digits (PSK)
#define WLAN_MAX_HOSTNAME_LENGTH 63


/* Read one line (with its '\n', if any) of any length. A line longer than WLAN_MAX_LINE_LENGTH is cut and
 * truncated is set (the rest of the line is skipped). Returns false at the end of the file and on read errors. */
static bool ReadWlanLine(FILE* pFile, std::string &line, bool &truncated)
{
    char zw[64];    // Small: the line is collected in the std::string (on the main task at boot)
    line.clear();
    truncated = false;

    while (fgets(zw, sizeof(zw), pFile) != NULL) {
        size_t len = strlen(zw);
        size_t room = WLAN_MAX_LINE_LENGTH - line.length();
        if (len > room)
            truncated = true;
        line.append(zw, std::min(len, room));
        if ((len > 0) && (zw[len - 1] == '\n'))
            return true;
    }
    return !line.empty();   // Last line without '\n'
}


static bool IsHexString(const std::string &value)
{
    for (size_t i = 0; i < value.length(); ++i) {
        if (!isxdigit((unsigned char)value[i]))
            return false;
    }
    return true;
}


/* Parse a wlan.ini file into cfg, starting from the defaults.
 * Returns 0 if usable, -1 if not readable or empty (cfg untouched), -2 if the SSID is empty or the SSID / password
 * can't be used by the WiFi driver (too long; cfg holds what was parsed: HTTP credentials, hostname, IP settings).
 * verbose: log the settings (never the passwords) and errors */
static int ParseWlanFile(std::string fn, struct wlan_config &cfg, bool verbose)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    auto parsedHeap = std::make_unique<struct wlan_config>();  // Defaults. ~220 bytes: heap, not the caller's (main task) stack
    struct wlan_config &parsed = *parsedHeap;
    std::string tmp = "";
    std::vector<string> splitted;

    fn = FormatFileName(fn);
    if (WlanFlashPathBlocked(fn) || WlanCardPathBlocked(fn))
        return -1;
    FILE* pFile = fopen(fn.c_str(), "r");
    if (pFile == NULL) {
        if (verbose)
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to open file " + fn + " (read)");
        return -1;
    }

    ESP_LOGD(TAG, "ParseWlanFile: %s opened", fn.c_str());

    std::string line;
    bool truncated;
    bool gotLine = false;
    while (ReadWlanLine(pFile, line, truncated))   // Stops at the end of the file and on read errors
    {
        gotLine = true;

        if ((line[0] == ';') || (line.find('=') == std::string::npos))  // Skip comments (lines which start with ';') and lines without a value
            continue;

        if (truncated) {    // Never use a cut value (the line may hold a password: not logged)
            if (verbose)
                LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Line longer than " + std::to_string(WLAN_MAX_LINE_LENGTH) + " characters in " + fn + ", ignored");
            continue;
        }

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
            if (parsed.hostname.length() > WLAN_MAX_HOSTNAME_LENGTH) {
                parsed.hostname.resize(WLAN_MAX_HOSTNAME_LENGTH);
                if (verbose)
                    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Hostname longer than " + std::to_string(WLAN_MAX_HOSTNAME_LENGTH) + " characters, cut");
            }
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

    /* The WiFi driver would cut longer values (a cut 64 character password even counts as a hex key): not usable */
    if (parsed.ssid.length() > WLAN_MAX_SSID_LENGTH) {
        if (verbose)
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "SSID longer than " + std::to_string(WLAN_MAX_SSID_LENGTH) + " characters in " + fn);
        return -2;
    }
    if ((parsed.password.length() > WLAN_MAX_PASSWORD_LENGTH) ||
        ((parsed.password.length() == WLAN_MAX_PASSWORD_LENGTH) && !IsHexString(parsed.password))) {
        if (verbose)    // Never log the password itself
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Password in " + fn + " too long: at most 63 characters, or 64 hex digits");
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
    auto cfgHeap = std::make_unique<struct wlan_config>();  // ~220 bytes: heap, not the caller's (main task) stack
    struct wlan_config &cfg = *cfgHeap;
    int status = ParseWlanFile(fn, cfg, verbose);
    if (status == 0)
        _cfg = cfg;
    return status;
}


int LoadWlanFromFile(std::string fn)
{
    auto cfgHeap = std::make_unique<struct wlan_config>();  // ~220 bytes: heap, not the caller's (main task) stack
    struct wlan_config &cfg = *cfgHeap;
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


/* Read the lines of a text file. Returns false if it is not readable or has a line longer than WLAN_MAX_LINE_LENGTH */
static bool ReadFileLines(const std::string &fn, std::vector<std::string> &lines)
{
    if (WlanFlashPathBlocked(fn) || WlanCardPathBlocked(fn))
        return false;
    FILE* pFile = fopen(fn.c_str(), "r");
    if (pFile == NULL)
        return false;

    lines.clear();
    std::string line;
    bool truncated;
    bool ok = true;
    while (ReadWlanLine(pFile, line, truncated)) {
        if (truncated)
            ok = false;
        lines.push_back(line);
    }
    ok = (ferror(pFile) == 0) && ok;
    fclose(pFile);
    return ok;
}


static bool ReadFileToString(const std::string &fn, std::string &content)
{
    if (WlanFlashPathBlocked(fn) || WlanCardPathBlocked(fn))
        return false;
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
 *   - fn present: leftover fn.tmp / fn.bak are outdated -> remove them
 * Removed files on the SD card are overwritten first (RemoveWlanFile): they hold passwords. */
static void RecoverWlanFile(const std::string &fn)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    std::string tmpfn = fn + ".tmp";
    std::string bakfn = fn + ".bak";

    if (WlanFlashPathBlocked(fn) || WlanCardPathBlocked(fn))
        return;

    if (FileExists(fn)) {
        if (FileExists(tmpfn))
            RemoveWlanFile(tmpfn);
        if (FileExists(bakfn))
            RemoveWlanFile(bakfn);
        return;
    }

    if (FileExists(bakfn)) {
        if (FileExists(tmpfn) && (rename(tmpfn.c_str(), fn.c_str()) == 0)) {
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Completed interrupted write of " + fn);
            RemoveWlanFile(bakfn);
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
        RemoveWlanFile(tmpfn);
    }
}


/* Write a WiFi settings file without leaving a half written or missing file behind (see RecoverWlanFile) */
bool WriteWlanFileSafely(const std::string &fn, const std::string &content)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    std::string tmpfn = fn + ".tmp";
    std::string bakfn = fn + ".bak";

    if (WlanFlashPathBlocked(fn)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Settings partition (flash) not mounted: not writing " + fn +
                                                " (it would land on the SD card)");
        return false;
    }
    if (WlanIsCardPath(fn) && !WlanCardCopyWritable()) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "SD card partition 2 not usable (missing, failed or failed the card check): not writing " + fn);
        return false;
    }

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
        RemoveWlanFile(tmpfn);
        return false;
    }

    if (rename(tmpfn.c_str(), fn.c_str()) == 0)
        return true;

    if (!FileExists(fn)) {  // Not the "target exists" case of FAT
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to rename " + tmpfn + " to " + fn + ": " + std::string(strerror(errno)));
        RemoveWlanFile(tmpfn);
        return false;
    }

    /* FAT does not rename onto an existing file: move the old file aside first, it stays until the new one is in place */
    if (rename(fn.c_str(), bakfn.c_str()) != 0) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to rename " + fn + " to " + bakfn + ": " + std::string(strerror(errno)));
        RemoveWlanFile(tmpfn);
        return false;
    }

    if (rename(tmpfn.c_str(), fn.c_str()) != 0) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to rename " + tmpfn + " to " + fn + ": " + std::string(strerror(errno)));
        if (rename(bakfn.c_str(), fn.c_str()) == 0) {    // Put the old file back; fn.tmp is removed by the next RecoverWlanFile()
            RemoveWlanFile(tmpfn);
        }
        else {                                          // Keep fn.tmp and fn.bak: RecoverWlanFile() completes the write
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to rename " + bakfn + " back to " + fn);
        }
        return false;
    }

    RemoveWlanFile(bakfn);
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
 * Returns 0 if loaded, -1 if no readable file, -2 if a file was found but its SSID is empty or not usable.
 * With -1/-2, wifi_init_sta() can still fall back to the settings stored by the WiFi driver. With -2 wlan_config
 * holds the rest of that file (HTTP credentials, hostname, IP settings; flash copy preferred), so the driver
 * fallback keeps them (never fall back to "no authentication" because of a bad SSID line). */
int LoadWlanConfig(void)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    int retval = -1;
    auto partialHeap = std::make_unique<struct wlan_config>();  // Parsed part of a file with status -2 (heap, not the main task stack)
    struct wlan_config &partial = *partialHeap;
    bool partialFromFlash = false;
    wlanConfigSource = WLAN_CONFIG_SOURCE_NONE;

    bool cardAccessible = WlanCardCopyAccessible();    // Not on a missing / failed card, nor without partition 2
    if (cardAccessible)
        RecoverWlanFile(WLAN_CONFIG_FILE_CARD);
    RecoverWlanFile(WLAN_CONFIG_FILE);

    wlanFlashCopyUnconfirmed = WlanFlashCopyUnconfirmed();  // Also while the SD card copy is on trial (flash copy = its fallback)
    if (wlanFlashCopyUnconfirmed) {
#ifdef ENABLE_SOFTAP
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "WiFi settings in flash (" WLAN_CONFIG_FILE ") not confirmed yet (never connected): "
                                               "without an IP address within " + std::to_string(WLAN_UNCONFIRMED_AP_TIMEOUT_MS / 60000) +
                                               " minutes the setup access point starts again");
#else
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "WiFi settings in flash (" WLAN_CONFIG_FILE ") not confirmed yet (never connected)");
#endif
    }

    if (cardAccessible && FileExists(WLAN_CONFIG_FILE_CARD)) {
        auto cfgHeap = std::make_unique<struct wlan_config>();  // ~220 bytes: heap, not the caller's (main task) stack
        struct wlan_config &cfg = *cfgHeap;
        int status = ParseWlanFile(WLAN_CONFIG_FILE_CARD, cfg, true);
        if (status == 0) {
            /* The SD card file has no HTTP credentials: keep the ones of the flash copy (the import keeps them too) */
            auto flashcfgHeap = std::make_unique<struct wlan_config>();  // ~220 bytes: heap, not the caller's (main task) stack
            struct wlan_config &flashcfg = *flashcfgHeap;
            if (!cfg.http_keys_present && WlanFlashCopyAvailable() && FileExists(WLAN_CONFIG_FILE) &&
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
        if (status == -2) {
            retval = -2;
            partial = cfg;
        }
    }

    if (WlanFlashCopyAvailable() && FileExists(WLAN_CONFIG_FILE)) {
        auto cfgHeap = std::make_unique<struct wlan_config>();  // ~220 bytes: heap, not the caller's (main task) stack
        struct wlan_config &cfg = *cfgHeap;
        int status = ParseWlanFile(WLAN_CONFIG_FILE, cfg, true);
        if (status == 0) {
            {
                std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
                wlan_config = cfg;
            }
            wlanConfigSource = WLAN_CONFIG_SOURCE_FLASH;
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Using WiFi settings from flash (" WLAN_CONFIG_FILE ")");
            return 0;
        }
        if (status == -2) {
            if ((retval == -2) && !cfg.http_keys_present && partial.http_keys_present) {    // Keep the SD card file's HTTP credentials
                cfg.http_username = partial.http_username;
                cfg.http_password = partial.http_password;
                cfg.http_keys_present = true;
            }
            retval = -2;
            partial = cfg;
            partialFromFlash = true;
        }
    }

    if (retval == -2) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, std::string("Keeping HTTP credentials, hostname and IP settings of ") +
                                               (partialFromFlash ? WLAN_CONFIG_FILE : WLAN_CONFIG_FILE_CARD) +
                                               " for the WiFi settings stored by the WiFi driver");
        std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
        wlan_config = partial;
    }

    return retval;
}


/* True if there is a wlan.ini that LoadWlanConfig() can use: the SD card copy (only if the card is accessible) or the
 * flash copy parses with a usable SSID and password. Just existing is not enough: an empty file, an empty or too long
 * SSID or a password the driver can't take make LoadWlanConfig() fail like no file at all. Repairs an interrupted
 * write first (like LoadWlanConfig). Logs nothing of the content. For the setup access point decision (CheckStartAPMode). */
bool WlanFileConfigUsable(void)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    auto cfgHeap = std::make_unique<struct wlan_config>();  // ~220 bytes: heap, not the caller's (main task) stack
    struct wlan_config &cfg = *cfgHeap;

    if (WlanCardCopyAccessible()) {
        RecoverWlanFile(WLAN_CONFIG_FILE_CARD);
        if (FileExists(WLAN_CONFIG_FILE_CARD) && (ParseWlanFile(WLAN_CONFIG_FILE_CARD, cfg, false) == 0))
            return true;
    }

    if (WlanFlashCopyAvailable()) {
        RecoverWlanFile(WLAN_CONFIG_FILE);
        if (FileExists(WLAN_CONFIG_FILE) && (ParseWlanFile(WLAN_CONFIG_FILE, cfg, false) == 0))
            return true;
    }

    return false;
}


/* The setup access point's WiFi settings form: write content (no HTTP credentials) to fn. If fn exists already (a
 * wlan.ini that is not usable, e.g. an empty SSID), its HTTP credential lines are kept (appended), so a fixed SSID never
 * turns the web interface into one without authentication. */
bool WriteWlanSetupFile(const std::string &fn, std::string content)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);

    bool isFlashCopy = (FormatFileName(fn) == WLAN_CONFIG_FILE);
    std::string readonlyTried;  // Kept, so a read-only card wlan.ini that failed before does not replace these settings again

    RecoverWlanFile(fn);
    if (FileExists(fn)) {
        std::string old;
        if (isFlashCopy && ReadFileToString(fn, old))
            readonlyTried = WlanContentValue(old, WLAN_KEY_READONLY_TRIED);
        std::string httpLines = ReadHttpCredentialLines(fn);
        if (!httpLines.empty()) {
            if (!content.empty() && (content[content.length() - 1] != '\n'))
                content += "\n";
            content += "\n;++++++++++++++++++++++++++++++++++\n"
                       "; HTTP credentials kept from the previous WiFi settings\n";
            content += httpLines;
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "WiFi settings form: keeping the HTTP credentials of " + fn);
        }
    }

    /* Not tried yet: if these settings get no IP address within WLAN_UNCONFIRMED_AP_TIMEOUT_MS of a boot, the setup access
     * point starts again (softAP.cpp), until they connected once. The SD card copy (no settings partition) is always on
     * trial anyway and can be edited on a PC: not marked */
    if (isFlashCopy)
        content = WlanContentMarkUnconfirmed(content, WLAN_UNCONFIRMED_SETUP, readonlyTried);

    std::string check;
    if (!WriteWlanFileSafely(fn, content) || !ReadFileToString(fn, check) || (check != content)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings form: unable to write " + fn);
        return false;
    }
    return true;
}


/* The flash copy has the unconfirmed marker. Repairs an interrupted write first. Logs nothing of the content */
bool WlanFlashCopyUnconfirmed(void)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    if (!WlanFlashCopyAvailable())
        return false;
    RecoverWlanFile(WLAN_CONFIG_FILE);
    std::string content;
    return FileExists(WLAN_CONFIG_FILE) && ReadFileToString(WLAN_CONFIG_FILE, content) && WlanContentUnconfirmed(content);
}


/* The flash settings got an IP address: remove the marker (rest of the file unchanged), so they never fall back to the
 * setup access point again, e.g. because of a router outage. Returns 1 if removed, 0 if there was none, -1 on errors
 * (marker kept: tried again at the next IP address, i.e. the next boot) */
int ConfirmWlanFlashCopy(void)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    if (!WlanFlashCopyAvailable())
        return 0;
    RecoverWlanFile(WLAN_CONFIG_FILE);

    std::string content;
    if (!FileExists(WLAN_CONFIG_FILE) || !ReadFileToString(WLAN_CONFIG_FILE, content)) {
        wlanFlashCopyUnconfirmed = false;   // Nothing there to confirm (or to fall back to the access point for)
        return 0;
    }
    if (!WlanContentUnconfirmed(content)) {
        wlanFlashCopyUnconfirmed = false;
        return 0;
    }

    std::string confirmed = WlanContentStripMarkers(content);
    std::string check;
    if (!WriteWlanFileSafely(WLAN_CONFIG_FILE, confirmed) || !ReadFileToString(WLAN_CONFIG_FILE, check) || (check != confirmed)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to mark the WiFi settings in flash (" WLAN_CONFIG_FILE ") as confirmed");
        return -1;
    }
    wlanFlashCopyUnconfirmed = false;
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "WiFi settings in flash (" WLAN_CONFIG_FILE ") confirmed (got an IP address): "
                                           "no setup access point for them any more");
    return 1;
}


/* Unconfirmed flash settings got no IP address within WLAN_UNCONFIRMED_AP_TIMEOUT_MS of this boot: settings typed into the
 * setup form have had their try now (WlanContentMarkTried), so a read-only card wlan.ini may replace them from the next
 * boot on (ImportWlanReadOnlyContent). Written once per form entry (no write when already marked). Returns 1 if marked,
 * 0 if there was nothing to mark, -1 on errors */
int MarkWlanFlashCopyTried(void)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    if (!WlanFlashCopyAvailable())
        return 0;
    RecoverWlanFile(WLAN_CONFIG_FILE);

    std::string content;
    if (!FileExists(WLAN_CONFIG_FILE) || !ReadFileToString(WLAN_CONFIG_FILE, content))
        return 0;
    std::string marked = WlanContentMarkTried(content);
    if (marked == content)
        return 0;

    std::string check;
    if (!WriteWlanFileSafely(WLAN_CONFIG_FILE, marked) || !ReadFileToString(WLAN_CONFIG_FILE, check) || (check != marked)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to mark the WiFi settings in flash (" WLAN_CONFIG_FILE ") as tried");
        return -1;
    }
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "WiFi settings from the setup access point marked as tried: a wlan.ini on the "
                                           "card's read-only partition may replace them from the next boot on");
    return 1;
}


/* A wlan.ini from the card's read-only partition 1 (content read by main.cpp; source: its path, for the log): copy it into
 * flash, marked unconfirmed (it never connected), if there is no flash copy, or the flash copy is unconfirmed and this
 * file was not copied over unconfirmed settings before (WlanReadOnlyImportAllowed). The HTTP credentials of a replaced
 * flash copy are kept if the card file has none. Never touches the card. Returns 1 if copied, 0 if not allowed, -1 on errors */
int ImportWlanReadOnlyContent(const std::string &content, const std::string &source)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    if (!WlanFlashCopyAvailable())
        return 0;
    RecoverWlanFile(WLAN_CONFIG_FILE);

    std::string hash = WlanContentHash(content);
    bool flashExists = FileExists(WLAN_CONFIG_FILE);
    std::string flash;
    if (flashExists && !ReadFileToString(WLAN_CONFIG_FILE, flash)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings: unable to read " WLAN_CONFIG_FILE ", " + source + " not copied");
        return -1;
    }
    bool flashUnconfirmed = flashExists && WlanContentUnconfirmed(flash);
    std::string origin = flashUnconfirmed ? WlanContentValue(flash, WLAN_KEY_UNCONFIRMED) : "";
    std::string tried = flashExists ? WlanContentValue(flash, WLAN_KEY_READONLY_TRIED) : "";
    if (!WlanReadOnlyImportAllowed(flashExists, flashUnconfirmed, origin, tried, hash)) {
        if (flashUnconfirmed && (origin == WLAN_UNCONFIRMED_SETUP))
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "WiFi settings: the ones typed into the setup access point are tried first (" +
                                                   std::to_string(WLAN_UNCONFIRMED_AP_TIMEOUT_MS / 60000) + " minutes), " +
                                                   source + " does not replace them before that");
        else if (flashUnconfirmed)
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "WiFi settings: " + source + " was already tried, it does not replace the "
                                                   "unconfirmed WiFi settings in flash again");
        return 0;
    }

    std::string newContent = WlanContentStripMarkers(content);
    bool cardHasHttpKeys = false, found = false;
    WlanContentValue(newContent, "http_username", &found);
    cardHasHttpKeys = found;
    WlanContentValue(newContent, "http_password", &found);
    cardHasHttpKeys = cardHasHttpKeys || found;
    if (flashExists && !cardHasHttpKeys) {
        std::string httpLines = ReadHttpCredentialLines(WLAN_CONFIG_FILE);
        if (!httpLines.empty()) {
            if (!newContent.empty() && (newContent[newContent.length() - 1] != '\n'))
                newContent += "\n";
            newContent += "\n;++++++++++++++++++++++++++++++++++\n"
                          "; HTTP credentials kept from the previous WiFi settings (the copied file had none)\n";
            newContent += httpLines;
        }
    }
    newContent = WlanContentMarkUnconfirmed(newContent, WLAN_UNCONFIRMED_CARD, hash);

    std::string check;
    if (!WriteWlanFileSafely(WLAN_CONFIG_FILE, newContent) || !ReadFileToString(WLAN_CONFIG_FILE, check) || (check != newContent)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings: unable to copy " + source + " into flash (" WLAN_CONFIG_FILE ")");
        return -1;
    }
    LogFile.WriteToFile(ESP_LOG_WARN, TAG, std::string("WiFi settings copied from the read-only card partition (") + source +
                                           ") into flash (" WLAN_CONFIG_FILE ")" +
                                           (flashExists ? ", replacing unconfirmed WiFi settings" : "") +
                                           ". Not confirmed until they connect. The copy on the card cannot be deleted there: "
                                           "re-prepare the card with tools/sdcard to remove the password from it");
    return 1;
}


/* Copy the WiFi settings from the SD card into flash, then delete the SD card copy (no password stays on the card).
 * Call only after the SD card settings got an IP address.
 * If the SD card file has no HTTP credentials, the ones of the old flash copy are kept (appended).
 * Returns true if the flash copy holds the SD card settings (wlanConfigSource is then WLAN_CONFIG_SOURCE_FLASH), even if
 * the SD card copy could not be deleted (it is imported again and deleted at the next boot: same content, no flash write). */
bool ImportWlanCardFile(void)
{
    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);

    if (!WlanFlashCopyAvailable()) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings import: settings partition (flash, /sdcard/config) not mounted, "
                                                WLAN_CONFIG_FILE_CARD " kept on the SD card and used as is");
        return false;
    }
    if (!WlanCardCopyAccessible()) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings import: SD card partition 2 no longer usable (card failed?), "
                                                "not imported; tried again at the next boot");
        return false;
    }

    RecoverWlanFile(WLAN_CONFIG_FILE_CARD);
    RecoverWlanFile(WLAN_CONFIG_FILE);

    std::string content;
    if (!ReadFileToString(WLAN_CONFIG_FILE_CARD, content) || content.empty()) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings import: Unable to read " WLAN_CONFIG_FILE_CARD);
        return false;
    }
    /* These settings got an IP address: confirmed. Drop an unconfirmed marker the card file may carry (e.g. a copy of an
     * unconfirmed flash wlan.ini), so the imported flash copy is confirmed */
    content = WlanContentStripMarkers(content);
    if (content.empty()) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings import: " WLAN_CONFIG_FILE_CARD " holds nothing but a device marker");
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
    wlanFlashCopyUnconfirmed = false;               // ... and they are proven (no marker, see above)

    /* Verified copy in flash: remove the SD card copy, so no password stays on the removable card (owner's rule).
     * Overwritten with zeros first (RemoveWlanFile), like any leftover temporary file of it */
    RemoveWlanFile(WLAN_CONFIG_FILE_CARD ".tmp");
    RemoveWlanFile(WLAN_CONFIG_FILE_CARD ".bak");
    if (!RemoveWlanFile(WLAN_CONFIG_FILE_CARD)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WiFi settings import: Copied into flash, but unable to delete "
                                                WLAN_CONFIG_FILE_CARD " (tried again at the next boot)");
        return true;
    }

    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "WiFi settings imported from SD card into flash (" WLAN_CONFIG_FILE "), "
                                           "SD card copy overwritten and deleted");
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


/* Reboot guard: kept over a software reset (esp_restart), random after power on (then the check value doesn't match).
 * Holds per setting a hash of the value a reboot was last done for, so a value that does not take effect after
 * the reboot (e.g. a card that accepts writes but doesn't keep them) never causes a second reboot. */
#define WLAN_REBOOT_GUARD_MAGIC 0x574C4E47u     // "WLNG"
typedef struct {
    uint32_t magic;
    uint32_t valueHash[2];  // Per WlanSetting
    uint32_t check;
} WlanRebootGuard;
static RTC_NOINIT_ATTR WlanRebootGuard wlanRebootGuard;


static uint32_t WlanRebootGuardCheck(void)
{
    return wlanRebootGuard.magic ^ wlanRebootGuard.valueHash[0] ^ (wlanRebootGuard.valueHash[1] * 31u) ^ 0xA5C3E10Fu;
}


static uint32_t WlanSettingHash(WlanSetting setting, const std::string &hostname, int rssi)
{
    std::string value = (setting == WLAN_SETTING_HOSTNAME) ? ("H" + hostname) : ("R" + std::to_string(rssi));
    uint32_t hash = 2166136261u;    // FNV-1a
    for (size_t i = 0; i < value.length(); ++i) {
        hash ^= (uint8_t)value[i];
        hash *= 16777619u;
    }
    return (hash == 0) ? 1 : hash;  // 0: no reboot done yet
}


/* True if a reboot may be done for this setting + value, and records it. False if the last reboot was for the same value */
static bool WlanRebootGuardAllow(WlanSetting setting, uint32_t hash)
{
    if ((wlanRebootGuard.magic != WLAN_REBOOT_GUARD_MAGIC) || (wlanRebootGuard.check != WlanRebootGuardCheck())) {
        wlanRebootGuard.magic = WLAN_REBOOT_GUARD_MAGIC;
        wlanRebootGuard.valueHash[0] = 0;
        wlanRebootGuard.valueHash[1] = 0;
    }

    if (wlanRebootGuard.valueHash[setting] == hash)
        return false;

    wlanRebootGuard.valueHash[setting] = hash;
    wlanRebootGuard.check = WlanRebootGuardCheck();
    return true;
}


/* Change the setting in the file fn, then read it back. Returns 1 if the file holds the new value now,
 * 0 if it already had it, -1 on errors (also if the value read back differs) */
static int ChangeAndVerifyWlanFileSetting(const std::string &fn, WlanSetting setting, const std::string &hostname, int rssi,
                                          const std::string &name)
{
    int result = ChangeWlanFileSetting(fn, setting, hostname, rssi);
    if (result != 1)
        return result;

    struct wlan_config readback;
    if ((ParseWlanFile(fn, readback, false) == -1) || !WlanSettingEquals(readback, setting, hostname, rssi)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "New " + name + " written to " + fn + ", but reading it back gives another value");
        return -1;
    }
    return 1;
}


/* A reboot is needed for the new value: true unless the last reboot was already for this value */
static bool WlanRebootNeeded(WlanSetting setting, const std::string &hostname, int rssi, const std::string &name)
{
    if (!WlanRebootGuardAllow(setting, WlanSettingHash(setting, hostname, rssi))) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Already rebooted once for this " + name + ", but it is still not in use: no further reboot");
        return false;
    }
    return true;
}


/* Web UI change of a WiFi setting (from config.ini at flow start). fn: the flash copy (WLAN_CONFIG_FILE).
 * The new value is compared with the file that holds the active settings, not with the settings in memory,
 * so a value that can't take effect this way never causes a reboot loop. The written file is read back, and
 * a reboot is never requested twice in a row for the same value (RTC memory guard).
 * Returns true only if a reboot is needed: a file changed that the next boot loads (flash copy in use). */
static bool ChangeWlanSetting(std::string fn, WlanSetting setting, const std::string &hostname, int rssi, const std::string &name)
{
    if ((setting == WLAN_SETTING_HOSTNAME) &&
        (hostname.empty() || (hostname.length() > WLAN_MAX_HOSTNAME_LENGTH) || (hostname.find_first_of("\r\n") != std::string::npos))) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "New hostname not used: it must have 1 to " + std::to_string(WLAN_MAX_HOSTNAME_LENGTH) + " characters");
        return false;
    }

    std::lock_guard<std::recursive_mutex> fileLock(wlanFileMutex);
    fn = FormatFileName(fn);
    RecoverWlanFile(fn);

    WlanConfigSource source = wlanConfigSource;

    if (source == WLAN_CONFIG_SOURCE_CARD) {
        /* SD card settings not imported yet: change the SD card copy, the import carries the change into flash and applies it.
         * Change the flash copy too (used if the SD card settings fail). No reboot: the SD card settings are on trial.
         * Never on a card that failed or failed the card check (e.g. read errors): then only the flash copy changes */
        int result = -1;
        if (WlanCardCopyWritable()) {
            RecoverWlanFile(WLAN_CONFIG_FILE_CARD);
            result = ChangeAndVerifyWlanFileSetting(WLAN_CONFIG_FILE_CARD, setting, hostname, rssi, name);
        }
        else {
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "SD card not usable for writes: new " + name + " not written to " WLAN_CONFIG_FILE_CARD);
        }
        bool flashChanged = FileExists(fn) && (ChangeAndVerifyWlanFileSetting(fn, setting, hostname, rssi, name) == 1);
        if (result == 1)
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "New " + name + " written to " WLAN_CONFIG_FILE_CARD ", used once these settings got imported into flash");
        else if (flashChanged)
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "New " + name + " written to " + fn + " only, used if the SD card settings are not used");
        return false;
    }

    if (FileExists(fn)) {
        int result = ChangeAndVerifyWlanFileSetting(fn, setting, hostname, rssi, name);
        if (result != 1)
            return false;
        if (source == WLAN_CONFIG_SOURCE_FLASH)
            return WlanRebootNeeded(setting, hostname, rssi, name);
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

    std::string content = BuildWlanFileContent(cfg);
    std::string check;
    if (!WriteWlanFileSafely(fn, content) || !ReadFileToString(fn, check) || (check != content)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unable to create " + fn + " for the new " + name);
        return false;
    }

    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Created " + fn + " from the WiFi settings stored by the WiFi driver, with the new " + name);
    return WlanRebootNeeded(setting, hostname, rssi, name);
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
