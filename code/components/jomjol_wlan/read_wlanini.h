#pragma once

#ifndef READ_WLANINI_H
#define READ_WLANINI_H

#include <string>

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
};
extern struct wlan_config wlan_config;

/* Where the active WiFi settings came from */
enum WlanConfigSource {
    WLAN_CONFIG_SOURCE_NONE = 0,
    WLAN_CONFIG_SOURCE_CARD,        // WLAN_CONFIG_FILE_CARD, imported into flash after a successful connection
    WLAN_CONFIG_SOURCE_FLASH,       // WLAN_CONFIG_FILE (master copy)
    WLAN_CONFIG_SOURCE_DRIVER       // Settings stored by the ESP-IDF WiFi driver (NVS)
};
extern WlanConfigSource wlanConfigSource;


int LoadWlanFromFile(std::string fn);
int LoadWlanFromFile(std::string fn, struct wlan_config &cfg);
int LoadWlanConfig(void);
bool ImportWlanCardFile(void);
bool ChangeHostName(std::string fn, std::string _newhostname);
bool ChangeRSSIThreshold(std::string fn, int _newrssithreshold);


#endif //READ_WLANINI_H