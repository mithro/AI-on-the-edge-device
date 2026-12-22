// fork (storage split): HTTP readers for the preallocated text logs. See server_log_api.h.
#include "server_log_api.h"

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "esp_log.h"

#include "basic_auth.h"
#include "fmt_int64.h"
#include "storage_paths.h"
#include "storage_service.h"

static const char *TAG = "LOG_API";

static const size_t CHUNK_BYTES = 4096;          // fixed read buffer, one per request
static const uint64_t HEADER_BYTES = STORAGE_SECTOR_SIZE;   // slot header line = sector 0
static const size_t QUERY_MAX = 128;

bool log_api_kind_ok(const char *kind)
{
    return kind && (strcmp(kind, "message") == 0 || strcmp(kind, "data") == 0 ||
                    strcmp(kind, "images") == 0);
}

static esp_err_t send_status(httpd_req_t *req, const char *status, const char *text)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, text);
    return ESP_OK;
}

static esp_err_t send_unavailable(httpd_req_t *req)
{
    return send_status(req, "503 Service Unavailable",
                       "Log not available (no SD card, card failed, log partition or this log "
                       "kind missing, or a read error). See /api/v1/storage and /api/v1/log/recent.");
}

// Digits only, no sign, fits in uint64_t.
static bool parse_u64(const char *s, uint64_t *out)
{
    if (!s || !*s || strlen(s) > 19) {
        return false;
    }
    uint64_t v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        v = v * 10 + (uint64_t)(*p - '0');
    }
    *out = v;
    return true;
}

// Today, or the day open for writing while the clock is not set. LONG_MIN if neither.
static long default_day(const char *kind)
{
    long day = storage_day_today();
    return day != LONG_MIN ? day : storage_text_current_day(kind);
}

esp_err_t log_api_send_day(httpd_req_t *req, const char *kind, long day, uint64_t offset,
                           uint64_t tail_bytes)
{
    if (!storage_text_available(kind)) {
        return send_unavailable(req);
    }
    if (day == LONG_MIN) {
        day = default_day(kind);
        if (day == LONG_MIN) {
            return send_status(req, "404 Not Found", "No log yet (clock not set).");
        }
    }
    uint64_t end = 0;
    switch (storage_text_day_end(kind, day, &end)) {
    case STORAGE_DAY_FOUND:
        break;
    case STORAGE_DAY_NONE:
        return send_status(req, "404 Not Found", "No log for this day on the card.");
    default:
        return send_unavailable(req);
    }

    uint64_t start = offset == UINT64_MAX ? HEADER_BYTES : offset;
    if (start > end) {
        start = end;
    }
    // Tail: start about tail_bytes before the end, at the first line boundary. Reading from one
    // byte earlier and dropping through the first '\n' keeps a line that starts exactly there.
    bool skip_partial = false;
    if (tail_bytes > 0 && end > tail_bytes && end - tail_bytes > start) {
        start = end - tail_bytes - 1;
        skip_partial = true;
    }

    char *buf = static_cast<char *>(malloc(CHUNK_BYTES));
    if (!buf) {
        return send_status(req, "500 Internal Server Error", "Out of memory.");
    }

    std::string day_str = storage_day_format(day);
    char next_str[FMT_INT64_LEN];   // no PRIu64 in the ROM printf (fmt_int64.h)
    fmt_u64(next_str, end);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Expose-Headers", "X-Log-Day, X-Log-Next-Offset");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Log-Day", day_str.c_str());
    httpd_resp_set_hdr(req, "X-Log-Next-Offset", next_str);

    uint64_t off = start;
    bool sent_any = false;
    esp_err_t ret = ESP_OK;
    while (off < end) {
        uint64_t left = end - off;
        size_t want = left < CHUNK_BYTES ? (size_t)left : CHUNK_BYTES;
        size_t got = 0;
        uint64_t next = off;
        bool eof = false;
        if (!storage_text_read_chunk(kind, day, off, buf, want, &got, &next, &eof)) {
            if (!sent_any) {
                free(buf);
                // Nothing sent yet: the status line can still change. The slot may have been
                // reused for a new day between the two calls (then it is 404 next time).
                return send_unavailable(req);
            }
            // Data already went out with 200: the status cannot change any more. End without
            // the final (empty) chunk and let httpd close the connection, so the client sees an
            // incomplete chunked body (an error), not a complete but silently cut log.
            char off_str[FMT_INT64_LEN];
            ESP_LOGW(TAG, "%s %s: read failed at offset %s, connection closed", kind,
                     day_str.c_str(), fmt_u64(off_str, off));
            ret = ESP_FAIL;
            break;
        }
        if (next <= off && got == 0 && !eof) {
            // No progress (should not happen): never loop forever, and never report the cut
            // body as complete.
            if (!sent_any) {
                free(buf);
                return send_unavailable(req);
            }
            char off_str[FMT_INT64_LEN];
            ESP_LOGW(TAG, "%s %s: no progress at offset %s, connection closed", kind,
                     day_str.c_str(), fmt_u64(off_str, off));
            ret = ESP_FAIL;
            break;
        }
        off = next;
        const char *p = buf;
        if (skip_partial) {
            const char *nl = static_cast<const char *>(memchr(buf, '\n', got));
            if (!nl) {
                got = 0;
            } else {
                skip_partial = false;
                got -= (size_t)(nl + 1 - buf);
                p = nl + 1;
            }
        }
        if (got > 0) {
            if (httpd_resp_send_chunk(req, p, got) != ESP_OK) {
                ret = ESP_FAIL;   // client went away
                break;
            }
            sent_any = true;
        }
        if (eof) {
            break;
        }
    }
    free(buf);
    if (ret == ESP_OK) {
        ret = httpd_resp_send_chunk(req, NULL, 0);   // end of a complete body
    }
    return ret;   // ESP_FAIL: httpd closes the socket without the final chunk
}

static esp_err_t log_get_handler(httpd_req_t *req)
{
    char query[QUERY_MAX];
    char kind[16] = "";
    char day_s[16] = "";
    char num[24];
    long day = LONG_MIN;
    uint64_t offset = UINT64_MAX;
    uint64_t tail = 0;

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "kind", kind, sizeof(kind)) != ESP_OK ||
        !log_api_kind_ok(kind)) {
        return send_status(req, "400 Bad Request", "Need kind=message|data|images.");
    }
    // A parameter that is present but too long (truncated) is an error, not "absent".
    esp_err_t r = httpd_query_key_value(query, "day", day_s, sizeof(day_s));
    if ((r == ESP_OK && !storage_day_parse(day_s, &day)) || (r != ESP_OK && r != ESP_ERR_NOT_FOUND)) {
        return send_status(req, "400 Bad Request", "day must be YYYY-MM-DD.");
    }
    r = httpd_query_key_value(query, "offset", num, sizeof(num));
    if ((r == ESP_OK && (!parse_u64(num, &offset) || offset == UINT64_MAX)) ||
        (r != ESP_OK && r != ESP_ERR_NOT_FOUND)) {
        return send_status(req, "400 Bad Request", "offset must be a byte position.");
    }
    r = httpd_query_key_value(query, "tail", num, sizeof(num));
    if ((r == ESP_OK && !parse_u64(num, &tail)) || (r != ESP_OK && r != ESP_ERR_NOT_FOUND)) {
        return send_status(req, "400 Bad Request", "tail must be a byte count.");
    }
    return log_api_send_day(req, kind, day, offset, tail);
}

static esp_err_t log_days_handler(httpd_req_t *req)
{
    char query[QUERY_MAX];
    char kind[16] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "kind", kind, sizeof(kind)) != ESP_OK ||
        !log_api_kind_ok(kind)) {
        return send_status(req, "400 Bad Request", "Need kind=message|data|images.");
    }
    std::vector<long> days;
    if (!storage_text_available(kind) || !storage_text_days(kind, days)) {
        return send_unavailable(req);
    }
    std::string out = "{\"kind\":\"";
    out += kind;
    out += "\",\"slots\":" + std::to_string(storage_text_slots(kind)) + ",\"today\":";
    long today = default_day(kind);
    out += today == LONG_MIN ? std::string("null") : "\"" + storage_day_format(today) + "\"";
    out += ",\"days\":[";
    for (size_t i = 0; i < days.size(); i++) {
        if (i) {
            out += ',';
        }
        out += "\"" + storage_day_format(days[i]) + "\"";
    }
    out += "]}";
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, out.c_str(), out.size());
}

void register_log_api_uri(httpd_handle_t server)
{
    httpd_uri_t log_uri = {};
    log_uri.uri = "/api/v1/log";
    log_uri.method = HTTP_GET;
    log_uri.handler = APPLY_BASIC_AUTH_FILTER(log_get_handler);
    if (httpd_register_uri_handler(server, &log_uri) != ESP_OK) {
        ESP_LOGE(TAG, "Cannot register /api/v1/log (raise max_uri_handlers?)");
    }

    httpd_uri_t days_uri = {};
    days_uri.uri = "/api/v1/log/days";
    days_uri.method = HTTP_GET;
    days_uri.handler = APPLY_BASIC_AUTH_FILTER(log_days_handler);
    if (httpd_register_uri_handler(server, &days_uri) != ESP_OK) {
        ESP_LOGE(TAG, "Cannot register /api/v1/log/days (raise max_uri_handlers?)");
    }
}
