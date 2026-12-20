#include "syslog_format.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---------------------------------------------------------------------------------------------
 * Configuration ([Syslog] section of config.ini)
 * ------------------------------------------------------------------------------------------- */

namespace {

void set_err(char *err, size_t errlen, const char *text)
{
    if (err != nullptr && errlen > 0) {
        snprintf(err, errlen, "%s", text);
    }
}

/* Trim spaces/tabs/CR/LF and one pair of surrounding double quotes into buf. */
bool clean_value(const char *in, char *buf, size_t cap)
{
    if (in == nullptr || cap == 0) {
        return false;
    }
    const char *b = in;
    while (*b == ' ' || *b == '\t' || *b == '\r' || *b == '\n') {
        b++;
    }
    size_t n = strlen(b);
    while (n > 0 && (b[n - 1] == ' ' || b[n - 1] == '\t' || b[n - 1] == '\r' || b[n - 1] == '\n')) {
        n--;
    }
    if (n >= 2 && b[0] == '"' && b[n - 1] == '"') {
        b++;
        n -= 2;
    }
    if (n >= cap) {
        return false;
    }
    memcpy(buf, b, n);
    buf[n] = '\0';
    return true;
}

/* Strict non-negative decimal integer. */
bool parse_uint(const char *s, long *out)
{
    if (s == nullptr || *s == '\0') {
        return false;
    }
    long v = 0;
    for (const char *p = s; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        v = v * 10 + (*p - '0');
        if (v > 1000000) {
            return false;
        }
    }
    *out = v;
    return true;
}

bool parse_bool(const char *s, bool *out)
{
    static const char *const yes[] = {"true", "1", "yes", "on", "enabled"};
    static const char *const no[] = {"false", "0", "no", "off", "disabled"};
    for (const char *y : yes) {
        if (strcasecmp(s, y) == 0) {
            *out = true;
            return true;
        }
    }
    for (const char *n : no) {
        if (strcasecmp(s, n) == 0) {
            *out = false;
            return true;
        }
    }
    return false;
}

bool valid_host(const char *s)
{
    for (const char *p = s; *p != '\0'; p++) {
        if (!(isalnum((unsigned char)*p) || *p == '.' || *p == '-' || *p == '_')) {
            return false;
        }
    }
    return true;
}

}  // namespace

extern "C" void syslog_config_defaults(syslog_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->enabled = false;
    cfg->port = SYSLOG_DEFAULT_PORT;
    cfg->level = SYSLOG_DEFAULT_LEVEL;
    cfg->format = SYSLOG_FORMAT_RFC3164;
    cfg->facility = SYSLOG_DEFAULT_FACILITY;
}

extern "C" syslog_cfg_result_t syslog_config_set(syslog_config_t *cfg, const char *key,
                                                 const char *value, char *err, size_t errlen)
{
    char v[SYSLOG_HOST_MAX + 8];
    set_err(err, errlen, "");

    if (cfg == nullptr || key == nullptr) {
        return SYSLOG_CFG_UNKNOWN_KEY;
    }

    bool known = strcasecmp(key, "Enabled") == 0 || strcasecmp(key, "Host") == 0 ||
                 strcasecmp(key, "Port") == 0 || strcasecmp(key, "Level") == 0 ||
                 strcasecmp(key, "Format") == 0 || strcasecmp(key, "Facility") == 0;
    if (!known) {
        return SYSLOG_CFG_UNKNOWN_KEY;
    }

    if (!clean_value(value, v, sizeof(v))) {
        set_err(err, errlen, "value missing or too long");
        return SYSLOG_CFG_INVALID;
    }

    if (strcasecmp(key, "Enabled") == 0) {
        bool b;
        if (!parse_bool(v, &b)) {
            set_err(err, errlen, "Enabled must be true or false");
            return SYSLOG_CFG_INVALID;
        }
        cfg->enabled = b;
        return SYSLOG_CFG_OK;
    }

    if (strcasecmp(key, "Host") == 0) {
        if (strlen(v) >= SYSLOG_HOST_MAX || !valid_host(v)) {
            set_err(err, errlen, "Host must be a host name or IPv4 address (max 63 chars)");
            return SYSLOG_CFG_INVALID;
        }
        memcpy(cfg->host, v, strlen(v) + 1);  /* length checked above */
        return SYSLOG_CFG_OK;
    }

    if (strcasecmp(key, "Port") == 0) {
        long p;
        if (!parse_uint(v, &p) || p < 1 || p > 65535) {
            set_err(err, errlen, "Port must be 1..65535");
            return SYSLOG_CFG_INVALID;
        }
        cfg->port = (uint16_t)p;
        return SYSLOG_CFG_OK;
    }

    if (strcasecmp(key, "Level") == 0) {
        long l;
        if (!parse_uint(v, &l) || l > 4) {
            set_err(err, errlen, "Level must be 1 (error) .. 4 (debug)");
            return SYSLOG_CFG_INVALID;
        }
        cfg->level = (uint8_t)(l == 0 ? 1 : l);  /* upstream LogLevel treats 0 like 1 */
        return SYSLOG_CFG_OK;
    }

    if (strcasecmp(key, "Format") == 0) {
        if (strcasecmp(v, "3164") == 0 || strcasecmp(v, "RFC3164") == 0) {
            cfg->format = SYSLOG_FORMAT_RFC3164;
        }
        else if (strcasecmp(v, "5424") == 0 || strcasecmp(v, "RFC5424") == 0) {
            cfg->format = SYSLOG_FORMAT_RFC5424;
        }
        else {
            set_err(err, errlen, "Format must be 3164 or 5424");
            return SYSLOG_CFG_INVALID;
        }
        return SYSLOG_CFG_OK;
    }

    /* Facility */
    long f = -1;
    if (strncasecmp(v, "local", 5) == 0 && v[5] >= '0' && v[5] <= '7' && v[6] == '\0') {
        f = 16 + (v[5] - '0');
    }
    else if (!parse_uint(v, &f)) {
        f = -1;
    }
    if (f < 16 || f > 23) {
        set_err(err, errlen, "Facility must be 16..23 (local0..local7)");
        return SYSLOG_CFG_INVALID;
    }
    cfg->facility = (uint8_t)f;
    return SYSLOG_CFG_OK;
}

/* ---------------------------------------------------------------------------------------------
 * Formatting
 * ------------------------------------------------------------------------------------------- */

namespace syslogfmt {

int severity_for_level(int level)
{
    switch (level) {
        case 1: return 3;   /* ESP_LOG_ERROR -> err */
        case 2: return 4;   /* ESP_LOG_WARN -> warning */
        case 3: return 6;   /* ESP_LOG_INFO -> informational */
        default: return 7;  /* debug, verbose */
    }
}

int pri(int facility, int level)
{
    if (facility < 0 || facility > 23) {
        facility = SYSLOG_DEFAULT_FACILITY;
    }
    return facility * 8 + severity_for_level(level);
}

size_t utf8_safe_len(const char *s, size_t len, size_t max)
{
    if (len <= max) {
        return len;
    }
    /* s[max] is the first byte left out. If it continues a sequence, cut before that sequence's
     * lead byte, which is at most 3 bytes back (UTF-8 sequences are at most 4 bytes). If there is
     * no lead byte that close, the input is not valid UTF-8 there: cut at max. */
    for (size_t back = 0; back <= 3 && back <= max; back++) {
        size_t k = max - back;
        if ((((unsigned char)s[k]) & 0xC0) != 0x80) {
            return k;
        }
    }
    return max;
}

size_t copy_clean(char *dst, size_t cap, const char *src, size_t len)
{
    if (cap == 0) {
        return 0;
    }
    if (src == nullptr) {
        len = 0;
    }
    size_t n = utf8_safe_len(src, len, cap - 1);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)src[i];
        dst[i] = (c < 0x20 || c == 0x7F) ? ' ' : (char)c;
    }
    dst[n] = '\0';
    return n;
}

size_t copy_token(char *dst, size_t cap, const char *src, size_t len, size_t maxlen,
                  const char *fallback)
{
    if (cap == 0) {
        return 0;
    }
    if (src == nullptr || len == 0) {
        src = fallback;
        len = strlen(fallback);
    }
    size_t n = len;
    if (n > maxlen) {
        n = maxlen;
    }
    if (n > cap - 1) {
        n = cap - 1;
    }
    for (size_t i = 0; i < n; i++) {
        char c = src[i];
        bool ok = isalnum((unsigned char)c) || c == '.' || c == '_' || c == '-' || c == '/';
        dst[i] = ok ? c : '_';
    }
    dst[n] = '\0';
    return n;
}

namespace {

const char *const kMonths[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

const char *level_text(int level)
{
    switch (level) {
        case 1: return "ERR";
        case 2: return "WRN";
        case 3: return "INF";
        case 4: return "DBG";
        case 5: return "VER";
        default: return "NONE";
    }
}

/* Append printf output at *pos without overflowing; returns false if it did not fit. */
bool append(char *out, size_t lim, size_t *pos, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

bool append(char *out, size_t lim, size_t *pos, const char *fmt, ...)
{
    if (*pos >= lim) {
        return false;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *pos, lim + 1 - *pos, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n > lim - *pos) {
        out[*pos] = '\0';  /* drop the partial piece */
        return false;
    }
    *pos += (size_t)n;
    return true;
}

}  // namespace

size_t format_packet(char *out, size_t cap, int format, const Line &line)
{
    if (cap == 0) {
        return 0;
    }
    out[0] = '\0';
    size_t lim = cap - 1;  /* max bytes before the NUL */
    if (lim > SYSLOG_MAX_PACKET) {
        lim = SYSLOG_MAX_PACKET;
    }

    char host[64];
    char tag[49];
    const char *h = line.hostname != nullptr ? line.hostname : "";
    /* RFC 5424 has a NILVALUE for an unknown hostname; RFC 3164 needs a word there. */
    copy_token(host, sizeof(host), h, strlen(h), 63,
               format == SYSLOG_FORMAT_RFC5424 ? "-" : "aiote");
    bool have_msg = line.replayed || (line.msg != nullptr && line.msg_len > 0);

    size_t pos = 0;
    bool ok = true;
    int p = pri(line.facility, line.level);

    if (format == SYSLOG_FORMAT_RFC5424) {
        copy_token(tag, sizeof(tag), line.tag, line.tag_len, 48, "aiote");
        ok = append(out, lim, &pos, "<%d>1 ", p);
        if (ok && line.have_time) {
            time_t secs = (time_t)(line.unix_ms / 1000);
            int ms = (int)(line.unix_ms % 1000);
            if (ms < 0) {
                ms += 1000;
                secs -= 1;
            }
            struct tm tm;
            gmtime_r(&secs, &tm);
            ok = append(out, lim, &pos, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ ", tm.tm_year + 1900,
                        tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ms);
        }
        else if (ok) {
            ok = append(out, lim, &pos, "- ");
        }
        if (ok) {
            /* HOSTNAME APP-NAME PROCID MSGID STRUCTURED-DATA [SP MSG] */
            ok = append(out, lim, &pos, "%s %s - - -%s", host, tag, have_msg ? " " : "");
        }
    }
    else {
        copy_token(tag, sizeof(tag), line.tag, line.tag_len, 32, "aiote");
        ok = append(out, lim, &pos, "<%d>", p);
        if (ok && line.have_time) {
            time_t secs = (time_t)(line.unix_ms / 1000);
            struct tm tm;
            localtime_r(&secs, &tm);
            int mon = (tm.tm_mon >= 0 && tm.tm_mon < 12) ? tm.tm_mon : 0;
            ok = append(out, lim, &pos, "%s %2d %02d:%02d:%02d ", kMonths[mon], tm.tm_mday,
                        tm.tm_hour, tm.tm_min, tm.tm_sec);
        }
        if (ok && line.have_time) {
            ok = append(out, lim, &pos, "%s %s: ", host, tag);
        }
        else if (ok) {
            /* No timestamp: leave the hostname out too, like Tasmota. Receivers parse the first
             * word after PRI as the TAG when there is no timestamp, so "<PRI>host TAG: msg"
             * would show "host" as the tag. */
            ok = append(out, lim, &pos, "%s: ", tag);
        }
    }

    if (!ok) {
        /* Cannot happen with the token limits above unless cap is tiny. */
        out[pos] = '\0';
        return pos;
    }

    bool msg_empty = line.msg == nullptr || line.msg_len == 0;
    if (line.replayed) {
        if (!append(out, lim, &pos, msg_empty ? "(replayed)" : "(replayed) ")) {
            return pos;
        }
    }

    pos += copy_clean(out + pos, lim - pos + 1, line.msg, line.msg != nullptr ? line.msg_len : 0);
    return pos;
}

size_t format_text_line(char *out, size_t cap, int level, int64_t uptime_ms, bool have_time,
                        int64_t unix_ms, const char *tag, size_t tag_len, const char *msg,
                        size_t msg_len)
{
    if (cap < 2) {
        if (cap == 1) {
            out[0] = '\0';
        }
        return 0;
    }
    size_t lim = cap - 2;  /* leave room for '\n' and NUL */
    size_t pos = 0;
    out[0] = '\0';

    int64_t up = uptime_ms < 0 ? 0 : uptime_ms / 1000;
    long days = (long)(up / 86400);
    int hours = (int)((up % 86400) / 3600);
    int minutes = (int)((up % 3600) / 60);
    int seconds = (int)(up % 60);

    char when[24] = "";
    if (have_time) {
        time_t secs = (time_t)(unix_ms / 1000);
        struct tm tm;
        localtime_r(&secs, &tm);
        strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%S", &tm);
    }

    bool ok = append(out, lim, &pos, "[%ldd%02dh%02dm%02ds] %s\t<%s>\t", days, hours, minutes,
                     seconds, when, level_text(level));
    if (ok && tag != nullptr && tag_len > 0) {
        char t[40];
        copy_clean(t, sizeof(t), tag, tag_len);
        ok = append(out, lim, &pos, "[%s] ", t);
    }
    if (ok) {
        pos += copy_clean(out + pos, lim - pos + 1, msg, msg != nullptr ? msg_len : 0);
    }
    out[pos++] = '\n';
    out[pos] = '\0';
    return pos;
}

}  // namespace syslogfmt
