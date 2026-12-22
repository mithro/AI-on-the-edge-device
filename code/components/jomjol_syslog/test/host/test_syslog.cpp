// Host tests for syslog_format.cpp, log_ring.cpp, rate_limit.h and send_retry.h.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <string>
#include <vector>

#include "log_ring.h"
#include "rate_limit.h"
#include "send_retry.h"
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

    // No time: Tasmota-style "<PRI>TAG: msg" without timestamp and hostname (receivers would
    // otherwise take the hostname as the tag).
    l.have_time = false;
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC3164, l);
    CHECK_STR(out, "<134>MAIN: Hello world");
    l.replayed = true;
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC3164, l);
    CHECK_STR(out, "<134>MAIN: (replayed) Hello world");
    l.tag = "";
    l.tag_len = 0;
    l.replayed = false;
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC3164, l);
    CHECK_STR(out, "<134>aiote: Hello world");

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

    // Empty or missing hostname is the NILVALUE "-".
    l = make_line("T", "x");
    l.hostname = "";
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC5424, l);
    CHECK_STR(out, "<134>1 2025-12-20T21:30:00.123Z - T - - - x");
    l.hostname = nullptr;
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC5424, l);
    CHECK_STR(out, "<134>1 2025-12-20T21:30:00.123Z - T - - - x");

    // Empty message: no trailing space after the structured data.
    l = make_line("T", "");
    size_t n = syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC5424, l);
    CHECK_STR(out, "<134>1 2025-12-20T21:30:00.123Z esp32cam-elec T - - -");
    CHECK(n == strlen(out));
    l.msg = nullptr;
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC5424, l);
    CHECK_STR(out, "<134>1 2025-12-20T21:30:00.123Z esp32cam-elec T - - -");
    l.msg = "";
    l.replayed = true;
    syslogfmt::format_packet(out, sizeof(out), SYSLOG_FORMAT_RFC5424, l);
    CHECK_STR(out, "<134>1 2025-12-20T21:30:00.123Z esp32cam-elec T - - - (replayed)");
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
    // 4-byte sequence cut after each of its bytes goes back to the lead byte (at most 3 back).
    const char *cam = "ab\xF0\x9F\x93\xB7z";  // 'a' 'b' U+1F4F7 'z'
    CHECK(syslogfmt::utf8_safe_len(cam, 7, 2) == 2);
    CHECK(syslogfmt::utf8_safe_len(cam, 7, 3) == 2);
    CHECK(syslogfmt::utf8_safe_len(cam, 7, 4) == 2);
    CHECK(syslogfmt::utf8_safe_len(cam, 7, 5) == 2);
    CHECK(syslogfmt::utf8_safe_len(cam, 7, 6) == 6);
    // Invalid input (a long run of continuation bytes): walk back at most 3, then cut at max.
    std::string cont(200, '\x80');
    CHECK(syslogfmt::utf8_safe_len(cont.c_str(), cont.size(), 100) == 100);
    std::string cont2 = "abc" + std::string(10, '\x80');
    CHECK(syslogfmt::utf8_safe_len(cont2.c_str(), cont2.size(), 5) == 2);  // 'c' is 3 back
    CHECK(syslogfmt::utf8_safe_len(cont2.c_str(), cont2.size(), 6) == 6);  // 4 back: give up
    CHECK(syslogfmt::utf8_safe_len(cont.c_str(), cont.size(), 2) == 2);   // near the start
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

static void test_seq()
{
    CHECK(seq_before(1, 2));
    CHECK(!seq_before(2, 1));
    CHECK(!seq_before(5, 5));
    CHECK(seq_before(0xFFFFFFF0u, 0x10u));   // across the 2^32 wrap
    CHECK(!seq_before(0x10u, 0xFFFFFFF0u));
    CHECK(seq_before(0, 0x7FFFFFFFu));
    CHECK(!seq_before(0, 0x80000000u));      // exactly half way: neither is before
    CHECK(!seq_before(0x80000000u, 0));
}

static std::string msg_of(const LogRecord &rec)
{
    return std::string(rec.msg, rec.msg_len);
}

static void test_cursor()
{
    const size_t cap = 2048;
    std::vector<uint8_t> buf(cap);
    char text[LogRing::kMaxTag + LogRing::kMaxMsg];
    LogRecord rec;

    // Start near the 2^32 wrap so the sequence numbers wrap during the test.
    for (uint32_t first : {1u, 0xFFFFFFF0u}) {
        LogRing r;
        CHECK(r.init(buf.data(), cap, first));
        CHECK(r.next_seq() == first);
        LogRing::Cursor c = r.end();
        CHECK(r.at_end(c));
        CHECK(!r.next(&c, &rec, text, sizeof(text)));

        // A cursor taken at the end follows new records without any seek.
        uint32_t s = r.append(3, true, 0, 0, "T", 1, "a", 1);
        CHECK(s == first);
        CHECK(r.next(&c, &rec, text, sizeof(text)) && rec.seq == first && msg_of(rec) == "a");
        CHECK(r.at_end(c));
        for (int i = 0; i < 20; i++) {
            std::string m = "m" + std::to_string(i);
            r.append(3, true, 0, 0, "T", 1, m.c_str(), m.size());
            CHECK(r.next(&c, &rec, text, sizeof(text)) && msg_of(rec) == m);
        }
        CHECK(r.at_end(c));

        // Let the ring evict past the cursor: next() resumes at the oldest record.
        uint32_t held = c.seq;
        for (int i = 0; i < 400; i++) {
            std::string m = "e" + std::to_string(i);
            r.append(3, true, 0, 0, "T", 1, m.c_str(), m.size());
        }
        CHECK(seq_before(held, r.oldest_seq()));
        uint32_t oldest = r.oldest_seq();
        CHECK(r.next(&c, &rec, text, sizeof(text)) && rec.seq == oldest);
        uint32_t expect = oldest + 1;
        while (r.next(&c, &rec, text, sizeof(text))) {
            CHECK(rec.seq == expect);
            expect++;
        }
        CHECK(expect == r.next_seq());

        // seek(): clamps old seqs to the oldest, future ones to the end, finds held ones.
        CHECK(r.seek(oldest - 5).seq == oldest);
        CHECK(r.at_end(r.seek(r.next_seq())));
        CHECK(r.at_end(r.seek(r.next_seq() + 7)));
        LogRing::Cursor m = r.seek(oldest + 3);
        CHECK(m.seq == oldest + 3);
        CHECK(r.next(&m, &rec, text, sizeof(text)) && rec.seq == oldest + 3);
        CHECK(r.read(oldest + 3, &rec, text, sizeof(text)) && rec.seq == oldest + 3);
    }
}

static void test_replay()
{
    const size_t cap = 8192;
    std::vector<uint8_t> buf(cap);
    char text[LogRing::kMaxTag + LogRing::kMaxMsg];
    LogRecord rec;
    uint32_t elig = 0, skipped = 0;

    for (uint32_t first : {1u, 0xFFFFFFE0u}) {
        LogRing r;
        CHECK(r.init(buf.data(), cap, first));
        // Empty ring.
        LogRing::Cursor c = r.replay_start(first, 32, 3, &elig, &skipped);
        CHECK(r.at_end(c) && elig == 0 && skipped == 0);

        // 10 info lines: all replayed.
        for (int i = 0; i < 10; i++) {
            r.append(3, true, 0, 0, "T", 1, "i", 1);
        }
        c = r.replay_start(first, 32, 3, &elig, &skipped);
        CHECK(c.seq == first && elig == 10 && skipped == 0);

        // 100 lines alternating debug/info: with Level 3 only info counts, and the last 32 info
        // lines are replayed; debug lines (kept for the log file level) are not counted.
        r.init(buf.data(), cap, first);
        for (int i = 0; i < 100; i++) {
            std::string m = std::to_string(i);
            r.append(i % 2 == 0 ? 4 : 3, true, 0, 0, "T", 1, m.c_str(), m.size());
        }
        c = r.replay_start(first, 32, 3, &elig, &skipped);
        CHECK(elig == 50 && skipped == 18);
        int sent = 0;
        int first_sent = -1;
        while (r.next(&c, &rec, text, sizeof(text))) {
            if (rec.level <= 3) {
                if (first_sent < 0) {
                    first_sent = atoi(msg_of(rec).c_str());
                }
                sent++;
            }
        }
        CHECK(sent == 32);
        CHECK(first_sent == 37);  // info lines are the odd ones: 37, 39, .., 99
        // With Level 4 everything counts.
        c = r.replay_start(first, 32, 4, &elig, &skipped);
        CHECK(elig == 100 && skipped == 68 && c.seq == first + 68);

        // A from inside the ring counts from there.
        c = r.replay_start(first + 90, 32, 4, &elig, &skipped);
        CHECK(c.seq == first + 90 && elig == 10 && skipped == 0);

        // Stale from values: older than the oldest record, or "after" next_seq (left over from
        // long ago, e.g. while syslog was disabled for 2^31 lines): counted from the oldest
        // record held, so not_replayed never counts lines that were never in the ring.
        for (int i = 0; i < 2000; i++) {
            r.append(3, true, 0, 0, "T", 1, "x", 1);
        }
        uint32_t oldest = r.oldest_seq();
        uint32_t held = r.count();
        c = r.replay_start(first, 32, 3, &elig, &skipped);
        CHECK(elig == held && skipped == held - 32 && c.seq == r.next_seq() - 32);
        c = r.replay_start(r.next_seq() + 5, 32, 3, &elig, &skipped);
        CHECK(elig == held && skipped == held - 32);
        c = r.replay_start(oldest - 0x80000000u, 32, 3, &elig, &skipped);
        CHECK(elig == held && skipped == held - 32);
        // Nothing unsent.
        c = r.replay_start(r.next_seq(), 32, 3, &elig, &skipped);
        CHECK(r.at_end(c) && elig == 0 && skipped == 0);
    }
}

static void test_rate_limit()
{
    syslogfmt::TokenBucket b(50, 100);
    int64_t t = 1000000;
    // A burst of 100 passes, the 101st does not.
    int ok = 0;
    for (int i = 0; i < 150; i++) {
        ok += b.take(t) ? 1 : 0;
    }
    CHECK(ok == 100);
    // 20 ms later: one more token (50/s).
    t += 20000;
    CHECK(b.take(t));
    CHECK(!b.take(t));
    // Many small steps do not lose time to rounding: 1 s in 1 ms steps gives 50 tokens.
    ok = 0;
    for (int i = 0; i < 1000; i++) {
        t += 1000;
        ok += b.take(t) ? 1 : 0;
        while (b.take(t)) {
            ok++;
        }
    }
    CHECK(ok == 50);
    // A long pause refills only up to the burst.
    t += 3600LL * 1000000;
    ok = 0;
    for (int i = 0; i < 300; i++) {
        ok += b.take(t) ? 1 : 0;
    }
    CHECK(ok == 100);
    // Sustained 1000 lines/s for 10 s: about 50/s get through.
    ok = 0;
    for (int i = 0; i < 10000; i++) {
        t += 1000;
        ok += b.take(t) ? 1 : 0;
    }
    CHECK(ok >= 499 && ok <= 501);
    // Time going backwards does not add tokens or crash.
    CHECK(!b.take(t - 5000000));
}

// ---- send_retry.h ----

// A model of what lwIP + the ESP32 WiFi driver do with a burst of UDP packets right after boot
// (ESP-IDF 5.3, ESP_LWIP_ARP): the first packet to a host not yet in the ARP cache starts an ARP
// lookup; while it is pending at most 3 packets are queued (ARP_QUEUE_LEN) and the rest get ENOMEM.
// Once resolved, packets go to the WiFi TX buffers (16 static), which drain at one packet per
// drain_us; a full buffer also gives ENOMEM. Each sendto() takes send_cost_us.
struct FakeNet {
    int64_t t = 0;
    int64_t arp_delay_us = 30000;
    int64_t drain_us = 1000;
    int64_t send_cost_us = 200;
    int tx_slots = 16;
    bool arp_known = false;
    int64_t arp_done_at = -1;
    int arp_queued = 0;
    std::vector<int64_t> tx;  // times queued packets leave the TX buffers
    int delivered = 0;
    int calls = 0;
    int forced_err = 0;        // if non-zero, every send fails with it until forced_until
    int64_t forced_until = 0;

    void advance(int64_t us) { t += us; }
    bool send(int *err)
    {
        calls++;
        t += send_cost_us;
        if (forced_err != 0 && t < forced_until) {
            *err = forced_err;
            return false;
        }
        if (!arp_known) {
            if (arp_done_at < 0) {
                arp_done_at = t + arp_delay_us;
            }
            if (t >= arp_done_at) {
                arp_known = true;
                delivered += arp_queued;  // the queued ones go out on the reply
                arp_queued = 0;
            }
            else if (arp_queued >= 3) {
                *err = ENOMEM;
                return false;
            }
            else {
                arp_queued++;
                return true;
            }
        }
        // TX buffers: drop the ones that left.
        std::vector<int64_t> left;
        for (int64_t d : tx) {
            if (d > t) {
                left.push_back(d);
            }
        }
        tx.swap(left);
        if ((int)tx.size() >= tx_slots) {
            *err = ENOMEM;
            return false;
        }
        int64_t start = tx.empty() ? t : tx.back();
        tx.push_back(start + drain_us);
        delivered++;
        return true;
    }
};

static syslogfmt::SendOutcome fake_send(FakeNet &net, const syslogfmt::RetryPolicy &p,
                                        uint32_t *retries, int *last_err = nullptr)
{
    return syslogfmt::send_with_retry([&](int *err) { return net.send(err); },
                                      [&](int64_t us) { net.advance(us); },
                                      [&]() { return net.t; }, p, retries, last_err);
}

static void test_send_classify()
{
    using syslogfmt::SendAction;
    using syslogfmt::classify_send_errno;
    CHECK(classify_send_errno(ENOMEM) == SendAction::kRetry);
    CHECK(classify_send_errno(ENOBUFS) == SendAction::kRetry);
    CHECK(classify_send_errno(EAGAIN) == SendAction::kRetry);
    CHECK(classify_send_errno(EWOULDBLOCK) == SendAction::kRetry);
    CHECK(classify_send_errno(EINTR) == SendAction::kRetry);
    CHECK(classify_send_errno(-1) == SendAction::kRetry);  // lwIP ERR_IF
    CHECK(classify_send_errno(EHOSTUNREACH) == SendAction::kOffline);
    CHECK(classify_send_errno(ENETUNREACH) == SendAction::kOffline);
    CHECK(classify_send_errno(EBADF) == SendAction::kOffline);
    // A closed port (ICMP port unreachable) never stops the replay: that line only.
    CHECK(classify_send_errno(ECONNREFUSED) == SendAction::kSkip);
    CHECK(classify_send_errno(EMSGSIZE) == SendAction::kSkip);
    CHECK(classify_send_errno(EINVAL) == SendAction::kSkip);
    CHECK(classify_send_errno(EIO) == SendAction::kSkip);  // lwIP ERR_ARG
}

static void test_send_with_retry()
{
    syslogfmt::RetryPolicy p;
    uint32_t retries = 0;
    int last_err = 0;

    // Fails twice with ENOMEM, then works.
    int n = 0;
    int64_t t = 0;
    auto flaky = [&](int *err) {
        if (++n <= 2) {
            *err = ENOMEM;
            return false;
        }
        return true;
    };
    auto sleep = [&](int64_t us) { t += us; };
    auto now = [&]() { return t; };
    CHECK(syslogfmt::send_with_retry(flaky, sleep, now, p, &retries, &last_err) ==
          syslogfmt::SendOutcome::kSent);
    CHECK(retries == 2 && n == 3 && last_err == ENOMEM);
    CHECK(t == p.first_us + 2 * p.first_us);  // 10 ms, then 20 ms

    // Always ENOMEM: gives up (stall) within the budget, with doubling waits capped at max_us.
    retries = 0;
    t = 0;
    n = 0;
    auto never = [&](int *err) {
        n++;
        *err = ENOMEM;
        return false;
    };
    CHECK(syslogfmt::send_with_retry(never, sleep, now, p, &retries, &last_err) ==
          syslogfmt::SendOutcome::kStalled);
    CHECK(t <= p.budget_us && t > p.budget_us - p.max_us);
    CHECK(retries == (uint32_t)n - 1 && retries > 5);

    // Closed port: that line is skipped at once, no retry.
    retries = 0;
    t = 0;
    auto refused = [&](int *err) {
        *err = ECONNREFUSED;
        return false;
    };
    CHECK(syslogfmt::send_with_retry(refused, sleep, now, p, &retries, &last_err) ==
          syslogfmt::SendOutcome::kSkipped);
    CHECK(retries == 0 && t == 0 && last_err == ECONNREFUSED);

    // No route: stall at once (the line is kept for the replay).
    auto noroute = [&](int *err) {
        *err = EHOSTUNREACH;
        return false;
    };
    CHECK(syslogfmt::send_with_retry(noroute, sleep, now, p, &retries, &last_err) ==
          syslogfmt::SendOutcome::kStalled);
    CHECK(retries == 0 && t == 0);

    // A transient error that turns into a permanent one: skipped, after the retries so far.
    n = 0;
    auto mixed = [&](int *err) {
        *err = ++n < 3 ? ENOMEM : EMSGSIZE;
        return false;
    };
    CHECK(syslogfmt::send_with_retry(mixed, sleep, now, p, &retries, &last_err) ==
          syslogfmt::SendOutcome::kSkipped);
    CHECK(retries == 2 && last_err == EMSGSIZE);
}

static void test_send_boot_replay()
{
    // The bench case (build d172c0c): 32 replayed lines in one burst right after boot, the first
    // packet starting the ARP lookup. Without retries (old behaviour: every error drops the line)
    // only the 3 packets lwIP queues on the pending ARP entry go out.
    {
        FakeNet net;
        syslogfmt::RetryPolicy none;
        none.budget_us = 0;
        int sent = 0, errors = 0;
        for (int i = 0; i < 32; i++) {
            uint32_t r = 0;
            if (fake_send(net, none, &r) == syslogfmt::SendOutcome::kSent) {
                sent++;
            }
            else {
                errors++;
            }
        }
        CHECK(sent == 3 && errors == 29);
    }
    // With retries and pacing (as the sender does): all 32 go out, once each, in order.
    for (int64_t arp_delay : {5000LL, 30000LL, 300000LL}) {
        FakeNet net;
        net.arp_delay_us = arp_delay;
        syslogfmt::RetryPolicy p;
        syslogfmt::Pacer pacer(8);
        uint32_t retries = 0;
        int sent = 0;
        for (int i = 0; i < 32; i++) {
            if (fake_send(net, p, &retries) == syslogfmt::SendOutcome::kSent) {
                sent++;
                if (pacer.after_send()) {
                    net.advance(10000);
                }
            }
        }
        // Lines still queued on the ARP entry go out with the reply.
        net.advance(arp_delay);
        uint32_t r2 = 0;
        CHECK(fake_send(net, p, &r2) == syslogfmt::SendOutcome::kSent);
        CHECK(sent == 32 && net.delivered == 33 && retries > 0);
    }
    // ARP known, but the WiFi TX buffers drain slowly (modem sleep): a burst of 100 (the rate limit
    // burst) without pacing still all goes out, by retrying.
    {
        FakeNet net;
        net.arp_known = true;
        net.drain_us = 5000;
        syslogfmt::RetryPolicy p;
        uint32_t retries = 0;
        int sent = 0;
        for (int i = 0; i < 100; i++) {
            sent += fake_send(net, p, &retries) == syslogfmt::SendOutcome::kSent ? 1 : 0;
        }
        CHECK(sent == 100 && net.delivered == 100 && retries > 0);
    }
}

static void test_stall_guard_and_pacer()
{
    syslogfmt::StallGuard g(3);
    CHECK(!g.stalled(7));
    CHECK(!g.stalled(7));
    CHECK(g.stalled(7));    // third stall in a row on line 7: give it up
    CHECK(!g.stalled(7));   // counting starts again
    CHECK(!g.stalled(8));   // another line: count restarts
    CHECK(!g.stalled(8));
    g.sent();               // something went out: the network works
    CHECK(!g.stalled(8));
    CHECK(!g.stalled(8));
    CHECK(g.stalled(8));
    syslogfmt::StallGuard g1(0);  // treated as 1
    CHECK(g1.stalled(1));
    // reset() (config changed) forgets the stalls too.
    syslogfmt::StallGuard g3(3);
    CHECK(!g3.stalled(9));
    CHECK(!g3.stalled(9));
    g3.reset();
    CHECK(!g3.stalled(9));
    CHECK(!g3.stalled(9));
    CHECK(g3.stalled(9));
    // take_warn(): once per run of stalls, again after sent() or reset().
    syslogfmt::StallGuard w(3);
    CHECK(w.take_warn());
    CHECK(!w.take_warn());
    w.sent();
    CHECK(w.take_warn());
    CHECK(!w.take_warn());
    w.reset();
    CHECK(w.take_warn());

    syslogfmt::Pacer pc(8);
    int pauses = 0;
    for (int i = 0; i < 32; i++) {
        pauses += pc.after_send() ? 1 : 0;
    }
    CHECK(pauses == 4);
    for (int i = 0; i < 5; i++) {
        pc.after_send();
    }
    pc.reset();
    for (int i = 0; i < 7; i++) {
        CHECK(!pc.after_send());
    }
    CHECK(pc.after_send());
}

static void test_decide_line()
{
    using syslogfmt::LineAction;
    using syslogfmt::SendOutcome;
    syslogfmt::StallGuard g(3);
    // Sent: counts, no warning.
    syslogfmt::LineDecision d = syslogfmt::decide_line(SendOutcome::kSent, 1, &g);
    CHECK(d.action == LineAction::kSent && !d.warn);
    // Skipped (not sendable): given up at once, the stall count is not touched.
    d = syslogfmt::decide_line(SendOutcome::kSkipped, 2, &g);
    CHECK(d.action == LineAction::kGiveUp && !d.warn);
    // Line 3 stalls: the first stall warns, the second (still nothing sent) does not, the third
    // gives the line up.
    d = syslogfmt::decide_line(SendOutcome::kStalled, 3, &g);
    CHECK(d.action == LineAction::kStall && d.warn);
    d = syslogfmt::decide_line(SendOutcome::kStalled, 3, &g);
    CHECK(d.action == LineAction::kStall && !d.warn);
    d = syslogfmt::decide_line(SendOutcome::kStalled, 3, &g);
    CHECK(d.action == LineAction::kGiveUp && !d.warn);
    // Line 4 stalls straight after: same run of stalls (nothing sent), no new warning.
    d = syslogfmt::decide_line(SendOutcome::kStalled, 4, &g);
    CHECK(d.action == LineAction::kStall && !d.warn);
    // A packet goes out: the next stall warns again.
    d = syslogfmt::decide_line(SendOutcome::kSent, 4, &g);
    CHECK(d.action == LineAction::kSent);
    d = syslogfmt::decide_line(SendOutcome::kStalled, 5, &g);
    CHECK(d.action == LineAction::kStall && d.warn);
    // Config change (reset): count and warning start afresh.
    g.reset();
    d = syslogfmt::decide_line(SendOutcome::kStalled, 5, &g);
    CHECK(d.action == LineAction::kStall && d.warn);
    d = syslogfmt::decide_line(SendOutcome::kStalled, 5, &g);
    CHECK(d.action == LineAction::kStall && !d.warn);
}

// The sender's loop (syslog.cpp) over a real LogRing: a stall keeps the line and the ones after it
// in the ring (s_unsent_from), and the next replay sends them, so every line goes out exactly once
// even when the network refuses packets for longer than the retry budget.
static void test_send_stall_replay()
{
    const size_t cap = 8192;
    std::vector<uint8_t> buf(cap);
    char text[LogRing::kMaxTag + LogRing::kMaxMsg];
    LogRing ring;
    CHECK(ring.init(buf.data(), cap, 1));
    for (int i = 0; i < 20; i++) {
        std::string m = std::to_string(i);
        ring.append(3, true, 0, 0, "T", 1, m.c_str(), m.size());
    }
    FakeNet net;
    net.arp_known = true;
    net.forced_err = ENOMEM;
    net.forced_until = 5000000;  // the stack refuses everything for 5 s (longer than the budget)
    syslogfmt::RetryPolicy p;
    syslogfmt::StallGuard guard(3);
    std::vector<int> got;
    uint32_t unsent_from = 1;
    int stalls = 0, errors = 0, warnings = 0;
    for (int round = 0; round < 20 && got.size() < 20; round++) {
        uint32_t elig = 0, skipped = 0;
        LogRing::Cursor cur = ring.replay_start(unsent_from, 32, 3, &elig, &skipped);
        CHECK(skipped == 0);
        LogRecord rec;
        bool stalled = false;
        while (ring.next(&cur, &rec, text, sizeof(text))) {
            uint32_t r = 0;
            syslogfmt::LineDecision d = syslogfmt::decide_line(fake_send(net, p, &r), rec.seq, &guard);
            if (d.action == syslogfmt::LineAction::kSent) {
                got.push_back(atoi(std::string(rec.msg, rec.msg_len).c_str()));
                continue;
            }
            if (d.action == syslogfmt::LineAction::kStall) {
                stalls++;
                warnings += d.warn ? 1 : 0;
                unsent_from = rec.seq;
                stalled = true;
                break;
            }
            errors++;
        }
        if (!stalled) {
            unsent_from = ring.next_seq();
        }
        net.advance(1000000);  // the sender retries about a second later
    }
    CHECK(stalls >= 1 && errors == 0);
    CHECK(warnings == 1);  // one "Send stalled" warning for the whole outage
    CHECK(got.size() == 20);
    for (size_t i = 0; i < got.size(); i++) {
        CHECK(got[i] == (int)i);
    }

    // A line that can never be sent (e.g. no route to the host for ever) is given up after 3 stalls,
    // so the sender does not stop for ever on it.
    FakeNet dead;
    dead.arp_known = true;
    dead.forced_err = EHOSTUNREACH;
    dead.forced_until = INT64_MAX;
    syslogfmt::StallGuard g2(3);
    int gave_up = 0, kept = 0;
    for (int round = 0; round < 3; round++) {
        uint32_t r = 0;
        syslogfmt::LineDecision d = syslogfmt::decide_line(fake_send(dead, p, &r), 42, &g2);
        gave_up += d.action == syslogfmt::LineAction::kGiveUp ? 1 : 0;
        kept += d.action == syslogfmt::LineAction::kStall ? 1 : 0;
    }
    CHECK(gave_up == 1 && kept == 2);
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
    test_seq();
    test_cursor();
    test_replay();
    test_rate_limit();
    test_send_classify();
    test_send_with_retry();
    test_send_boot_replay();
    test_stall_guard_and_pacer();
    test_decide_line();
    test_send_stall_replay();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
