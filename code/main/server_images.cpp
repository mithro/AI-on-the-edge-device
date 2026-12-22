// GET /api/v1/images and GET /api/v1/image: see server_images.h.
#include "server_images.h"

#include <cinttypes>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "fmt_int64.h"

#include "basic_auth.h"
#include "prealloc_image.h"
#include "sd_partitions.h"
#include "storage_paths.h"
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

// Day the list and the image search use when no day is given: today, or the day the index has
// open for writing while the clock is not set. LONG_MIN if neither.
static long default_day(void)
{
    long day = storage_day_today();
    return day != LONG_MIN ? day : storage_text_current_day("images");
}

// The index of a day as a fixed list: lines up to the end found by storage_text_day_end() before
// reading. Lines appended while the request runs are left out, so two passes see the same lines.
enum scan_result_t { SCAN_DONE, SCAN_STOPPED, SCAN_READ_ERROR };

// Calls on_line(line, len) (no '\n') for every complete line of the "images" index of day, up to
// byte position end. on_line returns false to stop (SCAN_STOPPED). Lines longer than MAX_LINE
// are skipped. buf holds LIST_CHUNK bytes.
template <typename F>
static scan_result_t scan_index_day(long day, uint64_t end, char *buf, F on_line)
{
    std::string line;
    bool skipping = false;   // inside a line longer than MAX_LINE
    uint64_t off = end > STORAGE_SECTOR_SIZE ? STORAGE_SECTOR_SIZE : end;   // after the slot header
    while (off < end) {
        uint64_t left = end - off;
        size_t want = left < LIST_CHUNK ? (size_t)left : LIST_CHUNK;
        size_t got = 0;
        uint64_t next = off;
        bool eof = false;
        if (!storage_text_read_chunk("images", day, off, buf, want, &got, &next, &eof)) {
            return SCAN_READ_ERROR;
        }
        if (next <= off && got == 0 && !eof) {
            return SCAN_READ_ERROR;   // no progress (should not happen): never loop forever
        }
        for (size_t i = 0; i < got; i++) {
            char c = buf[i];
            if (c == '\n') {
                if (!skipping && !on_line(line.data(), line.size())) {
                    return SCAN_STOPPED;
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
        off = next;
        if (eof) {
            break;
        }
    }
    // A trailing piece without '\n' is an unfinished line: ignored (end is after a full line).
    return SCAN_DONE;
}

struct ListState {
    const char *kind = nullptr;   // filter, or nullptr for every kind
    unsigned long lo = 0;         // window of matching lines (oldest first index) to emit
    unsigned long hi = 0;
    unsigned long total = 0;      // matching lines seen so far
    unsigned long emitted = 0;
    bool desc = false;
    std::string out;              // asc: JSON not yet sent; desc: the objects, back to back
    std::vector<size_t> starts;   // desc: start of each object in out
};

// Counts a matching index line and, inside the window, appends its JSON object.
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
    if (index < st.lo || index >= st.hi) {
        return;
    }
    // The name is everything after the fourth comma.
    size_t commas = 0, pos = 0;
    while (pos < len && commas < 4) {
        if (line[pos++] == ',') {
            commas++;
        }
    }
    if (st.desc) {
        st.starts.push_back(st.out.size());
    } else if (st.emitted > 0) {
        st.out += ",";
    }
    char num[96];
    char time_str[FMT_INT64_LEN];   // no %lld in the ROM printf (fmt_int64.h)
    snprintf(num, sizeof(num), "{\"time\":%s,\"local\":\"", fmt_i64(time_str, unix_time));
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

static void set_json_headers(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
}

// Sends out once it holds SEND_AT bytes (or always with force). The first send sets the headers.
static esp_err_t flush_json(httpd_req_t *req, std::string &out, bool force, bool *sent)
{
    if (out.empty() || (!force && out.size() < SEND_AT)) {
        return ESP_OK;
    }
    if (!*sent) {
        set_json_headers(req);
        *sent = true;
    }
    esp_err_t err = httpd_resp_send_chunk(req, out.data(), out.size());
    out.clear();
    return err;
}

static esp_err_t images_list_handler(httpd_req_t *req)
{
    char kind[24], day_str[16], num[16], order[8];
    bool has_kind = false, has_day = false, has_order = false, has;
    if (!query_value(req, "kind", kind, sizeof(kind), &has_kind) ||
        !query_value(req, "day", day_str, sizeof(day_str), &has_day) ||
        !query_value(req, "order", order, sizeof(order), &has_order)) {
        send_status(req, "400 Bad Request", "Bad query");
        return ESP_OK;
    }
    if (has_kind && !valid_kind(kind)) {
        send_status(req, "400 Bad Request", "Bad kind");
        return ESP_OK;
    }
    bool desc = false;
    if (has_order) {
        if (strcmp(order, "desc") == 0) {
            desc = true;
        } else if (strcmp(order, "asc") != 0) {
            send_status(req, "400 Bad Request", "Bad order (asc|desc)");
            return ESP_OK;
        }
    }

    unsigned long offset = 0, limit = DEFAULT_LIMIT;
    if (!query_value(req, "offset", num, sizeof(num), &has) ||
        (has && !parse_ulong(num, ULONG_MAX / 2, &offset))) {
        send_status(req, "400 Bad Request", "Bad offset");
        return ESP_OK;
    }
    if (!query_value(req, "limit", num, sizeof(num), &has) ||
        (has && !parse_ulong(num, MAX_LIMIT, &limit))) {
        send_status(req, "400 Bad Request", "Bad limit (0..1000)");
        return ESP_OK;
    }

    if (!storage_text_available("images")) {
        send_status(req, "503 Service Unavailable", "No image index (no card or no log partition)");
        return ESP_OK;
    }
    long day;
    if (has_day) {
        if (!storage_day_parse(day_str, &day)) {
            send_status(req, "400 Bad Request", "Bad day (YYYY-MM-DD)");
            return ESP_OK;
        }
    } else {
        day = default_day();
        if (day == LONG_MIN) {
            send_status(req, "404 Not Found", "No image index yet (clock not set): pass day=YYYY-MM-DD");
            return ESP_OK;
        }
    }
    if (has_kind && !storage_image_available(kind)) {
        send_status(req, "404 Not Found", "Unknown or unavailable image kind");
        return ESP_OK;
    }

    // Not retained (404) and a read error (503) are told apart before anything is read.
    uint64_t end = 0;
    switch (storage_text_day_end("images", day, &end)) {
    case STORAGE_DAY_FOUND:
        break;
    case STORAGE_DAY_NONE:
        send_status(req, "404 Not Found", "No image index for that day (never written or no longer retained)");
        return ESP_OK;
    default:
        send_status(req, "503 Service Unavailable", "Image index unreadable (card error or busy)");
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

    ListState st;
    st.kind = has_kind ? kind : nullptr;
    st.desc = desc;
    unsigned long total = 0;
    if (desc) {
        // Pass 1: count the matching lines (newest first needs the total to place the window).
        st.lo = st.hi = 0;
        if (scan_index_day(day, end, buf, [&](const char *l, size_t n) { list_line(st, l, n); return true; })
            != SCAN_DONE) {
            free(buf);
            send_status(req, "503 Service Unavailable", "Image index read failed");
            return ESP_OK;
        }
        total = st.total;
        // offset counts from the newest line: window [total - offset - limit, total - offset).
        st.hi = total > offset ? total - offset : 0;
        st.lo = st.hi > limit ? st.hi - limit : 0;
        st.total = 0;
    } else {
        st.lo = offset;
        st.hi = offset + limit;   // no overflow: offset <= ULONG_MAX / 2, limit <= 1000
    }

    std::string head = "{\"day\":\"" + storage_day_format(day) + "\",\"kind\":";
    if (has_kind) {
        head += "\"";
        json_escape_append(head, kind, strlen(kind));
        head += "\"";
    } else {
        head += "null";
    }
    char tmp[128];
    snprintf(tmp, sizeof(tmp), ",\"order\":\"%s\",\"offset\":%lu,\"limit\":%lu,\"images\":[",
             desc ? "desc" : "asc", offset, limit);
    head += tmp;

    bool sent = false, complete = true;
    esp_err_t err = ESP_OK;
    std::string pending = head;   // JSON not sent yet
    if (desc) {
        // Pass 2: collect the window (at most limit objects), stop once past it, send newest first.
        scan_result_t r = scan_index_day(day, end, buf, [&](const char *l, size_t n) {
            list_line(st, l, n);
            return st.total < st.hi;
        });
        free(buf);
        if (r == SCAN_READ_ERROR) {
            send_status(req, "503 Service Unavailable", "Image index read failed");
            return ESP_OK;
        }
        for (size_t i = st.starts.size(); i-- > 0 && err == ESP_OK;) {
            size_t from = st.starts[i];
            size_t to = (i + 1 < st.starts.size()) ? st.starts[i + 1] : st.out.size();
            if (i + 1 < st.starts.size()) {
                pending += ",";
            }
            pending.append(st.out, from, to - from);
            err = flush_json(req, pending, false, &sent);
        }
    } else {
        st.out.swap(pending);
        scan_result_t r = scan_index_day(day, end, buf, [&](const char *l, size_t n) {
            list_line(st, l, n);
            err = flush_json(req, st.out, false, &sent);
            return err == ESP_OK;
        });
        free(buf);
        st.out.swap(pending);
        if (r == SCAN_READ_ERROR) {
            if (!sent) {
                send_status(req, "503 Service Unavailable", "Image index read failed");
                return ESP_OK;
            }
            complete = false;   // part of the list already went out with 200: say so in the JSON
        }
        total = st.total;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Sending the image list failed");
        return ESP_FAIL;
    }

    snprintf(tmp, sizeof(tmp), "],\"total\":%lu,\"more\":%s,\"complete\":%s}", total,
             (offset + st.emitted < total) ? "true" : "false", complete ? "true" : "false");
    pending += tmp;
    if (flush_json(req, pending, true, &sent) != ESP_OK) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

// Decimal digits only (no sign), 1 .. 10^18 - 1: a unix time from the list.
static bool parse_unix_time(const char *s, long long *out)
{
    if (s[0] < '1' || s[0] > '9' || strlen(s) > 18) {
        return false;
    }
    char *end = nullptr;
    long long v = strtoll(s, &end, 10);
    if (*end != '\0' || v <= 0) {
        return false;
    }
    *out = v;
    return true;
}

// After a failed read or search: 503 if the card / image store has gone away meanwhile (the
// failure was an I/O error), else 404 with msg.
static void send_not_found_or_unavailable(httpd_req_t *req, const char *kind, const char *msg)
{
    if (sd_partitions_card_failed() || !storage_text_available("images") || !storage_image_available(kind)) {
        send_status(req, "503 Service Unavailable", "Image store not available (card error)");
    } else {
        send_status(req, "404 Not Found", msg);
    }
}

static esp_err_t image_get_handler(httpd_req_t *req)
{
    char kind[24], slot_str[16], day_str[16], time_str[24], len_str[16];
    bool has_kind = false, has_slot = false, has_day = false, has_time = false, has_len = false;
    if (!query_value(req, "kind", kind, sizeof(kind), &has_kind) ||
        !query_value(req, "slot", slot_str, sizeof(slot_str), &has_slot) ||
        !query_value(req, "day", day_str, sizeof(day_str), &has_day) ||
        !query_value(req, "time", time_str, sizeof(time_str), &has_time) ||
        !query_value(req, "length", len_str, sizeof(len_str), &has_len)) {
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
    if (has_time != has_len) {
        send_status(req, "400 Bad Request", "Pass time and length together (from /api/v1/images)");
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
    size_t max_len = storage_image_max_bytes(kind);

    storage_image_entry_t e;
    bool have_name = false;
    if (has_time) {
        // From the list: read the slot directly, no index search. The slot's trailer (length,
        // time, CRC-32) still proves it holds that image.
        unsigned long length = 0;
        long long unix_time = 0;
        if (!parse_unix_time(time_str, &unix_time) || !parse_ulong(len_str, max_len, &length) || length == 0) {
            send_status(req, "400 Bad Request", "Bad time or length");
            return ESP_OK;
        }
        e.slot = (uint32_t)slot;
        e.length = (uint32_t)length;
        e.unix_time = unix_time;
        e.day = day;
    } else {
        // Search the index: the given day only, or else today and yesterday (an older image
        // needs day=, from /api/v1/images). Each day is one backwards scan of that day's index.
        long first = day, last = day;
        if (day == LONG_MIN) {
            first = default_day();
            if (first == LONG_MIN) {
                send_status(req, "404 Not Found", "Clock not set: pass day=YYYY-MM-DD");
                return ESP_OK;
            }
            last = first - 1;
        } else {
            uint64_t end = 0;
            storage_day_status_t ds = storage_text_day_end("images", day, &end);
            if (ds == STORAGE_DAY_NONE) {
                send_status(req, "404 Not Found", "No image index for that day (not retained)");
                return ESP_OK;
            }
            if (ds != STORAGE_DAY_FOUND) {
                send_status(req, "503 Service Unavailable", "Image index unreadable (card error or busy)");
                return ESP_OK;
            }
        }
        bool found = false;
        for (long d = first; d >= last && !found; d--) {
            found = storage_image_find(kind, (uint32_t)slot, d, &e);
        }
        if (!found) {
            send_not_found_or_unavailable(req, kind, day == LONG_MIN ?
                "No index line for that slot today or yesterday (pass day= for older images)" :
                "No index line for that slot on that day");
            return ESP_OK;
        }
        have_name = true;
        if (e.length == 0 || e.length > max_len) {
            send_status(req, "404 Not Found", "Index line has a bad length");
            return ESP_OK;
        }
    }

    uint8_t *jpg = (uint8_t *)heap_caps_malloc(e.length, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (jpg == nullptr) {
        send_status(req, "503 Service Unavailable", "Out of memory");
        return ESP_OK;
    }
    if (!storage_image_read(kind, e.slot, e.length, e.unix_time, jpg, e.length)) {
        heap_caps_free(jpg);
        send_not_found_or_unavailable(req, kind,
            "The slot no longer holds that image (overwritten or damaged)");
        return ESP_OK;
    }

    // Header values must stay valid until the response is sent.
    char time_hdr[FMT_INT64_LEN];   // no %lld in the ROM printf (fmt_int64.h)
    fmt_i64(time_hdr, e.unix_time);
    std::string name_hdr;
    for (char c : e.name) {   // header-safe copy of the index name
        name_hdr += (c >= 0x20 && c < 0x7f && c != '"') ? c : '_';
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Expose-Headers", "X-Image-Time, X-Image-Name");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "X-Image-Time", time_hdr);
    if (have_name) {
        httpd_resp_set_hdr(req, "X-Image-Name", name_hdr.c_str());
    }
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
