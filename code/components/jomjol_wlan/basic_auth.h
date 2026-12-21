#pragma once

#include <string>
#include <esp_http_server.h>

void init_basic_auth();     // Takes the HTTP credentials of the active WiFi settings (wlan_config)
void set_basic_auth_credentials(const std::string &username, const std::string &password);  // Empty username or password: no authentication
esp_err_t basic_auth_request_filter(httpd_req_t *req, esp_err_t original_handler(httpd_req_t *));
esp_err_t host_check_and_basic_auth_request_filter(httpd_req_t *req, esp_err_t original_handler(httpd_req_t *));

/* DNS rebinding protection: true if the request's Host header (port ignored) is an IP address literal, the
 * device's hostname or the hostname followed by a domain (hostname.local, hostname.lan, ...), or is missing.
 * A request that came in over the setup access point (softAP) is not checked (captive portal). */
bool basic_auth_host_ok(httpd_req_t *req);

/* Every request: basic auth (if set). Requests other than GET / HEAD (state-changing: POST uploads, deletes,
 * /ota_direct, ...): also the Host header check, answered with 403 */
#define APPLY_BASIC_AUTH_FILTER(method) [](httpd_req_t *req){ return basic_auth_request_filter(req, method); }
/* For GET endpoints that change state (/ota, /reboot, /setPreValue, ...): Host header check for GET too */
#define APPLY_HOST_CHECK_AND_BASIC_AUTH_FILTER(method) [](httpd_req_t *req){ return host_check_and_basic_auth_request_filter(req, method); }
