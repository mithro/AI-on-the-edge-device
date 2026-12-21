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
// Per thread, as the device's is per FreeRTOS task.
static thread_local int g_long_wait_depth = 0;
void sd_partitions_long_wait_enter(void)
{
    g_long_wait_depth++;
}
void sd_partitions_long_wait_exit(void)
{
    g_long_wait_depth--;
}
bool sd_partitions_long_wait(void)
{
    return g_long_wait_depth > 0;
}
bool SdExtentResolver::resolve(const std::string &path, Extent &out)
{
    return g_res && g_res->resolve(path, out);
}
ExtentResolver::Status SdExtentResolver::resolve_status(const std::string &path, Extent &out)
{
    return g_res ? g_res->resolve_status(path, out) : RESOLVE_ERROR;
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

static bool log_has(const char *needle)
{
    for (auto &l : LogFile.lines) {
        if (l.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

static void test_layout_probe_transient_error()
{
    // r3-1: a slot check that fails because the card was busy (or an I/O error) keeps the
    // verified window and is retried; it never turns computed extents off.
    reset_all();
    Card c;
    g_fake_now = local_time(2026, 12, 21, 12, 0);
    CHECK(storage_service_init());
    for (int i = 0; i < 10 && stats().find("\"layout\":\"computed\"") == std::string::npos; i++) {
        ticks(1);   // ring recovery (one index day per tick), then the layout probe
    }
    CHECK(stats().find("\"layout\":\"computed\"") != std::string::npos);
    LogFile.lines.clear();
    c.res.transient_fails = 1;
    ticks(1);   // the lazy check hits the error
    CHECK(stats().find("\"layout\":\"computed\"") != std::string::npos);
    CHECK(stats().find("\"layout_verified\":0") != std::string::npos);
    CHECK(!log_has("not in prep-tool order"));
    // r4: retried after a back-off of 12 rounds (1 min), not every round.
    long calls = c.res.calls;
    ticks(12);
    CHECK(c.res.calls == calls);
    CHECK(stats().find("\"layout_verified\":0") != std::string::npos);
    ticks(4);
    CHECK(stats().find("\"layout_verified\":40") != std::string::npos);
    CHECK(stats().find("\"layout\":\"computed\"") != std::string::npos);
}

static void test_slot_check_error_backs_off()
{
    // r4: a slot check that keeps failing (PROBE_ERROR) backs off 12, 24, 48 ... rounds up to
    // 720 (about 1 h at 5 s), instead of resolving slot files every round forever.
    reset_all();
    Card c;
    g_fake_now = local_time(2026, 12, 21, 12, 0);
    CHECK(storage_service_init());
    for (int i = 0; i < 10 && stats().find("\"layout\":\"computed\"") == std::string::npos; i++) {
        ticks(1);
    }
    CHECK(stats().find("\"layout\":\"computed\"") != std::string::npos);
    c.res.transient_fails = 1000000;
    long before = c.res.calls;
    // Nine failed checks: each takes a round, then waits 12, 24, ..., 384, 720, 720 rounds.
    ticks(9 + 12 + 24 + 48 + 96 + 192 + 384 + 720 + 720);
    CHECK_EQ(c.res.calls - before, 9);
    CHECK(stats().find("\"layout\":\"computed\"") != std::string::npos);   // never dropped
    c.res.transient_fails = 0;
    ticks(720);   // still waiting after the ninth failure
    CHECK(stats().find("\"layout_verified\":0") != std::string::npos);
    ticks(3);     // three checks of 16 slots
    CHECK(stats().find("\"layout_verified\":40") != std::string::npos);
}

static void test_long_wait_only_for_writers()
{
    // r4: card reads wait up to 30 s for the card mutex only in writing work (the tick task's
    // rounds, image saves, flush_all); readers (httpd: text chunks, image lookups) keep 1.5 s.
    reset_all();
    Card c;
    long short_io = 0, long_io = 0;
    auto note = [&]() { (sd_partitions_long_wait() ? long_io : short_io)++; };
    c.log.on_read = note;
    c.img.on_read = note;
    c.res.on_resolve = note;
    g_fake_now = local_time(2026, 12, 21, 13, 0);
    long day = PreallocTextLog::day_number(g_fake_now);
    CHECK(storage_service_init());
    short_io = long_io = 0;
    for (int i = 0; i < 12; i++) {
        append("message", "line " + std::to_string(i));
        ticks(1);   // header scan, day open, end search, ring recovery, layout probe and check
    }
    CHECK(long_io > 0);
    CHECK(short_io == 0);
    CHECK(!sd_partitions_long_wait());
    std::string j = jpeg(1000, 0x11);
    short_io = long_io = 0;
    CHECK(storage_image_save("roi", "a/x.jpg", reinterpret_cast<const uint8_t *>(j.data()), j.size(), nullptr));
    CHECK(short_io == 0);
    CHECK(!sd_partitions_long_wait());
    storage_service_flush_all();
    CHECK(short_io == 0);
    // Readers (httpd), of yesterday (on the card, not in RAM).
    g_fake_now += 86400;
    for (int i = 0; i < 6; i++) {
        append("message", "next day " + std::to_string(i));
        ticks(1);
    }
    short_io = long_io = 0;
    char buf[512];
    size_t got = 0;
    uint64_t next = 0;
    bool eof = false;
    CHECK(storage_text_read_chunk("message", day, 0, buf, sizeof(buf), &got, &next, &eof));
    storage_image_entry_t e;
    CHECK(storage_image_find("roi", 0, day, &e));
    CHECK(short_io > 0);
    CHECK(long_io == 0);
    CHECK(!sd_partitions_long_wait());
}

static void test_rtc_kept_until_replayed()
{
    // r4: the RTC copy stays valid until its lines are replayed, so resets before the clock is
    // set (a crash or a planned reboot) do not lose them; once replayed, the RTC copy mirrors
    // this run's RAM text (with the replayed lines) again.
    reset_all();
    Card c;
    g_fake_now = local_time(2026, 12, 21, 11, 0);
    long day = PreallocTextLog::day_number(g_fake_now);
    CHECK(storage_service_init());
    append("message", "kept line A");
    ticks(1);
    storage_service_flush_all();
    append("message", "unflushed line B");
    ticks(1);
    // Crash 1, then a boot without a clock.
    storage_service_test_reset();
    LogFile.lines.clear();
    g_fake_now = 100;
    CHECK(storage_service_init());
    CHECK(log_has("RTC memory"));
    ticks(3);   // nothing can be replayed without a clock
    // Crash 2, again no clock.
    storage_service_test_reset();
    LogFile.lines.clear();
    g_fake_now = 200;
    CHECK(storage_service_init());
    CHECK(log_has("RTC memory"));
    ticks(2);
    storage_service_flush_all();   // a planned reboot before the clock is set keeps it too
    storage_service_test_reset();
    LogFile.lines.clear();
    g_fake_now = 300;
    CHECK(storage_service_init());
    CHECK(log_has("RTC memory"));
    std::string t0 = c.msg_text(slot_of(day, TSLOTS));
    CHECK(t0.find("unflushed line B") == std::string::npos);
    // The clock is set: the lines are replayed into RAM (not on the card yet) ...
    g_fake_now = local_time(2026, 12, 21, 11, 10);
    ticks(2);
    CHECK(c.msg_text(slot_of(day, TSLOTS)).find("unflushed line B") == std::string::npos);
    CHECK(stats().find("\"rtc_recovery_pending\":0") != std::string::npos);
    // ... and a crash now still keeps them (the RTC copy mirrors the RAM text again).
    storage_service_test_reset();
    LogFile.lines.clear();
    CHECK(storage_service_init());
    CHECK(log_has("RTC memory"));
    ticks(2);
    storage_service_flush_all();
    std::string t = c.msg_text(slot_of(day, TSLOTS));
    if (getenv("DUMP")) {
        fprintf(stderr, "%s\n", t.c_str());
    }
    size_t a = t.find("kept line A"), b = t.find("unflushed line B");
    CHECK(a != std::string::npos && b != std::string::npos && a < b);
    CHECK(b == t.rfind("unflushed line B"));   // exactly once
    // Everything is on the card: nothing to recover after the next reboot.
    storage_service_test_reset();
    LogFile.lines.clear();
    CHECK(storage_service_init());
    CHECK(!log_has("RTC memory"));
}

static void test_append_never_writes_in_deferred_mode()
{
    // r3-2: storage_text_append() (httpd, MQTT, lwIP) never writes to the card: a block that
    // fills waits in a second RAM block for the tick task.
    reset_all();
    Card c;
    g_fake_now = local_time(2026, 12, 21, 15, 0);
    long day = PreallocTextLog::day_number(g_fake_now);
    CHECK(storage_service_init());
    CHECK(append("message", "open"));
    ticks(1);
    CHECK_EQ(storage_text_current_day("message"), day);
    long w0 = c.log.write_calls, r0 = c.log.read_calls;
    std::vector<std::string> lines;
    for (int i = 0; i < 60; i++) {   // ~6.3 KiB: one block fills and waits, the next one fills too
        lines.push_back("deferred line " + std::to_string(i) + " " + std::string(90, 'd'));
        CHECK(append("message", lines.back()));
    }
    CHECK_EQ(c.log.write_calls, w0);
    CHECK_EQ(c.log.read_calls, r0);
    CHECK(storage_service_test_block_pending("message"));
    CHECK(stats().find("\"queued\":0") != std::string::npos);   // no line had to be queued
    ticks(1);   // the tick task writes the waiting block
    CHECK(c.log.write_calls > w0);
    CHECK(!storage_service_test_block_pending("message"));
    storage_service_flush_all();
    std::string t = c.msg_text(slot_of(day, TSLOTS));
    size_t at = 0;
    bool order = true;
    for (auto &l : lines) {
        size_t p = t.find(l + "\n", at);
        order = order && p != std::string::npos;
        at = p == std::string::npos ? at : p + 1;
    }
    CHECK(order);
    CHECK_EQ(c.log.violations, 0u);
}

static void test_rtc_replay_drops_headless_tail()
{
    // r3-4: a line cut by a block write has its head on the card and its tail in RAM. After a
    // crash the tail must not come back as a line of its own.
    reset_all();
    Card c;
    g_fake_now = local_time(2026, 12, 21, 16, 0);
    long day = PreallocTextLog::day_number(g_fake_now);
    CHECK(storage_service_init());
    CHECK(append("message", "first"));
    ticks(1);
    int i = 0;
    while (!storage_service_test_block_pending("message") && i < 200) {
        CHECK(append("message", "filler " + std::to_string(i++) + std::string(57, 'f')));
    }
    // The block is full and waits; the next line starts in the second block. Make one line
    // cross the boundary: replace the scenario by a fresh one until the last line was cut.
    CHECK(append("message", "after the cut 1"));
    CHECK(append("message", "after the cut 2"));
    ticks(1);   // block 0 on the card; RAM (and RTC) now starts in block 1
    std::string card = c.msg_text(slot_of(day, TSLOTS));
    CHECK(card.size() == 4096);   // text up to the block end, then zeros
    bool cut = card.back() != '\n';
    CHECK(cut);
    size_t lastnl = card.rfind('\n');
    std::string head = card.substr(lastnl + 1);
    std::string line = "filler " + std::to_string(i - 1) + std::string(57, 'f');
    std::string tail = line.substr(head.size());
    CHECK(!tail.empty() && line.compare(0, head.size(), head) == 0);
    // Crash (no flush): RTC memory keeps block 1's text, which starts with the tail.
    storage_service_test_reset();
    LogFile.lines.clear();
    g_fake_now += 20;
    CHECK(storage_service_init());
    ticks(2);
    storage_service_flush_all();
    std::string t = c.msg_text(slot_of(day, TSLOTS));
    if (getenv("DUMP")) {
        fprintf(stderr, "%s\n", t.c_str());
    }
    CHECK(t.find("\n" + tail + "\n") == std::string::npos);   // no headless line
    CHECK(t.find("start was lost") != std::string::npos);
    size_t note = t.find("kept in RTC memory"), a1 = t.find("after the cut 1"), a2 = t.find("after the cut 2");
    CHECK(note != std::string::npos && a1 != std::string::npos && a2 != std::string::npos);
    CHECK(note < a1 && a1 < a2);
    CHECK(t.find("filler 0") != std::string::npos);
}

static void test_rtc_replay_skips_what_is_on_the_card()
{
    // r3-5: a reset after a block write or flush but before the RTC copy was updated must not
    // write the same lines twice.
    reset_all();
    Card c;
    g_fake_now = local_time(2026, 12, 21, 17, 0);
    long day = PreallocTextLog::day_number(g_fake_now);
    CHECK(storage_service_init());
    CHECK(append("message", "line A"));
    ticks(1);
    storage_service_flush_all();
    CHECK(append("message", "line B"));
    CHECK(append("message", "line C"));
    storage_service_test_rtc_save();   // the RTC copy as it was before the write below
    CHECK(append("message", "line D"));
    g_fake_now += 61;
    ticks(1);   // 60 s: B, C, D written; the RTC copy is cleared
    std::string t0 = c.msg_text(slot_of(day, TSLOTS));
    CHECK(t0.find("line D\n") != std::string::npos);
    storage_service_test_rtc_restore();   // reset "between the write and the RTC update"
    storage_service_test_reset();
    LogFile.lines.clear();
    g_fake_now += 5;
    CHECK(storage_service_init());
    CHECK(append("message", "line E"));
    ticks(2);
    storage_service_flush_all();
    std::string t = c.msg_text(slot_of(day, TSLOTS));
    CHECK(t.find("line B\n") == t.rfind("line B\n"));
    CHECK(t.find("line C\n") == t.rfind("line C\n"));
    CHECK(t.find("kept in RTC memory") == std::string::npos);   // nothing to replay: no note
    size_t b = t.find("line B"), d = t.find("line D"), e = t.find("line E");
    CHECK(b != std::string::npos && d != std::string::npos && e != std::string::npos && b < d && d < e);

    // Part on the card, part not (the full block was written, the rest was not): only the
    // missing lines are replayed, and the line the block write cut comes back whole.
    reset_all();
    Card c2;
    g_fake_now = local_time(2026, 12, 21, 17, 0);
    CHECK(storage_service_init());
    CHECK(append("message", "line A"));
    ticks(1);
    storage_service_flush_all();
    int i = 0;
    while (!storage_service_test_block_pending("message") && i < 200) {
        CHECK(append("message", "part " + std::to_string(i++) + std::string(61, 'p')));
    }
    CHECK(append("message", "part tail 1"));
    storage_service_test_rtc_save();   // the newest 4 KiB, across the block boundary
    ticks(1);                          // the full block is written, then the reset hits
    storage_service_test_rtc_restore();
    storage_service_test_reset();
    LogFile.lines.clear();
    g_fake_now += 5;
    CHECK(storage_service_init());
    ticks(2);
    storage_service_flush_all();
    std::string t2 = c2.msg_text(slot_of(day, TSLOTS));
    if (getenv("DUMP")) {
        fprintf(stderr, "%s\n", t2.c_str());
    }
    bool once = true;
    for (int k = 0; k < i; k++) {
        std::string l = "part " + std::to_string(k) + std::string(61, 'p') + "\n";
        size_t p = t2.find(l);
        once = once && p != std::string::npos && p == t2.rfind(l);
    }
    CHECK(once);
    CHECK(t2.find("part tail 1\n") != std::string::npos);
    CHECK(t2.find("kept in RTC memory") != std::string::npos);
    CHECK(t2.find("kept in RTC memory") < t2.find("part " + std::to_string(i - 1) + "p"));
}

static void test_queued_line_keeps_its_day()
{
    // r3-6: a line queued at 23:59:59 and fed back after midnight goes to its own day.
    reset_all();
    Card c;
    time_t t0 = local_time(2026, 12, 21, 23, 0);
    long d0 = PreallocTextLog::day_number(t0);
    g_fake_now = t0;
    CHECK(storage_service_init());
    CHECK(append("data", "open the day"));
    ticks(3);   // one day opened per tick (message, data)
    CHECK_EQ(storage_text_current_day("data"), d0);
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
    g_fake_now = local_time(2026, 12, 21, 23, 59, 59);
    CHECK(append("data", "last reading of the 21st"));   // mutex busy: queued
    release = true;
    holder.join();
    g_fake_now = local_time(2026, 12, 22, 0, 0, 30);       // fed back after midnight
    ticks(1);
    CHECK(append("data", "first reading of the 22nd"));
    ticks(3);
    storage_service_flush_all();
    std::string y = c.log.text(c.data0 + slot_of(d0, TSLOTS) * DATA_SECTORS, DATA_SECTORS);
    std::string tday = c.log.text(c.data0 + slot_of(d0 + 1, TSLOTS) * DATA_SECTORS, DATA_SECTORS);
    CHECK(y.find("last reading of the 21st\n") != std::string::npos);
    CHECK(tday.find("last reading of the 21st") == std::string::npos);
    CHECK(tday.find("first reading of the 22nd\n") != std::string::npos);
}

static void test_no_tick_task_feeds_queue_and_mirrors()
{
    // r3-7: without the tick task, lines queued before init are written by the next append,
    // and the RTC copy follows the appends.
    reset_all();
    Card c;
    g_fake_task_fail = true;
    g_fake_now = local_time(2026, 12, 21, 13, 0);
    long day = PreallocTextLog::day_number(g_fake_now);
    CHECK(append("message", "queued before init"));
    CHECK(storage_service_init());
    CHECK(stats().find("\"queued\":0") != std::string::npos);   // fed by init (clock is set)
    CHECK(append("message", "after init"));
    // Crash: the RTC copy has both lines.
    storage_service_test_reset();
    g_fake_task_fail = true;
    LogFile.lines.clear();
    CHECK(storage_service_init());
    CHECK(append("message", "after the crash"));
    g_fake_now += 61;
    CHECK(append("message", "a minute later"));   // the 60 s flush runs in the append now
    std::string t = c.msg_text(slot_of(day, TSLOTS));
    if (getenv("DUMP")) {
        fprintf(stderr, "%s\n", t.c_str());
    }
    size_t q = t.find("queued before init"), a = t.find("after init"), n = t.find("kept in RTC memory"),
           x = t.find("after the crash");
    CHECK(q != std::string::npos && a != std::string::npos && n != std::string::npos && x != std::string::npos);
    CHECK(n < q && q < a && a < x);   // the replay (note first) comes in init, before the append
    CHECK(t.find("# aiote slot", 10) == std::string::npos);   // the header is not replayed
    CHECK(t.find("queued before init") == t.rfind("queued before init"));

    // No "message" kind: an RTC copy is dropped, not kept in RAM.
    reset_all();
    Card c2;
    g_files["/sdcard/log/manifest.txt"] = "kind=data dir=log/data slots=4 bytes=8192\n";
    g_fake_now = local_time(2026, 12, 21, 13, 0);
    CHECK(storage_service_init());
    CHECK(stats().find("\"rtc_recovery_pending\":0") != std::string::npos);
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
        {"layout_probe_transient_error", test_layout_probe_transient_error},
        {"append_never_writes_in_deferred_mode", test_append_never_writes_in_deferred_mode},
        {"rtc_replay_drops_headless_tail", test_rtc_replay_drops_headless_tail},
        {"rtc_replay_skips_what_is_on_the_card", test_rtc_replay_skips_what_is_on_the_card},
        {"queued_line_keeps_its_day", test_queued_line_keeps_its_day},
        {"no_tick_task_feeds_queue_and_mirrors", test_no_tick_task_feeds_queue_and_mirrors},
        {"slot_check_error_backs_off", test_slot_check_error_backs_off},
        {"long_wait_only_for_writers", test_long_wait_only_for_writers},
        {"rtc_kept_until_replayed", test_rtc_kept_until_replayed},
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
