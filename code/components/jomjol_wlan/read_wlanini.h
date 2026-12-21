#pragma once

#ifndef READ_WLANINI_H
#define READ_WLANINI_H

#include <string>
#include <mutex>
#include <atomic>

struct wlan_config {
    std::string ssid = "";
    std::string password = "";
    std::string hostname = "watermeter";    // Default: watermeter
    std::string ipaddress = "";
    std::string gateway = "";
    std::string netmask = "";
    std::string dns = "";
    std::string http_username = "";
    std::string http_password = "";
    int rssi_threshold = 0;                 // Default: 0 -> ROAMING disabled
    bool http_keys_present = false;         // File has an (uncommented) http_username or http_password line, even if empty
};

/* Active WiFi settings. Once WiFi runs, an SD card -> flash fallback may replace them from another task:
 * hold wlanConfigMutex for every access (or use getSSID() / getIPAddress() / getHostname() in connect_wlan.h).
 * Don't log while holding the mutex. */
extern struct wlan_config wlan_config;
extern std::recursive_mutex wlanConfigMutex;

/* Where the active WiFi settings came from */
enum WlanConfigSource {
    WLAN_CONFIG_SOURCE_NONE = 0,
    WLAN_CONFIG_SOURCE_CARD,        // WLAN_CONFIG_FILE_CARD, imported into flash after a successful connection
    WLAN_CONFIG_SOURCE_FLASH,       // WLAN_CONFIG_FILE (master copy)
    WLAN_CONFIG_SOURCE_DRIVER       // Settings stored by the ESP-IDF WiFi driver (NVS)
};
extern std::atomic<WlanConfigSource> wlanConfigSource;

/* The flash copy holds WiFi settings that never connected yet (setup access point form, read-only card copy; marker in
 * the file, see wlan_confirm.h). Set by LoadWlanConfig(), cleared by ConfirmWlanFlashCopy() and ImportWlanCardFile().
 * While set, the WiFi driver keeps the flash settings in RAM only (its NVS copy stays the last proven settings). */
extern std::atomic<bool> wlanFlashCopyUnconfirmed;


int LoadWlanFromFile(std::string fn);
int LoadWlanFromFile(std::string fn, struct wlan_config &cfg, bool verbose = true);
int LoadWlanConfig(void);
bool ImportWlanCardFile(void);
bool WriteWlanFileSafely(const std::string &fn, const std::string &content);
bool WlanFlashCopyAvailable(void);  // Settings partition (flash) mounted: WLAN_CONFIG_FILE really is in flash
bool WlanCardCopyAccessible(void);  // WLAN_CONFIG_FILE_CARD may be read / deleted: card partition 2 mounted (or stock card read only), card not failed
bool WlanCardCopyWritable(void);    // ... and may be written: also on partition 2 and the card passed the boot card check
bool WlanFileConfigUsable(void);    // A wlan.ini (card or flash) that LoadWlanConfig() can use exists (not just a file)
bool WriteWlanSetupFile(const std::string &fn, std::string content);   // Setup access point form: keeps fn's HTTP credentials, marks the flash copy unconfirmed
bool WlanFlashCopyUnconfirmed(void);    // Reads the flash copy: it has the unconfirmed marker (false without settings partition / flash copy)
int ConfirmWlanFlashCopy(void);         // Remove the marker: 1 removed, 0 nothing to do, -1 write error
int MarkWlanFlashCopyTried(void);       // Setup form settings got no IP in time: "setup" -> "setup-tried" (1 marked, 0 nothing, -1 error)
int ImportWlanReadOnlyContent(const std::string &content, const std::string &source);  // 1 copied into flash (unconfirmed), 0 not allowed, -1 error
bool ChangeHostName(std::string fn, std::string _newhostname);
bool ChangeRSSIThreshold(std::string fn, int _newrssithreshold);


#endif //READ_WLANINI_H
