#pragma once

/* Remote syslog (UDP) and an in-RAM ring of recent log lines.
 *
 * - syslog_log() never blocks: it stores the line in a RAM ring (about 16 KiB, PSRAM when
 *   available) and wakes a small sender task. If the ring overwrites lines the task has not
 *   sent yet, they are counted as dropped.
 * - The ring works with no network and no SD card; read it with syslog_copy_recent() or
 *   GET /api/v1/log/recent.
 * - Lines logged while the network is down (or before time is set) are kept in the ring; when
 *   the sender becomes ready it sends the most recent 32 of them, marked "(replayed)".
 * - The ring keeps lines up to the more verbose of the [Syslog] Level and the log file level
 *   ([Debug] LogLevel, see syslog_set_file_level()), whether or not sending is enabled; only lines
 *   at or above the [Syslog] Level are sent.
 * - At most SYSLOG_RATE_PER_S packets per second are sent (bursts of SYSLOG_RATE_BURST); lines
 *   over that are counted as dropped.
 * - A packet the network stack cannot take right now (sendto ENOMEM: ARP lookup pending, WiFi TX
 *   buffers full) is retried with a short backoff (send_retry.h); bursts pause 10 ms after every
 *   8 packets. If sends keep failing, the sender stops and replays the unsent lines later.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <esp_http_server.h>

#include "syslog_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SYSLOG_RING_BYTES (16 * 1024)
#define SYSLOG_REPLAY_LINES 32
#define SYSLOG_RATE_PER_S 50
#define SYSLOG_RATE_BURST 100

/* Allocate the ring and start the sender task. Call once, early in app_main, before other tasks
 * log; safe to call again. The other functions also initialise on first use, but a line logged
 * while another task is initialising is lost (counted as busy). Returns false if the ring could
 * not be allocated. */
bool syslog_init(void);

/* Apply a new configuration (thread safe, takes effect within about a second). Waits (bounded)
 * if another task is initialising. */
void syslog_configure(const syslog_config_t *cfg);
void syslog_get_config(syslog_config_t *out);

/* Tell the ring the log file level (esp_log_level_t, [Debug] LogLevel). Default 3 (INFO), like
 * ClassLogFile. Lines up to max(this, [Syslog] Level) are kept in the ring. */
void syslog_set_file_level(int level);

/* Record one log line. level is an esp_log_level_t value (1=error .. 4=debug, 5=verbose).
 * Lines above both the [Syslog] Level and the file level are ignored. */
void syslog_log(int level, const char *tag, const char *message);

/* Copy the ring as text lines (upstream log file style), oldest first. If buf is too small,
 * the oldest lines are left out. Always NUL terminates when size > 0. Returns bytes written
 * (excluding the NUL). */
size_t syslog_copy_recent(char *buf, size_t size);

typedef struct {
    uint32_t lines;          /* lines stored in the ring */
    uint32_t sent;           /* packets sent */
    uint32_t replayed;       /* of which replayed after (re)connecting */
    uint32_t not_replayed;   /* unsent lines older than the last 32 when the sender got ready */
    uint32_t dropped;        /* unsent records overwritten in the ring while live, plus
                                rate_limited */
    uint32_t rate_limited;   /* lines not sent because of the rate limit (also in dropped) */
    uint32_t busy;           /* lines lost because the ring lock was busy (or not ready) */
    uint32_t send_errors;    /* lines not sent because sendto failed for good (refused, too
                                big, or the line stalled the sender 3 times in a row) */
    uint32_t send_retries;   /* sendto attempts retried after a transient error (ENOMEM while
                                the ARP lookup is pending or the WiFi TX buffers are full) */
    uint32_t send_stalls;    /* times the sender stopped because sends kept failing (retries used
                                up, or no route); the unsent lines are replayed about 1 s later */
    uint32_t socket_errors;  /* times socket() failed (no lwIP socket free); no line is lost, the
                                sender tries again about 1 s later (not in send_errors) */
    uint32_t resolve_errors; /* host name lookups that failed */
    uint32_t ring_count;     /* lines in the ring now */
    uint32_t ring_used;      /* bytes of the ring in use */
    uint8_t ring_level;      /* lines up to this level are kept in the ring */
    bool live;               /* sending now */
} syslog_stats_t;

void syslog_get_stats(syslog_stats_t *out);

/* Registers GET /api/v1/log/recent (text/plain) and GET /api/v1/log/stats (JSON), with basic
 * auth like the other handlers. Uses two URI handler slots. */
void register_syslog_uri(httpd_handle_t server);

#ifdef __cplusplus
}
#endif
