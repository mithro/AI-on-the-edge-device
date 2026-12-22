// Device-side glue between the firmware and the preallocated card writers. See storage_service.h
// and STORAGE_DESIGN.md ("storage_service: who touches the card when").
#include "storage_service.h"

#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <new>
#include <vector>

#include "storage_port.h"

#include "ClassLogFile.h"
#include "fmt_int64.h"
#include "manifest.h"
#include "prealloc_image.h"
#include "prealloc_text.h"
#include "sd_block_device.h"
#include "sd_partitions.h"
#include "storage_alloc.h"
#include "storage_paths.h"

static const char *TAG = "STORAGE_SVC";

namespace {

const char INDEX_KIND[] = "images";             // text kind that indexes every image store
const char MESSAGE_KIND[] = "message";          // mirrored in RTC memory (crash recovery)
const size_t MANIFEST_MAX_BYTES = 4096;
const size_t MAX_KINDS = 8;                     // per manifest
// Waits for the global storage mutex. Appends wait only briefly: a line that cannot get the
// mutex at once goes to the RAM queue (the syslog / RAM ring have it anyway), so no task that
// logs (httpd, MQTT, lwIP's time-sync callback) waits behind card I/O. Image saves and the HTTP
// readers wait longer (they need the card).
const TickType_t LOCK_APPEND_TICKS = pdMS_TO_TICKS(30);
const TickType_t LOCK_IO_TICKS = pdMS_TO_TICKS(2000);
const TickType_t LOCK_STATS_TICKS = pdMS_TO_TICKS(200);
const TickType_t LOCK_FLUSH_TICKS = pdMS_TO_TICKS(5000);
const TickType_t LOCK_TICK_TICKS = pdMS_TO_TICKS(1000);
const uint32_t TICK_PERIOD_MS = 5000;
const uint32_t TICK_FAST_MS = 200;              // while lines wait for a day to be opened
const uint32_t OPEN_CLEAR_BUDGET = 512;         // sectors cleared per mutex hold when a day opens
const uint32_t FLUSH_CLEAR_BUDGET = 2048;       // per step in flush_all()
const unsigned FLUSH_OPEN_STEPS = 4;           // per log: up to 8192 sectors (a 4 MiB slot) before a reboot
const uint32_t VERIFY_SLOTS_PER_TICK = 16;      // image slot files resolved per tick (lazy check)
// Back-off (in tick rounds of TICK_PERIOD_MS) after a failed layout probe or slot check: 1 min,
// doubling up to about 1 h.
const unsigned PROBE_BACKOFF_FIRST = 12;
const unsigned PROBE_BACKOFF_MAX = 720;
const unsigned BEGIN_MAX_STEPS = PreallocTextLog::MAX_SLOTS + 1;
const long FIND_ANY_DAY_DAYS = 2;               // storage_image_find(LONG_MIN): today, yesterday
const time_t REPORT_SECONDS = 3600;             // dropped / too-big reports at most hourly
const uint32_t TICK_TASK_STACK = 5120;
const UBaseType_t TICK_TASK_PRIO = tskIDLE_PRIORITY + 1;

// ---- RAM line queue -------------------------------------------------------------------------
// Lines that cannot go into a text log right now: logged before the clock was set, before
// storage_service_init(), while the mutex was busy, while their day is not open yet, or while
// both RAM blocks of their log are full. FIFO, fed back by the tick task. Entries are
// contiguous: [u16 line_len][u8 kind_len][u8 flags][i64 time queued][kind][line]; a kind_len of
// 0xFF (or fewer than QUEUE_HDR bytes left) marks the wrap to offset 0.
const size_t QUEUE_BYTES = 8192;
const size_t QUEUE_MAX_LINE = 1024;             // longer lines are cut (" [cut]")
const size_t QUEUE_HDR = 12;
const uint8_t QUEUE_WRAP = 0xFF;
const uint8_t QF_PRECLOCK = 1;
const char CUT_MARK[] = " [cut]";

struct LineQueue {
    StorageSpinLock lock;
    uint8_t *buf = nullptr;
    size_t head = 0, tail = 0;
    uint32_t count = 0;
    std::atomic<uint32_t> pending{0};    // == count, readable without the lock
    std::atomic<bool> disabled{false};
    std::atomic<uint32_t> dropped{0};    // no room (or disabled after being used)
    std::atomic<uint32_t> preclock_dropped{0};
};
LineQueue s_queue;

struct QueueEntry {
    const char *kind = nullptr;
    size_t kind_len = 0;
    const char *line = nullptr;
    size_t len = 0;
    uint8_t flags = 0;
    time_t time = 0;    // when it was queued (meaningless with QF_PRECLOCK)
    size_t next = 0;    // head after this entry
};

// queued_at: the clock when the line was logged; it chooses the line's day when it is fed back
// (see line_time()).
bool queue_push(const char *kind, const char *line, size_t len, bool preclock, time_t queued_at)
{
    if (s_queue.disabled) {
        return false;
    }
    if (!s_queue.buf) {
        // First use: allocate outside the spin lock (PSRAM), install once.
        uint8_t *b = static_cast<uint8_t *>(storage_big_alloc(QUEUE_BYTES));
        if (!b) {
            s_queue.dropped++;
            return false;
        }
        s_queue.lock.lock();
        bool installed = !s_queue.buf && !s_queue.disabled;
        if (installed) {
            s_queue.buf = b;
        }
        s_queue.lock.unlock();
        if (!installed) {
            storage_big_free(b);
        }
    }
    size_t kl = strlen(kind);
    if (kl == 0 || kl > 64) {
        return false;
    }
    if (len > 0 && line[len - 1] == '\n') {
        len--;
    }
    bool cut = len > QUEUE_MAX_LINE;
    size_t body = cut ? QUEUE_MAX_LINE + sizeof(CUT_MARK) - 1 : len;
    size_t need = QUEUE_HDR + kl + body;
    bool ok = false;
    s_queue.lock.lock();
    uint8_t *b = s_queue.buf;
    if (b) {
        size_t at = SIZE_MAX;
        if (s_queue.count == 0) {
            s_queue.head = s_queue.tail = 0;
        }
        if (s_queue.tail >= s_queue.head) {
            if (QUEUE_BYTES - s_queue.tail >= need) {
                at = s_queue.tail;
            } else if (s_queue.head > need) {   // wrap; keep tail != head
                if (QUEUE_BYTES - s_queue.tail >= QUEUE_HDR) {
                    b[s_queue.tail + 2] = QUEUE_WRAP;
                }
                at = 0;
            }
        } else if (s_queue.head - s_queue.tail > need) {
            at = s_queue.tail;
        }
        if (at != SIZE_MAX) {
            uint8_t *p = b + at;
            p[0] = (uint8_t)(body & 0xff);
            p[1] = (uint8_t)(body >> 8);
            p[2] = (uint8_t)kl;
            p[3] = preclock ? QF_PRECLOCK : 0;
            int64_t qt = (int64_t)queued_at;
            memcpy(p + 4, &qt, sizeof(qt));
            memcpy(p + QUEUE_HDR, kind, kl);
            memcpy(p + QUEUE_HDR + kl, line, cut ? QUEUE_MAX_LINE : len);
            if (cut) {
                memcpy(p + QUEUE_HDR + kl + QUEUE_MAX_LINE, CUT_MARK, sizeof(CUT_MARK) - 1);
            }
            s_queue.tail = at + need;
            s_queue.count++;
            s_queue.pending.store(s_queue.count);
            ok = true;
        }
    }
    s_queue.lock.unlock();
    if (!ok) {
        (preclock ? s_queue.preclock_dropped : s_queue.dropped)++;
    }
    return ok;
}

// Front entry, read in place (only the tick task / flush_all consume, under the storage mutex;
// producers never write into the used region).
bool queue_peek(QueueEntry &e)
{
    s_queue.lock.lock();
    bool ok = s_queue.buf && s_queue.count > 0;
    size_t head = s_queue.head;
    uint8_t *b = s_queue.buf;
    s_queue.lock.unlock();
    if (!ok) {
        return false;
    }
    if (QUEUE_BYTES - head < QUEUE_HDR || b[head + 2] == QUEUE_WRAP) {
        head = 0;
    }
    const uint8_t *p = b + head;
    e.len = (size_t)p[0] | ((size_t)p[1] << 8);
    e.kind_len = p[2];
    e.flags = p[3];
    int64_t qt;
    memcpy(&qt, p + 4, sizeof(qt));
    e.time = (time_t)qt;
    e.kind = reinterpret_cast<const char *>(p + QUEUE_HDR);
    e.line = e.kind + e.kind_len;
    e.next = head + QUEUE_HDR + e.kind_len + e.len;
    return true;
}

void queue_pop(const QueueEntry &e)
{
    s_queue.lock.lock();
    if (s_queue.count > 0) {
        s_queue.head = e.next;
        s_queue.count--;
        if (s_queue.count == 0) {
            s_queue.head = s_queue.tail = 0;
        }
        s_queue.pending.store(s_queue.count);
    }
    s_queue.lock.unlock();
}

// No card (or no usable writer): free the queue and stop queueing.
void queue_discard()
{
    s_queue.lock.lock();
    uint8_t *b = s_queue.buf;
    uint32_t lost = s_queue.count;
    s_queue.buf = nullptr;
    s_queue.count = 0;
    s_queue.head = s_queue.tail = 0;
    s_queue.pending.store(0);
    s_queue.disabled = true;
    s_queue.lock.unlock();
    s_queue.dropped += lost;
    storage_big_free(b);
}

// ---- RTC mirror of the message log's RAM text (crash recovery, STORAGE_DESIGN.md) ----------
// Holds the newest STORAGE_BLOCK_SIZE bytes of it (the RAM text can be two blocks while a full
// block waits for the tick task).
const uint32_t RTC_MAGIC = 0x41494C32;   // "AIL2" (layout with flags; "AILG" copies are ignored)
const uint32_t RTC_LINE_START = 1;       // data[0] starts a line
struct RtcMirror {
    uint32_t magic;
    uint32_t len;
    int32_t day;
    uint32_t pos_lo, pos_hi;             // byte position of data[0] in the day's slot
    uint32_t flags;
    uint32_t crc;                        // over day, pos_lo, pos_hi, flags, then data[0..len)
    uint8_t data[STORAGE_BLOCK_SIZE];
};
STORAGE_RTC_NOINIT RtcMirror s_rtc;

uint32_t rtc_header_crc(const RtcMirror &m)
{
    uint8_t h[16];
    memcpy(h, &m.day, 4);
    memcpy(h + 4, &m.pos_lo, 4);
    memcpy(h + 8, &m.pos_hi, 4);
    memcpy(h + 12, &m.flags, 4);
    return PreallocImageStore::crc32(h, sizeof(h));
}

struct Recovered {
    uint8_t *data = nullptr;
    size_t len = 0, off = 0;
    long day = LONG_MIN;
    uint64_t pos = 0;           // slot position of data[0] on that day
    bool line_start = true;     // data[0] starts a line
    bool checked = false;       // compared with the card (the part already there is skipped)
    size_t skipped_card = 0;    // bytes already on the card
    size_t skipped_head = 0;    // bytes of a line whose head was lost (dropped)
    bool header_done = false;
};
Recovered s_recovered;

void recovered_free()
{
    storage_big_free(s_recovered.data);
    s_recovered = Recovered();
}

// ---- writers --------------------------------------------------------------------------------
class QueueStager : public PreallocTextLog::LineStager {
public:
    const char *kind = nullptr;
    bool pending() override { return s_queue.pending.load() != 0; }
    bool stage(time_t now, const char *line, size_t len) override
    {
        return queue_push(kind, line, len, false, now);
    }
};

struct TextWriter {
    std::string kind;
    std::string dir;
    PreallocTextLog *log = nullptr;
    QueueStager stager;
    uint32_t reported_dropped = 0;
};

struct ImageWriter {
    std::string kind;
    std::string dir;
    PreallocImageStore *store = nullptr;
    std::atomic<uint32_t> saved{0};
    std::atomic<uint32_t> failed{0};
    std::atomic<uint32_t> too_big{0};
    uint32_t reported_too_big = 0;
    uint32_t reported_failed = 0;
    unsigned probe_wait = 0;      // ticks to wait before probing the slot layout again
    unsigned probe_backoff = 0;
};

SemaphoreHandle_t s_mutex = nullptr;
std::atomic<bool> s_ready{false};
std::atomic<bool> s_init_started{false};
std::atomic<bool> s_init_done{false};            // writers made (or none): queue no longer pre-init
std::atomic<bool> s_tick_running{false};
std::atomic<uint32_t> s_lock_timeouts{0};
std::atomic<uint32_t> s_deferred{0};             // appends that went to the queue (mutex busy)
std::atomic<uint32_t> s_rtc_dropped{0};          // recovered RTC lines that could not be written
std::atomic<bool> s_kick{false};                 // wake the tick task early (lines / a block wait)
uint32_t s_reported_queue_dropped = 0;
uint32_t s_reported_rtc_dropped = 0;
time_t s_last_report = 0;
// Fixed after init (only written before s_ready is set), so lookups need no lock.
std::vector<TextWriter *> s_text;
std::vector<ImageWriter *> s_image;
TextWriter *s_index = nullptr;
TextWriter *s_message = nullptr;
std::string s_log_manifest_state = "not read";
std::string s_img_manifest_state = "not read";

class Lock {
public:
    // take = false makes an empty guard (ok() false, nothing counted).
    explicit Lock(TickType_t ticks, bool take = true, bool count = true)
        : ok_(take && s_mutex && xSemaphoreTakeRecursive(s_mutex, ticks) == pdTRUE)
    {
        if (take && count && !ok_) {
            s_lock_timeouts++;
        }
    }
    ~Lock()
    {
        if (ok_) {
            xSemaphoreGiveRecursive(s_mutex);
        }
    }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
    bool ok() const { return ok_; }

private:
    bool ok_;
};

bool part_ok(storage_part_t part)
{
    // Both are RAM-only checks; a failed card reads as unmounted too, but check it first.
    return !sd_partitions_card_failed() && sd_partitions_is_mounted(part);
}

TextWriter *find_text(const char *kind)
{
    if (!kind || !s_ready) {
        return nullptr;
    }
    for (TextWriter *w : s_text) {
        if (w->kind == kind) {
            return w;
        }
    }
    return nullptr;
}

TextWriter *find_text_n(const char *kind, size_t n)
{
    if (!kind || !s_ready) {
        return nullptr;
    }
    for (TextWriter *w : s_text) {
        if (w->kind.size() == n && memcmp(w->kind.data(), kind, n) == 0) {
            return w;
        }
    }
    return nullptr;
}

ImageWriter *find_image(const char *kind)
{
    if (!kind || !s_ready) {
        return nullptr;
    }
    for (ImageWriter *w : s_image) {
        if (w->kind == kind) {
            return w;
        }
    }
    return nullptr;
}

bool images_ok()
{
    return part_ok(STORAGE_PART_IMG) && part_ok(STORAGE_PART_LOG);
}

long days_from_civil(long y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long)doe - 719468;
}

void civil_from_days(long z, long &y, unsigned &m, unsigned &d)
{
    z += 719468;
    const long era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = (long)yoe + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
}

void json_escape(std::string &out, const std::string &s)
{
    out += '"';
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += (char)c;
        } else if (c < 0x20) {
            char esc[8];
            snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
            out += esc;
        } else {
            out += (char)c;
        }
    }
    out += '"';
}

void json_kv_str(std::string &out, const char *key, const std::string &value)
{
    out += '"';
    out += key;
    out += "\":";
    json_escape(out, value);
}

void json_kv_u64(std::string &out, const char *key, uint64_t value)
{
    char num[FMT_INT64_LEN];   // no PRIu64 in the ROM printf (fmt_int64.h)
    fmt_u64(num, value);
    out += '"';
    out += key;
    out += "\":";
    out += num;
}

void json_kv_bool(std::string &out, const char *key, bool value)
{
    out += '"';
    out += key;
    out += "\":";
    out += value ? "true" : "false";
}

#ifndef STORAGE_HOST_TEST
// Whole file (FatFS read only). False with state set if missing, unreadable or too big.
bool storage_read_file(const char *path, std::string &out, size_t max, std::string &state)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        state = "missing";
        return false;
    }
    char *buf = static_cast<char *>(malloc(max + 1));
    if (!buf) {
        fclose(f);
        state = "no memory";
        return false;
    }
    size_t got = fread(buf, 1, max + 1, f);
    bool read_error = ferror(f) != 0;
    fclose(f);
    if (read_error || got > max) {
        free(buf);
        state = read_error ? "read error" : "too big";
        return false;
    }
    out.assign(buf, got);
    free(buf);
    return true;
}
#endif

// Reads and parses a manifest. ext: the kind every line must be ("txt" or "jpg"; lines
// without ext= take it and its caps, see manifest.h).
bool read_manifest(const char *path, const char *ext, std::vector<ManifestEntry> &entries,
                   std::string &state)
{
    std::string text;
    if (!storage_read_file(path, text, MANIFEST_MAX_BYTES, state)) {
        return false;
    }
    std::string err;
    if (!parse_manifest(text, entries, &err, ext)) {
        state = "invalid: " + err;
        return false;
    }
    if (entries.size() > MAX_KINDS) {
        state = "too many kinds (max " + std::to_string(MAX_KINDS) + ")";
        entries.clear();
        return false;
    }
    state = "ok";
    return true;
}

void create_text_writers(void)
{
    std::vector<ManifestEntry> entries;
    if (!read_manifest(STORAGE_LOG_MANIFEST, "txt", entries, s_log_manifest_state)) {
        return;
    }
    for (const ManifestEntry &e : entries) {
        if (e.ext != "txt") {
            ESP_LOGW(TAG, "log manifest: kind %s has ext=%s, ignored", e.kind.c_str(), e.ext.c_str());
            continue;
        }
        TextWriter *w = new (std::nothrow) TextWriter;
        if (!w) {
            break;
        }
        w->kind = e.kind;
        w->dir = std::string(STORAGE_LOG_MOUNT) + "/" + e.dir;
        w->log = new (std::nothrow) PreallocTextLog(sd_extent_resolver(), w->dir, e.kind, e.slots,
                                                    STORAGE_BLOCK_SIZE, STORAGE_TEXT_FLUSH_SECONDS);
        if (!w->log || w->log->slot_count() == 0) {
            ESP_LOGE(TAG, "text log %s not usable (memory or slot count)", e.kind.c_str());
            delete w->log;
            delete w;
            continue;
        }
        s_text.push_back(w);
        w->stager.kind = w->kind.c_str();   // the string is fixed from here on
        if (e.kind == INDEX_KIND) {
            s_index = w;
        }
        if (e.kind == MESSAGE_KIND) {
            s_message = w;
        }
    }
}

void create_image_writers(void)
{
    std::vector<ManifestEntry> entries;
    if (!read_manifest(STORAGE_IMG_MANIFEST, "jpg", entries, s_img_manifest_state)) {
        return;
    }
    if (!s_index) {
        if (!entries.empty()) {
            // Text logs keep working; only the image stores are off.
            s_img_manifest_state = "image kinds present, but no \"images\" text kind in "
                                   STORAGE_LOG_MANIFEST " (the image index): image saving disabled";
            ESP_LOGE(TAG, "%s", s_img_manifest_state.c_str());
        }
        return;
    }
    for (const ManifestEntry &e : entries) {
        if (e.ext != "jpg") {
            ESP_LOGW(TAG, "img manifest: kind %s has ext=%s, ignored", e.kind.c_str(), e.ext.c_str());
            continue;
        }
        ImageWriter *w = new (std::nothrow) ImageWriter;
        if (!w) {
            break;
        }
        w->kind = e.kind;
        w->dir = std::string(STORAGE_IMG_MOUNT) + "/" + e.dir;
        w->store = new (std::nothrow) PreallocImageStore(sd_extent_resolver(), STORAGE_IMG_MOUNT,
                                                         e.kind, e.slots, e.bytes, s_index->log, e.dir);
        if (!w->store || w->store->slot_count() == 0 || w->store->max_image_bytes() == 0) {
            ESP_LOGE(TAG, "image store %s not usable (memory or slot size)", e.kind.c_str());
            delete w->store;
            delete w;
            continue;
        }
        s_image.push_back(w);
    }
}

// ---- RTC mirror -----------------------------------------------------------------------------

// Make the RTC copy equal to the message log's RAM text that is not on the card yet (its newest
// STORAGE_BLOCK_SIZE bytes). Called with the mutex held right after every change of that log
// (append, block write, flush, tick). Mostly a short copy of the new line; a full copy only when
// the unflushed start moved (block write, flush) or the text is longer than the copy.
void rtc_sync(void)
{
    if (!s_message || s_recovered.data) {
        // While lines recovered at boot wait for their replay the RTC copy keeps them (a second
        // reset before the clock is set must not lose them); recovered_done() takes it over.
        return;
    }
    long day = LONG_MIN;
    uint64_t pos = 0;
    const uint8_t *p = nullptr;
    size_t n = 0;
    bool line_start = true;
    if (!s_message->log->unflushed(&day, &pos, &p, &n, &line_start) || n == 0) {
        if (s_rtc.magic != 0) {
            s_rtc.magic = 0;
        }
        return;
    }
    if (n > sizeof(s_rtc.data)) {
        // Two blocks while a full one waits for the tick task: keep the newest bytes. p[-1] is
        // RAM text too (n bytes follow it).
        size_t cut = n - sizeof(s_rtc.data);
        p += cut;
        pos += cut;
        n = sizeof(s_rtc.data);
        line_start = p[-1] == '\n';
    }
    const uint32_t flags = line_start ? RTC_LINE_START : 0;
    if (s_rtc.magic == RTC_MAGIC && s_rtc.day == (int32_t)day && s_rtc.pos_lo == (uint32_t)pos &&
        s_rtc.pos_hi == (uint32_t)(pos >> 32) && s_rtc.flags == flags && n >= s_rtc.len &&
        s_rtc.len <= sizeof(s_rtc.data)) {
        if (n == s_rtc.len) {
            return;
        }
        // Same start: append the new bytes (the RAM text only grows between flushes).
        size_t old = s_rtc.len;
        memcpy(s_rtc.data + old, p + old, n - old);
        uint32_t crc = PreallocImageStore::crc32(s_rtc.data + old, n - old, s_rtc.crc);
        s_rtc.len = (uint32_t)n;   // a reset between these two writes fails the CRC: dropped
        s_rtc.crc = crc;
        return;
    }
    s_rtc.magic = 0;
    s_rtc.day = (int32_t)day;
    s_rtc.pos_lo = (uint32_t)pos;
    s_rtc.pos_hi = (uint32_t)(pos >> 32);
    s_rtc.flags = flags;
    memcpy(s_rtc.data, p, n);
    s_rtc.len = (uint32_t)n;
    s_rtc.crc = PreallocImageStore::crc32(s_rtc.data, n, rtc_header_crc(s_rtc));
    s_rtc.magic = RTC_MAGIC;
}

// At init: take a valid RTC copy left by the previous run (reset before the 60 s flush). Only
// with a message log to put it in; otherwise it is dropped. The RTC copy itself stays valid
// (rtc_sync() leaves it alone) until the replay is done (recovered_done()), so a second reset
// before the clock is set replays it at the next boot. A reset in the middle of the replay may
// write some recovered lines twice; none is lost.
void rtc_take(void)
{
    if (s_rtc.magic != RTC_MAGIC) {
        return;
    }
    if (!s_message || s_rtc.len == 0 || s_rtc.len > sizeof(s_rtc.data) ||
        PreallocImageStore::crc32(s_rtc.data, s_rtc.len, rtc_header_crc(s_rtc)) != s_rtc.crc) {
        s_rtc.magic = 0;
        return;
    }
    s_recovered.data = static_cast<uint8_t *>(storage_big_alloc(s_rtc.len));
    if (!s_recovered.data) {
        s_rtc.magic = 0;   // nowhere to keep it; this run's lines take the RTC copy over
        return;
    }
    memcpy(s_recovered.data, s_rtc.data, s_rtc.len);
    s_recovered.len = s_rtc.len;
    s_recovered.off = 0;
    s_recovered.day = s_rtc.day;
    s_recovered.pos = (uint64_t)s_rtc.pos_lo | ((uint64_t)s_rtc.pos_hi << 32);
    s_recovered.line_start = (s_rtc.flags & RTC_LINE_START) != 0;
    s_recovered.checked = false;
    s_recovered.header_done = false;
}

// The replay is done (every recovered line went into this run's message log or was counted as
// dropped): drop the boot copy and mirror this run's RAM text from now on. The old copy is
// invalidated first: rtc_sync() would otherwise append to it if its day and position happened to
// equal those of the RAM text. Mutex held.
void recovered_done(void)
{
    recovered_free();
    s_rtc.magic = 0;
    rtc_sync();
}

// Before the replay: skip what is already on the card (a reset between a block write or flush
// and the RTC update), then a tail whose line head is gone. Mutex held.
void recovered_check(void)
{
    Recovered &r = s_recovered;
    r.checked = true;
    // Compare with the day's text at the same position. read_day_chunk() stops after the last
    // complete line on the card, so a match never ends inside a line the card has cut.
    const size_t CMP = 512;
    char *tmp = static_cast<char *>(storage_big_alloc(CMP));
    size_t match = 0;
    if (tmp) {
        uint64_t off = r.pos;
        bool eof = false;
        bool same = true;
        while (same && !eof && match < r.len) {
            size_t got = 0;
            uint64_t next = off;
            size_t want = std::min(CMP, r.len - match);
            if (!s_message->log->read_day_chunk(r.day, off, tmp, want, &got, &next, &eof)) {
                break;   // another day in the slot, or a read error: replay everything
            }
            size_t k = 0;
            while (k < got && match + k < r.len && (uint8_t)tmp[k] == r.data[match + k]) {
                k++;
            }
            match += k;
            same = k == got && got > 0;
            off = next;
        }
        storage_big_free(tmp);
    }
    if (match > 0 && match < r.len && r.data[match - 1] != '\n') {
        // Ended inside a line (a hole on the card?): take only whole lines as found.
        while (match > 0 && r.data[match - 1] != '\n') {
            match--;
        }
    }
    r.skipped_card = match;
    r.off = match;
    // The slot header (sector 0) is not a log line: it is written when the day is opened.
    const uint64_t header_end = STORAGE_SECTOR_SIZE;
    if (r.pos + r.off < header_end) {
        r.off = (size_t)std::min<uint64_t>(header_end - r.pos, r.len);   // ends with its '\n'
    }
    // A tail without its line head (a block write cut the line before the reset, or the copy
    // kept only the newest bytes): drop it up to the next line.
    bool at_start = r.off > 0 ? r.data[r.off - 1] == '\n' : r.line_start;
    if (!at_start && r.off < r.len) {
        const uint8_t *nl = static_cast<const uint8_t *>(memchr(r.data + r.off, '\n', r.len - r.off));
        size_t end = nl ? (size_t)(nl - r.data) + 1 : r.len;
        r.skipped_head = end - r.off;
        r.off = end;
    }
}

// ---- feeding lines back (tick task, flush_all) ---------------------------------------------

enum Feed { FEED_DONE, FEED_WAIT, FEED_DROP };

// Time that chooses a fed-back line's day: when it was queued, if that is a valid clock at most
// MIDNIGHT_GRACE_SECONDS before now (so a line queued at 23:59:59 and fed back after midnight
// still goes to its own day); otherwise now (the clock was stepped, or the line waited long).
time_t line_time(time_t queued, time_t now)
{
    if (PreallocTextLog::clock_valid(queued) && queued <= now &&
        (unsigned long long)(now - queued) <= PreallocTextLog::MIDNIGHT_GRACE_SECONDS) {
        return queued;
    }
    return now;
}

// One line into its log, opening its day when needed: at most `opens` open steps (budget
// sectors each) per mutex hold; FEED_WAIT when none is left or the day is still being opened.
// Mutex held.
Feed feed_line(TextWriter *w, time_t t, const char *line, size_t len, uint32_t budget, unsigned &opens)
{
    PreallocTextLog::AppendStatus st = w->log->append_now(t, line, len);
    if (st == PreallocTextLog::APPEND_NEED_OPEN) {
        if (opens == 0) {
            return FEED_WAIT;
        }
        opens--;
        PreallocTextLog::OpenStatus os = w->log->open_step(t, budget);
        if (os == PreallocTextLog::OPEN_BUSY) {
            return FEED_WAIT;
        }
        if (os == PreallocTextLog::OPEN_FAILED) {
            return FEED_DROP;
        }
        st = w->log->append_now(t, line, len);
    }
    if (w == s_message) {
        rtc_sync();   // right after a block write too, so the RTC copy does not lag the card
    }
    return st == PreallocTextLog::APPEND_OK ? FEED_DONE : FEED_DROP;
}

// Recovered RTC lines first (they are older than anything of this run), then the queue, in
// order. At most max_opens open steps of `budget` sectors (one mutex hold). Returns true while
// lines still wait. Mutex held.
bool drain(time_t now, uint32_t budget, unsigned max_opens)
{
    if (!PreallocTextLog::clock_valid(now)) {
        return false;
    }
    unsigned opens = max_opens;
    if (s_recovered.data && s_message) {
        if (!s_recovered.checked) {
            recovered_check();
        }
        if (!s_recovered.header_done && s_recovered.off < s_recovered.len) {
            std::string note = "[" + std::string(TAG) + "] " +
                               std::to_string(s_recovered.len - s_recovered.off) +
                               " bytes of log lines of " + storage_day_format(s_recovered.day) +
                               " were not on the card at the last reset; kept in RTC memory";
            if (s_recovered.skipped_card) {
                note += " (" + std::to_string(s_recovered.skipped_card) +
                        " bytes of the copy were already on the card)";
            }
            if (s_recovered.skipped_head) {
                note += " (" + std::to_string(s_recovered.skipped_head) +
                        " bytes of a line whose start was lost are left out)";
            }
            note += ":";
            Feed f = feed_line(s_message, now, note.data(), note.size(), budget, opens);
            if (f == FEED_WAIT) {
                return true;
            }
        }
        s_recovered.header_done = true;
        while (s_recovered.off < s_recovered.len) {
            const char *p = reinterpret_cast<const char *>(s_recovered.data) + s_recovered.off;
            size_t left = s_recovered.len - s_recovered.off;
            const char *nl = static_cast<const char *>(memchr(p, '\n', left));
            size_t n = nl ? (size_t)(nl - p) : left;
            Feed f = feed_line(s_message, now, p, n, budget, opens);
            if (f == FEED_WAIT) {
                return true;
            }
            if (f == FEED_DROP) {
                s_rtc_dropped++;
            }
            s_recovered.off += nl ? n + 1 : n;
        }
        recovered_done();
    }
    QueueEntry e;
    while (queue_peek(e)) {
        TextWriter *w = find_text_n(e.kind, e.kind_len);
        if (!w) {
            queue_pop(e);
            s_queue.dropped++;
            continue;
        }
        time_t t = (e.flags & QF_PRECLOCK) ? now : line_time(e.time, now);
        Feed f = feed_line(w, t, e.line, e.len, budget, opens);
        if (f == FEED_WAIT) {
            return true;
        }
        if (f == FEED_DROP) {
            s_queue.dropped++;
        }
        queue_pop(e);
    }
    return false;
}

void report_counters(time_t now)
{
    // Counters only (atomics / plain reads), no card access; LogFile is called with no lock held.
    if (now < s_last_report) {
        s_last_report = 0;   // the clock went back: start a new hour now
    }
    if (s_last_report != 0 && now - s_last_report < REPORT_SECONDS) {
        return;
    }
    s_last_report = now;
    for (TextWriter *w : s_text) {
        uint32_t d = w->log->dropped();
        if (d != w->reported_dropped) {
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Text log " + w->kind + ": " +
                                std::to_string(d - w->reported_dropped) + " line(s) dropped (" +
                                std::to_string(d) + " since boot, " +
                                std::to_string(w->log->io_errors()) + " I/O errors)");
            w->reported_dropped = d;
        }
    }
    uint32_t qd = s_queue.dropped.load() + s_queue.preclock_dropped.load();
    if (qd != s_reported_queue_dropped) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, std::to_string(qd - s_reported_queue_dropped) +
                            " line(s) not kept by the RAM line queue (" +
                            std::to_string(s_queue.preclock_dropped.load()) +
                            " logged before the clock was set; queue " +
                            std::to_string(QUEUE_BYTES) + " bytes)");
        s_reported_queue_dropped = qd;
    }
    uint32_t rd = s_rtc_dropped.load();
    if (rd != s_reported_rtc_dropped) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, std::to_string(rd - s_reported_rtc_dropped) +
                            " line(s) recovered from RTC memory could not be written");
        s_reported_rtc_dropped = rd;
    }
    for (ImageWriter *w : s_image) {
        uint32_t big = w->too_big.load(), failed = w->failed.load();
        if (big != w->reported_too_big || failed != w->reported_failed) {
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Image store " + w->kind + ": " +
                                std::to_string(big - w->reported_too_big) + " image(s) too big (max " +
                                std::to_string(w->store->max_image_bytes()) + " bytes), " +
                                std::to_string(failed - w->reported_failed) + " not saved");
            w->reported_too_big = big;
            w->reported_failed = failed;
        }
    }
}

// Ring recovery (one index day per tick) and the computed slot layout of each image store.
// The mutex is taken per step; slot files are resolved (FatFS) without it.
void tick_images(time_t now)
{
    if (!images_ok() || !PreallocTextLog::clock_valid(now)) {
        return;
    }
    for (ImageWriter *w : s_image) {
        PreallocImageStore *st = w->store;
        bool started;
        {
            Lock lock(LOCK_TICK_TICKS);
            if (!lock.ok()) {
                return;
            }
            if (!st->started()) {
                st->begin_step(storage_now());
            }
            started = st->started();
        }
        if (!started || st->layout_failed()) {
            continue;
        }
        PreallocImageStore::Layout l;
        uint32_t first = 0, count = 0;
        bool known, more;
        {
            Lock lock(LOCK_TICK_TICKS);
            if (!lock.ok()) {
                return;
            }
            known = st->layout_known();
            more = known && st->verify_range(l, first, count, VERIFY_SLOTS_PER_TICK);
        }
        if (!known) {
            if (w->probe_wait > 0) {
                w->probe_wait--;
                continue;
            }
            if (st->probe_layout(l)) {   // resolves a few sample slots, no mutex
                Lock lock(LOCK_TICK_TICKS);
                if (lock.ok() && !st->layout_known()) {
                    st->set_layout(l);
                }
                w->probe_backoff = 0;
            } else {
                // Not laid out by the prep tool, or a read error: every save resolves its slot
                // (without the mutex). Probe again later: 1 min, doubling up to about 1 h.
                if (w->probe_backoff == 0) {
                    ESP_LOGW(TAG, "image store %s: slot layout not confirmed, resolving each slot",
                             w->kind.c_str());
                }
                w->probe_backoff = w->probe_backoff ? std::min(w->probe_backoff * 2, PROBE_BACKOFF_MAX)
                                                    : PROBE_BACKOFF_FIRST;
                w->probe_wait = w->probe_backoff;
            }
        } else if (more) {
            if (w->probe_wait > 0) {   // the last slot check failed for a reason that may pass
                w->probe_wait--;
                continue;
            }
            // No mutex. A transient failure (card mutex timeout, I/O error, no memory) keeps the
            // verified window and the same range is checked again after the back-off.
            PreallocImageStore::ProbeResult r = st->probe_range_status(l, first, count);
            bool dropped = false;
            {
                Lock lock(LOCK_TICK_TICKS);
                if (lock.ok()) {
                    bool was_failed = st->layout_failed();
                    st->verify_done(l, first, count, r);
                    dropped = !was_failed && st->layout_failed();
                }
            }
            if (dropped) {
                LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Image store " + w->kind +
                                    ": slot files are not in prep-tool order; each slot is resolved");
            } else if (r == PreallocImageStore::PROBE_ERROR) {
                // Warn on the first failure of a run, then about once an hour (at the cap).
                const bool warn = w->probe_backoff == 0 || w->probe_backoff >= PROBE_BACKOFF_MAX;
                w->probe_backoff = w->probe_backoff ? std::min(w->probe_backoff * 2, PROBE_BACKOFF_MAX)
                                                    : PROBE_BACKOFF_FIRST;
                w->probe_wait = w->probe_backoff;
                if (warn) {
                    ESP_LOGW(TAG, "image store %s: slot check from %u failed (card busy or I/O error), "
                                  "retried in about %u min", w->kind.c_str(), (unsigned)first,
                             w->probe_backoff / PROBE_BACKOFF_FIRST);
                }
            } else {
                w->probe_backoff = 0;
            }
        }
    }
}

// One round of background work. Returns true when lines wait (tick again soon). The mutex is
// taken per step, each with a bounded amount of card work: the queue (at most one open step of
// OPEN_CLEAR_BUDGET sectors, plus the few blocks its lines fill), then each log on its own
// (a full block waiting from append(), the 60 s flush, at most preclear_sectors_per_tick
// sectors of tomorrow's slot). Appends, image saves and readers get the mutex in between.
bool tick_once(void)
{
    if (!s_ready || !part_ok(STORAGE_PART_LOG)) {
        return false;
    }
    // Writing work: the writers' read-backs and FatFS resolves may wait up to 30 s for the card
    // mutex (sd_partitions.h). Only this task's reads; httpd's keep the 1.5 s limit.
    SdLongWaitScope long_wait;
    bool more;
    time_t now;
    {
        Lock lock(LOCK_TICK_TICKS);
        if (!lock.ok()) {
            return true;
        }
        now = storage_now();   // after the lock
        more = drain(now, OPEN_CLEAR_BUDGET, 1);
    }
    for (TextWriter *w : s_text) {
        Lock lock(LOCK_TICK_TICKS);
        if (!lock.ok()) {
            return true;
        }
        w->log->tick(storage_now());
        if (w == s_message) {
            rtc_sync();   // right after its block write / flush, before any other log's writes
        }
    }
    tick_images(now);
    if (PreallocTextLog::clock_valid(now)) {
        report_counters(now);
    }
    return more;
}

#ifndef STORAGE_HOST_TEST
// Out of line: its string temporaries must not stay in tick_task's frame
__attribute__((noinline)) void log_tick_task_stack(void)
{
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "storage_tick task stack: " +
                        std::to_string(uxTaskGetStackHighWaterMark(NULL)) + " of " +
                        std::to_string(TICK_TASK_STACK) + " bytes never used");
}
#endif

void tick_task(void *)
{
    bool more = false;
    uint32_t waited = 0;
#ifndef STORAGE_HOST_TEST
    bool stack_logged = false;
#endif
    for (;;) {
        // Wake every TICK_FAST_MS; run a round when lines wait, when an append asked for one
        // (a full block or a queued line waits), or every TICK_PERIOD_MS.
        vTaskDelay(pdMS_TO_TICKS(TICK_FAST_MS));
        waited += TICK_FAST_MS;
        if (!more && !s_kick.exchange(false) && waited < TICK_PERIOD_MS) {
            continue;
        }
        waited = 0;
        more = tick_once();
#ifndef STORAGE_HOST_TEST
        if (!stack_logged && PreallocTextLog::clock_valid(storage_now())) {
            // Once, after the first round with the clock set (card writes done): stack headroom
            // for the bench. From this task LogFile only appends to RAM (no card work here).
            stack_logged = true;
            log_tick_task_stack();
        }
#endif
    }
}

struct FindCtx {
    const char *kind;
    uint32_t slot;
};

bool match_image_line(const char *line, size_t len, void *ctx)
{
    const FindCtx *c = static_cast<const FindCtx *>(ctx);
    std::string kind;
    uint32_t slot = 0, length = 0;
    long long t = 0;
    return PreallocImageStore::parse_index_line(line, len, &kind, &slot, &length, &t) &&
           slot == c->slot && kind == c->kind;
}

bool same_extent(const Extent &a, const Extent &b)
{
    return a.dev == b.dev && a.first_lba == b.first_lba && a.sector_count == b.sector_count;
}

}  // namespace

bool storage_service_init(void)
{
    bool expected = false;
    if (!s_init_started.compare_exchange_strong(expected, true)) {
        return s_ready;
    }
    s_mutex = xSemaphoreCreateRecursiveMutex();
    if (!s_mutex) {
        ESP_LOGE(TAG, "no memory for the storage mutex");
        queue_discard();
        s_init_done = true;
        return false;
    }

    if (part_ok(STORAGE_PART_LOG)) {
        create_text_writers();
    } else {
        s_log_manifest_state = "partition 2 not mounted";
    }
    if (part_ok(STORAGE_PART_IMG)) {
        create_image_writers();
    } else {
        s_img_manifest_state = "partition 3 not mounted";
    }

    bool ready = !s_text.empty();
    if (ready) {
        // Without the tick task nothing would feed staged lines back: then the logs open
        // their days themselves (round-1 behaviour).
        s_tick_running = xTaskCreate(tick_task, "storage_tick", TICK_TASK_STACK, nullptr,
                                     TICK_TASK_PRIO, nullptr) == pdPASS;
        if (!s_tick_running) {
            ESP_LOGE(TAG, "cannot start the storage tick task: logs open days themselves, no "
                          "block flush / pre-clear / image ring recovery in the background");
        }
        for (TextWriter *w : s_text) {
            if (s_tick_running) {
                w->log->set_stager(&w->stager);
            }
        }
        rtc_take();
    } else {
        queue_discard();   // nothing will take the queued lines; no tick task either (no card)
    }
    s_ready = ready;
    s_init_done = true;   // lines logged during init were queued and stay queued
    if (ready && !s_tick_running) {
        // No tick task: feed the queued lines now (if the clock is set; else the first append
        // with a set clock does).
        Lock lock(LOCK_IO_TICKS);
        if (lock.ok()) {
            time_t now = storage_now();
            for (unsigned i = 0; i < 4 * (s_text.size() + 1) && drain(now, UINT32_MAX, 1); i++) {
            }
            rtc_sync();
        }
    }

    std::string kinds;
    for (TextWriter *w : s_text) {
        kinds += " " + w->kind;
    }
    std::string ikinds;
    for (ImageWriter *w : s_image) {
        ikinds += " " + w->kind;
    }
    LogFile.WriteToFile(s_ready ? ESP_LOG_INFO : ESP_LOG_WARN, TAG,
                        "Text logs:" + (kinds.empty() ? std::string(" none") : kinds) + " (log manifest: " +
                        s_log_manifest_state + "); image stores:" +
                        (ikinds.empty() ? std::string(" none") : ikinds) + " (img manifest: " +
                        s_img_manifest_state + ")");
    if (s_recovered.data) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Found " + std::to_string(s_recovered.len) +
                            " bytes of message log lines in RTC memory that did not reach the card "
                            "before the last reset; they are added to the log once the clock is set");
    }
    return s_ready;
}

bool storage_service_ready(void)
{
    return s_ready && part_ok(STORAGE_PART_LOG);
}

void storage_service_discard_pending(void)
{
    if (!s_init_done && s_queue.buf) {
        queue_discard();
    }
}

void storage_service_flush_all(void)
{
    if (!s_ready || !part_ok(STORAGE_PART_LOG)) {
        return;
    }
    Lock lock(LOCK_FLUSH_TICKS);
    if (!lock.ok()) {
        ESP_LOGW(TAG, "flush_all: storage busy, RAM log lines not written");
        return;
    }
    SdLongWaitScope long_wait;   // writing work before a reboot: see tick_once()
    time_t now = storage_now();
    // Feed queued lines first (a day still being opened gets a few larger steps, per log).
    const unsigned steps = FLUSH_OPEN_STEPS * (unsigned)(s_text.size() + 1);
    for (unsigned i = 0; i < steps && drain(now, FLUSH_CLEAR_BUDGET, 1); i++) {
    }
    bool clean = true;
    for (TextWriter *w : s_text) {
        w->log->flush();
        clean = clean && !w->log->dirty();
    }
    if (clean && !s_recovered.data) {
        s_rtc.magic = 0;   // everything is on the card: nothing to recover after this reboot
    } else {
        // Not clean: mirror the RAM text. Lines recovered at boot not replayed yet (the clock
        // was never set): rtc_sync() keeps their RTC copy for the next boot.
        rtc_sync();
    }
}

bool storage_text_available(const char *kind)
{
    return part_ok(STORAGE_PART_LOG) && find_text(kind) != nullptr;
}

bool storage_text_append(const char *kind, const char *line, size_t len)
{
    if (!kind || !line || !part_ok(STORAGE_PART_LOG)) {
        return false;
    }
    const time_t t_in = storage_now();
    const bool clock_ok = PreallocTextLog::clock_valid(t_in);
    if (!s_init_done) {
        // Before storage_service_init(): keep the line (the card is mounted, its writers are
        // not made yet). Dropped by init if no writer can take it.
        return queue_push(kind, line, len, !clock_ok, t_in);
    }
    TextWriter *w = find_text(kind);
    if (!w) {
        return false;
    }
    if (!clock_ok) {
        return queue_push(kind, line, len, true, t_in);   // written with the first lines after sync
    }
    if (!s_tick_running) {
        // Fallback without the tick task: the logging task does the card work itself. That work
        // writes (writes wait up to 30 s anyway), so its reads, part of those writes, take the
        // long wait too (SdLongWaitScope): a busy card must not fail a block write partway. The
        // caller may be httpd; the scope ends with this append, so its own reads keep 1.5 s.
        SdLongWaitScope long_wait;
        Lock lock(LOCK_IO_TICKS);
        if (!lock.ok()) {
            return queue_push(kind, line, len, false, t_in);   // fed in by the next append
        }
        time_t now = storage_now();
        for (unsigned i = 0; i < 4 * (s_text.size() + 1) && drain(now, UINT32_MAX, 1); i++) {
        }
        bool ok = w->log->append(now, line, len);   // no stager: opens and writes itself
        for (TextWriter *x : s_text) {
            x->log->tick(now);   // the 60 s flush and tomorrow's pre-clear
        }
        rtc_sync();
        return ok;
    }
    if (s_queue.pending.load() != 0) {
        s_kick = true;
        return queue_push(kind, line, len, false, t_in);  // keep the order behind queued lines
    }
    Lock lock(LOCK_APPEND_TICKS, true, false);
    if (!lock.ok()) {
        s_deferred++;
        s_kick = true;
        return queue_push(kind, line, len, false, t_in);
    }
    // Deferred mode: RAM only, never a card write (a full block waits in the log's second RAM
    // block for the tick task); lines that need a day opened, or that find both RAM blocks
    // full, go to the queue.
    bool ok = w->log->append(storage_now(), line, len);
    if (w == s_message) {
        rtc_sync();
    }
    if (s_queue.pending.load() != 0 || w->log->block_pending()) {
        s_kick = true;   // the tick task writes the block / feeds the queue soon
    }
    return ok;
}

bool storage_text_read_chunk(const char *kind, long day, uint64_t offset, char *buf,
                             size_t buf_len, size_t *out_len, uint64_t *next_offset, bool *eof)
{
    if (out_len) {
        *out_len = 0;
    }
    if (eof) {
        *eof = true;
    }
    if (!buf || buf_len == 0 || !part_ok(STORAGE_PART_LOG)) {
        return false;
    }
    TextWriter *w = find_text(kind);
    if (!w) {
        return false;
    }
    Lock lock(LOCK_IO_TICKS);
    return lock.ok() && w->log->read_day_chunk(day, offset, buf, buf_len, out_len, next_offset, eof);
}

bool storage_text_last_line(const char *kind, std::string &out)
{
    out.clear();
    if (!part_ok(STORAGE_PART_LOG)) {
        return false;
    }
    TextWriter *w = find_text(kind);
    if (!w) {
        return false;
    }
    Lock lock(LOCK_IO_TICKS);
    return lock.ok() && w->log->last_line(storage_now(), out);
}

storage_day_status_t storage_text_day_end(const char *kind, long day, uint64_t *end)
{
    if (!end || !part_ok(STORAGE_PART_LOG)) {
        return STORAGE_DAY_ERROR;
    }
    TextWriter *w = find_text(kind);
    if (!w) {
        return STORAGE_DAY_ERROR;
    }
    Lock lock(LOCK_IO_TICKS);
    if (!lock.ok()) {
        return STORAGE_DAY_ERROR;
    }
    switch (w->log->day_text_end(day, end)) {
    case PreallocTextLog::FIND_FOUND:
        return STORAGE_DAY_FOUND;
    case PreallocTextLog::FIND_NONE:
        return STORAGE_DAY_NONE;
    default:
        return STORAGE_DAY_ERROR;
    }
}

bool storage_text_days(const char *kind, std::vector<long> &days)
{
    days.clear();
    if (!part_ok(STORAGE_PART_LOG)) {
        return false;
    }
    TextWriter *w = find_text(kind);
    if (!w) {
        return false;
    }
    const unsigned n = w->log->slot_count();   // fixed after construction
    for (unsigned s = 0; s < n; s++) {
        long d = LONG_MIN;
        PreallocTextLog::FindResult r;
        {
            Lock lock(LOCK_IO_TICKS);   // per slot, so log appends can run in between
            if (!lock.ok()) {
                days.clear();
                return false;
            }
            r = w->log->slot_day(s, &d);
        }
        if (r == PreallocTextLog::FIND_ERROR) {
            days.clear();
            return false;
        }
        if (r == PreallocTextLog::FIND_FOUND && d != LONG_MIN) {
            days.push_back(d);
        }
    }
    std::sort(days.begin(), days.end(), [](long a, long b) { return a > b; });
    days.erase(std::unique(days.begin(), days.end()), days.end());
    return true;
}

unsigned storage_text_slots(const char *kind)
{
    TextWriter *w = part_ok(STORAGE_PART_LOG) ? find_text(kind) : nullptr;
    return w ? w->log->slot_count() : 0;
}

long storage_text_current_day(const char *kind)
{
    TextWriter *w = part_ok(STORAGE_PART_LOG) ? find_text(kind) : nullptr;
    if (!w) {
        return LONG_MIN;
    }
    Lock lock(LOCK_STATS_TICKS);
    return lock.ok() ? w->log->current_day() : LONG_MIN;
}

bool storage_image_available(const char *kind)
{
    return images_ok() && find_image(kind) != nullptr;
}

size_t storage_image_max_bytes(const char *kind)
{
    ImageWriter *w = images_ok() ? find_image(kind) : nullptr;
    return w ? w->store->max_image_bytes() : 0;
}

void storage_image_note_too_big(const char *kind)
{
    ImageWriter *w = find_image(kind);
    if (w) {
        w->too_big++;   // reported in the log at most hourly by the tick task
    }
}

bool storage_image_save(const char *kind, const std::string &name, const uint8_t *jpeg,
                        size_t len, uint32_t *slot_out)
{
    if (!jpeg || len == 0 || !images_ok()) {
        return false;
    }
    ImageWriter *w = find_image(kind);
    if (!w) {
        return false;
    }
    if (len > w->store->max_image_bytes()) {
        w->too_big++;   // reported in the log at most hourly by the tick task
        return false;
    }
    SdLongWaitScope long_wait;   // writing work (the flow task): see tick_once()
    // Ring recovery if the tick task has not finished it yet: one index day per mutex hold.
    for (unsigned i = 0; i < BEGIN_MAX_STEPS; i++) {
        Lock lock(LOCK_IO_TICKS);
        if (!lock.ok()) {
            w->failed++;
            return false;
        }
        if (w->store->started()) {
            break;
        }
        PreallocImageStore::BeginStatus st = w->store->begin_step(storage_now());
        if (st == PreallocImageStore::BEGIN_NOT_READY) {
            w->failed++;
            return false;
        }
    }
    uint32_t slot = 0;
    Extent e;
    bool computed;
    {
        Lock lock(LOCK_IO_TICKS);
        if (!lock.ok() || !w->store->reserve(storage_now(), jpeg, len, &slot)) {
            w->failed++;
            return false;
        }
        computed = w->store->slot_extent(slot, e);
    }
    // FatFS f_open of the slot file (1000-entry directory, FAT walk) without the mutex.
    if (!computed && !w->store->resolve_slot(slot, e)) {
        w->failed++;
        return false;
    }
    bool ok;
    {
        Lock lock(LOCK_IO_TICKS);
        Extent now_e;
        // A computed extent must still be what the layout says (it may have been dropped).
        ok = lock.ok() && (!computed || (w->store->slot_extent(slot, now_e) && same_extent(now_e, e))) &&
             w->store->write_reserved(storage_now(), slot, e, name, jpeg, len);
    }
    if (ok) {
        w->saved++;
        if (slot_out) {
            *slot_out = slot;
        }
    } else {
        w->failed++;
    }
    return ok;
}

bool storage_image_find(const char *kind, uint32_t slot, long day, storage_image_entry_t *out)
{
    if (!out || !images_ok() || !s_index) {
        return false;
    }
    ImageWriter *w = find_image(kind);
    if (!w || slot >= w->store->slot_count()) {
        return false;
    }
    long first = day, last = day;
    if (day == LONG_MIN) {
        first = storage_day_today();
        if (first == LONG_MIN) {
            Lock lock(LOCK_STATS_TICKS);
            first = lock.ok() ? s_index->log->current_day() : LONG_MIN;
        }
        if (first == LONG_MIN) {
            return false;
        }
        long n = std::min<long>(FIND_ANY_DAY_DAYS, (long)s_index->log->slot_count());
        last = first - n + 1;
    }
    FindCtx ctx = {w->kind.c_str(), slot};
    for (long d = first; d >= last; d--) {
        std::string line;
        PreallocTextLog::FindResult r;
        {
            Lock lock(LOCK_IO_TICKS);   // per day, so log appends can run in between
            if (!lock.ok()) {
                return false;
            }
            r = s_index->log->find_last_status(d, match_image_line, &ctx, line);
        }
        if (r == PreallocTextLog::FIND_ERROR) {
            return false;
        }
        if (r != PreallocTextLog::FIND_FOUND) {
            continue;
        }
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
            line.pop_back();
        }
        std::string k;
        uint32_t s = 0, length = 0;
        long long t = 0;
        if (!PreallocImageStore::parse_index_line(line.data(), line.size(), &k, &s, &length, &t)) {
            return false;
        }
        out->slot = s;
        out->length = length;
        out->unix_time = t;
        out->day = d;
        out->name.clear();
        size_t pos = 0;
        for (int commas = 0; commas < 4 && pos != std::string::npos; commas++) {
            pos = line.find(',', pos);
            if (pos != std::string::npos) {
                pos++;
            }
        }
        if (pos != std::string::npos) {
            out->name = line.substr(pos);
        }
        return true;
    }
    return false;
}

bool storage_image_read(const char *kind, uint32_t slot, size_t len, long long unix_time,
                        uint8_t *buf, size_t buf_len)
{
    if (!buf || len == 0 || buf_len < len || !images_ok()) {
        return false;
    }
    ImageWriter *w = find_image(kind);
    if (!w || slot >= w->store->slot_count()) {
        return false;
    }
    Extent e;
    {
        Lock lock(LOCK_IO_TICKS);
        if (!lock.ok()) {
            return false;
        }
        if (w->store->slot_extent(slot, e)) {   // computed: read in the same hold
            return w->store->read_extent(slot, e, len, buf, buf_len, unix_time);
        }
    }
    // FatFS f_open of the slot file without the mutex (the trailer check catches a slot that
    // was rewritten meanwhile).
    if (!w->store->resolve_slot(slot, e)) {
        return false;
    }
    Lock lock(LOCK_IO_TICKS);
    return lock.ok() && w->store->read_extent(slot, e, len, buf, buf_len, unix_time);
}

bool storage_image_read_known(const char *kind, uint32_t slot, long long unix_time, size_t length,
                              uint8_t *buf, size_t buf_len)
{
    if (unix_time < 0) {
        return false;   // the time is part of what identifies the image
    }
    return storage_image_read(kind, slot, length, unix_time, buf, buf_len);
}

long storage_day_today(void)
{
    time_t now = storage_now();
    return PreallocTextLog::clock_valid(now) ? PreallocTextLog::day_number(now) : LONG_MIN;
}

bool storage_day_parse(const char *ymd, long *day)
{
    if (!ymd || !day || strlen(ymd) != 10 || ymd[4] != '-' || ymd[7] != '-') {
        return false;
    }
    for (int i = 0; i < 10; i++) {
        if (i != 4 && i != 7 && (ymd[i] < '0' || ymd[i] > '9')) {
            return false;
        }
    }
    long y = (ymd[0] - '0') * 1000 + (ymd[1] - '0') * 100 + (ymd[2] - '0') * 10 + (ymd[3] - '0');
    unsigned m = (unsigned)((ymd[5] - '0') * 10 + (ymd[6] - '0'));
    unsigned d = (unsigned)((ymd[8] - '0') * 10 + (ymd[9] - '0'));
    static const unsigned mdays[12] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12 || d < 1 || d > mdays[m - 1]) {
        return false;
    }
    bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    if (m == 2 && d == 29 && !leap) {
        return false;
    }
    *day = days_from_civil(y, m, d);
    return true;
}

std::string storage_day_format(long day)
{
    if (day == LONG_MIN) {
        return std::string();
    }
    long y;
    unsigned m, d;
    civil_from_days(day, y, m, d);
    char buf[32];
    snprintf(buf, sizeof(buf), "%04ld-%02u-%02u", y, m, d);
    return buf;
}

namespace {
// Lower-case path components of a VFS path; false if a component is "..".
bool split_path(const char *p, std::vector<std::string> &parts)
{
    parts.clear();
    std::string cur;
    for (const char *c = p;; c++) {
        if (*c == '/' || *c == '\0') {
            if (cur == "..") {
                return false;
            }
            if (!cur.empty() && cur != ".") {
                parts.push_back(cur);
            }
            cur.clear();
            if (*c == '\0') {
                break;
            }
        } else {
            char ch = *c;
            cur += (ch >= 'A' && ch <= 'Z') ? (char)(ch - 'A' + 'a') : ch;
        }
    }
    return true;
}
}  // namespace

bool storage_path_protected(const char *vfs_path)
{
    if (!vfs_path || vfs_path[0] != '/') {
        return true;   // not a path we can judge: refuse
    }
    std::vector<std::string> p;
    if (!split_path(vfs_path, p)) {
        return true;   // ".." anywhere: refuse
    }
    if (p.empty() || p[0] != "sdcard") {
        return false;  // not on the card
    }
    if (p.size() == 1) {
        return true;   // the card root itself
    }
    for (const auto &c : p) {
        if (c == "alignpad.sys") {
            return true;   // the prep tool's alignment pad (keeps every slot on a 4 MiB boundary)
        }
    }
    const std::string &top = p[1];
    if (top == "config") {
        return false;  // settings LittleFS in flash, not the card
    }
    if (top == "ro" || top == "log") {
        return true;   // partition 1 (read only); text slots and their manifest
    }
    if (top == "img") {
        // Image slots and the manifest; only the setup pages' work folder (/sdcard/img/tmp, its
        // files and the folder itself, so "DELETE ALL!" can empty it) may change.
        return !(p.size() >= 3 && p[2] == "tmp");
    }
    return false;
}

void storage_service_stats_json(std::string &out)
{
    out += '{';
    json_kv_bool(out, "ready", storage_service_ready());
    out += ',';
    json_kv_u64(out, "lock_timeouts", s_lock_timeouts.load());
    out += ',';
    json_kv_u64(out, "deferred", s_deferred.load());
    out += ',';
    json_kv_u64(out, "queued", s_queue.pending.load());
    out += ',';
    json_kv_u64(out, "queue_dropped", s_queue.dropped.load() + s_queue.preclock_dropped.load());
    out += ',';
    json_kv_u64(out, "rtc_dropped", s_rtc_dropped.load());
    out += ',';
    json_kv_bool(out, "tick_task", s_tick_running.load());
    out += ',';
    json_kv_str(out, "log_manifest", s_log_manifest_state);
    out += ',';
    json_kv_str(out, "img_manifest", s_img_manifest_state);

    // current_day / next_slot / started are plain members: read them under the mutex, but only
    // wait briefly so a slow card cannot stall the status page.
    Lock lock(LOCK_STATS_TICKS, s_ready);
    if (s_ready && !lock.ok()) {
        out += ',';
        json_kv_bool(out, "busy", true);
    }
    const bool live = s_ready && lock.ok();
    if (live) {
        out += ',';
        json_kv_u64(out, "rtc_recovery_pending", s_recovered.data ? s_recovered.len - s_recovered.off : 0);
    }

    out += ",\"text\":[";
    for (size_t i = 0; s_ready && i < s_text.size(); i++) {
        TextWriter *w = s_text[i];
        if (i) {
            out += ',';
        }
        out += '{';
        json_kv_str(out, "kind", w->kind);
        out += ',';
        json_kv_str(out, "dir", w->dir);
        out += ',';
        json_kv_u64(out, "slots", w->log->slot_count());
        if (live) {
            long day = w->log->current_day();
            out += ',';
            if (day == LONG_MIN) {
                out += "\"current_day\":null,\"current_slot\":null";
            } else {
                long n = (long)w->log->slot_count();
                json_kv_str(out, "current_day", storage_day_format(day));
                out += ',';
                json_kv_u64(out, "current_slot", (uint64_t)(((day % n) + n) % n));
            }
        }
        out += ',';
        json_kv_u64(out, "dropped", w->log->dropped());
        out += ',';
        json_kv_u64(out, "io_errors", w->log->io_errors());
        out += '}';
    }
    out += "],\"image\":[";
    for (size_t i = 0; s_ready && i < s_image.size(); i++) {
        ImageWriter *w = s_image[i];
        if (i) {
            out += ',';
        }
        out += '{';
        json_kv_str(out, "kind", w->kind);
        out += ',';
        json_kv_str(out, "dir", w->dir);
        out += ',';
        json_kv_u64(out, "slots", w->store->slot_count());
        out += ',';
        json_kv_u64(out, "slot_bytes", w->store->slot_bytes());
        out += ',';
        json_kv_u64(out, "max_image_bytes", w->store->max_image_bytes());
        if (live) {
            out += ',';
            json_kv_bool(out, "started", w->store->started());
            out += ',';
            json_kv_u64(out, "next_slot", w->store->next_slot());
            out += ',';
            json_kv_str(out, "layout", w->store->layout_failed() ? "resolve each slot"
                                       : w->store->layout_known() ? "computed" : "probing");
            out += ',';
            json_kv_u64(out, "layout_verified", w->store->layout_verified());
        }
        out += ',';
        json_kv_u64(out, "saved", w->saved.load());
        out += ',';
        json_kv_u64(out, "failed", w->failed.load());
        out += ',';
        json_kv_u64(out, "too_big", w->too_big.load());
        out += '}';
    }
    out += "]}";
}

#ifdef STORAGE_HOST_TEST
bool storage_service_test_tick(void)
{
    return tick_once();
}

SemaphoreHandle_t storage_service_test_mutex(void)
{
    return s_mutex;
}

void storage_service_test_reset(void)
{
    for (ImageWriter *w : s_image) {
        delete w->store;
        delete w;
    }
    for (TextWriter *w : s_text) {
        w->log->reset();   // a reset, not a shutdown: RAM lines are lost (RTC keeps its copy)
        delete w->log;
        delete w;
    }
    s_image.clear();
    s_text.clear();
    s_index = s_message = nullptr;
    if (s_mutex) {
        vSemaphoreDelete(s_mutex);
    }
    s_mutex = nullptr;
    s_ready = false;
    s_init_started = false;
    s_init_done = false;
    s_tick_running = false;
    s_lock_timeouts = 0;
    s_deferred = 0;
    s_reported_queue_dropped = 0;
    s_reported_rtc_dropped = 0;
    s_last_report = 0;
    s_log_manifest_state = s_img_manifest_state = "not read";
    queue_discard();
    s_queue.disabled = false;
    s_queue.dropped = 0;
    s_queue.preclock_dropped = 0;
    s_rtc_dropped = 0;
    s_kick = false;
    recovered_free();
    // s_rtc survives, as RTC memory does over a reset.
}

static RtcMirror s_rtc_saved;

void storage_service_test_rtc_save(void)
{
    memcpy(&s_rtc_saved, &s_rtc, sizeof(s_rtc));
}

void storage_service_test_rtc_restore(void)
{
    memcpy(&s_rtc, &s_rtc_saved, sizeof(s_rtc));
}

bool storage_service_test_block_pending(const char *kind)
{
    TextWriter *w = find_text(kind);
    return w && w->log->block_pending();
}
#endif
