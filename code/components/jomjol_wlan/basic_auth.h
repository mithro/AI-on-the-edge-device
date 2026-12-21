#pragma once

#include <string>
#include <esp_http_server.h>

void init_basic_auth();     // Takes the HTTP credentials of the active WiFi settings (wlan_config)
void set_basic_auth_credentials(const std::string &username, const std::string &password);  // Empty username or password: no authentication
esp_err_t basic_auth_request_filter(httpd_req_t *req, esp_err_t original_handler(httpd_req_t *));

#define APPLY_BASIC_AUTH_FILTER(method) [](httpd_req_t *req){ return basic_auth_request_filter(req, method); }
