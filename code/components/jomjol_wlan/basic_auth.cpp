#include "basic_auth.h"
#include "read_wlanini.h"
#include <esp_tls_crypto.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <lwip/sockets.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <mutex>
#include <string>


#define HTTPD_401 "401 UNAUTHORIZED"

static const char *TAG = "HTTPAUTH";

/* Own copy of the credentials: the active WiFi settings (wlan_config) can get replaced at runtime (SD card -> flash fallback) */
static std::mutex basic_auth_mutex;
static std::string basic_auth_username = "";
static std::string basic_auth_password = "";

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


bool basic_auth_host_ok(httpd_req_t *req)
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
    std::string host(value);

    if (!host.empty() && (host[0] == '[')) {
        return true;    // IPv6 address literal, e.g. [fe80::1]:80
    }
    size_t colon = host.find(':');
    if (colon != std::string::npos) {
        host.resize(colon);     // Port
    }
    if (!host.empty() && (host.back() == '.')) {
        host.pop_back();        // Fully qualified form "name."
    }

    struct in_addr addr4;
    if (inet_pton(AF_INET, host.c_str(), &addr4) == 1) {
        return true;    // IPv4 address literal (dotted quad)
    }

    const char *hostname = NULL;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if ((sta != NULL) && (esp_netif_get_hostname(sta, &hostname) == ESP_OK) && (hostname != NULL) && (hostname[0] != '\0')) {
        size_t n = strlen(hostname);
        if ((host.size() >= n) && (strncasecmp(host.c_str(), hostname, n) == 0) &&
            ((host.size() == n) || (host[n] == '.'))) {
            return true;    // hostname, hostname.local, hostname.<local domain>
        }
    }

    return request_on_softap(req);
}


static esp_err_t send_host_rejected(httpd_req_t *req)
{
    ESP_LOGW(TAG, "Request to %s refused: Host header is not this device's IP address or hostname", req->uri);
    const char msg[] = "Forbidden: use the device's IP address or hostname in the URL (Host header check, DNS rebinding protection)\n";
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_type(req, HTTPD_TYPE_TEXT);
    if (req->content_len > 0) {
        httpd_resp_set_hdr(req, "Connection", "close"); // Do not read (e.g. a firmware image): close the connection
    }
    httpd_resp_send(req, msg, strlen(msg));
    return (req->content_len > 0) ? ESP_FAIL : ESP_OK;  // ESP_FAIL: the server closes the socket
}


esp_err_t host_check_and_basic_auth_request_filter(httpd_req_t *req, esp_err_t original_handler(httpd_req_t *))
{
    if (!basic_auth_host_ok(req)) {
        return send_host_rejected(req);
    }
    return basic_auth_request_filter(req, original_handler);
}


esp_err_t basic_auth_request_filter(httpd_req_t *req, esp_err_t original_handler(httpd_req_t *))
{
    if ((req->method != HTTP_GET) && (req->method != HTTP_HEAD) && !basic_auth_host_ok(req)) {
        return send_host_rejected(req);     // State-changing request from a page on another site (DNS rebinding)
    }

    char *buf = NULL;
    size_t buf_len = 0;
    esp_err_t ret = ESP_OK;

    char unauthorized[] = "You are not authorized to use this website!";

    std::string username, password;
    {
        std::lock_guard<std::mutex> lock(basic_auth_mutex);
        username = basic_auth_username;
        password = basic_auth_password;
    }

    if (username.empty() || password.empty()) {
        ret = original_handler(req);
    } else {
        buf_len = httpd_req_get_hdr_value_len(req, "Authorization") + 1;
        if (buf_len > 1) {
            buf = static_cast<char*>(calloc(1, buf_len));
            if (!buf) {
                ESP_LOGE(TAG, "No enough memory for basic authorization");
                return ESP_ERR_NO_MEM;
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
                return ESP_ERR_NO_MEM;
            }

            if (strncmp(auth_credentials, buf, buf_len)) {
                ESP_LOGE(TAG, "Not authenticated");
                httpd_resp_set_status(req, HTTPD_401);
                httpd_resp_set_type(req, HTTPD_TYPE_TEXT);
                httpd_resp_set_hdr(req, "Connection", "keep-alive");
                httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"AIOTED\"");
                httpd_resp_send(req, unauthorized, strlen(unauthorized));
            } else {
                ESP_LOGI(TAG, "Authenticated calling http handler now!");
                ret=original_handler(req);
            }
            free(auth_credentials);
            free(buf);
        } else {
            ESP_LOGE(TAG, "No auth header received");
            httpd_resp_set_status(req, HTTPD_401);
            httpd_resp_set_type(req, HTTPD_TYPE_TEXT);
            httpd_resp_set_hdr(req, "Connection", "keep-alive");
            httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"AIOTED\"");
            httpd_resp_send(req, unauthorized, strlen(unauthorized));
        }
    }

    return ret;
}
