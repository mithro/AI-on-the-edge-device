#include "syslog.h"

#include <atomic>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "basic_auth.h"
#include "log_ring.h"
#include "rate_limit.h"
#include "send_retry.h"
#include "syslog_format.h"

/* Note: nothing in this file may call LogFile (ClassLogFile calls us). Use ESP_LOGx only. */

static const char *TAG = "SYSLOG";

namespace {

constexpr int64_t kResolveIntervalUs = 10LL * 60 * 1000000;  /* re-resolve the host every 10 min */
constexpr int64_t kResolveRetryUs = 30LL * 1000000;          /* after a failed lookup */
constexpr int64_t kTimeWaitUs = 60LL * 1000000;              /* send without time after 60 s */
constexpr TickType_t kLockTimeoutLog = pdMS_TO_TICKS(10);
constexpr TickType_t kLockTimeoutReader = pdMS_TO_TICKS(200);
constexpr uint32_t kTaskStack = 4096;
constexpr int kBurst = 32;  /* records handled per burst before yielding */
constexpr uint32_t kPaceEvery = 8;  /* packets sent in a row before a short pause (WiFi TX buffers: 16) */
constexpr TickType_t kPaceDelay = pdMS_TO_TICKS(10) > 0 ? pdMS_TO_TICKS(10) : 1;  /* 10 ms, >= 1 tick */
constexpr uint32_t kMaxStalls = 3;  /* a line that stalls the sender this often in a row is given up */
constexpr size_t kTextCap = LogRing::kMaxTag + LogRing::kMaxMsg;
constexpr int kInitWaitSteps = 100;                    /* x 10 ms: wait up to 1 s for init */
constexpr TickType_t kInitWaitStep = pdMS_TO_TICKS(10);

enum InitState { kUninit = 0, kIniting = 1, kReady = 2, kFailed = 3 };

std::atomic<int> s_init{kUninit};
StaticSemaphore_t s_mutex_buf;
SemaphoreHandle_t s_mutex = nullptr;
LogRing s_ring;
TaskHandle_t s_task = nullptr;

/* Read without the lock on the hot path: lines up to this level go into the ring. It is
 * max(s_cfg.level, s_file_level), so the RAM log (/api/v1/log/recent) holds what the log file
 * would, even with syslog disabled. The sender filters by s_cfg.level. */
std::atomic<uint8_t> s_ring_level{SYSLOG_DEFAULT_LEVEL};
std::atomic<uint8_t> s_file_level{3};  /* ESP_LOG_INFO, ClassLogFile's default */

/* Protected by s_mutex. */
syslog_config_t s_cfg;
bool s_cfg_changed = false;
bool s_live = false;
uint32_t s_unsent_from = 1;  /* first line not sent, valid while !s_live */

/* Statistics. */
std::atomic<uint32_t> s_lines{0};
std::atomic<uint32_t> s_sent{0};
std::atomic<uint32_t> s_replayed{0};
std::atomic<uint32_t> s_not_replayed{0};
std::atomic<uint32_t> s_dropped{0};
std::atomic<uint32_t> s_rate_limited{0};
std::atomic<uint32_t> s_busy{0};
std::atomic<uint32_t> s_send_errors{0};
std::atomic<uint32_t> s_send_retries{0};
std::atomic<uint32_t> s_send_stalls{0};
std::atomic<uint32_t> s_socket_errors{0};
std::atomic<uint32_t> s_resolve_errors{0};

void *alloc_prefer_psram(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == nullptr) {
        p = heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return p;
}

int64_t now_unix_ms(bool *valid)
{
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    if (valid != nullptr) {
        *valid = tv.tv_sec >= syslogfmt::kTimeValidAfter;
    }
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

int64_t uptime_ms()
{
    return esp_timer_get_time() / 1000;
}

/* Wall time for a record: its own if valid, else derived from the uptime if the clock is set
 * now. Returns false if neither is possible. */
bool record_time(const LogRecord &rec, int64_t *unix_ms)
{
    if (rec.time_valid) {
        *unix_ms = rec.unix_ms;
        return true;
    }
    bool valid;
    int64_t now = now_unix_ms(&valid);
    if (!valid) {
        *unix_ms = rec.unix_ms;
        return false;
    }
    *unix_ms = now - (uptime_ms() - rec.uptime_ms);
    return true;
}

void sender_task(void *arg);

uint8_t clamp_level(int level)
{
    return (uint8_t)(level < 1 ? 1 : level > 5 ? 5 : level);
}

void update_ring_level(uint8_t cfg_level)
{
    uint8_t f = s_file_level.load();
    s_ring_level.store(cfg_level > f ? cfg_level : f);
}

/* Initialise if nobody has; never waits. Returns false while another task is initialising. */
bool ensure_init()
{
    int st = s_init.load(std::memory_order_acquire);
    if (st == kReady) {
        return true;
    }
    if (st != kUninit) {
        return false;  /* failed, or another task is initialising right now */
    }
    int expected = kUninit;
    if (!s_init.compare_exchange_strong(expected, kIniting)) {
        return s_init.load(std::memory_order_acquire) == kReady;
    }

    s_mutex = xSemaphoreCreateMutexStatic(&s_mutex_buf);
    uint8_t *buf = static_cast<uint8_t *>(alloc_prefer_psram(SYSLOG_RING_BYTES));
    if (s_mutex == nullptr || buf == nullptr || !s_ring.init(buf, SYSLOG_RING_BYTES)) {
        ESP_LOGE(TAG, "Cannot allocate the log ring");
        free(buf);
        s_init.store(kFailed, std::memory_order_release);
        return false;
    }
    syslog_config_defaults(&s_cfg);
    s_unsent_from = s_ring.next_seq();

    if (xTaskCreate(sender_task, "syslog", kTaskStack, nullptr, tskIDLE_PRIORITY + 1, &s_task) !=
        pdPASS) {
        ESP_LOGE(TAG, "Cannot start the syslog task; RAM log ring only");
        s_task = nullptr;
    }
    s_init.store(kReady, std::memory_order_release);
    return true;
}

/* Like ensure_init(), but waits (up to about a second) while another task is initialising, so
 * a configuration is not silently lost. */
bool wait_ready()
{
    for (int i = 0; i < kInitWaitSteps; i++) {
        if (ensure_init()) {
            return true;
        }
        if (s_init.load(std::memory_order_acquire) == kFailed) {
            return false;
        }
        vTaskDelay(kInitWaitStep);
    }
    ESP_LOGE(TAG, "Timed out waiting for the syslog init");
    return false;
}

bool network_up(char *hostname, size_t cap)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == nullptr || !esp_netif_is_netif_up(netif)) {
        return false;
    }
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(netif, &ip) != ESP_OK || ip.ip.addr == 0) {
        return false;
    }
    const char *hn = nullptr;
    if (esp_netif_get_hostname(netif, &hn) == ESP_OK && hn != nullptr) {
        snprintf(hostname, cap, "%s", hn);
    }
    else {
        hostname[0] = '\0';
    }
    return true;
}

bool resolve(const char *host, uint16_t port, struct sockaddr_in *out)
{
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons(port);
    if (inet_aton(host, &out->sin_addr) != 0) {
        return true;
    }
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = nullptr;
    int err = getaddrinfo(host, nullptr, &hints, &res);
    if (err != 0 || res == nullptr) {
        if (res != nullptr) {
            freeaddrinfo(res);
        }
        return false;
    }
    out->sin_addr = reinterpret_cast<struct sockaddr_in *>(res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return true;
}

/* Stop sending; lines from next_send on are kept for a later replay. */
void go_offline(uint32_t next_send)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_live) {
        s_live = false;
        s_unsent_from = next_send;
    }
    xSemaphoreGive(s_mutex);
}

bool sending_wanted(const syslog_config_t &cfg)
{
    return cfg.enabled && cfg.host[0] != '\0';
}

void sender_task(void *arg)
{
    (void)arg;
    static char text[kTextCap];
    static char pkt[SYSLOG_MAX_PACKET + 1];
    char hostname[64] = "";

    syslog_config_t cfg;
    syslog_config_defaults(&cfg);
    int sock = -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    bool resolved = false;
    int64_t next_resolve_us = 0;
    int64_t net_up_since_us = -1;
    bool live = false;
    LogRing::Cursor cur = {0, 0};  /* next record to send, valid while live */
    uint32_t replay_end = 0;
    syslogfmt::TokenBucket bucket(SYSLOG_RATE_PER_S, SYSLOG_RATE_BURST);
    syslogfmt::StallGuard stall_guard(kMaxStalls);
    syslogfmt::Pacer pacer(kPaceEvery);
    const syslogfmt::RetryPolicy retry_policy;
    bool stack_logged = false;

    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));

        bool changed = false;
        bool was_wanted = sending_wanted(cfg);
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        if (s_cfg_changed) {
            cfg = s_cfg;
            s_cfg_changed = false;
            changed = true;
        }
        xSemaphoreGive(s_mutex);

        if (changed) {
            if (live) {
                go_offline(cur.seq);
                live = false;
            }
            if (was_wanted && !sending_wanted(cfg)) {
                /* Switched off: lines logged from now on are not owed to the server. */
                xSemaphoreTake(s_mutex, portMAX_DELAY);
                s_unsent_from = s_ring.next_seq();
                xSemaphoreGive(s_mutex);
            }
            resolved = false;
            next_resolve_us = 0;
            stall_guard.reset();  /* another host or port: earlier stalls say nothing about it */
            if (sock >= 0) {
                close(sock);
                sock = -1;
            }
            ESP_LOGI(TAG, "Config: enabled=%d host=%s port=%u level=%u format=%s facility=%u",
                     cfg.enabled, cfg.host, cfg.port, cfg.level,
                     cfg.format == SYSLOG_FORMAT_RFC5424 ? "5424" : "3164", cfg.facility);
        }

        bool net = network_up(hostname, sizeof(hostname));
        int64_t now = esp_timer_get_time();
        if (!net) {
            net_up_since_us = -1;
        }
        else if (net_up_since_us < 0) {
            net_up_since_us = now;
        }

        if (!sending_wanted(cfg) || !net) {
            if (live) {
                go_offline(cur.seq);
                live = false;
            }
            continue;
        }

        if (!resolved || now >= next_resolve_us) {
            struct sockaddr_in a;
            if (resolve(cfg.host, cfg.port, &a)) {
                addr = a;
                resolved = true;
                next_resolve_us = now + kResolveIntervalUs;
            }
            else {
                s_resolve_errors++;
                next_resolve_us = now + kResolveRetryUs;
                if (!resolved) {
                    ESP_LOGW(TAG, "Cannot resolve %s", cfg.host);
                    if (live) {
                        go_offline(cur.seq);
                        live = false;
                    }
                    continue;
                }
                /* keep using the last good address */
            }
        }

        if (sock < 0) {
            sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (sock < 0) {
                s_socket_errors++;  /* no line is lost: they wait in the ring, retried in ~1 s */
                continue;
            }
            int fl = fcntl(sock, F_GETFL, 0);
            fcntl(sock, F_SETFL, fl | O_NONBLOCK);
        }

        if (!live) {
            bool time_ok = false;
            now_unix_ms(&time_ok);
            if (!time_ok && now - net_up_since_us < kTimeWaitUs) {
                continue;  /* wait a little for SNTP so lines carry a timestamp */
            }
            uint32_t eligible = 0;
            uint32_t skipped = 0;
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            s_live = true;
            /* One walk over the ring, only here; while live the cursor follows the ring. */
            cur = s_ring.replay_start(s_unsent_from, SYSLOG_REPLAY_LINES, cfg.level, &eligible,
                                      &skipped);
            replay_end = s_ring.next_seq();
            xSemaphoreGive(s_mutex);

            s_not_replayed += skipped;
            live = true;
            ESP_LOGI(TAG, "Sending to %s:%u, replaying %u line(s)", cfg.host, cfg.port,
                     (unsigned)(eligible - skipped));
        }

        int burst = 0;
        bool stalled = false;
        pacer.reset();
        for (;;) {
            LogRecord rec;
            bool have = false;
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            uint32_t oldest = s_ring.oldest_seq();
            if (seq_before(cur.seq, oldest)) {
                s_dropped += oldest - cur.seq;  /* overwritten before we got to them */
            }
            have = s_ring.next(&cur, &rec, text, sizeof(text));  /* moves past evicted ones */
            xSemaphoreGive(s_mutex);
            if (!have) {
                break;
            }
            if (++burst >= kBurst) {
                burst = 0;
                vTaskDelay(1);  /* let other tasks (and the logging ones) run */
            }
            if (rec.level > cfg.level) {
                continue;  /* kept in the ring for the log file level only */
            }
            if (!bucket.take(esp_timer_get_time())) {
                s_rate_limited++;
                s_dropped++;
                continue;
            }

            syslogfmt::Line line;
            line.level = rec.level;
            line.facility = cfg.facility;
            line.hostname = hostname;
            line.tag = rec.tag;
            line.tag_len = rec.tag_len;
            line.msg = rec.msg;
            line.msg_len = rec.msg_len;
            line.have_time = record_time(rec, &line.unix_ms);
            line.replayed = seq_before(rec.seq, replay_end);
            size_t n = syslogfmt::format_packet(pkt, sizeof(pkt), cfg.format, line);

            /* A packet lwIP or the WiFi driver cannot take right now (ENOMEM while the ARP lookup
             * of a fresh boot is pending or the TX buffers are full) is retried with a short
             * backoff, not dropped; see send_retry.h. The rate limit token was taken once above
             * (retries take none; a line replayed after a stall takes one again). */
            uint32_t retries = 0;
            int last_err = 0;
            syslogfmt::SendOutcome out = syslogfmt::send_with_retry(
                [&](int *err) {
                    int r = sendto(sock, pkt, n, 0, reinterpret_cast<struct sockaddr *>(&addr),
                                   sizeof(addr));
                    if (r < 0) {
                        *err = errno;
                        return false;
                    }
                    return true;
                },
                [](int64_t us) {
                    TickType_t t = pdMS_TO_TICKS((uint32_t)((us + 999) / 1000));
                    vTaskDelay(t > 0 ? t : 1);
                },
                []() { return esp_timer_get_time(); }, retry_policy, &retries, &last_err);
            s_send_retries += retries;

            syslogfmt::LineDecision d = syslogfmt::decide_line(out, rec.seq, &stall_guard);
            if (d.action == syslogfmt::LineAction::kSent) {
                s_sent++;
                if (line.replayed) {
                    s_replayed++;
                }
                if (pacer.after_send()) {
                    vTaskDelay(kPaceDelay);  /* let the WiFi TX buffers and lwIP's queues drain */
                }
                continue;
            }
            if (d.action == syslogfmt::LineAction::kStall) {
                /* No route, or the stack kept refusing: keep this line (and the ones after it)
                 * for the replay once the sender is ready again, about a second from now. */
                s_send_stalls++;
                go_offline(rec.seq);
                live = false;
                stalled = true;
                if (d.warn) {  /* once per run of stalls, again after a line went out */
                    ESP_LOGW(TAG, "Send stalled (errno %d), retrying from line %u", last_err,
                             (unsigned)rec.seq);
                }
                break;
            }
            s_send_errors++;  /* not sendable, or stalled the sender kMaxStalls times: skip it */
        }
        if (stalled) {
            if (sock >= 0) {
                close(sock);  /* a fresh socket next time (EBADF, ENOTSOCK, ...) */
                sock = -1;
            }
            /* Lines logged while live (during the retries) left notifications pending: drop them,
             * so the wait at the top of the loop really pauses ~1 s before the replay. Offline,
             * new lines do not notify; a config change notified here is picked up within 1 s. */
            ulTaskNotifyTake(pdTRUE, 0);
        }
        if (!stack_logged && s_sent.load() > 0) {
            /* Once, after the first burst that sent (resolve + socket + send done): stack headroom for the bench.
             * ESP_LOG only (serial), never LogFile from this task (see the note at the top). */
            stack_logged = true;
            ESP_LOGI(TAG, "syslog task stack: %u of %u bytes never used", (unsigned)uxTaskGetStackHighWaterMark(NULL),
                     (unsigned)kTaskStack);
        }
    }
}

/* Snapshot the ring into a freshly allocated buffer (caller frees *buf). */
bool snapshot(LogRing *snap, uint8_t **buf)
{
    *buf = static_cast<uint8_t *>(alloc_prefer_psram(SYSLOG_RING_BYTES));
    if (*buf == nullptr) {
        return false;
    }
    if (xSemaphoreTake(s_mutex, kLockTimeoutReader) != pdTRUE) {
        free(*buf);
        *buf = nullptr;
        return false;
    }
    bool ok = s_ring.snapshot_to(snap, *buf, SYSLOG_RING_BYTES);
    xSemaphoreGive(s_mutex);
    if (!ok) {
        free(*buf);
        *buf = nullptr;
    }
    return ok;
}

size_t format_record(char *out, size_t cap, const LogRecord &rec)
{
    int64_t t;
    record_time(rec, &t);  /* falls back to the raw clock, like upstream's 1970 dates */
    return syslogfmt::format_text_line(out, cap, rec.level, rec.uptime_ms, true, t, rec.tag,
                                       rec.tag_len, rec.msg, rec.msg_len);
}

constexpr size_t kLineCap = kTextCap + 96;

esp_err_t recent_handler(httpd_req_t *req)
{
    LogRing snap;
    uint8_t *snapbuf = nullptr;
    char *work = nullptr;  /* text (kTextCap) + line (kLineCap) + chunk (2048) */
    constexpr size_t kChunk = 2048;

    /* Like the other /api/v1 handlers: readable from a page or script on another origin
     * (set first, so the error replies carry it too). */
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (!ensure_init() || !snapshot(&snap, &snapbuf)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "log ring not available");
        return ESP_FAIL;
    }
    work = static_cast<char *>(alloc_prefer_psram(kTextCap + kLineCap + kChunk));
    if (work == nullptr) {
        free(snapbuf);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        return ESP_FAIL;
    }
    char *text = work;
    char *line = work + kTextCap;
    char *chunk = line + kLineCap;
    size_t fill = 0;

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    esp_err_t err = ESP_OK;
    LogRing::Cursor c = snap.begin();
    LogRecord rec;
    while (err == ESP_OK && snap.next(&c, &rec, text, kTextCap)) {
        size_t n = format_record(line, kLineCap, rec);
        if (fill + n > kChunk) {
            err = httpd_resp_send_chunk(req, chunk, fill);
            fill = 0;
        }
        if (n > kChunk) {
            if (err == ESP_OK) {
                err = httpd_resp_send_chunk(req, line, n);
            }
            continue;
        }
        memcpy(chunk + fill, line, n);
        fill += n;
    }
    if (err == ESP_OK && fill > 0) {
        err = httpd_resp_send_chunk(req, chunk, fill);
    }
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, nullptr, 0);
    }
    free(work);
    free(snapbuf);
    return err;
}

esp_err_t stats_handler(httpd_req_t *req)
{
    syslog_stats_t st;
    syslog_get_stats(&st);
    syslog_config_t cfg;
    syslog_get_config(&cfg);

    char json[640];
    snprintf(json, sizeof(json),
             "{\"enabled\":%s,\"live\":%s,\"level\":%u,\"ring_level\":%u,"
             "\"lines\":%u,\"sent\":%u,\"replayed\":%u,\"not_replayed\":%u,"
             "\"dropped\":%u,\"rate_limited\":%u,\"busy\":%u,\"send_errors\":%u,"
             "\"send_retries\":%u,\"send_stalls\":%u,\"socket_errors\":%u,"
             "\"resolve_errors\":%u,\"ring_count\":%u,\"ring_used\":%u,"
             "\"ring_bytes\":%u,\"rate_per_s\":%u,\"rate_burst\":%u}",
             cfg.enabled ? "true" : "false", st.live ? "true" : "false", (unsigned)cfg.level,
             (unsigned)st.ring_level, (unsigned)st.lines, (unsigned)st.sent,
             (unsigned)st.replayed, (unsigned)st.not_replayed, (unsigned)st.dropped,
             (unsigned)st.rate_limited, (unsigned)st.busy, (unsigned)st.send_errors,
             (unsigned)st.send_retries, (unsigned)st.send_stalls, (unsigned)st.socket_errors,
             (unsigned)st.resolve_errors, (unsigned)st.ring_count, (unsigned)st.ring_used,
             (unsigned)SYSLOG_RING_BYTES, (unsigned)SYSLOG_RATE_PER_S,
             (unsigned)SYSLOG_RATE_BURST);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

}  // namespace

extern "C" bool syslog_init(void)
{
    return wait_ready();
}

extern "C" void syslog_set_file_level(int level)
{
    s_file_level.store(clamp_level(level));
    if (!wait_ready()) {
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    update_ring_level(s_cfg.level);  /* under the lock, so it cannot race syslog_configure() */
    xSemaphoreGive(s_mutex);
}

extern "C" void syslog_configure(const syslog_config_t *cfg)
{
    if (cfg == nullptr || !wait_ready()) {
        return;
    }
    syslog_config_t c = *cfg;
    c.host[SYSLOG_HOST_MAX - 1] = '\0';
    if (c.level < 1) {
        c.level = 1;
    }
    if (c.level > 4) {
        c.level = 4;
    }
    if (c.facility < 16 || c.facility > 23) {
        c.facility = SYSLOG_DEFAULT_FACILITY;
    }
    if (c.format != SYSLOG_FORMAT_RFC5424) {
        c.format = SYSLOG_FORMAT_RFC3164;
    }
    if (c.port == 0) {
        c.port = SYSLOG_DEFAULT_PORT;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool same = c.enabled == s_cfg.enabled && strcmp(c.host, s_cfg.host) == 0 &&
                c.port == s_cfg.port && c.level == s_cfg.level && c.format == s_cfg.format &&
                c.facility == s_cfg.facility;
    if (!same) {
        s_cfg = c;
        s_cfg_changed = true;
    }
    update_ring_level(c.level);
    xSemaphoreGive(s_mutex);
    if (!same && s_task != nullptr) {
        xTaskNotifyGive(s_task);
    }
}

extern "C" void syslog_get_config(syslog_config_t *out)
{
    if (out == nullptr) {
        return;
    }
    if (!wait_ready()) {
        syslog_config_defaults(out);
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_mutex);
}

extern "C" void syslog_log(int level, const char *tag, const char *message)
{
    if (level < 1 || message == nullptr) {
        return;
    }
    if (level > s_ring_level.load(std::memory_order_relaxed)) {
        return;
    }
    if (!ensure_init()) {
        s_busy++;  /* another task is initialising (syslog_init() not called early enough) */
        return;
    }
    bool valid;
    int64_t unix_ms = now_unix_ms(&valid);
    int64_t up = uptime_ms();
    size_t tag_len = tag != nullptr ? strlen(tag) : 0;
    size_t msg_len = strlen(message);

    if (xSemaphoreTake(s_mutex, kLockTimeoutLog) != pdTRUE) {
        s_busy++;
        return;
    }
    s_ring.append((uint8_t)level, valid, unix_ms, up, tag, tag_len, message, msg_len);
    bool wake = s_live;
    xSemaphoreGive(s_mutex);
    s_lines++;
    if (wake && s_task != nullptr) {
        xTaskNotifyGive(s_task);
    }
}

extern "C" size_t syslog_copy_recent(char *buf, size_t size)
{
    if (buf == nullptr || size == 0) {
        return 0;
    }
    buf[0] = '\0';
    LogRing snap;
    uint8_t *snapbuf = nullptr;
    if (!ensure_init() || !snapshot(&snap, &snapbuf)) {
        return 0;
    }
    char *work = static_cast<char *>(alloc_prefer_psram(kTextCap + kLineCap));
    if (work == nullptr) {
        free(snapbuf);
        return 0;
    }
    char *text = work;
    char *line = work + kTextCap;
    LogRecord rec;

    /* Pass 1: total length, to know how many of the oldest lines to skip. */
    size_t total = 0;
    LogRing::Cursor c = snap.begin();
    while (snap.next(&c, &rec, text, kTextCap)) {
        total += format_record(line, kLineCap, rec);
    }
    /* Pass 2: skip the oldest lines until the rest fits, then copy. */
    size_t pos = 0;
    c = snap.begin();
    while (snap.next(&c, &rec, text, kTextCap)) {
        size_t n = format_record(line, kLineCap, rec);
        if (total > size - 1) {
            total -= n;
            continue;
        }
        if (pos + n > size - 1) {
            break;  /* should not happen; be safe */
        }
        memcpy(buf + pos, line, n);
        pos += n;
    }
    buf[pos] = '\0';
    free(work);
    free(snapbuf);
    return pos;
}

extern "C" void syslog_get_stats(syslog_stats_t *out)
{
    if (out == nullptr) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->lines = s_lines.load();
    out->sent = s_sent.load();
    out->replayed = s_replayed.load();
    out->not_replayed = s_not_replayed.load();
    out->dropped = s_dropped.load();
    out->busy = s_busy.load();
    out->send_errors = s_send_errors.load();
    out->send_retries = s_send_retries.load();
    out->send_stalls = s_send_stalls.load();
    out->socket_errors = s_socket_errors.load();
    out->resolve_errors = s_resolve_errors.load();
    out->rate_limited = s_rate_limited.load();
    out->ring_level = s_ring_level.load();
    if (ensure_init()) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        out->live = s_live;
        out->ring_count = s_ring.count();
        out->ring_used = (uint32_t)s_ring.used();
        xSemaphoreGive(s_mutex);
    }
}

extern "C" void register_syslog_uri(httpd_handle_t server)
{
    httpd_uri_t uri = {};
    uri.uri = "/api/v1/log/recent";
    uri.method = HTTP_GET;
    uri.handler = APPLY_BASIC_AUTH_FILTER(recent_handler);
    uri.user_ctx = nullptr;
    if (httpd_register_uri_handler(server, &uri) != ESP_OK) {
        ESP_LOGE(TAG, "Cannot register /api/v1/log/recent (raise max_uri_handlers?)");
    }

    httpd_uri_t stats = {};
    stats.uri = "/api/v1/log/stats";
    stats.method = HTTP_GET;
    stats.handler = APPLY_BASIC_AUTH_FILTER(stats_handler);
    stats.user_ctx = nullptr;
    if (httpd_register_uri_handler(server, &stats) != ESP_OK) {
        ESP_LOGE(TAG, "Cannot register /api/v1/log/stats (raise max_uri_handlers?)");
    }
}
