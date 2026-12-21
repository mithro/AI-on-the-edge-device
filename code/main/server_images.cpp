// GET /api/v1/images and GET /api/v1/image: see server_images.h.
#include "server_images.h"

#include <cinttypes>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "basic_auth.h"
#include "prealloc_image.h"
#include "storage_service.h"

static const char *TAG = "API_IMAGES";

static const size_t LIST_CHUNK = 4096;       // index bytes read per storage call
static const size_t MAX_LINE = 1024;         // longer index lines are skipped
static const size_t SEND_AT = 1536;          // JSON bytes collected before a chunk is sent
static const long DEFAULT_LIMIT = 100;
static const long MAX_LIMIT = 1000;

static void send_status(httpd_req_t *req, const char *status, const char *msg)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, msg);
}

// Query value of key into out (empty string if missing). False if the value does not fit.
static bool query_value(httpd_req_t *req, const char *key, char *out, size_t out_len, bool *present)
{
    *present = false;
    out[0] = '\0';
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0) {
        return true;
    }
    if (qlen > 255) {
        return false;
    }
    char query[256];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return true;
    }
    esp_err_t err = httpd_query_key_value(query, key, out, out_len);
    if (err == ESP_OK) {
        *present = true;
        return true;
    }
    out[0] = '\0';
    return err == ESP_ERR_NOT_FOUND;
}

static bool valid_kind(const char *k)
{
    size_t n = strlen(k);
    if (n == 0 || n > 16) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = k[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

// Non-negative decimal integer below max; false otherwise.
static bool parse_ulong(const char *s, unsigned long max, unsigned long *out)
{
    if (s[0] < '0' || s[0] > '9') {
        return false;
    }
    char *end = nullptr;
    unsigned long v = strtoul(s, &end, 10);
    if (*end != '\0' || v > max) {
        return false;
    }
    *out = v;
    return true;
}

static void json_escape_append(std::string &out, const char *s, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') {
            out += '\\';
            out += (char)c;
        } else if (c < 0x20) {
            char esc[8];
            snprintf(esc, sizeof(esc), "\\u%04x", c);
            out += esc;
        } else {
            out += (char)c;
        }
    }
}

// "2026-12-21T08:30:00+10:30" in the device's local time.
static std::string local_time_string(long long unix_time)
{
    time_t t = (time_t)unix_time;
    struct tm tm_local;
    if (localtime_r(&t, &tm_local) == nullptr) {
        return std::string();
    }
    char buf[40];
    size_t n = strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S%z", &tm_local);
    if (n < 5) {
        return std::string();
    }
    std::string s(buf, n);
    if (s[n - 5] == '+' || s[n - 5] == '-') {   // "+1030" -> "+10:30"
        s.insert(n - 2, ":");
    }
    return s;
}

struct ListState {
    const char *kind;       // filter, or nullptr for every kind
    unsigned long offset;
    unsigned long limit;
    unsigned long total = 0;
    unsigned long emitted = 0;
    std::string out;        // JSON not yet sent
};

static void list_line(ListState &st, const char *line, size_t len)
{
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' ')) {
        len--;
    }
    if (len == 0 || line[0] == '#') {
        return;   // slot header or empty
    }
    std::string kind;
    uint32_t slot = 0, length = 0;
    long long unix_time = 0;
    if (!PreallocImageStore::parse_index_line(line, len, &kind, &slot, &length, &unix_time)) {
        return;
    }
    if (st.kind != nullptr && kind != st.kind) {
        return;
    }
    unsigned long index = st.total++;
    if (index < st.offset || st.emitted >= st.limit) {
        return;
    }
    // The name is everything after the fourth comma.
    size_t commas = 0, pos = 0;
    while (pos < len && commas < 4) {
        if (line[pos++] == ',') {
            commas++;
        }
    }
    char num[96];
    if (st.emitted > 0) {
        st.out += ",";
    }
    snprintf(num, sizeof(num), "{\"time\":%lld,\"local\":\"", unix_time);
    st.out += num;
    st.out += local_time_string(unix_time);
    st.out += "\",\"kind\":\"";
    json_escape_append(st.out, kind.data(), kind.size());
    snprintf(num, sizeof(num), "\",\"slot\":%" PRIu32 ",\"length\":%" PRIu32 ",\"name\":\"", slot, length);
    st.out += num;
    json_escape_append(st.out, line + pos, len - pos);
    st.out += "\"}";
    st.emitted++;
}

static esp_err_t flush_json(httpd_req_t *req, std::string &out, bool force)
{
    if (out.empty() || (!force && out.size() < SEND_AT)) {
        return ESP_OK;
    }
    esp_err_t err = httpd_resp_send_chunk(req, out.data(), out.size());
    out.clear();
    return err;
}

static esp_err_t images_list_handler(httpd_req_t *req)
{
    char kind[24], day_str[16], num[16];
    bool has_kind = false, has_day = false, has;
    if (!query_value(req, "kind", kind, sizeof(kind), &has_kind) ||
        !query_value(req, "day", day_str, sizeof(day_str), &has_day)) {
        send_status(req, "400 Bad Request", "Bad query");
        return ESP_OK;
    }
    if (has_kind && !valid_kind(kind)) {
        send_status(req, "400 Bad Request", "Bad kind");
        return ESP_OK;
    }

    ListState st;
    st.kind = has_kind ? kind : nullptr;
    st.offset = 0;
    st.limit = DEFAULT_LIMIT;
    if (!query_value(req, "offset", num, sizeof(num), &has) ||
        (has && !parse_ulong(num, ULONG_MAX / 2, &st.offset))) {
        send_status(req, "400 Bad Request", "Bad offset");
        return ESP_OK;
    }
    if (!query_value(req, "limit", num, sizeof(num), &has) ||
        (has && !parse_ulong(num, MAX_LIMIT, &st.limit))) {
        send_status(req, "400 Bad Request", "Bad limit (0..1000)");
        return ESP_OK;
    }

    long day;
    if (has_day) {
        if (!storage_day_parse(day_str, &day)) {
            send_status(req, "400 Bad Request", "Bad day (YYYY-MM-DD)");
            return ESP_OK;
        }
    } else {
        day = storage_day_today();
        if (day == LONG_MIN) {
            send_status(req, "400 Bad Request", "Clock not set: pass day=YYYY-MM-DD");
            return ESP_OK;
        }
    }

    if (!storage_text_available("images")) {
        send_status(req, "503 Service Unavailable", "No image index (no card or no log partition)");
        return ESP_OK;
    }
    if (has_kind && !storage_image_available(kind)) {
        send_status(req, "404 Not Found", "Unknown or unavailable image kind");
        return ESP_OK;
    }

    char *buf = (char *)heap_caps_malloc(LIST_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == nullptr) {
        buf = (char *)malloc(LIST_CHUNK);
    }
    if (buf == nullptr) {
        send_status(req, "503 Service Unavailable", "Out of memory");
        return ESP_OK;
    }

    std::string line;
    bool skipping = false;   // inside a line longer than MAX_LINE
    bool started = false, complete = true;
    esp_err_t err = ESP_OK;
    uint64_t off = 0;
    bool eof = false;
    do {
        size_t got = 0;
        uint64_t next = 0;
        if (!storage_text_read_chunk("images", day, off, buf, LIST_CHUNK, &got, &next, &eof)) {
            if (!started) {
                free(buf);
                send_status(req, "404 Not Found", "No image index for that day (not retained or unreadable)");
                return ESP_OK;
            }
            complete = false;
            break;
        }
        if (!started) {
            started = true;
            httpd_resp_set_type(req, "application/json");
            httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
            httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
            st.out = "{\"day\":\"" + storage_day_format(day) + "\",\"kind\":";
            if (has_kind) {
                st.out += "\"";
                json_escape_append(st.out, kind, strlen(kind));
                st.out += "\"";
            } else {
                st.out += "null";
            }
            char head[96];
            snprintf(head, sizeof(head), ",\"offset\":%lu,\"limit\":%lu,\"images\":[", st.offset, st.limit);
            st.out += head;
        }
        for (size_t i = 0; i < got; i++) {
            char c = buf[i];
            if (c == '\n') {
                if (!skipping) {
                    list_line(st, line.data(), line.size());
                }
                line.clear();
                skipping = false;
            } else if (!skipping) {
                if (line.size() >= MAX_LINE) {
                    line.clear();
                    skipping = true;
                } else {
                    line += c;
                }
            }
        }
        err = flush_json(req, st.out, false);
        if (err != ESP_OK) {
            break;
        }
        if (next <= off && !eof) {
            complete = false;   // no progress: stop instead of looping
            break;
        }
        off = next;
    } while (!eof);
    free(buf);
    // A trailing piece without '\n' is an unfinished line: ignored.

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Sending the image list failed");
        return ESP_FAIL;
    }
    char tail[128];
    snprintf(tail, sizeof(tail), "],\"total\":%lu,\"more\":%s,\"complete\":%s}", st.total,
             (st.offset + st.emitted < st.total) ? "true" : "false", complete ? "true" : "false");
    st.out += tail;
    if (flush_json(req, st.out, true) != ESP_OK) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

static esp_err_t image_get_handler(httpd_req_t *req)
{
    char kind[24], slot_str[16], day_str[16];
    bool has_kind = false, has_slot = false, has_day = false;
    if (!query_value(req, "kind", kind, sizeof(kind), &has_kind) ||
        !query_value(req, "slot", slot_str, sizeof(slot_str), &has_slot) ||
        !query_value(req, "day", day_str, sizeof(day_str), &has_day)) {
        send_status(req, "400 Bad Request", "Bad query");
        return ESP_OK;
    }
    unsigned long slot = 0;
    if (!has_kind || !valid_kind(kind) || !has_slot ||
        !parse_ulong(slot_str, PreallocImageStore::MAX_SLOTS - 1, &slot)) {
        send_status(req, "400 Bad Request", "Need kind=<kind>&slot=<number>");
        return ESP_OK;
    }
    long day = LONG_MIN;
    if (has_day && !storage_day_parse(day_str, &day)) {
        send_status(req, "400 Bad Request", "Bad day (YYYY-MM-DD)");
        return ESP_OK;
    }
    if (!storage_text_available("images")) {
        send_status(req, "503 Service Unavailable", "No image index (no card or no log partition)");
        return ESP_OK;
    }
    if (!storage_image_available(kind)) {
        send_status(req, "404 Not Found", "Unknown or unavailable image kind");
        return ESP_OK;
    }

    storage_image_entry_t e;
    if (!storage_image_find(kind, (uint32_t)slot, day, &e)) {
        send_status(req, "404 Not Found", "No index line for that slot");
        return ESP_OK;
    }
    size_t max_len = storage_image_max_bytes(kind);
    if (e.length == 0 || e.length > max_len) {
        send_status(req, "404 Not Found", "Index line has a bad length");
        return ESP_OK;
    }
    uint8_t *jpg = (uint8_t *)heap_caps_malloc(e.length, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (jpg == nullptr) {
        send_status(req, "503 Service Unavailable", "Out of memory");
        return ESP_OK;
    }
    if (!storage_image_read(kind, (uint32_t)slot, e.length, e.unix_time, jpg, e.length)) {
        heap_caps_free(jpg);
        send_status(req, "404 Not Found", "The slot no longer holds that image (overwritten or damaged)");
        return ESP_OK;
    }

    // Header values must stay valid until the response is sent.
    char time_hdr[24];
    snprintf(time_hdr, sizeof(time_hdr), "%lld", e.unix_time);
    std::string name_hdr;
    for (char c : e.name) {   // header-safe copy of the index name
        name_hdr += (c >= 0x20 && c < 0x7f && c != '"') ? c : '_';
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "X-Image-Time", time_hdr);
    httpd_resp_set_hdr(req, "X-Image-Name", name_hdr.c_str());
    esp_err_t err = httpd_resp_send(req, (const char *)jpg, e.length);
    heap_caps_free(jpg);
    return err;
}

void register_server_images_uri(httpd_handle_t server)
{
    httpd_uri_t list_uri = {
        .uri       = "/api/v1/images",
        .method    = HTTP_GET,
        .handler   = APPLY_BASIC_AUTH_FILTER(images_list_handler),
        .user_ctx  = NULL
    };
    httpd_register_uri_handler(server, &list_uri);

    httpd_uri_t image_uri = {
        .uri       = "/api/v1/image",
        .method    = HTTP_GET,
        .handler   = APPLY_BASIC_AUTH_FILTER(image_get_handler),
        .user_ctx  = NULL
    };
    httpd_register_uri_handler(server, &image_uri);
}
