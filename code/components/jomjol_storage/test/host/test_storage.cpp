// Host unit tests for the preallocated text log, image store and manifest parser.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "fakes.h"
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

static std::string header(const char *date, const char *kind = "message")
{
    return std::string("# aiote slot day=") + date + " kind=" + kind + "\n";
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

// ---------------------------------------------------------------------------------------------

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
    // Each flush leaves at most one partial sector, rewritten once by the next write.
    CHECK(extra <= (uint64_t)flush_writes);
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
    delete log;   // the original object goes away now (its flush hits the old device only)
}

static void test_crash_long_garbage_fallback()
{
    // An unfinished line longer than the 64-sector scan window: it is ended with '\n'.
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
    std::string tail = "\nnext\n";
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
    CHECK(log.read_day(day0, txt, 1 << 20));
    CHECK_EQ(txt, e0);
    // Day 2 reuses day 0's slot: it must be cleared (old end found by binary search), each
    // sector at most twice in total (data, then clearing) plus new data once.
    uint32_t lo = f.lba(s0), hi = lo + f.slot_sectors;
    uint32_t old_sectors = (uint32_t)((e0.size() + 511) / 512);
    f.dev.reset_counts();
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
    CHECK(f.dev.max_writes(lo, hi) <= 2u);   // sector 0: clear+header write, then flush
    // The one write that changes old bytes is sector 0's old header becoming the new one;
    // every other old sector was cleared to zeros exactly once.
    CHECK_EQ(f.dev.violations, 1u);
    CHECK_EQ(f.dev.clear_sector_writes, old_sectors - 1);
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
    PreallocTextLog log(&f.res, DIR_, "message", 1);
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
    //    already, so it is ended there with '\n' and later lines stay intact.
    {
        TextFixture f(1, 256);
        PreallocTextLog log(&f.res, DIR_, "message", 1, 4096);
        time_t t = local_time(2026, 12, 21, 15, 0);
        f.dev.fail_write_at = 2;
        CHECK(!log.append(t, std::string(9000, 'H')));
        CHECK(log.append(t, "tail"));
        CHECK(log.flush());
        std::string got = f.slot_text(0);
        std::string hdr = header("2026-12-21");
        CHECK_EQ(got, hdr + std::string(4096 - hdr.size(), 'H') + "\ntail\n");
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
        time_t t = local_time(2026, 12, 21, 15, 0);
        f.res.fail = true;
        CHECK(!log.append(t, "a"));
        f.res.fail = false;
        CHECK(log.append(t, "b"));
        CHECK(!log.append(5, "boot before SNTP"));
        CHECK_EQ(log.dropped(), 2u);
        long calls = f.res.calls;
        CHECK(log.append(t, "c"));
        CHECK_EQ(f.res.calls, calls);   // extent is cached per slot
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
            CHECK(log->read_day(PreallocTextLog::day_number(t), txt, 1 << 20));
            CHECK(txt == durable);
        } else {
            // Power cut: whole blocks written by appends are on the card, RAM is lost.
            // Model it by flushing nothing and re-reading what the card holds.
            PreallocTextLog *old = log;
            std::vector<uint8_t> card = f.dev.data;
            log = new PreallocTextLog(&f.res, DIR_, "message", 1, 4096, 60);
            std::string txt;
            CHECK(log->read_day(PreallocTextLog::day_number(t), txt, 1 << 20));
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
    CHECK(f.dev.violations <= garbage_sectors);
    CHECK(f.guards_intact());
    printf("  random: %zu bytes, %u flushes, %u reboots, %u power cuts, %u changed sectors "
           "(<= %u crash-garbage sectors), max %u writes/sector\n",
           durable.size(), flushes, reboots, crashes, f.dev.violations, garbage_sectors,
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
        } else if (nl != std::string::npos && !got.empty() && got.size() < e.line.size() &&
                   e.line.compare(0, got.size(), got) == 0) {
            heads++;
            p = nl + 1;
        }
    }
    CHECK(good);
    CHECK_EQ(p, txt.size());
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
    if (n >= 2) {
        v[0] = 0xFF;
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
    CHECK(!store.begin(t));   // empty index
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
    // Only the front part is written: 2 sectors, the last padded with zeros; the rest of the
    // slot keeps its old bytes.
    CHECK_EQ(f.img.wcount[f.lba(0)], 1u);
    CHECK_EQ(f.img.wcount[f.lba(0) + 1], 1u);
    CHECK_EQ(f.img.wcount[f.lba(0) + 2], 0u);
    CHECK_EQ(f.img.data[(size_t)f.lba(0) * 512 + 1000], 0u);
    CHECK_EQ(f.img.data[(size_t)f.lba(0) * 512 + 1023], 0u);
    CHECK_EQ(f.img.data[(size_t)f.lba(0) * 512 + 1024], 0xEEu);

    // Oversize and empty images are refused without touching the ring.
    std::vector<uint8_t> big = fake_jpeg(4097, 2);
    CHECK(!store.save(t, "big.jpg", big.data(), big.size()));
    CHECK(!store.save(t, "empty.jpg", big.data(), 0));
    CHECK_EQ(store.next_slot(), 1u);
    CHECK(!store.read(0, 4097, out));

    // Exactly one slot, whole sectors (no padding write).
    std::vector<uint8_t> full = fake_jpeg(4096, 3);
    CHECK(store.save(t, "full.jpg", full.data(), full.size(), &slot));
    CHECK_EQ(slot, 1u);
    CHECK(store.read(1, 4096, out));
    CHECK(out == full);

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
    // Two days later nothing is found: start at 0.
    CHECK(!rebooted.begin(local_time(2026, 12, 24, 12, 0)));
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
    std::vector<uint8_t> j = fake_jpeg(512, 4);
    CHECK(store.save(t, "a.jpg", j.data(), j.size()));
    CHECK(store.save(t, "b.jpg", j.data(), j.size()));
    CHECK_EQ(f.text.dev.write_calls, 0L);
    PreallocImageStore other(&f.res, "/sdcard/img", "roi", 3, 4096, &index);
    CHECK(other.begin(t));
    CHECK_EQ(other.next_slot(), 2u);
    CHECK_EQ(f.img.wcount[f.lba(0)], 1u);
    CHECK_EQ(f.img.wcount[f.lba(0) + 1], 0u);   // 512 bytes: exactly one sector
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
    CHECK(err.empty());
}

int main()
{
    setenv("TZ", "ACST-9:30ACDT,M10.1.0,M4.1.0/3", 1);   // Adelaide, +10:30 in December
    tzset();
    struct {
        const char *name;
        void (*fn)();
    } tests[] = {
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
        {"manifest", test_manifest},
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
