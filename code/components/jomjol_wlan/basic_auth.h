#pragma once

#include <string>
#include <esp_http_server.h>

void init_basic_auth();     // Takes the HTTP credentials of the active WiFi settings (wlan_config)
void set_basic_auth_credentials(const std::string &username, const std::string &password);  // Empty username or password: no authentication
esp_err_t basic_auth_request_filter(httpd_req_t *req, esp_err_t original_handler(httpd_req_t *));
esp_err_t host_check_and_basic_auth_request_filter(httpd_req_t *req, esp_err_t original_handler(httpd_req_t *));

/* DNS rebinding protection: true if
 * - HTTP basic auth is configured and the request carries the valid credentials, or
 * - the request's Host header is missing, an IP address literal (IPv4 strictly a.b.c.d, or [IPv6]), the
 *   device's hostname, "hostname.local" or a name listed in [System] AllowedHosts, optionally with ":port"
 *   (rules: host_check.h), or
 * - the request came in over the setup access point (softAP, captive portal).
 * "hostname.<any other domain>" is refused (an attacker's domain can be named like that). */
bool basic_auth_host_ok(httpd_req_t *req);
/* Send the 403 answer of a failed basic_auth_host_ok() */
esp_err_t basic_auth_send_host_rejected(httpd_req_t *req);

/* [System] AllowedHosts: extra names the Host header may use (DDNS / CNAME aliases, a reverse proxy that
 * passes its own name on), separated by commas and / or spaces. Replaces the previous list; an empty string
 * clears it. Returns the names that were skipped as invalid (comma separated, empty if none). */
std::string basic_auth_set_allowed_hosts(const std::string &list);
size_t basic_auth_allowed_host_count(void);

/* Every request: basic auth (if set; 401 without valid credentials). With basic auth off, requests other
 * than GET / HEAD (state-changing: POST uploads, deletes, /ota_direct, ...) also need basic_auth_host_ok()
 * (403 otherwise). */
#define APPLY_BASIC_AUTH_FILTER(method) [](httpd_req_t *req){ return basic_auth_request_filter(req, method); }
/* For GET endpoints that change state (/ota, /reboot, /setPreValue, ...): with basic auth off, the Host
 * header check for GET too */
#define APPLY_HOST_CHECK_AND_BASIC_AUTH_FILTER(method) [](httpd_req_t *req){ return host_check_and_basic_auth_request_filter(req, method); }
