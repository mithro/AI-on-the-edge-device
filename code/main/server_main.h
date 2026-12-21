#ifndef SERVER_MAIN_H
#define SERVER_MAIN_H

#include <esp_wifi.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_system.h>
#include <nvs_flash.h>
#include <sys/param.h>
#include "nvs_flash.h"
#include "esp_netif.h"
#include "esp_eth.h"
#include "server_GPIO.h"

#include <esp_http_server.h>

extern httpd_handle_t server;

httpd_handle_t start_webserver(void);

void register_server_main_uri(httpd_handle_t server, const char *base_path);

// A wlan.ini (WiFi + HTTP passwords) sits on the read-only card partition 1, where the firmware can never
// delete it (config_seed/ of an older prep tool, or a stock card). Found at boot (main.cpp); shown as
// "wlan_secret_on_readonly_card" in /api/v1/storage and /sysinfo.
void set_wlan_secret_on_readonly_card(bool present);
bool wlan_secret_on_readonly_card(void);

#endif
