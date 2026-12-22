// Host unit tests for the preallocated text log, image store and manifest parser.
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "fakes.h"
#include "fmt_int64.h"
#include "manifest.h"
#include "prealloc_image.h"
#include "prealloc_text.h"

static int g_checks = 0, g_failures = 0;
#define CHECK(cond)                                                                   \
    do {                                                                              \
        g_checks++;                                                                   \
        if (!(cond)) {                                                                \
            g_failures++;                                                             \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                             \
    } while (0)
#define CHECK_EQ(a, b)                                                                \
    do {                                                                              \
        g_checks++;                                                                   \
        if (!((a) == (b))) {                                                          \
            g_failures++;                                                             \
            fprintf(stderr, "%s:%d: CHECK_EQ failed: %s == %s\n", __FILE__, __LINE__, \
                    #a, #b);                                                          \
        }                                                                             \
    } while (0)

static const char *DIR_ = "/sdcard/log/message";
static const uint32_t GUARD = 8;   // guard sectors (0xAA) before and after the slots

static time_t local_time(int y, int mo, int d, int h, int mi, int s = 0)
{
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = s;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

// Slot header: one line padded with spaces to exactly one sector.
static std::string header(const char *date, const char *kind = "message")
{
    std::string h = std::string("# aiote slot day=") + date + " kind=" + kind;
    h.resize(511, ' ');
    return h + "\n";
}

struct TextFixture {
    unsigned slots;
    uint32_t slot_sectors;
    FakeDev dev;
    FakeResolver res;
    TextFixture(unsigned n, uint32_t sectors_per_slot)
        : slots(n), slot_sectors(sectors_per_slot), dev(2 * GUARD + n * sectors_per_slot)
    {
        memset(&dev.data[0], 0xAA, GUARD * 512);
        memset(&dev.data[(size_t)(GUARD + n * slot_sectors) * 512], 0xAA, GUARD * 512);
        for (unsigned i = 0; i < n; i++) {
            char p[64];
            snprintf(p, sizeof(p), "%s/slot_%02u.txt", DIR_, i);
            res.add(p, &dev, lba(i), slot_sectors);
        }
    }
    uint32_t lba(unsigned slot) const { return GUARD + slot * slot_sectors; }
    std::string slot_text(unsigned slot) const { return dev.text(lba(slot), slot_sectors); }
    bool guards_intact() const
    {
        uint32_t end = GUARD + slots * slot_sectors;
        for (uint32_t s = 0; s < GUARD; s++) {
            if (dev.wcount[s] || dev.wcount[end + s]) {
                return false;
            }
        }
        for (size_t i = 0; i < GUARD * 512; i++) {
            if (dev.data[i] != 0xAA || dev.data[(size_t)end * 512 + i] != 0xAA) {
                return false;
            }
        }
        return true;
    }
};

static std::string make_line(unsigned i)
{
    char b[128];
    // Varying lengths so lines straddle sector and block boundaries.
    snprintf(b, sizeof(b), "2026-12-21T08:%02u:%02u line %05u ", i / 60 % 60, i % 60, i);
    std::string s(b);
    s.append(i % 97, (char)('a' + i % 26));
    return s;
}

// Whole day through read_day_chunk with a given buffer size.
static bool read_all(PreallocTextLog &log, long day, std::string &out, size_t chunk = 1000)
{
    out.clear();
    std::vector<char> b(chunk);
    uint64_t off = 0;
    bool eof = false;
    for (long guard = 0; !eof; guard++) {
        size_t n = 0;
        uint64_t before = off;
        if (!log.read_day_chunk(day, off, b.data(), chunk, &n, &off, &eof)) {
            return false;
        }
        out.append(b.data(), n);
        if ((off == before && !eof) || guard > 100000000) {
            return false;
        }
    }
    return true;
}

static PreallocTextOptions opts(unsigned retry, unsigned preclear_per_tick = 128,
                                unsigned window = 6 * 3600, unsigned confirm = 600)
{
    PreallocTextOptions o;
    o.retry_seconds = retry;
    o.preclear_sectors_per_tick = preclear_per_tick;
    o.preclear_window_seconds = window;
    o.jump_confirm_seconds = confirm;
    return o;
}

// ---------------------------------------------------------------------------------------------

// fmt_int64.h: the firmware's ROM printf has no %lld / PRIu64; compare with glibc's
static void test_fmt_int64()
{
    char buf[FMT_INT64_LEN];
    char ref[32];
    const int64_t si[] = {0, 1, -1, 9, 10, -10, 1766237400LL, -1766237400LL, INT64_MAX, INT64_MIN};
    for (int64_t v : si) {
        snprintf(ref, sizeof(ref), "%lld", (long long)v);
        CHECK_EQ(std::string(fmt_i64(buf, v)), std::string(ref));
    }
    const uint64_t ui[] = {0, 7, 4294967295ULL, 4294967296ULL, 18446744073709551615ULL};
    for (uint64_t v : ui) {
        snprintf(ref, sizeof(ref), "%llu", (unsigned long long)v);
        CHECK_EQ(std::string(fmt_u64(buf, v)), std::string(ref));
    }
    CHECK_EQ(strlen(fmt_i64(buf, INT64_MIN)) + 1, FMT_INT64_LEN);
}

static void test_day_number()
{
    // 2026-12-20 23:30 local (+10:30) is still the 20th locally but the 20th 13:00 UTC.
    time_t t = local_time(2026, 12, 20, 23, 30);
    long d = PreallocTextLog::day_number(t);
    CHECK_EQ(d, 20807L);   // 2026-12-20
    // 00:10 local on the 21st is 13:40 UTC on the 20th: local day must be the 21st.
    time_t t2 = local_time(2026, 12, 21, 0, 10);
    CHECK_EQ(PreallocTextLog::day_number(t2), 20808L);
    CHECK_EQ(PreallocTextLog::day_number(0), 0L);   // 1970-01-01 09:30 local
}

static void test_empty_slot_and_read()
{
    TextFixture f(4, 64);
    PreallocTextLog log(&f.res, DIR_, "message", 4);
    time_t t = local_time(2026, 12, 21, 8, 30);
    long day = PreallocTextLog::day_number(t);
    unsigned slot = (unsigned)(day % 4);
    CHECK_EQ(log.slot_path(slot), std::string(DIR_) + "/slot_0" + std::to_string(slot) + ".txt");
    CHECK(log.append(t, "first"));
    CHECK(log.append(t, "second\n"));
    std::string last;
    CHECK(log.last_line(t, last));
    CHECK_EQ(last, std::string("second"));
    // Nothing on the card yet: lines are cached until a block fills or a flush.
    CHECK_EQ(f.dev.write_calls, 0L);
    std::string day_text;
    CHECK(log.read_day(day, day_text, 1 << 20));
    std::string expect = header("2026-12-21") + "first\nsecond\n";
    CHECK_EQ(day_text, expect);
    CHECK(log.flush());
    CHECK_EQ(f.slot_text(slot), expect);
    CHECK_EQ(f.dev.write_calls, 1L);
    CHECK(log.flush());   // nothing new: no write
    CHECK_EQ(f.dev.write_calls, 1L);
    CHECK(log.read_day(day, day_text, 10));
    CHECK_EQ(day_text, std::string(""));   // first 10 bytes hold no complete line
    CHECK(log.read_day(day, day_text, header("2026-12-21").size() + 6));
    CHECK_EQ(day_text, header("2026-12-21") + "first\n");
    CHECK(!log.read_day(day - 1, day_text, 100));   // that slot holds no data for that day
    CHECK_EQ(log.dropped(), 0u);
    CHECK(f.guards_intact());
    CHECK_EQ(f.dev.violations, 0u);
}

static void test_append_only_whole_blocks()
{
    // Many lines, no intermediate flush: every sector must be written exactly once, and every
    // write but the final flush must be one whole aligned 4 KiB block.
    TextFixture f(2, 2048);   // 1 MiB slots
    PreallocTextLog log(&f.res, DIR_, "message", 2);
    time_t t = local_time(2026, 12, 21, 9, 0);
    unsigned slot = (unsigned)(PreallocTextLog::day_number(t) % 2);
    std::string expect = header("2026-12-21");
    for (unsigned i = 0; i < 6000; i++) {
        std::string l = make_line(i);
        CHECK(log.append(t, l));
        expect += l + "\n";
    }
    CHECK(log.flush());
    CHECK_EQ(f.slot_text(slot), expect);
    uint32_t lo = f.lba(slot), hi = lo + f.slot_sectors;
    uint32_t used = (uint32_t)((expect.size() + 511) / 512);
    CHECK_EQ(f.dev.max_writes(lo, hi), 1u);
    CHECK_EQ(f.dev.distinct_written(lo, hi), used);
    CHECK_EQ(f.dev.total_sector_writes(lo, hi), (uint64_t)used);
    for (size_t i = 0; i + 1 < f.dev.write_log.size(); i++) {
        CHECK_EQ((f.dev.write_log[i].first - lo) % 8, 0u);
        CHECK_EQ(f.dev.write_log[i].second, 8u);
    }
    CHECK_EQ(f.dev.violations, 0u);
    CHECK(f.guards_intact());
    printf("  append-only: %zu bytes, %u sectors, %llu sector writes, %zu write calls\n",
           expect.size(), used, (unsigned long long)f.dev.total_sector_writes(lo, hi),
           f.dev.write_log.size());
}

static void test_flush_timing_and_rewrite_bound()
{
    TextFixture f(2, 2048);
    PreallocTextLog log(&f.res, DIR_, "message", 2, 4096, 60);
    time_t t = local_time(2026, 12, 21, 10, 0);
    unsigned slot = (unsigned)(PreallocTextLog::day_number(t) % 2);
    CHECK(log.append(t, "a"));
    log.tick(t + 59);
    CHECK_EQ(f.dev.write_calls, 0L);
    log.tick(t + 60);
    CHECK_EQ(f.dev.write_calls, 1L);
    log.tick(t + 200);   // nothing dirty
    CHECK_EQ(f.dev.write_calls, 1L);
    CHECK(log.append(t + 300, "b"));
    log.tick(t + 330);
    CHECK_EQ(f.dev.write_calls, 1L);   // dirty since t+300 only
    log.tick(t + 360);
    CHECK_EQ(f.dev.write_calls, 2L);
    CHECK(log.append(t + 400, "c"));
    log.tick(t + 100);   // clock went backwards: flush rather than wait
    CHECK_EQ(f.dev.write_calls, 3L);

    // Slow logging with a flush after every few lines (the worst case for rewrites).
    std::string expect = header("2026-12-21") + "a\nb\nc\n";
    long flush_writes = 3;
    time_t now = t + 500;
    for (unsigned i = 0; i < 3000; i++) {
        std::string l = make_line(i);
        CHECK(log.append(now, l));
        expect += l + "\n";
        now += 10;
        long before = f.dev.write_calls;
        log.tick(now);
        if (f.dev.write_calls != before) {
            flush_writes++;
        }
    }
    long before = f.dev.write_calls;
    CHECK(log.flush());
    flush_writes += f.dev.write_calls != before ? 1 : 0;
    CHECK_EQ(f.slot_text(slot), expect);
    uint32_t lo = f.lba(slot), hi = lo + f.slot_sectors;
    uint64_t extra = f.dev.total_sector_writes(lo, hi) - f.dev.distinct_written(lo, hi);
    // Each flush leaves at most one partial sector, rewritten once by the next write. The
    // header sector is written once only.
    CHECK(extra <= (uint64_t)flush_writes);
    CHECK_EQ(f.dev.wcount[lo], 1u);
    CHECK_EQ(f.dev.violations, 0u);
    printf("  flushes: %ld flush writes, %llu repeated sector writes, max %u per sector\n",
           flush_writes, (unsigned long long)extra, f.dev.max_writes(lo, hi));
}

static void test_resume_after_reboot()
{
    TextFixture f(2, 256);
    time_t t = local_time(2026, 12, 21, 11, 0);
    unsigned slot = (unsigned)(PreallocTextLog::day_number(t) % 2);
    std::string expect = header("2026-12-21");
    {
        PreallocTextLog log(&f.res, DIR_, "message", 2);
        for (unsigned i = 0; i < 50; i++) {
            CHECK(log.append(t, make_line(i)));
            expect += make_line(i) + "\n";
        }
    }   // destructor flushes (orderly reboot)
    CHECK_EQ(f.slot_text(slot), expect);
    long writes_before = f.dev.write_calls;
    {
        PreallocTextLog log(&f.res, DIR_, "message", 2);
        std::string last;
        CHECK(log.last_line(t, last));   // read from the card before any append
        CHECK_EQ(last, make_line(49));
        for (unsigned i = 50; i < 120; i++) {
            CHECK(log.append(t + 5, make_line(i)));
            expect += make_line(i) + "\n";
        }
        CHECK(log.flush());
    }
    CHECK_EQ(f.slot_text(slot), expect);
    CHECK(f.dev.write_calls > writes_before);
    uint32_t lo = f.lba(slot), hi = lo + f.slot_sectors;
    // Two flushes in total, so at most two sectors were written twice.
    CHECK(f.dev.total_sector_writes(lo, hi) - f.dev.distinct_written(lo, hi) <= 2);
    CHECK_EQ(f.dev.violations, 0u);
}

static void test_crash_partial_line()
{
    TextFixture f(2, 256);
    time_t t = local_time(2026, 12, 21, 12, 0);
    unsigned slot = (unsigned)(PreallocTextLog::day_number(t) % 2);
    std::string expect = header("2026-12-21");
    PreallocTextLog *log = new PreallocTextLog(&f.res, DIR_, "message", 2);
    for (unsigned i = 0; i < 30; i++) {
        CHECK(log->append(t, make_line(i)));
        expect += make_line(i) + "\n";
    }
    CHECK(log->flush());
    CHECK(log->append(t, "lost in RAM"));   // never flushed: power is cut
    // Power cut: copy the card as it is, drop the object without its destructor running.
    FakeDev crashed = f.dev;
    // A crash also left an unfinished line on the card, spanning into the next block.
    size_t end = (size_t)f.lba(slot) * 512 + expect.size();
    std::string garbage(5000, 'G');
    memcpy(&crashed.data[end], garbage.data(), garbage.size());
    crashed.reset_counts();
    // Only the crash garbage may be overwritten.
    uint32_t g0 = (uint32_t)(end / 512), g1 = (uint32_t)((end + garbage.size() + 511) / 512);
    crashed.rewrite_ok = [g0, g1](uint32_t lba) { return lba >= g0 && lba < g1; };
    FakeResolver res;
    for (unsigned i = 0; i < 2; i++) {
        char p[64];
        snprintf(p, sizeof(p), "%s/slot_%02u.txt", DIR_, i);
        res.add(p, &crashed, f.lba(i), f.slot_sectors);
    }
    {
        PreallocTextLog log2(&res, DIR_, "message", 2);
        std::string last;
        CHECK(log2.last_line(t, last));
        CHECK_EQ(last, make_line(29));
        CHECK(log2.append(t + 1, "after crash"));
        expect += "after crash\n";
        // Fill past the garbage so its whole range is overwritten.
        for (unsigned i = 0; i < 80; i++) {
            CHECK(log2.append(t + 1, make_line(i)));
            expect += make_line(i) + "\n";
        }
        CHECK(log2.flush());
    }
    std::string got = crashed.text(f.lba(slot), f.slot_sectors);
    CHECK_EQ(got, expect);
    CHECK(got.find("lost in RAM") == std::string::npos);
    CHECK(got.find('G') == std::string::npos);
    CHECK_EQ(crashed.violations, 0u);
    CHECK(crashed.garbage_rewrites > 0u);
    delete log;   // the original object goes away now (its flush hits the old device only)
}

static void test_crash_long_garbage_fallback()
{
    // An unfinished line longer than the 64-sector scan window: it is kept and ended with
    // "#TRUNC\n".
    TextFixture f(1, 512);
    time_t t = local_time(2026, 12, 21, 12, 30);
    std::string hdr = header("2026-12-21");
    memcpy(&f.dev.data[(size_t)f.lba(0) * 512], hdr.data(), hdr.size());
    std::string garbage(70 * 512, 'Z');
    memcpy(&f.dev.data[(size_t)f.lba(0) * 512 + hdr.size()], garbage.data(), garbage.size());
    PreallocTextLog log(&f.res, DIR_, "message", 1);
    CHECK(log.append(t, "next"));
    CHECK(log.flush());
    std::string got = f.slot_text(0);
    std::string tail = "Z#TRUNC\nnext\n";   // the unfinished line is kept and marked
    CHECK(got.size() > tail.size() &&
          got.compare(got.size() - tail.size(), tail.size(), tail) == 0);
    CHECK_EQ(f.dev.violations, 0u);
}

static void test_slot_full()
{
    TextFixture f(2, 4);   // 2 KiB slots, smaller than one block
    PreallocTextLog log(&f.res, DIR_, "message", 2);
    time_t t = local_time(2026, 12, 21, 13, 0);
    unsigned slot = (unsigned)(PreallocTextLog::day_number(t) % 2);
    std::string expect = header("2026-12-21");
    unsigned ok = 0, fail = 0;
    for (unsigned i = 0; i < 100; i++) {
        std::string l = "line " + std::to_string(i) + " xxxxxxxxxxxxxxxxxxxxxxxxx";
        if (log.append(t, l)) {
            expect += l + "\n";
            ok++;
        } else {
            fail++;
        }
    }
    CHECK(ok > 10 && fail > 10);
    CHECK_EQ(log.dropped(), fail);
    CHECK(log.flush());
    CHECK_EQ(f.slot_text(slot), expect.substr(0, 2048));
    CHECK_EQ(f.slot_text(slot), expect);
    CHECK(f.guards_intact());
    // The other slot is untouched.
    unsigned other = 1 - slot;
    CHECK_EQ(f.dev.distinct_written(f.lba(other), f.lba(other) + 4), 0u);
    // Exactly full: a slot of 4 sectors filled to the last byte.
    TextFixture g(1, 4);
    PreallocTextLog log2(&g.res, DIR_, "message", 1, 4096);
    std::string exact = header("2026-12-21");
    std::string l(1024 - exact.size() - 1, 'x');
    CHECK(log2.append(t, l));
    CHECK(log2.append(t, std::string(1023, 'y')));
    CHECK(!log2.append(t, ""));
    CHECK(log2.flush());
    CHECK_EQ(g.dev.data[(size_t)g.lba(0) * 512 + 1023], (uint8_t)'\n');
    CHECK_EQ(g.dev.data[(size_t)g.lba(0) * 512 + 2047], (uint8_t)'\n');
    CHECK(g.guards_intact());
    // After a reboot the full slot is found full.
    PreallocTextLog log3(&g.res, DIR_, "message", 1, 4096);
    CHECK(!log3.append(t, "no room"));
    CHECK_EQ(log3.dropped(), 1u);
    CHECK(g.guards_intact());
}

static void test_day_rollover_and_reuse()
{
    TextFixture f(2, 512);   // 2 slots of 256 KiB
    PreallocTextLog log(&f.res, DIR_, "message", 2);
    time_t d0 = local_time(2026, 12, 20, 23, 59);
    time_t d1 = local_time(2026, 12, 21, 0, 0, 30);
    time_t d2 = local_time(2026, 12, 22, 0, 1);
    long day0 = PreallocTextLog::day_number(d0);
    unsigned s0 = (unsigned)(day0 % 2), s1 = 1 - s0;
    std::string e0 = header("2026-12-20"), e1 = header("2026-12-21"), e2 = header("2026-12-22");
    for (unsigned i = 0; i < 400; i++) {
        CHECK(log.append(d0, make_line(i)));
        e0 += make_line(i) + "\n";
    }
    CHECK(log.append(d1, "new day"));   // flushes day 0 and opens the other slot
    e1 += "new day\n";
    CHECK_EQ(f.slot_text(s0), e0);
    CHECK(log.flush());
    CHECK_EQ(f.slot_text(s1), e1);
    std::string txt;
    CHECK(read_all(log, day0, txt));
    CHECK_EQ(txt, e0);
    CHECK(log.read_day(day0, txt, 1 << 20));   // the convenience is capped
    CHECK_EQ(txt.size() <= PreallocTextLog::READ_DAY_MAX, true);
    CHECK(txt.size() > PreallocTextLog::READ_DAY_MAX - 600);
    CHECK_EQ(e0.compare(0, txt.size(), txt), 0);
    CHECK_EQ(txt.back(), '\n');
    // Day 2 reuses day 0's slot: it must be cleared (old end found by binary search), each
    // sector at most twice in total (data, then clearing) plus new data once.
    uint32_t lo = f.lba(s0), hi = lo + f.slot_sectors;
    uint32_t old_sectors = (uint32_t)((e0.size() + 511) / 512);
    f.dev.reset_counts();
    f.dev.clear_ranges.push_back(std::make_pair(lo, hi));
    long w0 = f.dev.write_calls;
    CHECK(log.append(d2, "reused"));
    e2 += "reused\n";
    CHECK(log.flush());
    std::string got = f.slot_text(s0);
    CHECK_EQ(got, e2);
    for (size_t i = e2.size(); i < (size_t)f.slot_sectors * 512; i++) {
        if (f.dev.data[(size_t)lo * 512 + i] != 0) {
            CHECK(false);
            break;
        }
    }
    CHECK_EQ(f.dev.distinct_written(lo, hi), old_sectors);   // only the old range is touched
    CHECK(f.dev.max_writes(lo, hi) <= 2u);   // sector 0: cleared, then the header flush
    // Every old sector was cleared to zeros exactly once, backwards, sector 0 alone and last.
    CHECK_EQ(f.dev.violations, 0u);
    CHECK_EQ(f.dev.clear_sector_writes, old_sectors);
    {
        bool descending = true;
        uint32_t prev = UINT32_MAX;
        size_t n = 0;
        for (auto &w : f.dev.write_log) {
            if (n++ >= (size_t)(f.dev.write_calls - w0) - 1) {
                break;   // the last write is the header flush
            }
            descending = descending && w.first + w.second <= prev;
            prev = w.first;
        }
        CHECK(descending);
        CHECK(f.dev.write_log.size() >= 2);
        if (f.dev.write_log.size() >= 2) {
            auto &last_clear = f.dev.write_log[f.dev.write_log.size() - 2];
            CHECK(last_clear.first == lo && last_clear.second == 1u);
        }
    }
    CHECK(!log.read_day(day0, txt, 100));   // day 0 is gone
    CHECK(log.read_day(day0 + 1, txt, 1 << 20));
    CHECK_EQ(txt, e1);
    CHECK(f.guards_intact());
}

static void test_reuse_clear_interrupted()
{
    TextFixture f(1, 512);
    time_t d0 = local_time(2026, 12, 20, 12, 0);
    time_t d1 = local_time(2026, 12, 21, 12, 0);
    std::string e0 = header("2026-12-20");
    {
        PreallocTextLog log(&f.res, DIR_, "message", 1);
        for (unsigned i = 0; i < 1500; i++) {
            CHECK(log.append(d0, make_line(i)));
            e0 += make_line(i) + "\n";
        }
    }
    CHECK_EQ(f.slot_text(0), e0);
    // Fail the third clearing write: clearing goes backwards, so the slot stays "data then
    // zeros" and a retry finds the true remaining end.
    f.dev.fail_write_at = f.dev.write_calls + 3;
    f.dev.clear_ranges.push_back(std::make_pair(f.lba(0), f.lba(0) + f.slot_sectors));
    PreallocTextLog log(&f.res, DIR_, "message", 1);
    log.set_options(opts(0));
    CHECK(!log.append(d1, "x"));
    CHECK_EQ(log.dropped(), 1u);
    std::string partial = f.slot_text(0);
    CHECK(partial.size() < e0.size() && e0.compare(0, partial.size(), partial) == 0);
    CHECK(log.append(d1, "y"));
    CHECK(log.flush());
    CHECK_EQ(f.slot_text(0), header("2026-12-21") + "y\n");
    for (size_t i = 0; i < (size_t)f.slot_sectors * 512; i++) {
        if (i >= header("2026-12-21").size() + 2 && f.dev.data[(size_t)f.lba(0) * 512 + i]) {
            CHECK(false);
            break;
        }
    }
    CHECK_EQ(f.dev.violations, 0u);
}

static void test_multiblock_and_sanitize()
{
    TextFixture f(1, 256);
    PreallocTextLog log(&f.res, DIR_, "data", 1, 4096);
    time_t t = local_time(2026, 12, 21, 14, 0);
    std::string big(10000, 'q');
    std::string odd("has\nnew\0line", 12);
    CHECK(log.append(t, big));
    CHECK(log.append(t, odd));
    CHECK(log.append(t, ""));
    CHECK(log.flush());
    std::string expect = header("2026-12-21", "data") + big + "\nhas new line\n\n";
    CHECK_EQ(f.slot_text(0), expect);
    std::string last;
    CHECK(log.last_line(t, last));
    CHECK_EQ(last, std::string(""));
    CHECK_EQ(f.dev.max_writes(f.lba(0), f.lba(0) + 256), 1u);
    CHECK_EQ(f.dev.violations, 0u);
}

static void test_io_failures()
{
    // 1. Read failure while opening: append fails, later succeeds.
    {
        TextFixture f(1, 256);
        PreallocTextLog log(&f.res, DIR_, "message", 1);
        log.set_options(opts(0));
        time_t t = local_time(2026, 12, 21, 15, 0);
        f.dev.fail_read_at = 1;
        CHECK(!log.append(t, "a"));
        CHECK(log.append(t, "b"));
        CHECK(log.flush());
        CHECK_EQ(f.slot_text(0), header("2026-12-21") + "b\n");
        CHECK_EQ(log.dropped(), 1u);
    }
    // 2. Block write fails while a line straddles into the next block: the line is dropped,
    //    the earlier lines stay in RAM and are written by the retry.
    {
        TextFixture f(1, 256);
        PreallocTextLog log(&f.res, DIR_, "message", 1, 4096);
        log.set_options(opts(0));
        time_t t = local_time(2026, 12, 21, 15, 0);
        std::string expect = header("2026-12-21");
        unsigned i = 0;
        while (expect.size() < 4000) {
            CHECK(log.append(t, make_line(i)));
            expect += make_line(i++) + "\n";
        }
        f.dev.fail_write_at = 1;
        CHECK(!log.append(t, std::string(300, 'L')));   // needs the block written: fails
        CHECK_EQ(log.dropped(), 1u);
        CHECK(log.append(t, "after"));   // retries the write
        expect += "after\n";
        CHECK(log.flush());
        CHECK_EQ(f.slot_text(0), expect);
        CHECK_EQ(f.dev.violations, 0u);
    }
    // 3. A line longer than a block whose second block write fails: its head is on the card
    //    already, so it is ended there with "#TRUNC\n" and later lines stay intact.
    {
        TextFixture f(1, 256);
        PreallocTextLog log(&f.res, DIR_, "message", 1, 4096);
        log.set_options(opts(0));
        time_t t = local_time(2026, 12, 21, 15, 0);
        f.dev.fail_write_at = 2;
        CHECK(!log.append(t, std::string(9000, 'H')));
        CHECK(log.append(t, "tail"));
        CHECK(log.flush());
        std::string got = f.slot_text(0);
        std::string hdr = header("2026-12-21");
        CHECK_EQ(got, hdr + std::string(4096 - hdr.size(), 'H') + "#TRUNC\ntail\n");
        std::string l;
        CHECK(log.last_line(t, l));
        CHECK_EQ(l, std::string("tail"));
        CHECK_EQ(log.dropped(), 1u);
    }
    // 4. Flush failure keeps the data and a later tick writes it.
    {
        TextFixture f(1, 256);
        PreallocTextLog log(&f.res, DIR_, "message", 1, 4096, 60);
        time_t t = local_time(2026, 12, 21, 15, 0);
        CHECK(log.append(t, "keep"));
        f.dev.fail_all_writes = true;
        CHECK(!log.flush());
        f.dev.fail_all_writes = false;
        log.tick(t + 61);
        CHECK_EQ(f.slot_text(0), header("2026-12-21") + "keep\n");
        CHECK_EQ(log.dropped(), 0u);
    }
    // 5. Resolver failure, then recovery; time not set yet.
    {
        TextFixture f(1, 256);
        PreallocTextLog log(&f.res, DIR_, "message", 1);
        log.set_options(opts(0));
        time_t t = local_time(2026, 12, 21, 15, 0);
        f.res.fail = true;
        CHECK(!log.append(t, "a"));
        f.res.fail = false;
        CHECK(log.append(t, "b"));
        CHECK(!log.append(5, "boot before SNTP"));
        CHECK_EQ(log.dropped(), 2u);
        long calls = f.res.calls;
        CHECK(log.append(t, "c"));
        CHECK_EQ(f.res.calls, calls);   // no resolve while the day stays open
        CHECK(log.flush());
        CHECK_EQ(f.slot_text(0), header("2026-12-21") + "b\nc\n");
    }
    // 6. Day rollover while the old slot cannot be written: its RAM lines are counted.
    {
        TextFixture f(2, 256);
        PreallocTextLog log(&f.res, DIR_, "message", 2);
        CHECK(log.append(local_time(2026, 12, 21, 23, 0), "a"));
        CHECK(log.append(local_time(2026, 12, 21, 23, 1), "b"));
        f.dev.fail_write_at = f.dev.write_calls + 1;
        CHECK(log.append(local_time(2026, 12, 22, 0, 1), "c"));
        CHECK_EQ(log.dropped(), 2u);
    }
}

static void test_reentrancy()
{
    TextFixture f(1, 256);
    PreallocTextLog log(&f.res, DIR_, "message", 1);
    time_t t = local_time(2026, 12, 21, 16, 0);
    bool inner_result = true;
    f.dev.on_write = [&]() { inner_result = log.append(t, "re-entered"); };
    CHECK(log.append(t, "outer"));
    CHECK(log.flush());
    CHECK(!inner_result);
    CHECK_EQ(log.dropped(), 1u);
    f.dev.on_write = nullptr;
    CHECK_EQ(f.slot_text(0), header("2026-12-21") + "outer\n");
}

static void test_random_reboots_and_crashes()
{
    // Random line lengths, flushes, orderly reboots and power cuts (no flush). After every
    // reboot the card must hold exactly the lines flushed so far, in order, and no write may
    // change a non-zero byte except the unfinished line a power cut left behind.
    TextFixture f(1, 1024);
    uint32_t rng = 12345;
    auto next = [&rng]() { rng = rng * 1103515245u + 12345u; return (rng >> 8) & 0xffff; };
    time_t t = local_time(2026, 12, 21, 1, 0);
    std::string durable = header("2026-12-21"), pending;
    PreallocTextLog *log = new PreallocTextLog(&f.res, DIR_, "message", 1, 4096, 60);
    unsigned flushes = 0, reboots = 0, crashes = 0, garbage_sectors = 0;
    std::set<uint32_t> garbage;   // sectors holding crash garbage: the only ones a write may change
    f.dev.rewrite_ok = [&garbage](uint32_t lba) { return garbage.count(lba) != 0; };
    for (unsigned i = 0; i < 4000; i++) {
        unsigned op = next() % 100;
        if (op < 85) {
            std::string l(next() % 300, (char)('A' + i % 26));
            l += std::to_string(i);
            if (log->append(t, l)) {
                pending += l + "\n";
            }
        } else if (op < 92) {
            if (log->flush()) {
                durable += pending;
                pending.clear();
                flushes++;
            }
        } else if (op < 96) {
            delete log;   // orderly reboot: the destructor flushes
            durable += pending;
            pending.clear();
            log = new PreallocTextLog(&f.res, DIR_, "message", 1, 4096, 60);
            reboots++;
            std::string txt;
            CHECK(read_all(*log, PreallocTextLog::day_number(t), txt, 1 + next() % 3000));
            CHECK(txt == durable);
        } else {
            // Power cut: whole blocks written by appends are on the card, RAM is lost.
            // Model it by flushing nothing and re-reading what the card holds.
            PreallocTextLog *old = log;
            std::vector<uint8_t> card = f.dev.data;
            log = new PreallocTextLog(&f.res, DIR_, "message", 1, 4096, 60);
            std::string txt;
            CHECK(read_all(*log, PreallocTextLog::day_number(t), txt, 1 + next() % 3000));
            // The card holds the durable text plus any whole blocks written since.
            CHECK(txt.compare(0, durable.size(), durable) == 0);
            CHECK(txt.size() <= durable.size() + pending.size());
            CHECK((durable + pending).compare(0, txt.size(), txt) == 0);
            // A block written mid-line leaves the line's head after the last '\n'. Those
            // sectors are the only ones a later write may change (once each).
            size_t base = (size_t)f.lba(0) * 512, g = txt.size();
            while (g < (size_t)f.slot_sectors * 512 && f.dev.data[base + g]) {
                g++;
            }
            if (g > txt.size()) {
                garbage_sectors += (unsigned)((g + 511) / 512 - txt.size() / 512);
                for (size_t s = txt.size() / 512; s < (g + 511) / 512; s++) {
                    garbage.insert(f.lba(0) + (uint32_t)s);
                }
            }
            durable = txt;
            pending.clear();
            // Drop the old object without letting it write.
            f.dev.fail_all_writes = true;
            delete old;
            f.dev.fail_all_writes = false;
            CHECK(f.dev.data == card);
            crashes++;
        }
        t += next() % 40;
    }
    delete log;
    durable += pending;
    CHECK_EQ(f.slot_text(0), durable);
    CHECK_EQ(f.dev.violations, 0u);
    CHECK(f.dev.garbage_rewrites <= garbage_sectors);
    CHECK(f.guards_intact());
    printf("  random: %zu bytes, %u flushes, %u reboots, %u power cuts, %u changed sectors "
           "(<= %u crash-garbage sectors), max %u writes/sector\n",
           durable.size(), flushes, reboots, crashes, f.dev.garbage_rewrites, garbage_sectors,
           f.dev.max_writes(f.lba(0), f.lba(0) + f.slot_sectors));
}

static void test_random_write_failures()
{
    // Random write failures: every accepted line must end up on the card, in order; a dropped
    // line leaves nothing, or (only when its head was already written in an earlier block) a
    // truncated head ended with '\n'. dropped() counts every refused line.
    TextFixture f(1, 16384);   // 8 MiB: big enough that no line is refused for space
    uint32_t rng = 777;
    auto next = [&rng]() { rng = rng * 1103515245u + 12345u; return (rng >> 8) & 0xffff; };
    time_t t = local_time(2026, 12, 21, 2, 0);
    PreallocTextLog log(&f.res, DIR_, "message", 1, 4096, 60);
    log.set_options(opts(0));
    struct Ev {
        bool ok;
        std::string line;
    };
    std::vector<Ev> evs;
    uint32_t refused = 0;
    for (unsigned i = 0; i < 3000; i++) {
        f.dev.fail_all_writes = (next() % 100) < 10;
        if (next() % 100 < 15) {
            f.dev.fail_write_at = f.dev.write_calls + 1 + next() % 3;   // may hit mid-line
        }
        std::string l(next() % (i % 7 == 0 ? 9000 : 1500), (char)('a' + i % 26));
        l += "#" + std::to_string(i);
        bool ok = log.append(t, l);
        refused += ok ? 0 : 1;
        evs.push_back(Ev{ok, l});
        if (next() % 10 == 0) {
            log.flush();
        }
        log.tick(t);
        t += next() % 5;
    }
    f.dev.fail_all_writes = false;
    CHECK(log.flush());
    CHECK_EQ(log.dropped(), refused);
    std::string txt = f.slot_text(0);
    std::string hdr = header("2026-12-21");
    CHECK(txt.compare(0, hdr.size(), hdr) == 0);
    size_t p = hdr.size();
    bool good = true;
    unsigned heads = 0;
    for (const Ev &e : evs) {
        size_t nl = txt.find('\n', p);
        std::string got = nl == std::string::npos ? std::string() : txt.substr(p, nl - p);
        if (e.ok) {
            if (got != e.line) {
                good = false;
                break;
            }
            p = nl + 1;
        } else if (nl != std::string::npos && got.size() > 6 &&
                   got.compare(got.size() - 6, 6, "#TRUNC") == 0 &&
                   got.size() - 6 < e.line.size() &&
                   e.line.compare(0, got.size() - 6, got, 0, got.size() - 6) == 0) {
            heads++;   // a truncated head always carries the marker
            p = nl + 1;
        }
    }
    CHECK(good);
    CHECK_EQ(p, txt.size());
    CHECK_EQ(f.dev.violations, 0u);
    printf("  failures: %u of %zu lines refused, %u truncated heads\n", refused, evs.size(),
           heads);
}

// ---------------------------------------------------------------------------------------------

struct ImageFixture {
    TextFixture text;
    FakeDev img;
    FakeResolver res;
    uint32_t slots, slot_sectors;
    ImageFixture(uint32_t n, uint32_t sectors)
        : text(4, 256), img(n * sectors + 2, 0xEE), slots(n), slot_sectors(sectors)
    {
        img.check_monotonic = false;   // image slots are overwritten when the ring wraps
        for (uint32_t i = 0; i < n; i++) {
            char p[64];
            snprintf(p, sizeof(p), "/sdcard/img/roi/%03u/%06u.jpg", i / 1000, i);
            res.add(p, &img, 1 + i * sectors, sectors);
        }
    }
    uint32_t lba(uint32_t slot) const { return 1 + slot * slot_sectors; }
};

static std::vector<uint8_t> fake_jpeg(size_t n, uint8_t seed)
{
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; i++) {
        v[i] = (uint8_t)(seed + i * 7);
    }
    if (n >= 4) {
        v[0] = 0xFF;
        v[1] = 0xD8;
        v[n - 2] = 0xFF;
        v[n - 1] = 0xD9;
    }
    return v;
}

static void test_image_store()
{
    ImageFixture f(5, 8);   // 5 slots of 4 KiB
    PreallocTextLog index(&f.text.res, "/sdcard/log/message", "images", 4);
    PreallocImageStore store(&f.res, "/sdcard/img", "roi", 5, 4096, &index);
    CHECK_EQ(store.slot_path(1234), std::string("/sdcard/img/roi/001/001234.jpg"));
    time_t t = local_time(2026, 12, 21, 17, 0);
    CHECK_EQ(store.max_image_bytes(), 4096u - PreallocImageStore::TRAILER_BYTES);
    CHECK(!store.begin(t));   // empty index
    CHECK(store.started());
    CHECK_EQ(store.next_slot(), 0u);

    std::vector<uint8_t> a = fake_jpeg(1000, 1);
    uint32_t slot = 99;
    CHECK(store.save(t, "20261221-170000_dig,1\n.jpg", a.data(), a.size(), &slot));
    CHECK_EQ(slot, 0u);
    std::string last;
    CHECK(index.last_line(t, last));
    CHECK_EQ(last, std::to_string((long long)t) + ",roi,0,1000,20261221-170000_dig_1_.jpg");
    std::vector<uint8_t> out;
    CHECK(store.read(0, 1000, out));
    CHECK(out == a);
    CHECK(store.read(0, 1000, out, (long long)t));
    CHECK(out == a);
    CHECK(!store.read(0, 1000, out, (long long)t + 1));   // another time: not this image
    CHECK(!store.read(0, 999, out));                       // another length
    // Only the front part is written: 2 sectors, the last padded with zeros and ending with
    // the trailer; the rest of the slot keeps its old bytes.
    CHECK_EQ(f.img.wcount[f.lba(0)], 1u);
    CHECK_EQ(f.img.wcount[f.lba(0) + 1], 1u);
    CHECK_EQ(f.img.wcount[f.lba(0) + 2], 0u);
    CHECK_EQ(f.img.data[(size_t)f.lba(0) * 512 + 1000], 0u);
    CHECK_EQ(f.img.data[(size_t)f.lba(0) * 512 + 1023 - 20], 0u);
    CHECK_EQ(memcmp(&f.img.data[(size_t)f.lba(0) * 512 + 1024 - 20], "AIMG", 4), 0);
    CHECK_EQ(f.img.data[(size_t)f.lba(0) * 512 + 1024], 0xEEu);

    // Oversize and empty images are refused without touching the ring.
    std::vector<uint8_t> big = fake_jpeg(4077, 2);
    CHECK(!store.save(t, "big.jpg", big.data(), big.size()));
    CHECK(!store.save(t, "empty.jpg", big.data(), 0));
    CHECK_EQ(store.next_slot(), 1u);
    CHECK(!store.read(0, 4077, out));
    std::vector<uint8_t> notjpeg(100, 0x11);
    CHECK(!store.save(t, "x.jpg", notjpeg.data(), notjpeg.size()));
    CHECK_EQ(store.next_slot(), 1u);

    // Exactly fills the slot with its trailer.
    std::vector<uint8_t> full = fake_jpeg(4076, 3);
    CHECK(store.save(t, "full.jpg", full.data(), full.size(), &slot));
    CHECK_EQ(slot, 1u);
    CHECK(store.read(1, 4076, out));
    CHECK(out == full);
    // A JPEG ending exactly on a sector boundary gets its trailer in one extra sector.
    std::vector<uint8_t> whole = fake_jpeg(2048, 5);
    ImageFixture g(1, 8);
    PreallocImageStore one(&g.res, "/sdcard/img", "roi", 1, 4096, nullptr);
    CHECK(one.save(t, "w.jpg", whole.data(), whole.size()));
    CHECK_EQ(g.img.wcount[g.lba(0) + 4], 1u);
    CHECK_EQ(g.img.wcount[g.lba(0) + 5], 0u);
    CHECK(one.read(0, 2048, out, (long long)t));
    CHECK(out == whole);
    std::vector<uint8_t> small(2048);
    CHECK(one.read(0, 2048, small.data(), small.size(), (long long)t));
    CHECK(small == whole);
    CHECK(!one.read(0, 2048, small.data(), 2047));

    // Ring wraparound: slots 2,3,4 then 0 again.
    for (uint32_t i = 2; i < 6; i++) {
        std::vector<uint8_t> j = fake_jpeg(600 + i * 100, (uint8_t)i);
        CHECK(store.save(t + i, "img" + std::to_string(i) + ".jpg", j.data(), j.size(), &slot));
        CHECK_EQ(slot, i % 5);
        CHECK(store.read(slot, j.size(), out));
        CHECK(out == j);
    }
    CHECK_EQ(store.next_slot(), 1u);
    CHECK(!store.read(5, 10, out));   // out of range

    // Another kind in the same index must not confuse recovery.
    CHECK(index.append(t + 10, std::to_string((long long)t + 10) + ",raw,3,5000,x.jpg"));

    // Reboot: recovery from the index (lines still in RAM count; flush them first anyway).
    CHECK(index.flush());
    PreallocImageStore again(&f.res, "/sdcard/img", "roi", 5, 4096, &index);
    CHECK(again.begin(t + 20));
    CHECK_EQ(again.next_slot(), 1u);

    // Recovery across a day boundary: nothing for roi today yet, newest is yesterday's.
    time_t tomorrow = local_time(2026, 12, 22, 0, 5);
    CHECK(index.append(tomorrow, std::to_string((long long)tomorrow) + ",raw,4,5000,y.jpg"));
    PreallocImageStore next_day(&f.res, "/sdcard/img", "roi", 5, 4096, &index);
    CHECK(next_day.begin(tomorrow));
    CHECK_EQ(next_day.next_slot(), 1u);
    // And from a fresh index object (reboot after midnight, yesterday only on the card).
    CHECK(index.flush());
    PreallocTextLog index2(&f.text.res, "/sdcard/log/message", "images", 4);
    PreallocImageStore rebooted(&f.res, "/sdcard/img", "roi", 5, 4096, &index2);
    CHECK(rebooted.begin(tomorrow + 60));
    CHECK_EQ(rebooted.next_slot(), 1u);
    // Two days later the newest line is still found (every retained day is searched).
    CHECK(rebooted.begin(local_time(2026, 12, 24, 12, 0)));
    CHECK_EQ(rebooted.next_slot(), 1u);
    // Beyond the index's retention (4 days) nothing is found: start at 0.
    CHECK(!rebooted.begin(local_time(2026, 12, 26, 12, 0)));
    CHECK_EQ(rebooted.next_slot(), 0u);

    // A failed image write advances the ring and adds no index line.
    f.img.fail_all_writes = true;
    std::vector<uint8_t> j = fake_jpeg(700, 9);
    CHECK(!rebooted.save(tomorrow + 70, "fail.jpg", j.data(), j.size(), &slot));
    CHECK_EQ(slot, 0u);
    CHECK_EQ(rebooted.next_slot(), 1u);
    f.img.fail_all_writes = false;
    CHECK(index2.last_line(tomorrow, last));
    CHECK(last.find("fail.jpg") == std::string::npos);

    // Index line parser.
    std::string k;
    uint32_t s = 0, l = 0;
    long long ut = 0;
    std::string good = "1797000000,roi,12,3456,a.jpg";
    CHECK(PreallocImageStore::parse_index_line(good.data(), good.size(), &k, &s, &l, &ut));
    CHECK(k == "roi" && s == 12 && l == 3456 && ut == 1797000000LL);
    std::string bad1 = "x,roi,1,2,n", bad2 = "1,roi,1,2", bad3 = "1,,1,2,n", bad4 = "1,r,99999999999,2,n";
    std::string bad5 = "1797000000,roi,12,3456,a.jp#TRUNC", bad6 = "1797000000,roi,12,34#TRUNC";
    CHECK(!PreallocImageStore::parse_index_line(bad5.data(), bad5.size(), &k, &s, &l, &ut));
    CHECK(!PreallocImageStore::parse_index_line(bad6.data(), bad6.size(), &k, &s, &l, &ut));
    CHECK(!PreallocImageStore::parse_index_line(bad1.data(), bad1.size(), &k, &s, &l, &ut));
    CHECK(!PreallocImageStore::parse_index_line(bad2.data(), bad2.size(), &k, &s, &l, &ut));
    CHECK(!PreallocImageStore::parse_index_line(bad3.data(), bad3.size(), &k, &s, &l, &ut));
    CHECK(!PreallocImageStore::parse_index_line(bad4.data(), bad4.size(), &k, &s, &l, &ut));
}

static void test_image_index_in_ram()
{
    // begin() must see index lines that are still only in the RAM block.
    ImageFixture f(3, 8);
    PreallocTextLog index(&f.text.res, "/sdcard/log/message", "images", 4);
    PreallocImageStore store(&f.res, "/sdcard/img", "roi", 3, 4096, &index);
    time_t t = local_time(2026, 12, 21, 18, 0);
    std::vector<uint8_t> j = fake_jpeg(512 - PreallocImageStore::TRAILER_BYTES, 4);
    CHECK(store.save(t, "a.jpg", j.data(), j.size()));
    CHECK(store.save(t, "b.jpg", j.data(), j.size()));
    CHECK_EQ(f.text.dev.write_calls, 0L);
    PreallocImageStore other(&f.res, "/sdcard/img", "roi", 3, 4096, &index);
    CHECK(other.begin(t));
    CHECK_EQ(other.next_slot(), 2u);
    CHECK_EQ(f.img.wcount[f.lba(0)], 1u);
    CHECK_EQ(f.img.wcount[f.lba(0) + 1], 0u);   // 492 bytes + trailer: exactly one sector
}

// --- regression tests for the review findings (from /tmp/review-C/adv) -----------------------

static bool all_zero_range(const FakeDev &dev, uint32_t lo, uint32_t hi)
{
    for (size_t i = (size_t)lo * 512; i < (size_t)hi * 512; i++) {
        if (dev.data[i]) {
            return false;
        }
    }
    return true;
}

static std::string slot_bytes(const FakeDev &dev, uint32_t lba, uint32_t sectors)
{
    return std::string((const char *)&dev.data[(size_t)lba * 512], (size_t)sectors * 512);
}

static void test_zero_sector_inside_text()
{
    // adv.cpp case 1 and hole2.cpp: a zeroed sector inside the text (card fault or torn write)
    // must not be taken for the end: nothing after it may be overwritten, appends go after the
    // real end, and readers skip the hole.
    for (uint32_t hole : {1u, 20u, 128u, 170u}) {
        TextFixture f(1, 1024);
        time_t t = local_time(2026, 12, 21, 9, 0);
        long day = PreallocTextLog::day_number(t);
        std::string expect = header("2026-12-21");
        {
            PreallocTextLog l(&f.res, DIR_, "message", 1);
            for (int i = 0; i < 2000; i++) {
                std::string line = "line " + std::to_string(i) + " xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx";
                CHECK(l.append(t, line));
                expect += line + "\n";
            }
            CHECK(l.flush());
        }
        uint32_t used = (uint32_t)((expect.size() + 511) / 512);
        CHECK(hole < used);
        memset(&f.dev.data[(size_t)(f.lba(0) + hole) * 512], 0, 512);
        std::string without = expect.substr(0, hole * 512) + expect.substr(hole * 512 + 512);
        f.dev.reset_counts();
        {
            PreallocTextLog l(&f.res, DIR_, "message", 1);
            std::string last;
            CHECK(l.last_line(t, last));   // found across the hole, from the card
            CHECK_EQ(last, std::string("line 1999 xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"));
            CHECK(l.append(t, "AFTER-HOLE"));
            CHECK(l.flush());
            std::string got;
            CHECK(read_all(l, day, got, 777));
            CHECK_EQ(got, without + "AFTER-HOLE\n");
        }
        CHECK_EQ(f.dev.violations, 0u);
        std::string all = slot_bytes(f.dev, f.lba(0), f.slot_sectors);
        CHECK_EQ(all.find("AFTER-HOLE"), expect.size());
        {
            PreallocTextLog l(&f.res, DIR_, "message", 1);
            CHECK(l.append(t, "AFTER-REBOOT"));
            CHECK(l.flush());
            std::string got;
            CHECK(read_all(l, day, got, 512));   // closed path is not used: day is open
            CHECK_EQ(got, without + "AFTER-HOLE\nAFTER-REBOOT\n");
        }
        {
            PreallocTextLog l(&f.res, DIR_, "message", 1);   // closed-day read from the card
            std::string got;
            CHECK(read_all(l, day, got, 4096));
            CHECK_EQ(got, without + "AFTER-HOLE\nAFTER-REBOOT\n");
            CHECK(l.read_day(day, got, 2048));
            CHECK_EQ(without.compare(0, got.size(), got), 0);
            CHECK(got.size() > 1900 && got.back() == '\n');
        }
        CHECK_EQ(f.dev.violations, 0u);
        CHECK(f.guards_intact());
    }
}

static void test_header_sector_lost()
{
    // Sector 0 of today's slot zeroed while text follows: the header is written back into the
    // zero sector and appends continue after the text; nothing non-zero is overwritten.
    TextFixture f(1, 256);
    time_t t = local_time(2026, 12, 21, 9, 0);
    std::string expect = header("2026-12-21");
    {
        PreallocTextLog l(&f.res, DIR_, "message", 1);
        for (int i = 0; i < 100; i++) {
            CHECK(l.append(t, make_line(i)));
            expect += make_line(i) + "\n";
        }
    }
    memset(&f.dev.data[(size_t)f.lba(0) * 512], 0, 512);
    f.dev.reset_counts();
    PreallocTextLog l(&f.res, DIR_, "message", 1);
    CHECK(l.append(t, "next"));
    CHECK(l.flush());
    std::string got;
    CHECK(read_all(l, PreallocTextLog::day_number(t), got));
    CHECK_EQ(got, header("2026-12-21") + expect.substr(512) + "next\n");
    CHECK_EQ(f.dev.violations, 0u);
}

static void test_image_begin_after_gap()
{
    // adv.cpp case 2: a day without captures must not restart the ring at slot 0.
    TextFixture tf(4, 256);
    PreallocTextLog idx(&tf.res, "/sdcard/log/message", "images", 4);
    ImageFixture f(10, 8);
    time_t d1 = local_time(2026, 12, 21, 9, 0);
    PreallocImageStore s(&f.res, "/sdcard/img", "roi", 10, 4096, &idx);
    CHECK(!s.begin(d1));
    std::vector<uint8_t> j = fake_jpeg(1000, 7);
    for (int i = 0; i < 6; i++) {
        CHECK(s.save(d1 + i, "a.jpg", j.data(), j.size()));
    }
    CHECK(idx.flush());
    CHECK_EQ(s.next_slot(), 6u);
    PreallocImageStore s2(&f.res, "/sdcard/img", "roi", 10, 4096, &idx);
    CHECK(s2.begin(local_time(2026, 12, 23, 9, 0)));   // nothing on the 22nd
    CHECK_EQ(s2.next_slot(), 6u);
    PreallocTextLog idx2(&tf.res, "/sdcard/log/message", "images", 4);   // after a reboot
    PreallocImageStore s3(&f.res, "/sdcard/img", "roi", 10, 4096, &idx2);
    CHECK(s3.begin(local_time(2026, 12, 24, 9, 0)));
    CHECK_EQ(s3.next_slot(), 6u);
    // An unreadable index day: begin() does not start (save() retries), and starts after three
    // failures with what it found.
    PreallocImageStore s4(&f.res, "/sdcard/img", "roi", 10, 4096, &idx2);
    tf.dev.fail_all_reads = true;
    CHECK(!s4.begin(local_time(2026, 12, 24, 9, 0)));
    CHECK(!s4.started());
    tf.dev.fail_all_reads = false;
    CHECK(s4.begin(local_time(2026, 12, 24, 9, 0)));
    CHECK_EQ(s4.next_slot(), 6u);
}

static void test_image_clock_unset()
{
    // adv.cpp case 2b: no images or index lines with a clock before 2020; begin() again after
    // the first time sync, or save() does it.
    TextFixture tf(4, 256);
    PreallocTextLog idx(&tf.res, "/sdcard/log/message", "images", 4);
    ImageFixture f(10, 8);
    time_t d1 = local_time(2026, 12, 21, 9, 0);
    {
        PreallocImageStore s(&f.res, "/sdcard/img", "roi", 10, 4096, &idx);
        std::vector<uint8_t> j = fake_jpeg(1000, 1);
        for (int i = 0; i < 3; i++) {
            CHECK(s.save(d1 + i, "a.jpg", j.data(), j.size()));
        }
    }
    PreallocImageStore s3(&f.res, "/sdcard/img", "roi", 10, 4096, &idx);
    CHECK(!s3.begin(1000));
    CHECK(!s3.started());
    std::vector<uint8_t> j = fake_jpeg(1000, 2);
    long w = f.img.write_calls;
    uint32_t dropped = idx.dropped();
    CHECK(!s3.save(1000, "b.jpg", j.data(), j.size()));
    CHECK_EQ(f.img.write_calls, w);
    CHECK_EQ(idx.dropped(), dropped);
    // First save after the time sync recovers the ring itself.
    uint32_t slot = 99;
    CHECK(s3.save(d1 + 100, "c.jpg", j.data(), j.size(), &slot));
    CHECK_EQ(slot, 3u);
    CHECK(s3.begin(d1 + 101));   // and begin() may be called again
    CHECK_EQ(s3.next_slot(), 4u);
}

static void test_image_stale_index()
{
    // A stale index line (slot reused after the ring wrapped, or a torn image write) must not
    // serve the wrong image.
    TextFixture tf(4, 256);
    PreallocTextLog idx(&tf.res, "/sdcard/log/message", "images", 4);
    ImageFixture f(2, 8);
    PreallocImageStore s(&f.res, "/sdcard/img", "roi", 2, 4096, &idx);
    time_t t = local_time(2026, 12, 21, 10, 0);
    std::vector<uint8_t> a = fake_jpeg(1500, 1), b = fake_jpeg(1500, 2), c = fake_jpeg(3000, 3);
    uint32_t sa, sb, sc;
    CHECK(s.save(t, "a.jpg", a.data(), a.size(), &sa));
    CHECK(s.save(t + 1, "b.jpg", b.data(), b.size(), &sb));
    std::vector<uint8_t> out;
    CHECK(s.read(sa, a.size(), out, (long long)t) && out == a);
    // Same length and slot, newer image: the old line's time no longer matches.
    CHECK(s.save(t + 2, "a2.jpg", b.data(), b.size(), &sc));
    CHECK_EQ(sc, sa);
    CHECK(!s.read(sa, a.size(), out, (long long)t));
    CHECK(s.read(sa, b.size(), out, (long long)t + 2) && out == b);
    // A torn write of a longer image: the old line's length/time no longer match, and the new
    // image's head without its trailer is not served either.
    f.img.fail_write_at = f.img.write_calls + 2;   // first chunk lands, the rest fails
    CHECK(!s.save(t + 3, "c.jpg", c.data(), c.size(), &sc));
    CHECK_EQ(sc, sb);
    CHECK(!s.read(sb, b.size(), out, (long long)t + 1));
    CHECK(!s.read(sb, c.size(), out));
    // A flipped byte fails the CRC.
    CHECK(s.save(t + 4, "c.jpg", c.data(), c.size(), &sc));
    CHECK(s.read(sc, c.size(), out, (long long)t + 4) && out == c);
    f.img.data[(size_t)f.lba(sc) * 512 + 100] ^= 1;
    CHECK(!s.read(sc, c.size(), out));
    CHECK(out.empty());
    CHECK_EQ(PreallocImageStore::crc32((const uint8_t *)"123456789", 9), 0xCBF43926u);
}

static void test_dead_card_backoff()
{
    // adv.cpp case 3: a dead card is not probed for every log line.
    FakeResolver res;
    res.fail = true;
    PreallocTextLog l(&res, DIR_, "message", 32);
    time_t t = local_time(2026, 12, 21, 9, 0);
    for (int i = 0; i < 1000; i++) {
        CHECK(!l.append(t + i / 100, "x"));   // 10 s of logging
    }
    CHECK(res.calls <= 32);   // one probe (the slot scan), then back-off
    CHECK_EQ(l.dropped(), 1000u);
    CHECK(l.io_errors() >= 1u);
    long calls = res.calls;
    CHECK(!l.append(t + 31, "x"));   // back-off over: one more probe
    CHECK(res.calls > calls);
    CHECK(res.calls <= calls + 32);

    // Device I/O errors with an open day: lines in the RAM block keep going, the full block is
    // not retried for every line, and everything is written once the card answers again.
    TextFixture f(1, 256);
    PreallocTextLog g(&f.res, DIR_, "message", 1, 4096);
    PreallocTextOptions o;
    o.retry_seconds = 45;
    g.set_options(o);
    std::string expect = header("2026-12-21");
    unsigned i = 0;
    while (expect.size() < 3900) {
        CHECK(g.append(t, make_line(i)));
        expect += make_line(i++) + "\n";
    }
    f.dev.fail_all_writes = true;
    CHECK(!g.append(t, std::string(400, 'L')));   // needs the block written: fails, backs off
    long writes = f.dev.write_calls;
    for (int k = 0; k < 500; k++) {
        CHECK(!g.append(t + 10, std::string(400, 'M')));
    }
    CHECK_EQ(f.dev.write_calls, writes);   // no write attempts during the back-off
    g.tick(t + 30);
    CHECK_EQ(f.dev.write_calls, writes);
    f.dev.fail_all_writes = false;
    CHECK(g.append(t + 46, "back"));   // back-off over: the block is retried and written
    expect += "back\n";
    CHECK(g.flush());
    CHECK_EQ(f.slot_text(0), expect);
    CHECK_EQ(g.dropped(), 501u);
    CHECK_EQ(f.dev.violations, 0u);
}

static void test_preclear_bounded()
{
    // adv.cpp case 4: the midnight clear must not be one big synchronous rewrite. tick()
    // clears tomorrow's slot a bounded number of sectors at a time in the evening, backwards
    // and header last; the first line after midnight then writes almost nothing.
    const unsigned S = 8192;
    TextFixture f(2, S);
    time_t day1 = local_time(2026, 12, 21, 9, 0);
    {
        // Fill both slots: the 20th (slot of the 22nd) and the 21st.
        PreallocTextLog l(&f.res, DIR_, "message", 2);
        std::string line(200, 'q');
        time_t d0 = local_time(2026, 12, 20, 9, 0);
        while (l.append(d0, line)) {
        }
        CHECK(l.append(day1, line));
        CHECK(l.flush());
    }
    long day0 = PreallocTextLog::day_number(local_time(2026, 12, 20, 9, 0));
    unsigned s0 = (unsigned)(day0 % 2);
    uint32_t lo = f.lba(s0), hi = lo + S;
    f.dev.reset_counts();
    f.dev.clear_ranges.push_back(std::make_pair(lo, hi));
    PreallocTextLog l(&f.res, DIR_, "message", 2);
    l.set_options(opts(30, 256, 6 * 3600));
    CHECK(l.append(day1, "morning"));
    l.tick(local_time(2026, 12, 21, 12, 0));   // outside the window: no clearing
    CHECK_EQ(f.dev.total_sector_writes(lo, hi), 0u);
    unsigned ticks = 0;
    uint64_t max_per_tick = 0;
    std::vector<std::pair<uint32_t, uint32_t>> clears;
    for (time_t t = local_time(2026, 12, 21, 18, 0); t < local_time(2026, 12, 22, 0, 0); t += 30) {
        uint64_t before = f.dev.total_sector_writes(lo, hi);
        size_t log_before = f.dev.write_log.size();
        l.tick(t);
        uint64_t n = f.dev.total_sector_writes(lo, hi) - before;
        max_per_tick = n > max_per_tick ? n : max_per_tick;
        for (size_t k = log_before; k < f.dev.write_log.size(); k++) {
            if (f.dev.write_log[k].first >= lo && f.dev.write_log[k].first < hi) {
                clears.push_back(f.dev.write_log[k]);
            }
        }
        ticks++;
    }
    CHECK(max_per_tick <= 256u);
    CHECK(max_per_tick > 0u);
    // Strictly backwards, sector 0 alone and last.
    bool desc = true;
    for (size_t k = 1; k < clears.size(); k++) {
        desc = desc && clears[k].first + clears[k].second <= clears[k - 1].first;
    }
    CHECK(desc);
    CHECK(!clears.empty() && clears.back().first == lo && clears.back().second == 1u);
    CHECK(all_zero_range(f.dev, lo, hi));
    CHECK_EQ(f.dev.violations, 0u);
    // Before midnight the day stays readable in full on the other slot; after midnight the
    // first line writes nothing synchronously (the header is written with the first block).
    long w2 = f.dev.write_calls;
    CHECK(l.append(local_time(2026, 12, 22, 0, 0, 5), "new day"));
    CHECK(f.dev.write_calls - w2 <= 1);   // only the flush of the 21st's partial block
    CHECK(l.flush());
    CHECK_EQ(f.slot_text(s0), header("2026-12-22") + "new day\n");
    printf("  preclear: %u ticks, max %llu sectors per tick, %zu clearing writes\n", ticks,
           (unsigned long long)max_per_tick, clears.size());

    // Without ticks the day change still clears synchronously (fallback), and a pre-clear that
    // was cut short (reboot) is finished from where it stopped.
    TextFixture g(2, 512);
    {
        PreallocTextLog a(&g.res, DIR_, "message", 2);
        for (unsigned i = 0; i < 1000; i++) {
            CHECK(a.append(local_time(2026, 12, 20, 9, 0), make_line(i)));
        }
        CHECK(a.append(day1, "x"));
        CHECK(a.flush());
        a.set_options(opts(30, 16, 6 * 3600));
        a.tick(local_time(2026, 12, 21, 23, 0));   // clears 16 sectors only
    }
    uint32_t glo = g.lba(s0);
    g.dev.reset_counts();
    g.dev.clear_ranges.push_back(std::make_pair(glo, glo + 512));
    PreallocTextLog b(&g.res, DIR_, "message", 2);
    CHECK(b.append(local_time(2026, 12, 22, 0, 1), "y"));
    CHECK(b.flush());
    CHECK_EQ(g.slot_text(s0), header("2026-12-22") + "y\n");
    CHECK_EQ(g.dev.violations, 0u);
    CHECK(g.dev.clear_sector_writes > 0u);
}

static void test_bad_manifest_and_caps()
{
    // Huge slot counts must not allocate per-slot tables or crash: the writers are disabled.
    FakeResolver res;
    PreallocTextLog big(&res, DIR_, "message", 1000000);
    CHECK_EQ(big.slot_count(), 0u);
    CHECK(!big.append(local_time(2026, 12, 21, 9, 0), "x"));
    CHECK_EQ(big.dropped(), 1u);
    std::string out;
    CHECK(!big.read_day(20808, out, 100));
    big.tick(local_time(2026, 12, 21, 9, 0));
    CHECK(big.flush());
    PreallocTextLog ok(&res, DIR_, "message", PreallocTextLog::MAX_SLOTS, 1 << 20);
    CHECK_EQ(ok.slot_count(), PreallocTextLog::MAX_SLOTS);
    PreallocImageStore img(&res, "/sdcard/img", "roi", 2000000, 4096, nullptr);
    CHECK_EQ(img.slot_count(), 0u);
    PreallocImageStore img2(&res, "/sdcard/img", "roi", 10, 64u * 1024 * 1024, nullptr);
    CHECK_EQ(img2.slot_count(), 0u);
    std::vector<uint8_t> j = fake_jpeg(100, 1);
    CHECK(!img2.save(local_time(2026, 12, 21, 9, 0), "a.jpg", j.data(), j.size()));
}

static void test_read_day_chunk()
{
    // Chunked reads give the same text for any buffer size, from RAM and from the card.
    TextFixture f(2, 512);
    PreallocTextLog l(&f.res, DIR_, "message", 2, 4096);
    time_t t = local_time(2026, 12, 21, 9, 0);
    long day = PreallocTextLog::day_number(t);
    std::string expect = header("2026-12-21");
    for (unsigned i = 0; i < 700; i++) {
        CHECK(l.append(t, make_line(i)));
        expect += make_line(i) + "\n";
    }
    for (size_t chunk : {1u, 7u, 511u, 512u, 513u, 4096u, 9000u, 300000u}) {
        std::string got;
        CHECK(read_all(l, day, got, chunk));
        CHECK(got == expect);
    }
    CHECK(l.flush());
    PreallocTextLog r(&f.res, DIR_, "message", 2, 4096);
    for (size_t chunk : {1u, 100u, 512u, 1024u, 65536u}) {
        std::string got;
        CHECK(read_all(r, day, got, chunk));
        CHECK(got == expect);
    }
    // Offsets in the middle, and past the end.
    char buf[64];
    size_t n;
    uint64_t next;
    bool eof;
    CHECK(r.read_day_chunk(day, 1000, buf, sizeof(buf), &n, &next, &eof));
    CHECK_EQ(n, sizeof(buf));
    CHECK_EQ(std::string(buf, n), expect.substr(1000, 64));
    CHECK_EQ(next, (uint64_t)1064);
    CHECK(!eof);
    CHECK(r.read_day_chunk(day, expect.size(), buf, sizeof(buf), &n, &next, &eof));
    CHECK(eof && n == 0);
    CHECK(!r.read_day_chunk(day - 1, 0, buf, sizeof(buf), &n, &next, &eof));
    CHECK(!r.read_day_chunk(day, 0, nullptr, 10, &n, &next, &eof));
}

static void test_day_text_end_and_slot_day()
{
    // day_text_end() is where read_day_chunk() stops (RAM lines included); slot_day() names the
    // day in each slot header, and the open day even before its header reached the card.
    TextFixture f(4, 256);
    PreallocTextLog l(&f.res, DIR_, "message", 4, 4096);
    l.set_options(opts(30, 128, 6 * 3600, 0));
    time_t t1 = local_time(2026, 12, 20, 9, 0);
    time_t t2 = local_time(2026, 12, 21, 9, 0);
    long d1 = PreallocTextLog::day_number(t1), d2 = PreallocTextLog::day_number(t2);
    uint64_t end = 0;
    long d = 0;
    CHECK_EQ(l.day_text_end(d1, &end), PreallocTextLog::FIND_NONE);
    for (unsigned s = 0; s < 4; s++) {
        CHECK_EQ(l.slot_day(s, &d), PreallocTextLog::FIND_NONE);
        CHECK_EQ(d, LONG_MIN);
    }
    std::string e1 = header("2026-12-20");
    for (unsigned i = 0; i < 50; i++) {
        CHECK(l.append(t1, make_line(i)));
        e1 += make_line(i) + "\n";
    }
    // Open day, nothing flushed yet: from RAM.
    CHECK_EQ(l.day_text_end(d1, &end), PreallocTextLog::FIND_FOUND);
    CHECK_EQ(end, (uint64_t)e1.size());
    CHECK_EQ(l.slot_day((unsigned)(d1 % 4), &d), PreallocTextLog::FIND_FOUND);
    CHECK_EQ(d, d1);
    std::string e2 = header("2026-12-21");
    for (unsigned i = 0; i < 30; i++) {
        CHECK(l.append(t2, make_line(i)));
        e2 += make_line(i) + "\n";
    }
    CHECK(l.flush());
    // Closed day from the card, open day from RAM + card.
    CHECK_EQ(l.day_text_end(d1, &end), PreallocTextLog::FIND_FOUND);
    CHECK_EQ(end, (uint64_t)e1.size());
    CHECK_EQ(l.day_text_end(d2, &end), PreallocTextLog::FIND_FOUND);
    CHECK_EQ(end, (uint64_t)e2.size());
    CHECK_EQ(l.day_text_end(d2 + 1, &end), PreallocTextLog::FIND_NONE);
    // A fresh object sees the same from the card.
    PreallocTextLog r(&f.res, DIR_, "message", 4, 4096);
    CHECK_EQ(r.day_text_end(d2, &end), PreallocTextLog::FIND_FOUND);
    CHECK_EQ(end, (uint64_t)e2.size());
    std::set<long> days;
    for (unsigned s = 0; s < 4; s++) {
        PreallocTextLog::FindResult fr = r.slot_day(s, &d);
        CHECK(fr != PreallocTextLog::FIND_ERROR);
        if (fr == PreallocTextLog::FIND_FOUND) {
            days.insert(d);
        }
    }
    CHECK(days == std::set<long>({d1, d2}));
    CHECK_EQ(r.slot_day(4, &d), PreallocTextLog::FIND_NONE);
    // Reading from the end gives nothing more.
    char buf[16];
    size_t n = 1;
    uint64_t next = 0;
    bool eof = false;
    CHECK(r.read_day_chunk(d2, end, buf, sizeof(buf), &n, &next, &eof));
    CHECK(eof && n == 0);
    // I/O errors are FIND_ERROR, not "no such day".
    f.dev.fail_all_reads = true;
    PreallocTextLog q(&f.res, DIR_, "message", 4, 4096);
    CHECK_EQ(q.slot_day((unsigned)(d1 % 4), &d), PreallocTextLog::FIND_ERROR);
    CHECK_EQ(q.day_text_end(d1, &end), PreallocTextLog::FIND_ERROR);
    f.dev.fail_all_reads = false;
}

static void test_card_swap_invalidate()
{
    // Cached extents must not outlive a card swap: after invalidate() (or an I/O error) the
    // open slot is re-resolved and its header re-checked before anything is written.
    TextFixture f(1, 256);
    FakeDev other(f.dev.data.size() / 512);
    PreallocTextLog l(&f.res, DIR_, "message", 1);
    l.set_options(opts(0));
    time_t t = local_time(2026, 12, 21, 9, 0);
    CHECK(l.append(t, "a"));
    CHECK(l.flush());
    CHECK(l.append(t, "b"));
    // Same card, remounted: RAM lines are kept.
    l.invalidate();
    long calls = f.res.calls;
    CHECK(l.flush());
    CHECK(f.res.calls > calls);
    CHECK_EQ(f.slot_text(0), header("2026-12-21") + "a\nb\n");
    // Another card in the slot (other contents at that place): nothing is written there, the
    // lines in RAM are counted as dropped, and the day is opened again on the new card.
    CHECK(l.append(t, "c"));
    std::string foreign = "# aiote slot day=2026-12-01 kind=message\nold\n";
    memcpy(&other.data[(size_t)f.lba(0) * 512], foreign.data(), foreign.size());
    f.res.add(std::string(DIR_) + "/slot_00.txt", &other, f.lba(0) + 0, 256);
    other.clear_ranges.push_back(std::make_pair(f.lba(0), f.lba(0) + 256));
    l.invalidate();
    long w = other.write_calls;
    CHECK(!l.flush());
    CHECK_EQ(other.write_calls, w);
    CHECK_EQ(l.dropped(), 1u);
    CHECK(l.append(t, "d"));
    CHECK(l.flush());
    CHECK_EQ(other.text(f.lba(0), 256), header("2026-12-21") + "d\n");
    CHECK_EQ(other.violations, 0u);
    // An I/O error drops the extent cache too: the retry re-resolves and re-checks the header.
    other.fail_write_at = other.write_calls + 1;
    CHECK(l.append(t, "e"));
    CHECK(!l.flush());
    calls = f.res.calls;
    CHECK(l.flush());
    CHECK(f.res.calls > calls);
    CHECK_EQ(other.text(f.lba(0), 256), header("2026-12-21") + "d\ne\n");
    CHECK_EQ(l.dropped(), 1u);
}

static void test_clock_jump()
{
    // A bad forward clock jump must not wipe a retained day.
    TextFixture f(4, 256);
    PreallocTextLog l(&f.res, DIR_, "message", 4);
    time_t t = local_time(2026, 12, 21, 9, 0);
    long day = PreallocTextLog::day_number(t);
    for (long d = 0; d < 4; d++) {
        CHECK(l.append(t - (3 - d) * 86400, "day " + std::to_string(d)));
    }
    CHECK(l.flush());
    std::string snapshot = slot_bytes(f.dev, f.lba(0), 4 * 256);
    // One bad timestamp 101 days ahead (slot of the 18th), then the clock is right again.
    time_t bad = t + 101 * 86400;
    CHECK(l.append(bad, "glitch"));
    CHECK_EQ(l.current_day(), day);
    CHECK(l.append(t + 60, "fine"));
    CHECK(l.flush());
    std::string txt;
    CHECK(read_all(l, day - 3, txt));
    CHECK_EQ(txt, header("2026-12-18") + "day 0\n");
    CHECK(read_all(l, day, txt));
    CHECK_EQ(txt, header("2026-12-21") + "day 3\nglitch\nfine\n");
    for (unsigned sl = 0; sl < 4; sl++) {   // the other three days are untouched
        if (sl != (unsigned)(day % 4)) {
            CHECK(slot_bytes(f.dev, f.lba(sl), 256) == snapshot.substr((size_t)sl * 256 * 512, 256 * 512));
        }
    }
    // A lasting jump is accepted once seen twice at least 10 minutes apart.
    CHECK(l.append(bad, "j1"));
    CHECK(l.append(bad + 300, "j2"));
    CHECK_EQ(l.current_day(), day);
    CHECK(l.append(bad + 600, "j3"));
    CHECK_EQ(l.current_day(), day + 101);
    CHECK(l.flush());
    CHECK(read_all(l, day + 101, txt));
    CHECK_EQ(txt, header("2027-04-01") + "j3\n");
    // Same at boot: the newest day on the card is the reference.
    TextFixture g(4, 256);
    {
        PreallocTextLog a(&g.res, DIR_, "message", 4);
        CHECK(a.append(t, "today"));
    }
    PreallocTextLog b(&g.res, DIR_, "message", 4);
    CHECK(b.append(t + 5 * 86400, "far"));
    CHECK_EQ(b.current_day(), day);
    CHECK(b.append(t + 86400, "tomorrow"));   // the next day is fine at once
    CHECK_EQ(b.current_day(), day + 1);
    // Backwards beyond the retained window needs confirmation too.
    CHECK(b.append(t - 10 * 86400, "old"));
    CHECK_EQ(b.current_day(), day + 1);
    PreallocTextLog c(&g.res, DIR_, "message", 4);
    c.set_options(opts(30, 128, 6 * 3600, 0));   // check off
    CHECK(c.append(t + 5 * 86400, "far"));
    CHECK_EQ(c.current_day(), day + 5);
}

static void test_concurrent_try_lock()
{
    // Without the external mutex, overlapping calls are refused, never interleaved.
    TextFixture f(1, 4096);
    PreallocTextLog l(&f.res, DIR_, "message", 1);
    time_t t = local_time(2026, 12, 21, 9, 0);
    const int N = 20000;
    int ok[2] = {0, 0};
    auto worker = [&](int id) {
        for (int i = 0; i < N; i++) {
            if (l.append(t, (id ? "B" : "A") + std::to_string(i))) {
                ok[id]++;
            }
            std::this_thread::yield();
        }
    };
    std::thread a(worker, 0), b(worker, 1);
    a.join();
    b.join();
    CHECK(l.flush());
    CHECK_EQ((uint32_t)(ok[0] + ok[1]) + l.dropped(), (uint32_t)(2 * N));
    std::string got;
    CHECK(read_all(l, PreallocTextLog::day_number(t), got));
    size_t lines = 0;
    for (char c : got) {
        lines += c == '\n';
    }
    CHECK_EQ(lines, (size_t)(ok[0] + ok[1] + 1));
    printf("  try-lock: %d + %d accepted, %u refused\n", ok[0], ok[1], l.dropped());
}

// Day of a slot header, parsed independently of the writer.
static long test_header_day(const uint8_t *p)
{
    char b[80];
    memcpy(b, p, sizeof(b) - 1);
    b[sizeof(b) - 1] = 0;
    int y, m, d;
    char kind[16];
    if (sscanf(b, "# aiote slot day=%4d-%2d-%2d kind=%15s", &y, &m, &d, kind) != 4) {
        return LONG_MIN;
    }
    char date[16];
    snprintf(date, sizeof(date), "%04d-%02d-%02d", y % 10000, m % 100, d % 100);
    if (memcmp(p, header(date, kind).data(), 512) != 0) {
        return LONG_MIN;   // torn or damaged header sector
    }
    return PreallocTextLog::day_number(local_time(y, m, d, 12, 0));
}

struct VecStager : PreallocTextLog::LineStager {
    std::vector<std::string> lines;
    size_t room = 1000;
    bool pending() override { return !lines.empty(); }
    bool stage(time_t, const char *line, size_t len) override
    {
        if (lines.size() >= room) {
            return false;
        }
        lines.push_back(std::string(line, len));
        return true;
    }
};

// deferred: the storage_service way (set_stager(), append_now(), open_step() with a small
// random clear budget, lines fed back after each step), so power cuts also hit budgeted clears.
static void run_multiday_random_crashes(bool deferred)
{
    // Many days over few slots (each slot is reused many times), with flushes, ticks (some days
    // none, so the day change clears synchronously), orderly reboots, power cuts at random
    // writes (also inside the incremental and the synchronous clear, with torn sectors), and
    // zeroed sectors injected into the text. The fake device allows exactly three kinds of
    // change to a non-zero byte: crash garbage after the last complete line (computed here from
    // the card after each power cut), and all-zero writes into a slot whose header day has
    // expired (older than the S - 1 newest days). Anything else is a violation.
    const unsigned S = 4;
    const uint32_t SS = 256;   // 128 KiB slots
    TextFixture f(S, SS);
    uint32_t rng = getenv("MDSEED") ? (uint32_t)atol(getenv("MDSEED")) : 4242;
    auto next = [&rng]() { rng = rng * 1103515245u + 12345u; return (rng >> 8) & 0xffff; };
    time_t t = local_time(2026, 11, 1, 0, 30);
    long now_day = PreallocTextLog::day_number(t);
    std::set<uint32_t> garbage;
    f.dev.rewrite_ok = [&garbage](uint32_t lba) { return garbage.count(lba) != 0; };
    std::map<unsigned, long> torn_header_day;   // slot -> day whose first header write tore
    f.dev.clear_ok = [&](uint32_t lba) {
        if (lba < GUARD || lba >= GUARD + S * SS) {
            return false;
        }
        unsigned sl = (lba - GUARD) / SS;
        long h = test_header_day(&f.dev.data[(size_t)f.lba(sl) * 512]);
        if (h == LONG_MIN && torn_header_day.count(sl)) {
            h = torn_header_day[sl];
        }
        return h != LONG_MIN && h <= now_day + 1 - (long)S;
    };
    struct Epoch {
        long id;
        std::vector<std::string> lines;
    };
    std::map<long, std::vector<Epoch>> model;
    std::set<long> holey;
    long epoch = 0;
    PreallocTextOptions o = opts(0, 8, 4 * 3600);
    VecStager stager;
    auto make = [&]() {
        PreallocTextLog *l = new PreallocTextLog(&f.res, DIR_, "message", S, 4096, 60);
        l->set_options(o);
        stager.lines.clear();   // staged lines are RAM: lost with a reboot or power cut
        if (deferred) {
            l->set_stager(&stager);
        }
        return l;
    };
    unsigned budgeted_opens = 0, blocks_moved_aside = 0;
    auto record = [&](PreallocTextLog *l, const std::string &line) {
        std::vector<Epoch> &ep = model[l->current_day()];
        if (ep.empty() || ep.back().id != epoch) {
            ep.push_back(Epoch{epoch, {}});
        }
        ep.back().lines.push_back(line);
    };
    // Feed staged lines back as the tick task does (at the current time).
    auto feed = [&](PreallocTextLog *l, time_t now) {
        while (!stager.lines.empty() && !f.dev.dead) {
            const std::string line = stager.lines.front();
            PreallocTextLog::AppendStatus st = l->append_now(now, line.data(), line.size());
            if (st == PreallocTextLog::APPEND_NEED_OPEN) {
                PreallocTextLog::OpenStatus os = l->open_step(now, 1 + next() % 64);
                if (os == PreallocTextLog::OPEN_BUSY) {
                    budgeted_opens++;
                    return;
                }
                st = os == PreallocTextLog::OPEN_READY ? l->append_now(now, line.data(), line.size())
                                                       : PreallocTextLog::APPEND_DROPPED;
            }
            if (st == PreallocTextLog::APPEND_OK) {
                CHECK_EQ(l->current_day(), PreallocTextLog::day_number(now));
                record(l, line);
            }
            stager.lines.erase(stager.lines.begin());
        }
    };
    PreallocTextLog *log = make();
    unsigned crashes = 0, clear_crashes = 0, torn_zero = 0, holes = 0, reboots = 0;
    unsigned verified_days = 0, sync_clears = 0, lines_ok = 0;
    bool ticks_today = true;
    long ticks_day = now_day;

    unsigned cur_step = 0;
    auto verify = [&](PreallocTextLog &l) {
        for (auto &kv : model) {
            long d = kv.first;
            // Only the S - 1 newest days are fully retained: the oldest slot may be in the
            // middle of being cleared (torn clearing writes leave short holes there).
            if (d <= now_day + 1 - (long)S || holey.count(d)) {
                continue;
            }
            unsigned sl = (unsigned)(d % S);
            if (test_header_day(&f.dev.data[(size_t)f.lba(sl) * 512]) != d &&
                !(l.current_day() == d)) {
                continue;   // pre-cleared already, or never reached the card
            }
            std::string txt;
            bool ok = read_all(l, d, txt, 1 + next() % 5000);
            if (!ok) {
                fprintf(stderr, "  step %u day %ld: read failed (open %ld, header %ld, io %u)\n", cur_step, d,
                        l.current_day(), test_header_day(&f.dev.data[(size_t)f.lba(sl) * 512]),
                        l.io_errors());
            }
            CHECK(ok);
            if (!ok) {
                continue;
            }
            char date[32];
            {
                time_t base = local_time(2026, 1, 1, 12, 0);
                time_t noon = base + (d - PreallocTextLog::day_number(base)) * 86400;
                struct tm tm;
                localtime_r(&noon, &tm);
                strftime(date, sizeof(date), "%Y-%m-%d", &tm);
            }
            std::string h = header(date);
            bool good = txt.compare(0, h.size(), h) == 0;
            // Every line read must continue the current epoch, or start a later one: lines lost
            // in a power cut are always a suffix of an epoch.
            size_t p = h.size(), ei = 0, li = 0;
            const std::vector<Epoch> &ep = kv.second;
            while (good && p < txt.size()) {
                size_t nl = txt.find('\n', p);
                if (nl == std::string::npos) {
                    good = false;
                    break;
                }
                std::string line = txt.substr(p, nl - p);
                p = nl + 1;
                for (;;) {
                    if (ei >= ep.size()) {
                        good = false;
                        break;
                    }
                    if (li < ep[ei].lines.size() && ep[ei].lines[li] == line) {
                        li++;
                        lines_ok++;
                        break;
                    }
                    ei++;
                    li = 0;
                }
            }
            if (!good) {
                fprintf(stderr, "  day %ld: content does not match the model (open %ld)\n", d,
                        l.current_day());
            }
            CHECK(good);
            verified_days++;
        }
    };

    for (unsigned step = 0; step < 6000; step++) {
        cur_step = step;
        long d = PreallocTextLog::day_number(t);
        if (d != ticks_day) {
            ticks_day = d;
            ticks_today = next() % 4 != 0;   // one day in four: no ticks (synchronous clear)
        }
        now_day = d;
        unsigned op = next() % 100;
        if (op < 70) {
            std::string l(next() % 400, (char)('a' + step % 26));
            l = "#" + std::to_string(step) + " " + l;
            long w0 = f.dev.write_calls;
            uint32_t c0 = f.dev.clear_sector_writes;
            long before_day = log->current_day();
            size_t staged = stager.lines.size();
            bool was_pending = log->block_pending();
            if (log->append(t, l) && stager.lines.size() == staged) {
                CHECK_EQ(log->current_day(), d);
                record(log, l);
            }
            if (deferred) {
                CHECK_EQ(f.dev.write_calls, w0);   // deferred append(): never a card write
                blocks_moved_aside += !was_pending && log->block_pending();
                feed(log, t);
            }
            if (before_day != d && f.dev.clear_sector_writes > c0 && f.dev.write_calls > w0) {
                sync_clears++;
            }
        } else if (op < 85) {
            if (ticks_today) {
                log->tick(t);
            }
            if (deferred) {
                feed(log, t);
            }
        } else if (op < 90) {
            log->flush();
        } else if (op < 93) {
            if (!f.dev.dead) {
                delete log;   // orderly reboot (unless the power cut hits its flush)
                log = nullptr;
                if (!f.dev.dead) {
                    epoch++;
                    reboots++;
                    log = make();
                    verify(*log);
                }
            }
        } else if (op < 98) {
            if (f.dev.crash_at < 0) {
                f.dev.crash_at = f.dev.write_calls + 1 + next() % 6;
                f.dev.torn_sectors = next() % 9;
                f.dev.torn_bytes = next() % 2 ? next() % 512 : 0;
                f.dev.torn_zero_rest = next() % 2;
            }
        } else {
            // Card fault: zero one sector inside the written text of a random slot (not the
            // header sector), and mark that slot's day as not checkable.
            unsigned sl = next() % S;
            long h = test_header_day(&f.dev.data[(size_t)f.lba(sl) * 512]);
            uint32_t used = 0;
            for (uint32_t k = SS; k-- > 1;) {
                if (!all_zero_range(f.dev, f.lba(sl) + k, f.lba(sl) + k + 1)) {
                    used = k;
                    break;
                }
            }
            if (h != LONG_MIN && used > 2) {
                uint32_t k = 1 + next() % (used - 1);
                memset(&f.dev.data[(size_t)(f.lba(sl) + k) * 512], 0, 512);
                holey.insert(h);
                holes++;
            }
        }
        if (f.dev.dead) {
            // A power cut happened during the last call. Did it hit a clearing write?
            crashes++;
            if (f.dev.crash_was_zero) {
                clear_crashes++;
                // A torn clear of a header sector leaves a damaged header on an expired slot.
                for (unsigned sl = 0; sl < S; sl++) {
                    if (f.dev.torn_lba == f.lba(sl) || f.dev.crash_lba == f.lba(sl)) {
                        torn_header_day[sl] = LONG_MIN + 1;
                    }
                }
            }
            if (f.dev.torn_zeroed_text) {
                torn_zero++;
                for (unsigned sl = 0; sl < S; sl++) {
                    if (f.dev.torn_lba >= f.lba(sl) && f.dev.torn_lba < f.lba(sl) + SS) {
                        long h = test_header_day(&f.dev.data[(size_t)f.lba(sl) * 512]);
                        holey.insert(h);
                        holey.insert(d);
                    }
                }
            }
            delete log;   // its writes fail: the power is off
            f.dev.power_on();
            epoch++;
            // Crash garbage: bytes after the last '\n' up to the last non-zero byte of each slot
            // (computed from the card, not by the writer's algorithm).
            garbage.clear();
            for (unsigned sl = 0; sl < S; sl++) {
                size_t base = (size_t)f.lba(sl) * 512, n = (size_t)SS * 512, last_nz = n;
                for (size_t i = n; i-- > 0;) {
                    if (f.dev.data[base + i]) {
                        last_nz = i;
                        break;
                    }
                }
                if (last_nz == n) {
                    continue;
                }
                size_t nl = last_nz + 1;
                while (nl > 0 && f.dev.data[base + nl - 1] != '\n') {
                    nl--;
                }
                for (size_t i = nl / 512; i <= last_nz / 512; i++) {
                    if (nl <= last_nz) {
                        garbage.insert(f.lba(sl) + (uint32_t)i);
                    }
                }
                if (nl == 0) {
                    torn_header_day[sl] = d;   // the header itself is crash garbage
                }
            }
            log = make();
            verify(*log);
        }
        t += next() % 1200;   // up to 20 minutes per step
    }
    if (!f.dev.dead) {
        f.dev.crash_at = -1;   // no power cut in the final orderly shutdown
    }
    delete log;
    f.dev.power_on();
    log = make();
    verify(*log);
    delete log;
    CHECK_EQ(f.dev.violations, 0u);
    if (f.dev.violations) {
        for (uint32_t v : f.dev.violation_lbas) {
            fprintf(stderr, "  violation at slot %u sector %u\n", (v - GUARD) / SS, (v - GUARD) % SS);
        }
    }
    CHECK(f.guards_intact());
    CHECK(crashes > 50);
    CHECK(clear_crashes > 0);
    CHECK(deferred ? budgeted_opens > 0 : sync_clears > 0);
    CHECK(!deferred || blocks_moved_aside > 20);
    if (deferred) {
        printf("  multiday (deferred): %u full blocks waited in RAM for a tick\n", blocks_moved_aside);
    }
    CHECK(f.dev.clear_sector_writes > 0);
    CHECK(verified_days > 100);
    printf("  multiday%s: %ld days, %u reboots, %u power cuts (%u inside a clear, %u tore text), "
           "%u holes, %u sync clears, %u budgeted open steps, %u cleared sectors, %u garbage "
           "rewrites, %u days / %u lines verified\n", deferred ? " (deferred)" : "",
           now_day - PreallocTextLog::day_number(local_time(2026, 11, 1, 0, 30)) + 1, reboots,
           crashes, clear_crashes, torn_zero, holes, sync_clears, budgeted_opens,
           f.dev.clear_sector_writes, f.dev.garbage_rewrites, verified_days, lines_ok);
}

static void test_multiday_random_crashes()
{
    run_multiday_random_crashes(false);
}

static void test_multiday_random_crashes_deferred()
{
    run_multiday_random_crashes(true);
}

// ---------------------------------------------------------------------------------------------

static void test_manifest()
{
    std::vector<ManifestEntry> m;
    std::string err;
    std::string ok =
        "# written by prepare_sdcard.py\r\n"
        "\n"
        "kind=message dir=log/message slots=32 bytes=4194304 ext=txt\r\n"
        "  kind=data\tdir=log/data slots=32 bytes=1048576 future=1 # trailing comment\n"
        "kind=roi dir=roi slots=65536 bytes=16384 ext=jpg";
    CHECK(parse_manifest(ok, m, &err));
    CHECK_EQ(m.size(), (size_t)3);
    if (m.size() == 3) {
        CHECK(m[0].kind == "message" && m[0].dir == "log/message" && m[0].slots == 32 &&
              m[0].bytes == 4194304 && m[0].ext == "txt");
        CHECK(m[1].kind == "data" && m[1].ext.empty() && m[1].bytes == 1048576);
        CHECK(m[2].kind == "roi" && m[2].slots == 65536 && m[2].ext == "jpg");
        CHECK(manifest_find(m, "data") == &m[1]);
        CHECK(manifest_find(m, "nope") == nullptr);
    }
    CHECK(parse_manifest("", m, &err) && m.empty());
    const char *bad[] = {
        "kind=a dir=a slots=1",                        // missing bytes
        "kind=a dir=a slots=1 bytes=1000",             // not a multiple of 512
        "kind=a dir=a slots=0 bytes=512",              // zero slots
        "kind=a dir=a slots=1000001 bytes=512",        // too many slots
        "kind=a dir=a slots=1 bytes=99999999999",      // overflow
        "kind=a dir=a slots=1 bytes=-512",
        "kind=a dir=a slots=1x bytes=512",
        "kind=a dir=/abs slots=1 bytes=512",
        "kind=a dir=a/../b slots=1 bytes=512",
        "kind=a dir=a//b slots=1 bytes=512",
        "kind=a dir=a/ slots=1 bytes=512",
        "kind=a b dir=a slots=1 bytes=512",            // token without '='
        "kind=a kind=b dir=a slots=1 bytes=512",       // duplicate key
        "kind=a dir=a slots=1 bytes=512 ext=png",
        "kind=a dir=a slots=401 bytes=4096 ext=txt",      // text slot cap
        "kind=a dir=a slots=1 bytes=512 ext=txt",         // text slot too small
        "kind=a dir=a slots=1 bytes=268435968 ext=txt",   // text slot too big
        "kind=a dir=a slots=1 bytes=16777216 ext=jpg",    // image slot too big
        "kind=a dir=a slots=1 bytes=512 ext=jpg",         // no room for a trailer
        "kind=a dir=a slots=1 bytes=268435968",           // too big without ext
        "kind=a/b dir=a slots=1 bytes=512",
        "kind= dir=a slots=1 bytes=512",
        "kind=a dir=a slots=1 bytes=512\nkind=a dir=b slots=1 bytes=512",   // duplicate kind
        "=x kind=a dir=a slots=1 bytes=512",
        "only=unknown",
    };
    for (const char *b : bad) {
        m.push_back(ManifestEntry());
        bool r = parse_manifest(b, m, &err);
        CHECK(!r);
        CHECK(m.empty());
        CHECK(!err.empty());
        if (r) {
            fprintf(stderr, "  accepted bad manifest: %s\n", b);
        }
    }
    CHECK(!parse_manifest(std::string("kind=a dir=a slots=1 bytes=512\0", 31), m, &err));
    CHECK(parse_manifest("kind=a dir=a slots=1 bytes=512\nkind=b dir=a slots=1 bytes=512", m,
                         &err));
    CHECK(parse_manifest("kind=a dir=a slots=400 bytes=268435456 ext=txt\n"
                         "kind=b dir=b slots=1000000 bytes=8388608 ext=jpg", m, &err));
    CHECK_EQ(m.size(), (size_t)2);
    CHECK(err.empty());
}

// ---- round 2 (r2-A) ------------------------------------------------------------------------

static unsigned slot_of(long day, unsigned n)
{
    return (unsigned)(((day % (long)n) + (long)n) % (long)n);
}

static void test_deferred_open()
{
    // The stager gets every line that needs a scan/open/clear; open_step() clears with a budget.
    TextFixture f(4, 256);
    time_t t0 = local_time(2026, 12, 21, 23, 0);
    long d0 = PreallocTextLog::day_number(t0);
    {
        PreallocTextLog seed(&f.res, DIR_, "message", 4);
        PreallocTextOptions o;
        o.jump_confirm_seconds = 0;
        seed.set_options(o);
        time_t old = local_time(2026, 12, 18, 12, 0);   // slot of the 22nd
        for (int i = 0; i < 1500; i++) {
            seed.append(old, make_line((unsigned)i));
        }
        seed.append(t0 - 60, "today");
        seed.flush();
    }
    PreallocTextLog log(&f.res, DIR_, "message", 4);
    VecStager st;
    log.set_stager(&st);
    long r = f.dev.read_calls, w = f.dev.write_calls, rc = f.res.calls;
    CHECK(log.append(t0, "a"));
    CHECK_EQ(st.lines.size(), (size_t)1);
    CHECK(log.append(t0, "b"));   // pending lines keep the order
    CHECK_EQ(st.lines.size(), (size_t)2);
    CHECK_EQ(f.dev.read_calls, r);
    CHECK_EQ(f.dev.write_calls, w);
    CHECK_EQ(f.res.calls, rc);
    CHECK_EQ(log.append_now(t0, "a", 1), PreallocTextLog::APPEND_NEED_OPEN);
    CHECK_EQ(log.open_step(t0, 64), PreallocTextLog::OPEN_READY);   // today is in use: no clear
    CHECK_EQ(log.current_day(), d0);
    for (auto &l : st.lines) {
        CHECK_EQ(log.append_now(t0, l.data(), l.size()), PreallocTextLog::APPEND_OK);
    }
    st.lines.clear();
    CHECK(log.append(t0 + 1, "c"));   // RAM only now
    CHECK(st.lines.empty());
    // Day change onto the old, never pre-cleared slot: bounded steps.
    time_t t1 = local_time(2026, 12, 22, 0, 0, 10);
    unsigned s1 = slot_of(d0 + 1, 4);
    f.dev.clear_ranges.push_back(std::make_pair(f.lba(s1), f.lba(s1) + 256));
    CHECK(log.append(t1, "next day"));
    CHECK_EQ(st.lines.size(), (size_t)1);
    int steps = 0;
    PreallocTextLog::OpenStatus os;
    do {
        long before = f.dev.write_calls;
        os = log.open_step(t1, 64);
        CHECK(f.dev.write_calls - before <= 64 / 8 + 2);
        steps++;
    } while (os == PreallocTextLog::OPEN_BUSY && steps < 1000);
    CHECK_EQ(os, PreallocTextLog::OPEN_READY);
    CHECK(steps > 3);
    CHECK_EQ(log.current_day(), d0 + 1);
    CHECK_EQ(log.append_now(t1, "next day", 8), PreallocTextLog::APPEND_OK);
    // Midnight grace: a line twelve seconds before the open day goes into it.
    CHECK_EQ(log.append_now(t1 - 12, "late", 4), PreallocTextLog::APPEND_OK);
    CHECK_EQ(log.current_day(), d0 + 1);
    // ...but not one from an hour before midnight (that needs yesterday's slot).
    CHECK_EQ(log.append_now(t1 - 3600, "old", 3), PreallocTextLog::APPEND_NEED_OPEN);
    CHECK(log.flush());
    std::string today = f.slot_text(slot_of(d0 + 1, 4));
    CHECK(today.find("next day\nlate\n") != std::string::npos);
    CHECK(today.find("line 0") == std::string::npos);
    std::string yday = f.slot_text(slot_of(d0, 4));
    CHECK(yday.find("today\na\nb\nc\n") != std::string::npos);
    CHECK_EQ(f.dev.violations, 0u);
    // Unflushed view (RTC mirror) and dirty().
    long day = 0;
    uint64_t pos = 0;
    const uint8_t *p = nullptr;
    size_t n = 1;
    CHECK(!log.dirty());
    CHECK(log.unflushed(&day, &pos, &p, &n));
    CHECK_EQ(n, (size_t)0);
    CHECK_EQ(log.append_now(t1 + 5, "zz", 2), PreallocTextLog::APPEND_OK);
    CHECK(log.dirty());
    CHECK(log.unflushed(&day, &pos, &p, &n));
    CHECK_EQ(day, d0 + 1);
    CHECK_EQ(std::string((const char *)p, n), std::string("zz\n"));
    // A full stager drops (counted).
    uint32_t dropped = log.dropped();
    st.room = 0;
    CHECK(!log.append(t1 - 3600, "nowhere"));
    CHECK_EQ(log.dropped(), dropped + 1);
}

static void test_live_read_stops_at_complete_line()
{
    // R7: a resume that keeps an unfinished line (hole in it) must not let a reader of the open
    // day end with that fragment before the next append ends it with "#TRUNC".
    TextFixture f(1, 128);
    time_t t = local_time(2026, 12, 21, 12, 0);
    long d = PreallocTextLog::day_number(t);
    std::string hdr = header("2026-12-21");
    std::string body = "line one\nline two\nunfinis";
    uint8_t *base = &f.dev.data[(size_t)f.lba(0) * 512];
    memcpy(base, hdr.data(), hdr.size());
    memcpy(base + 512, body.data(), body.size());
    base[512 + body.size()] = 0;   // hole inside the unfinished line
    memcpy(base + 512 + body.size() + 1, "hed", 3);
    PreallocTextLog log(&f.res, DIR_, "message", 1);
    VecStager st;
    log.set_stager(&st);
    CHECK_EQ(log.open_step(t, 64), PreallocTextLog::OPEN_READY);
    std::string all;
    CHECK(read_all(log, d, all, 100));
    CHECK(all.size() >= 2 && all.back() == '\n');
    CHECK(all.find("unfinis") == std::string::npos);
    CHECK(all.find("line two\n") != std::string::npos);
    uint64_t end = 0;
    CHECK_EQ(log.day_text_end(d, &end), PreallocTextLog::FIND_FOUND);
    CHECK_EQ(end, (uint64_t)(512 + strlen("line one\nline two\n")));
    CHECK_EQ(log.append_now(t, "next", 4), PreallocTextLog::APPEND_OK);
    CHECK(read_all(log, d, all, 100));
    CHECK(all.find("hed#TRUNC\nnext\n") != std::string::npos);
    CHECK(all.back() == '\n');
}

static bool match_roi(const char *l, size_t n, void *)
{
    return n > 6 && memcmp(l, "1,roi,", 6) == 0;
}

static void test_chunked_reads()
{
    // find_last and the end searches read 16 sectors at a time.
    TextFixture f(1, 2048);
    time_t t = local_time(2026, 12, 21, 12, 0);
    long d = PreallocTextLog::day_number(t);
    {
        PreallocTextLog log(&f.res, DIR_, "images", 1);
        log.append(t, "1,roi,3,100,x.jpg");
        for (int i = 0; i < 4000; i++) {
            log.append(t, "1,raw,0,100,line-" + std::to_string(i) + std::string(150, 'x'));
        }
        log.flush();
    }
    PreallocTextLog log(&f.res, DIR_, "images", 1);
    long r0 = f.dev.read_calls;
    std::string out;
    CHECK_EQ(log.find_last_status(d, match_roi, nullptr, out), PreallocTextLog::FIND_FOUND);
    long reads = f.dev.read_calls - r0;
    // About 1300 sectors of text: one sector per read would be more than 1300 reads.
    CHECK(reads < 140);
    CHECK(out == "1,roi,3,100,x.jpg");
}

static void test_image_begin_step_and_layout()
{
    ImageFixture f(30, 8);
    PreallocTextLog idx(&f.text.res, "/sdcard/log/message", "images", 4);
    time_t t0 = local_time(2026, 12, 21, 9, 0);
    PreallocImageStore s(&f.res, "/sdcard/img", "roi", 30, 4096, &idx);
    std::vector<uint8_t> j = fake_jpeg(1000, 3);
    CHECK(!s.begin(t0));
    for (int i = 0; i < 4; i++) {
        CHECK(s.save(t0 + i, "a.jpg", j.data(), j.size()));
    }
    CHECK(idx.flush());
    // A new store recovers one index day per begin_step(): the 21st has the lines.
    PreallocImageStore s2(&f.res, "/sdcard/img", "roi", 30, 4096, &idx);
    CHECK_EQ(s2.begin_step(t0 + 2 * 86400), PreallocImageStore::BEGIN_MORE);   // the 23rd: none
    CHECK(!s2.started());
    CHECK_EQ(s2.begin_step(t0 + 2 * 86400), PreallocImageStore::BEGIN_MORE);   // the 22nd: none
    CHECK_EQ(s2.begin_step(t0 + 2 * 86400), PreallocImageStore::BEGIN_DONE);  // the 21st
    CHECK(s2.started());
    CHECK_EQ(s2.next_slot(), 4u);
    // Layout: probe, then computed extents only inside the verified window.
    PreallocImageStore::Layout l;
    CHECK(s2.probe_layout(l));
    CHECK_EQ(l.stride, 8u);
    CHECK_EQ(l.first_lba, 1u);
    s2.set_layout(l);
    Extent e;
    CHECK(!s2.slot_extent(4, e));   // nothing verified yet
    uint32_t first = 0, count = 0;
    CHECK(s2.verify_range(l, first, count, 10));
    CHECK_EQ(first, 4u);
    CHECK_EQ(count, 10u);
    CHECK(s2.probe_range(l, first, count));
    s2.verify_done(l, first, count, true);
    CHECK(s2.slot_extent(4, e) && e.first_lba == f.lba(4) && e.sector_count == 8);
    CHECK(s2.slot_extent(13, e) && e.first_lba == f.lba(13));
    CHECK(!s2.slot_extent(14, e));
    CHECK(!s2.slot_extent(3, e));
    // Save through the steps with the computed extent: no resolve.
    long rc = f.res.calls;
    uint32_t slot = 0;
    time_t t2 = t0 + 2 * 86400;
    CHECK(s2.reserve(t2, j.data(), j.size(), &slot));
    CHECK_EQ(slot, 4u);
    CHECK(s2.slot_extent(slot, e));
    CHECK(s2.write_reserved(t2, slot, e, "b.jpg", j.data(), j.size()));
    CHECK_EQ(f.res.calls, rc);
    std::vector<uint8_t> back(j.size());
    CHECK(s2.read_extent(slot, e, j.size(), back.data(), back.size(), (long long)t2));
    CHECK(back == j);
    // Wrapping window.
    while (s2.verify_range(l, first, count, 10)) {
        s2.verify_done(l, first, count, s2.probe_range(l, first, count));
    }
    CHECK_EQ(s2.layout_verified(), 30u);
    CHECK(s2.slot_extent(3, e) && e.first_lba == f.lba(3));
    // A failed write drops the layout (probed again by the caller).
    f.img.fail_write_at = f.img.write_calls + 1;
    CHECK(s2.reserve(t2, j.data(), j.size(), &slot));
    CHECK(s2.slot_extent(slot, e));
    CHECK(!s2.write_reserved(t2, slot, e, "c.jpg", j.data(), j.size()));
    CHECK(!s2.layout_known());
    CHECK(!s2.layout_failed());
    // A misplaced slot: the sample probe fails (middle slot), or the lazy check marks it.
    f.res.add("/sdcard/img/roi/000/000015.jpg", &f.img, f.lba(29) + 1, 8);
    CHECK(!s2.probe_layout(l));
    f.res.add("/sdcard/img/roi/000/000015.jpg", &f.img, f.lba(15), 8);
    f.res.add("/sdcard/img/roi/000/000020.jpg", &f.img, f.lba(29) + 1, 8);
    CHECK(s2.probe_layout(l));
    s2.set_layout(l);
    bool bad = false;
    while (s2.verify_range(l, first, count, 7)) {
        bool ok = s2.probe_range(l, first, count);
        bad = bad || !ok;
        s2.verify_done(l, first, count, ok);
    }
    CHECK(bad);
    CHECK(s2.layout_failed());
    CHECK(!s2.slot_extent(20, e));
    s2.set_layout(l);   // refused once a mismatch was seen
    CHECK(!s2.layout_known());
}

static void test_image_probe_transient_error()
{
    // Finding r3-1: a resolve that fails for a reason that may pass (card mutex timeout, I/O
    // error, no memory) is not a layout mismatch: the verified window stays, the range is
    // checked again, and computed extents are never turned off for it.
    ImageFixture f(30, 8);
    PreallocTextLog idx(&f.text.res, "/sdcard/log/message", "images", 4);
    time_t t0 = local_time(2026, 12, 21, 9, 0);
    PreallocImageStore s(&f.res, "/sdcard/img", "roi", 30, 4096, &idx);
    CHECK(s.begin(t0) || s.started());
    PreallocImageStore::Layout l;
    CHECK(s.probe_layout(l));
    s.set_layout(l);
    uint32_t first = 0, count = 0;
    CHECK(s.verify_range(l, first, count, 10));
    f.res.transient_fails = 1;
    CHECK_EQ(s.probe_range_status(l, first, count), PreallocImageStore::PROBE_ERROR);
    s.verify_done(l, first, count, PreallocImageStore::PROBE_ERROR);
    CHECK(s.layout_known());
    CHECK(!s.layout_failed());
    CHECK_EQ(s.layout_verified(), 0u);
    uint32_t first2 = 99, count2 = 0;
    CHECK(s.verify_range(l, first2, count2, 10));   // the same range again
    CHECK_EQ(first2, first);
    CHECK_EQ(count2, count);
    CHECK_EQ(s.probe_range_status(l, first2, count2), PreallocImageStore::PROBE_MATCH);
    s.verify_done(l, first2, count2, PreallocImageStore::PROBE_MATCH);
    CHECK_EQ(s.layout_verified(), 10u);
    // A real mismatch still turns the computed layout off.
    f.res.add("/sdcard/img/roi/000/000012.jpg", &f.img, f.lba(29) + 1, 8);
    CHECK(s.verify_range(l, first, count, 10));
    PreallocImageStore::ProbeResult r = s.probe_range_status(l, first, count);
    CHECK_EQ(r, PreallocImageStore::PROBE_MISMATCH);
    s.verify_done(l, first, count, r);
    CHECK(s.layout_failed());
    // A missing slot file is a mismatch too (not a transient error).
    PreallocImageStore s2(&f.res, "/sdcard/img", "roi", 30, 4096, &idx);
    f.res.map.erase("/sdcard/img/roi/000/000012.jpg");
    CHECK_EQ(s2.probe_range_status(l, 10, 5), PreallocImageStore::PROBE_MISMATCH);
}

static void test_deferred_double_buffer()
{
    // Finding r3-2: in deferred mode append() never writes to the card. A block that fills is
    // kept in a second RAM block for the tick task; lines are staged only when both are full.
    TextFixture f(1, 64);   // 32 KiB slot: 8 blocks
    time_t t = local_time(2026, 12, 21, 12, 0);
    long d = PreallocTextLog::day_number(t);
    PreallocTextLog log(&f.res, DIR_, "message", 1, 4096, 60);
    VecStager st;
    log.set_stager(&st);
    CHECK_EQ(log.open_step(t, 64), PreallocTextLog::OPEN_READY);
    std::vector<std::string> lines;
    long w0 = f.dev.write_calls;
    unsigned i = 0;
    // Fill block 0 (header + text) and move it aside, then fill block 1 too.
    while (st.lines.empty() && i < 1000) {
        std::string l = make_line(i++);
        CHECK(log.append(t, l));
        lines.push_back(l);
    }
    CHECK(!st.lines.empty());           // both RAM blocks full: the last line was staged
    CHECK(log.block_pending());
    CHECK_EQ(f.dev.write_calls, w0);    // not one card write from append()
    CHECK(log.dirty());
    // Readers see every line, from RAM.
    std::string all;
    CHECK(read_all(log, d, all, 777));
    for (size_t k = 0; k + 1 < lines.size(); k++) {
        CHECK(all.find(lines[k] + "\n") != std::string::npos);
    }
    // The unflushed view spans both blocks, from the slot start.
    long day = 0;
    uint64_t pos = 1;
    const uint8_t *p = nullptr;
    size_t n = 0;
    bool ls = false;
    CHECK(log.unflushed(&day, &pos, &p, &n, &ls));
    CHECK_EQ(pos, (uint64_t)0);
    CHECK(ls);
    CHECK(n > 4096 && n <= 8192);
    // flush() writes the waiting block, then the current one.
    CHECK(log.flush());
    CHECK(!log.block_pending());
    CHECK(!log.dirty());
    CHECK(f.slot_text(0).find(lines[lines.size() - 2] + "\n") != std::string::npos);
    // tick() writes the waiting full block (one write call of 8 sectors) before the 60 s flush.
    TextFixture f2(1, 64);
    PreallocTextLog log2(&f2.res, DIR_, "message", 1, 4096, 60);
    VecStager st2;
    log2.set_stager(&st2);
    CHECK_EQ(log2.open_step(t, 64), PreallocTextLog::OPEN_READY);
    std::vector<std::string> lines2;
    unsigned j = 0;
    while (!log2.block_pending() && j < 1000) {
        std::string l = make_line(j++);
        CHECK(log2.append(t, l));
        lines2.push_back(l);
    }
    CHECK(st2.lines.empty());
    long w1 = f2.dev.write_calls;
    log2.tick(t + 1);   // before the 60 s flush: only the waiting full block is written
    CHECK_EQ(f2.dev.write_calls, w1 + 1);
    CHECK(!log2.block_pending());
    CHECK(f2.dev.write_log.back() == std::make_pair(f2.lba(0), 8u));
    // The line that crossed the block boundary: its head is on the card now, its tail in RAM.
    CHECK(log2.unflushed(&day, &pos, &p, &n, &ls));
    CHECK_EQ(pos, (uint64_t)4096);
    bool cut = f2.dev.data[(size_t)(f2.lba(0) + 7) * 512 + 511] != '\n';
    CHECK_EQ(ls, !cut);
    CHECK(cut);   // make_line() lengths do not end exactly on 4096
    // Keep appending: block 1 fills and waits; later lines go on into block 2 in RAM.
    long w2 = f2.dev.write_calls;
    while (!log2.block_pending() && j < 2000) {
        std::string l = make_line(j++);
        CHECK(log2.append(t + 2, l));
        lines2.push_back(l);
    }
    CHECK_EQ(f2.dev.write_calls, w2);
    CHECK(log2.flush());
    CHECK(!log2.block_pending());
    std::string card = f2.slot_text(0);
    size_t at = 0;
    bool order = true;
    for (auto &l : lines2) {
        size_t q = card.find(l + "\n", at);
        order = order && q != std::string::npos;
        at = q == std::string::npos ? at : q + l.size() + 1;
    }
    CHECK(order);
    CHECK_EQ(f2.dev.violations, 0u);
    // A failed write keeps the full block in RAM (retried by the next tick).
    while (!log2.block_pending() && j < 3000) {
        CHECK(log2.append(t + 3, make_line(j++)));
    }
    f2.dev.fail_write_at = f2.dev.write_calls + 1;
    log2.tick(t + 4);
    CHECK(log2.block_pending());
    log2.tick(t + 40);   // after the 30 s back-off
    CHECK(!log2.block_pending());
    CHECK_EQ(f2.dev.violations, 0u);
    // Re-check after an error while block 0 (with the header) has never been written: the
    // slot is still ours (zero header sector), nothing is dropped.
    TextFixture f3(1, 64);
    PreallocTextLog log3(&f3.res, DIR_, "message", 1, 4096, 60);
    VecStager st3;
    log3.set_stager(&st3);
    CHECK_EQ(log3.open_step(t, 64), PreallocTextLog::OPEN_READY);
    unsigned k = 0;
    while (!log3.block_pending() && k < 1000) {
        CHECK(log3.append(t, make_line(k++)));
    }
    CHECK_EQ(f3.dev.write_calls, 0L);
    log3.invalidate();
    log3.tick(t + 1);
    CHECK(!log3.block_pending());
    CHECK(log3.flush());
    CHECK_EQ(log3.dropped(), 0u);
    std::string c3 = f3.slot_text(0);
    CHECK(c3.find(make_line(0) + "\n") != std::string::npos);
    CHECK(c3.find(make_line(k - 1) + "\n") != std::string::npos);
}

static void test_manifest_default_ext()
{
    std::vector<ManifestEntry> m;
    std::string err;
    CHECK(parse_manifest("kind=data dir=log/data slots=32 bytes=1048576", m, &err, "txt"));
    CHECK(m.size() == 1 && m[0].ext == "txt");
    CHECK(!parse_manifest("kind=data dir=log/data slots=401 bytes=1048576", m, &err, "txt"));
    CHECK(!parse_manifest("kind=data dir=log/data slots=1 bytes=512", m, &err, "txt"));
    CHECK(parse_manifest("kind=roi dir=roi slots=65536 bytes=16384", m, &err, "jpg"));
    CHECK(m.size() == 1 && m[0].ext == "jpg");
    CHECK(!parse_manifest("kind=roi dir=roi slots=1 bytes=16777216", m, &err, "jpg"));
    // An explicit ext wins (the service then ignores the line in the wrong manifest).
    CHECK(parse_manifest("kind=roi dir=roi slots=1 bytes=16384 ext=jpg", m, &err, "txt"));
    CHECK(m.size() == 1 && m[0].ext == "jpg");
    CHECK(!parse_manifest("kind=a dir=a slots=1 bytes=4096", m, &err, "png"));
}

int main()
{
    setenv("TZ", "ACST-9:30ACDT,M10.1.0,M4.1.0/3", 1);   // Adelaide, +10:30 in December
    tzset();
    struct {
        const char *name;
        void (*fn)();
    } tests[] = {
        {"fmt_int64", test_fmt_int64},
        {"day_number", test_day_number},
        {"empty_slot_and_read", test_empty_slot_and_read},
        {"append_only_whole_blocks", test_append_only_whole_blocks},
        {"flush_timing_and_rewrite_bound", test_flush_timing_and_rewrite_bound},
        {"resume_after_reboot", test_resume_after_reboot},
        {"crash_partial_line", test_crash_partial_line},
        {"crash_long_garbage_fallback", test_crash_long_garbage_fallback},
        {"slot_full", test_slot_full},
        {"day_rollover_and_reuse", test_day_rollover_and_reuse},
        {"reuse_clear_interrupted", test_reuse_clear_interrupted},
        {"multiblock_and_sanitize", test_multiblock_and_sanitize},
        {"io_failures", test_io_failures},
        {"reentrancy", test_reentrancy},
        {"random_reboots_and_crashes", test_random_reboots_and_crashes},
        {"random_write_failures", test_random_write_failures},
        {"image_store", test_image_store},
        {"image_index_in_ram", test_image_index_in_ram},
        {"zero_sector_inside_text", test_zero_sector_inside_text},
        {"header_sector_lost", test_header_sector_lost},
        {"image_begin_after_gap", test_image_begin_after_gap},
        {"image_clock_unset", test_image_clock_unset},
        {"image_stale_index", test_image_stale_index},
        {"dead_card_backoff", test_dead_card_backoff},
        {"preclear_bounded", test_preclear_bounded},
        {"bad_manifest_and_caps", test_bad_manifest_and_caps},
        {"read_day_chunk", test_read_day_chunk},
        {"day_text_end_and_slot_day", test_day_text_end_and_slot_day},
        {"card_swap_invalidate", test_card_swap_invalidate},
        {"clock_jump", test_clock_jump},
        {"concurrent_try_lock", test_concurrent_try_lock},
        {"multiday_random_crashes", test_multiday_random_crashes},
        {"manifest", test_manifest},
        {"multiday_random_crashes_deferred", test_multiday_random_crashes_deferred},
        {"deferred_open", test_deferred_open},
        {"live_read_stops_at_complete_line", test_live_read_stops_at_complete_line},
        {"chunked_reads", test_chunked_reads},
        {"image_begin_step_and_layout", test_image_begin_step_and_layout},
        {"manifest_default_ext", test_manifest_default_ext},
        {"image_probe_transient_error", test_image_probe_transient_error},
        {"deferred_double_buffer", test_deferred_double_buffer},
    };
    for (auto &t : tests) {
        int before = g_failures;
        printf("[ RUN  ] %s\n", t.name);
        t.fn();
        printf("[ %s ] %s\n", g_failures == before ? " OK " : "FAIL", t.name);
    }
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
