// Host tests for storage_service.cpp (built with -DSTORAGE_HOST_TEST and the fakes in fake/):
// lock timeouts, no card / failed card, the pre-clock and pre-init queue, a day change while
// lines wait, the midnight grace, RTC crash recovery, image ring recovery one day per tick, the
// computed slot layout and storage_path_protected().
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "fakes.h"
#include "prealloc_image.h"
#include "prealloc_text.h"
#include "sd_block_device.h"
#include "sd_partitions.h"
#include "storage_service.h"
#include "storage_port.h"
#include "ClassLogFile.h"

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

// ---- fakes the service links against ------------------------------------------------------

bool g_fake_console = false;
std::atomic<int> g_fake_task_creates{0};
std::atomic<bool> g_fake_task_fail{false};
std::atomic<long long> g_fake_now{0};
ClassLogFile LogFile;

static bool g_mounted[STORAGE_PART_COUNT] = {true, true, true};
static bool g_card_failed = false;
static FakeResolver *g_res = nullptr;
static std::map<std::string, std::string> g_files;

void ClassLogFile::WriteToFile(esp_log_level_t, std::string tag, std::string message)
{
    std::string line = "[" + tag + "] " + message;
    lines.push_back(line);
    storage_text_append("message", line.c_str(), line.size());
}

bool sd_partitions_card_failed(void)
{
    return g_card_failed;
}
bool sd_partitions_is_mounted(storage_part_t part)
{
    return (unsigned)part < STORAGE_PART_COUNT && g_mounted[part] && !g_card_failed;
}
bool sd_partitions_card_present(void)
{
    return true;
}
bool SdExtentResolver::resolve(const std::string &path, Extent &out)
{
    return g_res && g_res->resolve(path, out);
}
SdExtentResolver *sd_extent_resolver(void)
{
    static SdExtentResolver r;
    return &r;
}
bool storage_read_file(const char *path, std::string &out, size_t max, std::string &state)
{
    auto it = g_files.find(path);
    if (it == g_files.end()) {
        state = "missing";
        return false;
    }
    if (it->second.size() > max) {
        state = "too big";
        return false;
    }
    out = it->second;
    return true;
}

// ---- card fixture ---------------------------------------------------------------------------

static const unsigned TSLOTS = 4;
static const uint32_t MSG_SECTORS = 2048;    // 1 MiB message slots
static const uint32_t DATA_SECTORS = 16;
static const uint32_t IDX_SECTORS = 64;
static const unsigned ISLOTS = 40;
static const uint32_t IMG_BYTES = 4096;      // 8 sectors
static const uint32_t IMG_STRIDE = 8;

struct Card {
    FakeDev log;
    FakeDev img;
    FakeResolver res;
    uint32_t msg0 = 0, data0, idx0, img0 = 16;
    Card()
        : log(TSLOTS * (MSG_SECTORS + DATA_SECTORS + IDX_SECTORS)), img(16 + ISLOTS * IMG_STRIDE + 16)
    {
        data0 = TSLOTS * MSG_SECTORS;
        idx0 = data0 + TSLOTS * DATA_SECTORS;
        for (unsigned i = 0; i < TSLOTS; i++) {
            char p[64];
            snprintf(p, sizeof(p), "/sdcard/log/message/slot_%02u.txt", i);
            res.add(p, &log, msg0 + i * MSG_SECTORS, MSG_SECTORS);
            snprintf(p, sizeof(p), "/sdcard/log/data/slot_%02u.txt", i);
            res.add(p, &log, data0 + i * DATA_SECTORS, DATA_SECTORS);
            snprintf(p, sizeof(p), "/sdcard/log/images/slot_%02u.txt", i);
            res.add(p, &log, idx0 + i * IDX_SECTORS, IDX_SECTORS);
        }
        for (unsigned i = 0; i < ISLOTS; i++) {
            char p[64];
            snprintf(p, sizeof(p), "/sdcard/img/roi/%03u/%06u.jpg", i / 1000, i);
            res.add(p, &img, img0 + i * IMG_STRIDE, IMG_BYTES / 512);
        }
        g_res = &res;
        g_files.clear();
        g_files["/sdcard/log/manifest.txt"] =
            "kind=message dir=log/message slots=4 bytes=1048576 ext=txt\n"
            "kind=data dir=log/data slots=4 bytes=8192\n"           // no ext: text (default)
            "kind=images dir=log/images slots=4 bytes=32768 ext=txt\n";
        g_files["/sdcard/img/manifest.txt"] = "kind=roi dir=roi slots=40 bytes=4096 ext=jpg\n";
    }
    ~Card() { g_res = nullptr; }
    std::string msg_text(unsigned slot) const { return log.text(msg0 + slot * MSG_SECTORS, MSG_SECTORS); }
    std::string idx_text(unsigned slot) const { return log.text(idx0 + slot * IDX_SECTORS, IDX_SECTORS); }
};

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

static unsigned slot_of(long day, unsigned n)
{
    return (unsigned)(((day % (long)n) + (long)n) % (long)n);
}

static void reset_all()
{
    storage_service_test_reset();
    for (bool &m : g_mounted) {
        m = true;
    }
    g_card_failed = false;
    g_fake_task_fail = false;
    g_fake_task_creates = 0;
    LogFile.lines.clear();
}

static void ticks(int n)
{
    for (int i = 0; i < n; i++) {
        storage_service_test_tick();
    }
}

static std::string stats()
{
    std::string s;
    storage_service_stats_json(s);
    return s;
}

static bool append(const char *kind, const std::string &line)
{
    return storage_text_append(kind, line.c_str(), line.size());
}

static std::string jpeg(size_t len, uint8_t fill)
{
    std::string j(len, (char)fill);
    j[0] = (char)0xFF;
    j[1] = (char)0xD8;
    j[len - 2] = (char)0xFF;
    j[len - 1] = (char)0xD9;
    return j;
}

// ---- tests ----------------------------------------------------------------------------------

static void test_no_card()
{
    reset_all();
    Card c;
    g_mounted[STORAGE_PART_LOG] = false;
    g_mounted[STORAGE_PART_IMG] = false;
    g_fake_now = local_time(2026, 12, 21, 8, 0);
    CHECK(!append("message", "before init, no card"));   // not mounted: not even queued
    CHECK(!storage_service_init());
    CHECK_EQ(g_fake_task_creates.load(), 0);              // no 5 KiB tick task without a card
    CHECK(!storage_service_ready());
    CHECK(!append("message", "x"));
    CHECK(!storage_text_available("message"));
    std::string j = jpeg(1000, 1);
    CHECK(!storage_image_save("roi", "a.jpg", (const uint8_t *)j.data(), j.size()));
    CHECK(!storage_service_test_tick());
    CHECK_EQ(c.log.write_calls + c.log.read_calls + c.img.write_calls + c.img.read_calls, 0L);
    CHECK(stats().find("\"ready\":false") != std::string::npos);

    // Card mounted but its manifest missing: no writers, queued pre-init lines are freed.
    reset_all();
    Card c2;
    g_files.erase("/sdcard/log/manifest.txt");
    CHECK(append("message", "queued before init"));
    CHECK(stats().find("\"queued\":1") != std::string::npos);
    CHECK(!storage_service_init());
    CHECK(stats().find("\"queued\":0") != std::string::npos);
    CHECK(!append("message", "after"));
}

static void test_card_failed_noop()
{
    reset_all();
    Card c;
    g_fake_now = local_time(2026, 12, 21, 8, 0);
    CHECK(storage_service_init());
    CHECK_EQ(g_fake_task_creates.load(), 1);
    CHECK(append("message", "one"));
    ticks(2);
    CHECK(c.msg_text(slot_of(PreallocTextLog::day_number(g_fake_now), TSLOTS)).find("one") == std::string::npos);
    storage_service_flush_all();
    CHECK(c.msg_text(slot_of(PreallocTextLog::day_number(g_fake_now), TSLOTS)).find("one\n") != std::string::npos);
    g_card_failed = true;
    long r = c.log.read_calls, w = c.log.write_calls, ir = c.img.read_calls, iw = c.img.write_calls;
    CHECK(!append("message", "two"));
    CHECK(!storage_text_available("message"));
    std::string j = jpeg(1000, 2);
    CHECK(!storage_image_save("roi", "a.jpg", (const uint8_t *)j.data(), j.size()));
    storage_image_entry_t e;
    CHECK(!storage_image_find("roi", 0, LONG_MIN, &e));
    std::vector<long> days;
    CHECK(!storage_text_days("message", days));
    storage_service_flush_all();
    CHECK(!storage_service_test_tick());
    CHECK_EQ(c.log.read_calls, r);
    CHECK_EQ(c.log.write_calls, w);
    CHECK_EQ(c.img.read_calls, ir);
    CHECK_EQ(c.img.write_calls, iw);
}

static void test_preclock_and_preinit_queue()
{
    reset_all();
    Card c;
    g_fake_now = 5;   // uptime-only clock (1970)
    CHECK(append("message", "[0d00h00m05s] 1970-01-01T00:00:05\t<INF>\tboot 1"));   // before init
    CHECK(storage_service_init());
    CHECK(append("message", "[0d00h00m06s] 1970-01-01T00:00:06\t<INF>\tboot 2"));   // after init
    ticks(3);   // clock not set: nothing written, nothing dropped
    CHECK_EQ(c.log.write_calls, 0L);
    CHECK(stats().find("\"queued\":") != std::string::npos);
    g_fake_now = local_time(2026, 12, 21, 9, 0);
    CHECK(append("message", "after sync"));
    long day = PreallocTextLog::day_number(g_fake_now);
    ticks(1);
    storage_service_flush_all();
    std::string t = c.msg_text(slot_of(day, TSLOTS));
    size_t a = t.find("boot 1"), b = t.find("boot 2"), s = t.find("after sync");
    CHECK(a != std::string::npos && b != std::string::npos && s != std::string::npos);
    CHECK(a < b && b < s);   // queue order kept, pre-clock lines first
    CHECK(t.find("[0d00h00m05s] 1970-01-01T00:00:05") != std::string::npos);   // marker kept

    // Overflow: the 8 KiB queue keeps the first lines and counts the rest.
    reset_all();
    Card c2;
    g_fake_now = 7;
    CHECK(storage_service_init());
    unsigned kept = 0;
    for (unsigned i = 0; i < 200; i++) {
        kept += append("message", "pre-clock line " + std::to_string(i) + std::string(80, 'p')) ? 1 : 0;
    }
    CHECK(kept > 50 && kept < 200);
    g_fake_now = local_time(2026, 12, 21, 9, 0);
    ticks(2);
    storage_service_flush_all();
    std::string t2 = c2.msg_text(slot_of(PreallocTextLog::day_number(g_fake_now), TSLOTS));
    CHECK(t2.find("pre-clock line 0p") != std::string::npos);
    CHECK(t2.find("pre-clock line " + std::to_string(kept - 1) + "p") != std::string::npos);
    CHECK(t2.find("pre-clock line " + std::to_string(kept) + "p") == std::string::npos);
    CHECK(t2.find("logged before the clock was set") != std::string::npos);   // hourly report
    CHECK(stats().find("\"queue_dropped\":" + std::to_string(200 - kept)) != std::string::npos);
}

static void test_lock_timeouts()
{
    reset_all();
    Card c;
    g_fake_now = local_time(2026, 12, 21, 10, 0);
    CHECK(storage_service_init());
    append("message", "open the day");
    ticks(1);
    std::atomic<bool> held{false}, release{false};
    std::thread holder([&] {
        SemaphoreHandle_t m = storage_service_test_mutex();
        xSemaphoreTakeRecursive(m, 10000);
        held = true;
        while (!release) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        xSemaphoreGiveRecursive(m);
    });
    while (!held) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    auto t0 = std::chrono::steady_clock::now();
    CHECK(append("message", "while busy 1"));
    CHECK(append("message", "while busy 2"));
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ms < 200);   // two appends, ~30 ms each at most
    CHECK(stats().find("\"deferred\":1") != std::string::npos);   // the second only saw the queue
    std::string j = jpeg(1000, 3);
    CHECK(!storage_image_save("roi", "busy.jpg", (const uint8_t *)j.data(), j.size()));   // 2 s
    CHECK(stats().find("\"lock_timeouts\":0") == std::string::npos);
    release = true;
    holder.join();
    ticks(1);
    storage_service_flush_all();
    std::string t = c.msg_text(slot_of(PreallocTextLog::day_number(g_fake_now), TSLOTS));
    size_t a = t.find("open the day"), b1 = t.find("while busy 1"), b2 = t.find("while busy 2");
    CHECK(a != std::string::npos && b1 != std::string::npos && b2 != std::string::npos);
    CHECK(a < b1 && b1 < b2);
}

static void test_first_line_and_day_change_while_held()
{
    reset_all();
    Card c;
    time_t t0 = local_time(2026, 12, 21, 23, 0);
    long d0 = PreallocTextLog::day_number(t0);
    // The slot of tomorrow holds an old day full of text (a power cut across midnight: never
    // pre-cleared).
    unsigned s1 = slot_of(d0 + 1, TSLOTS);
    {
        PreallocTextLog old(&c.res, "/sdcard/log/message", "message", TSLOTS);
        PreallocTextOptions o;
        o.jump_confirm_seconds = 0;
        old.set_options(o);
        time_t told = local_time(2026, 12, 21 + 1 - (int)TSLOTS, 12, 0);
        for (int i = 0; i < 12000; i++) {
            old.append(told, "old text line " + std::to_string(i) + std::string(60, 'o'));
        }
        // Today's slot already in use (else the 3-day-old header would be the newest day and
        // the clock-jump check would hold today's lines in it for 10 minutes).
        old.append(t0 - 3600, "earlier today");
        old.flush();
    }
    CHECK(c.msg_text(s1).find("old text line 11999") != std::string::npos);
    g_fake_now = t0;
    CHECK(storage_service_init());
    long rr = c.log.read_calls, ww = c.log.write_calls, rc = c.res.calls;
    CHECK(append("message", "first line after the clock is set"));
    // The logging task did no I/O: no header scan, no resolve, no open.
    CHECK_EQ(c.log.read_calls, rr);
    CHECK_EQ(c.log.write_calls, ww);
    CHECK_EQ(c.res.calls, rc);
    ticks(1);
    CHECK_EQ(storage_text_current_day("message"), d0);

    // Midnight: the clock is now in d0 + 1 and its slot was not pre-cleared.
    g_fake_now = local_time(2026, 12, 22, 0, 0, 5);
    ww = c.log.write_calls;
    for (int i = 0; i < 5; i++) {
        CHECK(append("message", "after midnight " + std::to_string(i)));
    }
    CHECK_EQ(c.log.write_calls, ww);   // appends wait in the queue, they do not clear
    int n = 0;
    bool more = true;
    while (more && n < 100) {
        long before = c.log.write_calls;
        more = storage_service_test_tick();
        CHECK(c.log.write_calls - before <= 512 / 8 + 2);   // budgeted: 512 sectors per tick
        n++;
    }
    CHECK(n > 1);    // took several ticks
    CHECK(!more);
    CHECK_EQ(storage_text_current_day("message"), d0 + 1);
    storage_service_flush_all();
    std::string t = c.msg_text(s1);
    CHECK(t.find("old text") == std::string::npos);
    size_t p0 = t.find("after midnight 0"), p4 = t.find("after midnight 4");
    CHECK(p0 != std::string::npos && p4 != std::string::npos && p0 < p4);

    // Midnight grace: a line a few seconds before the open day (clock jitter) goes into it.
    g_fake_now = local_time(2026, 12, 21, 23, 59, 58);
    CHECK(append("message", "late by two seconds"));
    ticks(1);
    CHECK_EQ(storage_text_current_day("message"), d0 + 1);
    storage_service_flush_all();
    CHECK(c.msg_text(s1).find("late by two seconds") != std::string::npos);
}

static void test_rtc_recovery()
{
    reset_all();
    Card c;
    g_fake_now = local_time(2026, 12, 21, 11, 0);
    long day = PreallocTextLog::day_number(g_fake_now);
    CHECK(storage_service_init());
    append("message", "kept line A");
    ticks(1);
    storage_service_flush_all();
    append("message", "unflushed line B");
    append("message", "unflushed line C");
    ticks(1);   // not 60 s yet: B and C are only in RAM (and RTC)
    CHECK(c.msg_text(slot_of(day, TSLOTS)).find("unflushed line B") == std::string::npos);
    // Crash: no flush. RTC memory survives.
    storage_service_test_reset();
    LogFile.lines.clear();
    g_fake_now += 30;
    CHECK(storage_service_init());
    bool found = false;
    for (auto &l : LogFile.lines) {
        found = found || l.find("RTC memory") != std::string::npos;
    }
    CHECK(found);
    append("message", "after reboot D");
    ticks(2);
    storage_service_flush_all();
    std::string t = c.msg_text(slot_of(day, TSLOTS));
    if (getenv("DUMP")) {
        fprintf(stderr, "%s\n", t.c_str());
    }
    size_t a = t.find("kept line A"), note = t.find("kept in RTC memory"), b = t.find("unflushed line B"),
           cc = t.find("unflushed line C"), d = t.find("after reboot D");
    CHECK(a != std::string::npos && note != std::string::npos && b != std::string::npos &&
          cc != std::string::npos && d != std::string::npos);
    CHECK(a < note && note < b && b < cc && cc < d);
    // A planned reboot (flush_all) leaves nothing to recover.
    storage_service_test_reset();
    LogFile.lines.clear();
    CHECK(storage_service_init());
    for (auto &l : LogFile.lines) {
        CHECK(l.find("RTC memory") == std::string::npos);
    }
    ticks(1);
    storage_service_flush_all();
    std::string t2 = c.msg_text(slot_of(day, TSLOTS));
    CHECK(t2.find("unflushed line B") == t2.rfind("unflushed line B"));   // not twice
}

static void test_images_begin_and_layout()
{
    reset_all();
    Card c;
    time_t t0 = local_time(2026, 12, 21, 12, 0);
    long d0 = PreallocTextLog::day_number(t0);
    // Index lines two days and one day back.
    {
        PreallocTextLog idx(&c.res, "/sdcard/log/images", "images", TSLOTS);
        PreallocTextOptions o;
        o.jump_confirm_seconds = 0;
        idx.set_options(o);
        idx.append(t0 - 2 * 86400, std::to_string((long long)(t0 - 2 * 86400)) + ",roi,5,1000,older.jpg");
        idx.append(t0 - 86400, std::to_string((long long)(t0 - 86400)) + ",roi,6,1000,old.jpg");
        idx.flush();
    }
    g_fake_now = t0;
    CHECK(storage_service_init());
    CHECK(stats().find("\"started\":false") != std::string::npos);
    ticks(1);   // begin: today (nothing)
    CHECK(stats().find("\"started\":false") != std::string::npos);
    ticks(1);   // yesterday: slot 6
    CHECK(stats().find("\"started\":true") != std::string::npos);
    CHECK(stats().find("\"next_slot\":7") != std::string::npos);
    ticks(1);   // layout probe
    CHECK(stats().find("\"layout\":\"computed\"") != std::string::npos);
    ticks(1);   // first verified window (16 slots from the ring position)
    long rc = c.res.calls;
    std::string j = jpeg(1500, 9);
    uint32_t slot = 999;
    CHECK(storage_image_save("roi", "new.jpg", (const uint8_t *)j.data(), j.size(), &slot));
    CHECK_EQ(slot, 7u);
    CHECK_EQ(c.res.calls, rc);   // computed extent, no FatFS resolve
    ticks(1);
    storage_image_entry_t e;
    CHECK(storage_image_find("roi", 7, LONG_MIN, &e));
    CHECK_EQ(e.length, 1500u);
    CHECK_EQ(e.day, d0);
    CHECK_EQ(e.name, std::string("new.jpg"));
    std::vector<uint8_t> buf(e.length);
    CHECK(storage_image_read_known("roi", 7, e.unix_time, e.length, buf.data(), buf.size()));
    CHECK(memcmp(buf.data(), j.data(), j.size()) == 0);
    CHECK(!storage_image_read_known("roi", 7, e.unix_time + 1, e.length, buf.data(), buf.size()));
    CHECK(!storage_image_read_known("roi", 7, -1, e.length, buf.data(), buf.size()));
    // find(LONG_MIN) only looks at today and yesterday: the slot-5 line is two days old.
    CHECK(storage_image_find("roi", 6, LONG_MIN, &e));
    CHECK(!storage_image_find("roi", 5, LONG_MIN, &e));
    CHECK(storage_image_find("roi", 5, d0 - 2, &e));
    CHECK_EQ(e.name, std::string("older.jpg"));
    // Too-big counter from the caller.
    storage_image_note_too_big("roi");
    CHECK(stats().find("\"too_big\":1") != std::string::npos);
    // The lazy check finishes; a write error drops the layout, which is then probed again.
    ticks(5);
    CHECK(stats().find("\"layout_verified\":40") != std::string::npos);
    c.img.fail_write_at = c.img.write_calls + 1;
    CHECK(!storage_image_save("roi", "fail.jpg", (const uint8_t *)j.data(), j.size()));
    CHECK(stats().find("\"layout\":\"probing\"") != std::string::npos);
    ticks(1);
    CHECK(stats().find("\"layout\":\"computed\"") != std::string::npos);
}

static void test_images_fragmented_layout()
{
    reset_all();
    Card c;
    // Slot 20 sits elsewhere (not in prep-tool order): the sample check passes (0, 1, 20? no:
    // the middle sample is 20) -> fails, every save resolves its slot.
    c.res.add("/sdcard/img/roi/000/000020.jpg", &c.img, c.img0 + 39 * IMG_STRIDE + 8, IMG_BYTES / 512);
    g_fake_now = local_time(2026, 12, 21, 12, 0);
    CHECK(storage_service_init());
    ticks(6);
    CHECK(stats().find("\"layout\":\"probing\"") != std::string::npos);
    long rc = c.res.calls;
    std::string j = jpeg(600, 4);
    CHECK(storage_image_save("roi", "a.jpg", (const uint8_t *)j.data(), j.size()));
    CHECK_EQ(c.res.calls, rc + 1);   // resolved (without the storage mutex)

    // A slot that is wrong but not sampled: found by the lazy full check.
    reset_all();
    Card c2;
    c2.res.add("/sdcard/img/roi/000/000013.jpg", &c2.img, c2.img0 + 39 * IMG_STRIDE + 8, IMG_BYTES / 512);
    g_fake_now = local_time(2026, 12, 21, 12, 0);
    CHECK(storage_service_init());
    ticks(4);
    CHECK(stats().find("\"layout\":\"computed\"") != std::string::npos);
    ticks(4);
    CHECK(stats().find("\"layout\":\"resolve each slot\"") != std::string::npos);
}

static void test_tick_task_missing()
{
    reset_all();
    Card c;
    g_fake_task_fail = true;
    g_fake_now = local_time(2026, 12, 21, 13, 0);
    CHECK(storage_service_init());
    CHECK(append("message", "synchronous fallback"));
    storage_service_flush_all();
    CHECK(c.msg_text(slot_of(PreallocTextLog::day_number(g_fake_now), TSLOTS)).find("synchronous fallback") !=
          std::string::npos);
}

static void test_report_after_clock_step_back()
{
    reset_all();
    Card c;
    g_fake_now = local_time(2026, 12, 21, 14, 0);
    CHECK(storage_service_init());
    ticks(1);   // first report (nothing to say)
    // Drop lines (queue full while the clock is unset is easiest: step the clock back).
    g_fake_now = 100;
    for (int i = 0; i < 200; i++) {
        append("message", std::string(100, 'q'));
    }
    g_fake_now = local_time(2026, 6, 1, 14, 0);   // valid, but months before the last report
    LogFile.lines.clear();
    ticks(1);
    bool reported = false;
    for (auto &l : LogFile.lines) {
        reported = reported || l.find("not kept by the RAM line queue") != std::string::npos;
    }
    CHECK(reported);
}

static void test_path_protected()
{
    CHECK(storage_path_protected("/sdcard/log/message/slot_00.txt"));
    CHECK(storage_path_protected("/sdcard/log/manifest.txt"));
    CHECK(storage_path_protected("/sdcard/LOG/Message/slot_00.txt"));
    CHECK(storage_path_protected("/sdcard/img/roi/000/000001.jpg"));
    CHECK(storage_path_protected("/sdcard/img/manifest.txt"));
    CHECK(storage_path_protected("/sdcard/img/ALIGNPAD.SYS"));
    CHECK(storage_path_protected("/sdcard/alignpad.sys"));
    CHECK(storage_path_protected("/sdcard/ro/html/index.html"));
    CHECK(!storage_path_protected("/sdcard/img/tmp"));       // the work folder itself (DELETE ALL)
    CHECK(!storage_path_protected("/sdcard/img/tmp/"));
    CHECK(storage_path_protected("/sdcard/img/tmp/ALIGNPAD.SYS"));
    CHECK(storage_path_protected("/sdcard/foo/alignpad.sys/x"));
    CHECK(storage_path_protected("/sdcard/"));
    CHECK(storage_path_protected("/sdcard/img"));
    CHECK(storage_path_protected("/sdcard/img/"));
    CHECK(storage_path_protected("/sdcard/log/"));
    CHECK(!storage_path_protected("/sdcard/firmware/fw.bin"));
    CHECK(storage_path_protected("/sdcard/img/tmp/../roi/000/000001.jpg"));
    CHECK(storage_path_protected("/sdcard//log/x"));
    CHECK(storage_path_protected("/sdcard/./img/roi"));
    CHECK(storage_path_protected("/sdcard"));
    CHECK(storage_path_protected("relative/path"));
    CHECK(storage_path_protected(nullptr));
    CHECK(!storage_path_protected("/sdcard/img/tmp/raw.jpg"));
    CHECK(!storage_path_protected("/sdcard/IMG/TMP/ref0.jpg"));
    CHECK(!storage_path_protected("/sdcard/config/config.ini"));
    CHECK(!storage_path_protected("/sdcard/wlan.ini"));
    CHECK(!storage_path_protected("/spiffs/x"));
}

int main()
{
    setenv("TZ", "ACST-9:30ACDT,M10.1.0,M4.1.0/3", 1);   // Adelaide, +10:30 in December
    tzset();
    struct {
        const char *name;
        void (*fn)();
    } tests[] = {
        {"no_card", test_no_card},
        {"card_failed_noop", test_card_failed_noop},
        {"preclock_and_preinit_queue", test_preclock_and_preinit_queue},
        {"lock_timeouts", test_lock_timeouts},
        {"first_line_and_day_change_while_held", test_first_line_and_day_change_while_held},
        {"rtc_recovery", test_rtc_recovery},
        {"images_begin_and_layout", test_images_begin_and_layout},
        {"images_fragmented_layout", test_images_fragmented_layout},
        {"tick_task_missing", test_tick_task_missing},
        {"report_after_clock_step_back", test_report_after_clock_step_back},
        {"path_protected", test_path_protected},
    };
    for (auto &t : tests) {
        int before = g_failures;
        printf("[ RUN  ] %s\n", t.name);
        t.fn();
        printf("[ %s ] %s\n", g_failures == before ? " OK " : "FAIL", t.name);
    }
    storage_service_test_reset();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
