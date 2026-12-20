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

/* Apply a new configuration (thread safe, takes effect within about a second). */
void syslog_configure(const syslog_config_t *cfg);
void syslog_get_config(syslog_config_t *out);

/* Record one log line. level is an esp_log_level_t value (1=error .. 4=debug, 5=verbose).
 * Lines above the configured Level are ignored (both for the ring and the network). */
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
    uint32_t dropped;        /* unsent lines overwritten in the ring while live */
    uint32_t busy;           /* lines lost because the ring lock was busy */
    uint32_t send_errors;    /* sendto failures */
    uint32_t resolve_errors; /* host name lookups that failed */
    bool live;               /* sending now */
} syslog_stats_t;

void syslog_get_stats(syslog_stats_t *out);

/* Registers GET /api/v1/log/recent (text/plain, basic auth like the other handlers).
 * Uses one URI handler slot. */
void register_syslog_uri(httpd_handle_t server);

#ifdef __cplusplus
}
#endif
