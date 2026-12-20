#pragma once

/* Pure formatting helpers for the syslog sender. No ESP-IDF dependencies, so they are unit
 * tested on the host (test/host/). */

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "syslog_config.h"

namespace syslogfmt {

/* Wall clock values at or above this (2023-11-14) count as "time is set". */
constexpr int64_t kTimeValidAfter = 1700000000;

/* Syslog severity for an esp_log_level_t value (1=error .. 5=verbose). */
int severity_for_level(int level);

/* PRI value = facility * 8 + severity. */
int pri(int facility, int level);

/* Largest n <= max such that s[0..n) does not end in the middle of a UTF-8 sequence. Looks back
 * at most 3 bytes; if there is no lead byte that close (invalid UTF-8), returns max. */
size_t utf8_safe_len(const char *s, size_t len, size_t max);

/* Copy at most len bytes of src to dst (capacity cap, always NUL terminated when cap > 0),
 * replacing control characters (< 0x20 and 0x7F) with spaces and never cutting a UTF-8
 * sequence. Returns the number of bytes written (excluding NUL). */
size_t copy_clean(char *dst, size_t cap, const char *src, size_t len);

/* Copy a header token (hostname, tag) keeping only [A-Za-z0-9._/-]; anything else becomes '_'.
 * At most maxlen bytes. Empty input gives fallback. Returns bytes written. */
size_t copy_token(char *dst, size_t cap, const char *src, size_t len, size_t maxlen,
                  const char *fallback);

struct Line {
    int level;             /* esp_log_level_t value */
    int facility;          /* 16..23 */
    const char *hostname;  /* may be NULL or empty */
    const char *tag;       /* may be NULL or empty */
    size_t tag_len;
    const char *msg;
    size_t msg_len;
    bool have_time;        /* if false, no timestamp is sent ("-" in RFC 5424) */
    int64_t unix_ms;       /* UTC milliseconds since 1970 */
    bool replayed;         /* line was logged before the network was up; prefixed "(replayed) " */
};

/* Format one syslog packet into out (capacity cap). The result is at most
 * min(cap - 1, SYSLOG_MAX_PACKET) bytes, NUL terminated, truncated in the message part on a
 * UTF-8 boundary. RFC 3164 uses local time (localtime_r, honours TZ); RFC 5424 uses UTC.
 * Without a time, RFC 3164 sends "<PRI>TAG: msg" (no timestamp and no hostname, like Tasmota) and
 * RFC 5424 sends "-" for the timestamp. An empty hostname is "-" (NILVALUE) in RFC 5424. An
 * empty message leaves no trailing space after the RFC 5424 structured data.
 * Returns the packet length (excluding NUL). */
size_t format_packet(char *out, size_t cap, int format, const Line &line);

/* Human-readable line in the upstream log file style:
 * "[0d00h01m23s] 2026-12-21T08:30:00\t<INF>\t[TAG] message\n" (local time). If have_time is
 * false the time field is left empty, like upstream before SNTP. Returns bytes written
 * (excluding NUL), truncated to cap - 1. */
size_t format_text_line(char *out, size_t cap, int level, int64_t uptime_ms, bool have_time,
                        int64_t unix_ms, const char *tag, size_t tag_len, const char *msg,
                        size_t msg_len);

}  // namespace syslogfmt
