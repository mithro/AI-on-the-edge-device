#include "basic_auth.h"
#include "read_wlanini.h"
#include "host_check.h"
#include <esp_tls_crypto.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <lwip/sockets.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <mutex>
#include <string>
#include <vector>


#define HTTPD_401 "401 UNAUTHORIZED"

static const char *TAG = "HTTPAUTH";

/* Own copy of the credentials: the active WiFi settings (wlan_config) can get replaced at runtime (SD card -> flash fallback) */
static std::mutex basic_auth_mutex;
static std::string basic_auth_username = "";
static std::string basic_auth_password = "";
static std::vector<std::string> allowed_hosts;     // [System] AllowedHosts (host_check_parse_list())

void set_basic_auth_credentials(const std::string &username, const std::string &password)
{
    std::lock_guard<std::mutex> lock(basic_auth_mutex);
    if (!username.empty() && !password.empty()) {
        basic_auth_username = username;
        basic_auth_password = password;
    }
    else {
        basic_auth_username = "";
        basic_auth_password = "";
    }
}

void init_basic_auth() {
    std::string username, password;
    {
        std::lock_guard<std::recursive_mutex> lock(wlanConfigMutex);
        username = wlan_config.http_username;
        password = wlan_config.http_password;
    }
    set_basic_auth_credentials(username, password);
}

static char *http_auth_basic(const char *username, const char *password)
{
    int out;
    char *user_info = NULL;
    char *digest = NULL;
    size_t n = 0;
    asprintf(&user_info, "%s:%s", username, password);
    if (!user_info) {
        ESP_LOGE(TAG, "No enough memory for user information");
        return NULL;
    }
    esp_crypto_base64_encode(NULL, 0, &n, (const unsigned char *)user_info, strlen(user_info));

    /* 6: The length of the "Basic " string
     * n: Number of bytes for a base64 encode format
     * 1: Number of bytes for a reserved which be used to fill zero
    */
    digest = static_cast<char*>(calloc(1, 6 + n + 1));
    if (digest) {
        strcpy(digest, "Basic ");
        esp_crypto_base64_encode((unsigned char *)digest + 6, n, (size_t *)&out, (const unsigned char *)user_info, strlen(user_info));
    }
    free(user_info);
    return digest;
}

#define HOST_HEADER_MAX_LEN     255     // Longest DNS name is 253 characters, plus a port


/* True if the request came in over the setup access point (softAP): the local address of the socket is the
 * AP interface's IP address */
static bool request_on_softap(httpd_req_t *req)
{
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_ip_info_t ap_ip;
    if ((ap == NULL) || (esp_netif_get_ip_info(ap, &ap_ip) != ESP_OK) || (ap_ip.ip.addr == 0)) {
        return false;
    }

    struct sockaddr_storage local;
    socklen_t local_len = sizeof(local);
    if (getsockname(httpd_req_to_sockfd(req), (struct sockaddr *)&local, &local_len) != 0) {
        return false;
    }
    if (local.ss_family == AF_INET) {
        return ((struct sockaddr_in *)&local)->sin_addr.s_addr == ap_ip.ip.addr;
    }
#if CONFIG_LWIP_IPV6
    if (local.ss_family == AF_INET6) {   // IPv4 connection on an IPv6 socket: IPv4-mapped address ::ffff:a.b.c.d
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)&local;
        static const uint8_t mapped_prefix[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
        uint32_t addr;
        memcpy(&addr, &in6->sin6_addr.s6_addr[12], sizeof(addr));
        return (memcmp(in6->sin6_addr.s6_addr, mapped_prefix, sizeof(mapped_prefix)) == 0) && (addr == ap_ip.ip.addr);
    }
#endif
    return false;
}


/* Result of checking the request's Authorization header against the configured credentials */
typedef enum {
    AUTH_OFF,       // no credentials configured (basic auth off)
    AUTH_OK,        // credentials configured, the request carries them
    AUTH_MISSING,   // credentials configured, no Authorization header
    AUTH_BAD,       // credentials configured, wrong Authorization header
    AUTH_NO_MEM,
} auth_result_t;

static auth_result_t check_credentials(httpd_req_t *req)
{
    std::string username, password;
    {
        std::lock_guard<std::mutex> lock(basic_auth_mutex);
        username = basic_auth_username;
        password = basic_auth_password;
    }
    if (username.empty() || password.empty()) {
        return AUTH_OFF;
    }

    size_t buf_len = httpd_req_get_hdr_value_len(req, "Authorization") + 1;
    if (buf_len <= 1) {
        return AUTH_MISSING;
    }
    char *buf = static_cast<char*>(calloc(1, buf_len));
    if (!buf) {
        ESP_LOGE(TAG, "No enough memory for basic authorization");
        return AUTH_NO_MEM;
    }
    if (httpd_req_get_hdr_value_str(req, "Authorization", buf, buf_len) == ESP_OK) {
        ESP_LOGD(TAG, "Found header => Authorization");    // Never log the value: it holds the password
    } else {
        ESP_LOGE(TAG, "No auth value received");
    }

    char *auth_credentials = http_auth_basic(username.c_str(), password.c_str());
    if (!auth_credentials) {
        ESP_LOGE(TAG, "No enough memory for basic authorization credentials");
        free(buf);
        return AUTH_NO_MEM;
    }
    auth_result_t result = (strncmp(auth_credentials, buf, buf_len) == 0) ? AUTH_OK : AUTH_BAD;
    free(auth_credentials);
    free(buf);
    return result;
}


std::string basic_auth_set_allowed_hosts(const std::string &list)
{
    std::string rejected;
    std::vector<std::string> hosts = host_check_parse_list(list, &rejected);
    std::lock_guard<std::mutex> lock(basic_auth_mutex);
    allowed_hosts = hosts;
    return rejected;
}


size_t basic_auth_allowed_host_count(void)
{
    std::lock_guard<std::mutex> lock(basic_auth_mutex);
    return allowed_hosts.size();
}


static bool host_header_ok(httpd_req_t *req)
{
    size_t len = httpd_req_get_hdr_value_len(req, "Host");
    if (len == 0) {
        return true;    // No Host header (HTTP/1.0 client): not a browser, so no DNS rebinding
    }
    if (len > HOST_HEADER_MAX_LEN) {
        return false;
    }
    char value[HOST_HEADER_MAX_LEN + 1];
    if (httpd_req_get_hdr_value_str(req, "Host", value, sizeof(value)) != ESP_OK) {
        return false;
    }

    const char *hostname = NULL;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if ((sta == NULL) || (esp_netif_get_hostname(sta, &hostname) != ESP_OK)) {
        hostname = NULL;
    }
    std::vector<std::string> allowed;
    {
        std::lock_guard<std::mutex> lock(basic_auth_mutex);
        allowed = allowed_hosts;
    }
    // lwIP keeps no DHCP domain name (option 15), so "hostname.<DHCP domain>" is not known here: list such
    // names (and DDNS / CNAME / reverse proxy names) in [System] AllowedHosts.
    return host_header_allowed(value, hostname, allowed);
}


static bool host_ok_without_credentials(httpd_req_t *req)
{
    return host_header_ok(req) || request_on_softap(req);
}


bool basic_auth_host_ok(httpd_req_t *req)
{
    // Valid basic auth credentials: a page on another site cannot have them (the browser only sends them to
    // the origin they were entered for), so no Host check is needed.
    return (check_credentials(req) == AUTH_OK) || host_ok_without_credentials(req);
}


/* The Host header for a message: printable ASCII only (anything else becomes '?'), at most HOST_HEADER_MAX_LEN */
static std::string host_header_for_message(httpd_req_t *req)
{
    size_t len = httpd_req_get_hdr_value_len(req, "Host");
    if ((len == 0) || (len > HOST_HEADER_MAX_LEN)) {
        return (len == 0) ? "" : "(too long)";
    }
    char value[HOST_HEADER_MAX_LEN + 1];
    if (httpd_req_get_hdr_value_str(req, "Host", value, sizeof(value)) != ESP_OK) {
        return "";
    }
    std::string out(value);
    for (size_t i = 0; i < out.length(); ++i) {
        if ((out[i] < 0x20) || (out[i] > 0x7e)) {
            out[i] = '?';
        }
    }
    return out;
}


static esp_err_t send_host_rejected(httpd_req_t *req)
{
    std::string host = host_header_for_message(req);
    ESP_LOGW(TAG, "Request to %s refused: Host \"%s\" is not this device's IP address, hostname or an AllowedHosts name",
             req->uri, host.c_str());

    std::string ip, name;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip_info;
    if ((sta != NULL) && (esp_netif_get_ip_info(sta, &ip_info) == ESP_OK) && (ip_info.ip.addr != 0)) {
        char buf[16];
        snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip_info.ip));
        ip = buf;
    }
    const char *hostname = NULL;
    if ((sta != NULL) && (esp_netif_get_hostname(sta, &hostname) == ESP_OK) && (hostname != NULL)) {
        name = hostname;
    }

    // Plain text (and nosniff): the echoed Host value is never taken for markup
    std::string msg = "Forbidden: the Host name \"" + host + "\" is not allowed for this request (Host header check, "
                      "protection against DNS rebinding while basic auth is off).\n"
                      "Use the camera's IP address" + (ip.empty() ? std::string("") : " (http://" + ip + "/)") +
                      (name.empty() ? std::string(" or its hostname") : ", " + name + " or " + name + ".local") +
                      " in the URL, or add this name to [System] AllowedHosts in config.ini (comma separated, e.g. "
                      "AllowedHosts = cam.example.net,watermeter.lan) and reboot.\n";
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_type(req, HTTPD_TYPE_TEXT);
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    if (req->content_len > 0) {
        httpd_resp_set_hdr(req, "Connection", "close"); // Do not read (e.g. a firmware image): close the connection
    }
    httpd_resp_send(req, msg.c_str(), msg.length());
    return (req->content_len > 0) ? ESP_FAIL : ESP_OK;  // ESP_FAIL: the server closes the socket
}


static esp_err_t send_unauthorized(httpd_req_t *req)
{
    static const char unauthorized[] = "You are not authorized to use this website!";
    httpd_resp_set_status(req, HTTPD_401);
    httpd_resp_set_type(req, HTTPD_TYPE_TEXT);
    httpd_resp_set_hdr(req, "Connection", "keep-alive");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"AIOTED\"");
    httpd_resp_send(req, unauthorized, strlen(unauthorized));
    return ESP_OK;
}


/* force_host_check: check the Host header for GET / HEAD too */
static esp_err_t auth_and_host_filter(httpd_req_t *req, esp_err_t original_handler(httpd_req_t *), bool force_host_check)
{
    switch (check_credentials(req)) {
        case AUTH_OK:
            ESP_LOGI(TAG, "Authenticated calling http handler now!");
            return original_handler(req);   // valid credentials: no Host check (see basic_auth_host_ok)
        case AUTH_MISSING:
            ESP_LOGE(TAG, "No auth header received");
            return send_unauthorized(req);
        case AUTH_BAD:
            ESP_LOGE(TAG, "Not authenticated");
            return send_unauthorized(req);
        case AUTH_NO_MEM:
            return ESP_ERR_NO_MEM;
        case AUTH_OFF:
        default:
            break;
    }

    // Basic auth off: state-changing requests (anything but GET / HEAD, and the GET endpoints that change
    // state) only with a Host header that names this device (DNS rebinding from a page on another site)
    if ((force_host_check || ((req->method != HTTP_GET) && (req->method != HTTP_HEAD))) && !host_ok_without_credentials(req)) {
        return send_host_rejected(req);
    }
    return original_handler(req);
}


esp_err_t basic_auth_request_filter(httpd_req_t *req, esp_err_t original_handler(httpd_req_t *))
{
    return auth_and_host_filter(req, original_handler, false);
}


esp_err_t host_check_and_basic_auth_request_filter(httpd_req_t *req, esp_err_t original_handler(httpd_req_t *))
{
    return auth_and_host_filter(req, original_handler, true);
}


esp_err_t basic_auth_send_host_rejected(httpd_req_t *req)
{
    return send_host_rejected(req);
}
