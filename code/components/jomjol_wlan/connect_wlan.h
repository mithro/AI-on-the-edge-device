#pragma once

#ifndef CONNECT_WLAN_H
#define CONNECT_WLAN_H

#include <string>

int wifi_init_sta(void);

/* True if the ESP-IDF WiFi driver has STA settings stored in NVS. Safe to call before wifi_init_sta() (app_main,
 * CheckStartAPMode; needs nvs_flash_init done): it then initializes + deinitializes the WiFi driver once and caches
 * the result. After wifi_init_sta() it returns what wifi_init_sta() read. Don't call it after wifi_init_softAP(). */
bool WlanDriverStaConfigStored(void);

/* Called (from a WiFi task) if unconfirmed WiFi settings in flash get no IP address within WLAN_UNCONFIRMED_AP_TIMEOUT_MS
 * of boot. Set before wifi_init_sta(). main: request the setup access point and reboot (softAP.cpp) */
void WlanSetUnconfirmedTimeoutHandler(void (*handler)(void));

/* Copies of the active settings (thread safe) */
std::string getIPAddress();
std::string getSSID();
int get_WIFI_RSSI();
std::string getHostname();

bool getWIFIisConnected();

/* WiFi diagnostics as JSON for GET /api/v1/wifi (no secrets): RSSI, channel, phy mode, power save, bandwidth, counters of
 * esp_wifi_set_config / esp_wifi_set_storage calls since boot (and of those made while connected: must be 0), heap */
std::string WlanDiagJson(void);
void WIFIDestroy();

#if (defined WLAN_USE_MESH_ROAMING && defined WLAN_USE_MESH_ROAMING_ACTIVATE_CLIENT_TRIGGERED_QUERIES)
void wifiRoamingQuery(void);
#endif

#ifdef WLAN_USE_ROAMING_BY_SCANNING
void wifiRoamByScanning(void);
#endif

#endif //CONNECT_WLAN_H