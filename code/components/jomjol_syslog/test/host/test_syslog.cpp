// Host tests for syslog_format.cpp and log_ring.cpp.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <string>
#include <vector>

#include "log_ring.h"
#include "syslog_config.h"
#include "syslog_format.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        g_checks++;                                                              \
        if (!(cond)) {                                                           \
            g_failures++;                                                        \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

#define CHECK_STR(a, b)                                                                  \
    do {                                                                                 \
        g_checks++;                                                                      \
        std::string _a = (a), _b = (b);                                                  \
        if (_a != _b) {                                                                  \
            g_failures++;                                                                \
            fprintf(stderr, "%s:%d: expected\n  [%s]\ngot\n  [%s]\n", __FILE__, __LINE__, \
                    _b.c_str(), _a.c_str());                                             \
        }                                                                                \
    } while (0)

static bool valid_utf8(const char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (len == 0 || i + len > n) {
            return false;
        }
        for (size_t k = 1; k < len; k++) {
            if ((((unsigned char)s[i + k]) & 0xC0) != 0x80) {
                return false;
            }
        }
        i += len;
    }
    return true;
}

static syslogfmt::Line make_line(const char *tag, const char *msg)
{
    syslogfmt::Line l;
    l.level = 3;
    l.facility = 16;
    l.hostname = "esp32cam-elec";
    l.tag = tag;
    l.tag_len = tag ? strlen(tag) : 0;
    l.msg = msg;
    l.msg_len = msg ? strlen(msg) : 0;
    l.have_time = true;
    l.unix_ms = 1766266200123LL;  // 2025-12-20T21:30:00.123Z
    l.replayed = false;
    return l;
}

static void test_pri()
{
    using namespace syslogfmt;
    CHECK(severity_for_level(1) == 3);
    CHECK(severity_for_level(2) == 4);
    CHECK(severity_for_level(3) == 6);
    CHECK(severity_for_level(4) == 7);
    CHECK(severity_for_level(5) == 7);
    CHECK(pri(16, 1) == 131);
    CHECK(pri(16, 3) == 134);
    CHECK(pri(23, 4) == 191);
    CHECK(pri(99, 3) == 134);  // invalid facility -> local0
}

static void test_3164()
{
    char out[SYSLOG_MAX_PACKET + 1];
    syslogfmt::Line l = make_line("MAIN", "Hello world");
    size_t n = syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC3164, l);
    CHECK_STR(out, "<134>Dec 20 21:30:00 esp32cam-elec MAIN: Hello world");
    CHECK(n == strlen(out));

    // Single-digit day is space padded.
    l.unix_ms = 1764633600000LL;  // 2025-12-02T00:00:00Z
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC3164, l);
    CHECK_STR(out, "<134>Dec  2 00:00:00 esp32cam-elec MAIN: Hello world");

    // Local time honours TZ (Adelaide, +10:30 in summer).
    setenv("TZ", "ACST-9:30ACDT,M10.1.0,M4.1.0/3", 1);
    tzset();
    l.unix_ms = 1766266200123LL;
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC3164, l);
    CHECK_STR(out, "<134>Dec 21 08:00:00 esp32cam-elec MAIN: Hello world");
    setenv("TZ", "UTC", 1);
    tzset();

    // No time: Tasmota-style header without timestamp.
    l.have_time = false;
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC3164, l);
    CHECK_STR(out, "<134>esp32cam-elec MAIN: Hello world");

    // Replayed, error level, tag sanitising, empty hostname.
    l = make_line("WIFI CONNECT", "lost\r\nlink\tx");
    l.level = 1;
    l.replayed = true;
    l.hostname = "";
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC3164, l);
    CHECK_STR(out, "<131>Dec 20 21:30:00 aiote WIFI_CONNECT: (replayed) lost  link x");

    // Empty tag and NULL hostname use the fallback.
    l = make_line("", "m");
    l.hostname = nullptr;
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC3164, l);
    CHECK_STR(out, "<134>Dec 20 21:30:00 aiote aiote: m");

    // Long tag is cut to 32 chars.
    std::string tag(40, 'T');
    l = make_line(tag.c_str(), "m");
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC3164, l);
    CHECK_STR(out, "<134>Dec 20 21:30:00 esp32cam-elec " + std::string(32, 'T') + ": m");
}

static void test_5424()
{
    char out[SYSLOG_MAX_PACKET + 1];
    syslogfmt::Line l = make_line("MAIN", "Hello world");
    l.facility = 23;
    l.level = 4;
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC5424, l);
    CHECK_STR(out, "<191>1 2025-12-20T21:30:00.123Z esp32cam-elec MAIN - - - Hello world");

    l.have_time = false;
    l.replayed = true;
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC5424, l);
    CHECK_STR(out, "<191>1 - esp32cam-elec MAIN - - - (replayed) Hello world");

    // Pre-1970 / negative ms does not produce a negative millisecond field.
    l = make_line("T", "x");
    l.unix_ms = -1;
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC5424, l);
    CHECK_STR(out, "<134>1 1969-12-31T23:59:59.999Z esp32cam-elec T - - - x");
}

static void test_truncation()
{
    char out[SYSLOG_MAX_PACKET + 64];
    // 2-byte characters: the cut must not split one.
    std::string msg;
    for (int i = 0; i < 700; i++) {
        msg += "\xC3\xA9";  // é
    }
    for (int fmt : {SYSLOG_FORMAT_RFC3164, SYSLOG_FORMAT_RFC5424}) {
        for (int shift = 0; shift < 4; shift++) {
            std::string tag = std::string("T") + std::string(shift, 'x');
            syslogfmt::Line l = make_line(tag.c_str(), msg.c_str());
            size_t n = syslogfmt::format_packet(out, sizeof(out), fmt, l);
            CHECK(n <= SYSLOG_MAX_PACKET);
            CHECK(n >= SYSLOG_MAX_PACKET - 1);
            CHECK(n == strlen(out));
            CHECK(valid_utf8(out, n));
        }
    }
    // 4-byte characters.
    msg.clear();
    for (int i = 0; i < 400; i++) {
        msg += "\xF0\x9F\x93\xB7";  // camera emoji
    }
    for (int shift = 0; shift < 5; shift++) {
        std::string tag = std::string("T") + std::string(shift, 'x');
        syslogfmt::Line l = make_line(tag.c_str(), msg.c_str());
        size_t n = syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC3164, l);
        CHECK(n <= SYSLOG_MAX_PACKET && n > SYSLOG_MAX_PACKET - 4);
        CHECK(valid_utf8(out, n));
    }
    // Small output buffers never overflow (ASan checks) and stay terminated.
    syslogfmt::Line l = make_line("MAIN", "Hello world");
    for (size_t cap = 0; cap < 80; cap++) {
        std::vector<char> b(cap + 1, 'Z');
        size_t n = syslogfmt::format_packet(b.data(), cap, SYSLOG_FORMAT_RFC5424, l);
        CHECK(b[cap] == 'Z');
        if (cap > 0) {
            CHECK(n < cap);
            CHECK(b[n] == '\0');
        }
    }
    // utf8_safe_len basics
    CHECK(syslogfmt::utf8_safe_len("abc", 3, 10) == 3);
    CHECK(syslogfmt::utf8_safe_len("a\xC3\xA9", 3, 2) == 1);
    CHECK(syslogfmt::utf8_safe_len("a\xC3\xA9z", 4, 3) == 3);
    CHECK(syslogfmt::utf8_safe_len("\xC3\xA9", 2, 0) == 0);
}

static void test_text_line()
{
    char out[256];
    size_t n = syslogfmt::format_text_line(out, sizeof(out), 2, 90061000, true, 1766266200123LL,
                                           "MAIN", 4, "hi\nthere", 8);
    CHECK_STR(out, "[1d01h01m01s] 2025-12-20T21:30:00\t<WRN>\t[MAIN] hi there\n");
    CHECK(n == strlen(out));
    syslogfmt::format_text_line(out, sizeof(out), 1, 0, false, 0, "", 0, "x", 1);
    CHECK_STR(out, "[0d00h00m00s] \t<ERR>\tx\n");
    // Truncated line still ends in newline.
    std::string big(500, 'a');
    n = syslogfmt::format_text_line(out, 64, 3, 0, true, 0, "T", 1, big.c_str(), big.size());
    CHECK(n == 63);
    CHECK(out[62] == '\n');
    CHECK(out[63] == '\0');
}

static void test_config()
{
    syslog_config_t c;
    char err[96];
    syslog_config_defaults(&c);
    CHECK(!c.enabled && c.port == 514 && c.level == 3 && c.format == SYSLOG_FORMAT_RFC3164 &&
          c.facility == 16 && c.host[0] == '\0');

    CHECK(syslog_config_set(&c, "Enabled", "true", err, sizeof(err)) == SYSLOG_CFG_OK && c.enabled);
    CHECK(syslog_config_set(&c, "ENABLED", " false ", err, sizeof(err)) == SYSLOG_CFG_OK && !c.enabled);
    CHECK(syslog_config_set(&c, "enabled", "maybe", err, sizeof(err)) == SYSLOG_CFG_INVALID);
    CHECK(strlen(err) > 0);

    CHECK(syslog_config_set(&c, "Host", "\"192.168.1.10\"", err, sizeof(err)) == SYSLOG_CFG_OK);
    CHECK_STR(c.host, "192.168.1.10");
    CHECK(syslog_config_set(&c, "Host", "syslog.home.arpa", err, sizeof(err)) == SYSLOG_CFG_OK);
    CHECK_STR(c.host, "syslog.home.arpa");
    CHECK(syslog_config_set(&c, "Host", "bad host", err, sizeof(err)) == SYSLOG_CFG_INVALID);
    CHECK_STR(c.host, "syslog.home.arpa");
    std::string longhost(64, 'h');
    CHECK(syslog_config_set(&c, "Host", longhost.c_str(), err, sizeof(err)) == SYSLOG_CFG_INVALID);
    std::string maxhost(63, 'h');
    CHECK(syslog_config_set(&c, "Host", maxhost.c_str(), err, sizeof(err)) == SYSLOG_CFG_OK);
    CHECK(syslog_config_set(&c, "Host", "", err, sizeof(err)) == SYSLOG_CFG_OK && c.host[0] == '\0');

    CHECK(syslog_config_set(&c, "Port", "1514", err, sizeof(err)) == SYSLOG_CFG_OK && c.port == 1514);
    CHECK(syslog_config_set(&c, "Port", "0", err, sizeof(err)) == SYSLOG_CFG_INVALID && c.port == 1514);
    CHECK(syslog_config_set(&c, "Port", "65536", err, sizeof(err)) == SYSLOG_CFG_INVALID);
    CHECK(syslog_config_set(&c, "Port", "-1", err, sizeof(err)) == SYSLOG_CFG_INVALID);
    CHECK(syslog_config_set(&c, "Port", "12a", err, sizeof(err)) == SYSLOG_CFG_INVALID);
    CHECK(syslog_config_set(&c, "Port", "99999999999999999999", err, sizeof(err)) == SYSLOG_CFG_INVALID);

    CHECK(syslog_config_set(&c, "Level", "4", err, sizeof(err)) == SYSLOG_CFG_OK && c.level == 4);
    CHECK(syslog_config_set(&c, "Level", "0", err, sizeof(err)) == SYSLOG_CFG_OK && c.level == 1);
    CHECK(syslog_config_set(&c, "Level", "5", err, sizeof(err)) == SYSLOG_CFG_INVALID && c.level == 1);

    CHECK(syslog_config_set(&c, "Format", "5424", err, sizeof(err)) == SYSLOG_CFG_OK &&
          c.format == SYSLOG_FORMAT_RFC5424);
    CHECK(syslog_config_set(&c, "Format", "rfc3164", err, sizeof(err)) == SYSLOG_CFG_OK &&
          c.format == SYSLOG_FORMAT_RFC3164);
    CHECK(syslog_config_set(&c, "Format", "json", err, sizeof(err)) == SYSLOG_CFG_INVALID);

    CHECK(syslog_config_set(&c, "Facility", "23", err, sizeof(err)) == SYSLOG_CFG_OK && c.facility == 23);
    CHECK(syslog_config_set(&c, "Facility", "local3", err, sizeof(err)) == SYSLOG_CFG_OK && c.facility == 19);
    CHECK(syslog_config_set(&c, "Facility", "15", err, sizeof(err)) == SYSLOG_CFG_INVALID && c.facility == 19);
    CHECK(syslog_config_set(&c, "Facility", "local8", err, sizeof(err)) == SYSLOG_CFG_INVALID);

    CHECK(syslog_config_set(&c, "Hostname", "x", err, sizeof(err)) == SYSLOG_CFG_UNKNOWN_KEY);
    CHECK(syslog_config_set(&c, "Port", nullptr, err, sizeof(err)) == SYSLOG_CFG_INVALID);
    CHECK(syslog_config_set(&c, "Port", "1", nullptr, 0) == SYSLOG_CFG_OK);
}

static void test_ring()
{
    const size_t cap = 4096;
    std::vector<uint8_t> buf(cap);
    LogRing r;
    CHECK(!r.init(buf.data(), 100));  // too small
    CHECK(r.init(buf.data(), cap));
    CHECK(r.count() == 0 && r.next_seq() == 1 && r.oldest_seq() == 1);

    char text[LogRing::kMaxTag + LogRing::kMaxMsg];
    LogRecord rec;
    CHECK(!r.read(1, &rec, text, sizeof(text)));

    uint32_t s1 = r.append(3, true, 1000, 5, "MAIN", 4, "first", 5);
    uint32_t s2 = r.append(1, false, 2000, 6, nullptr, 0, "second", 6);
    CHECK(s1 == 1 && s2 == 2 && r.count() == 2);
    CHECK(r.read(1, &rec, text, sizeof(text)));
    CHECK(rec.seq == 1 && rec.level == 3 && rec.time_valid && rec.unix_ms == 1000 && rec.uptime_ms == 5);
    CHECK_STR(std::string(rec.tag, rec.tag_len), "MAIN");
    CHECK_STR(std::string(rec.msg, rec.msg_len), "first");
    CHECK(r.read(2, &rec, text, sizeof(text)));
    CHECK(!rec.time_valid && rec.tag_len == 0);
    CHECK_STR(std::string(rec.msg, rec.msg_len), "second");
    CHECK(!r.read(3, &rec, text, sizeof(text)));
    CHECK(!r.read(0, &rec, text, sizeof(text)));

    // Fill well past capacity: old records evicted, newest kept, data intact across the wrap.
    for (int i = 0; i < 1000; i++) {
        std::string m = "line " + std::to_string(i) + std::string(i % 37, '.');
        r.append(3, true, i, i, "T", 1, m.c_str(), m.size());
        CHECK(r.used() <= cap);
    }
    CHECK(r.next_seq() == 1003);
    CHECK(r.count() > 10);
    uint32_t expect = r.oldest_seq();
    LogRing::Cursor c = r.begin();
    size_t seen = 0;
    while (r.next(&c, &rec, text, sizeof(text))) {
        CHECK(rec.seq == expect);
        int i = (int)rec.seq - 3;
        std::string m = "line " + std::to_string(i) + std::string(i % 37, '.');
        CHECK_STR(std::string(rec.msg, rec.msg_len), m);
        expect++;
        seen++;
    }
    CHECK(seen == r.count());
    CHECK(expect == r.next_seq());
    CHECK(!r.read(r.oldest_seq() - 1, &rec, text, sizeof(text)));
    CHECK(r.read(r.next_seq() - 1, &rec, text, sizeof(text)));

    // Oversized message and tag are cut on UTF-8 boundaries.
    std::string big;
    for (int i = 0; i < 600; i++) {
        big += "\xC3\xA9";
    }
    std::string bigtag = "abcdefghijklmnopqrstuvwxyz01234\xC3\xA9";  // 33 bytes
    uint32_t s = r.append(4, true, 0, 0, bigtag.c_str(), bigtag.size(), big.c_str(), big.size());
    CHECK(r.read(s, &rec, text, sizeof(text)));
    CHECK(rec.msg_len == LogRing::kMaxMsg);
    CHECK(rec.tag_len == 31);
    CHECK(valid_utf8(rec.msg, rec.msg_len));

    // Text buffer too small -> read fails rather than overflowing.
    char small[8];
    CHECK(!r.read(s, &rec, small, sizeof(small)));

    // Snapshot is independent of the original.
    std::vector<uint8_t> snapbuf(cap);
    LogRing snap;
    CHECK(!r.snapshot_to(&snap, snapbuf.data(), cap - 1));
    CHECK(r.snapshot_to(&snap, snapbuf.data(), cap));
    uint32_t n_before = snap.next_seq();
    r.append(3, true, 0, 0, "X", 1, "after", 5);
    CHECK(snap.next_seq() == n_before);
    CHECK(snap.read(s, &rec, text, sizeof(text)) && rec.msg_len == LogRing::kMaxMsg);

    // A ring holding only maximum-size records keeps working.
    std::vector<uint8_t> b2(LogRing::kMaxRecord);
    LogRing r2;
    CHECK(r2.init(b2.data(), b2.size()));
    std::string maxmsg(LogRing::kMaxMsg, 'm');
    std::string maxtag(LogRing::kMaxTag, 't');
    for (int i = 0; i < 5; i++) {
        uint32_t q = r2.append(3, true, 0, 0, maxtag.c_str(), maxtag.size(), maxmsg.c_str(), maxmsg.size());
        CHECK(r2.count() == 1);
        CHECK(r2.read(q, &rec, text, sizeof(text)) && rec.msg_len == LogRing::kMaxMsg);
    }
}

int main()
{
    setenv("TZ", "UTC", 1);
    tzset();
    test_pri();
    test_3164();
    test_5424();
    test_truncation();
    test_text_line();
    test_config();
    test_ring();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
