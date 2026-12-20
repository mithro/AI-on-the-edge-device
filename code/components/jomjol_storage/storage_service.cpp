// Device-side glue between the firmware and the preallocated card writers. See storage_service.h.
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

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"

#include "ClassLogFile.h"
#include "manifest.h"
#include "prealloc_image.h"
#include "prealloc_text.h"
#include "sd_block_device.h"
#include "sd_partitions.h"
#include "storage_paths.h"

static const char *TAG = "STORAGE_SVC";

namespace {

const char INDEX_KIND[] = "images";             // text kind that indexes every image store
const size_t MANIFEST_MAX_BYTES = 4096;
const size_t MAX_KINDS = 8;                     // per manifest
const TickType_t LOCK_IO_TICKS = pdMS_TO_TICKS(2000);
const TickType_t LOCK_STATS_TICKS = pdMS_TO_TICKS(200);
const TickType_t LOCK_FLUSH_TICKS = pdMS_TO_TICKS(5000);
const TickType_t LOCK_TICK_TICKS = pdMS_TO_TICKS(1000);
const uint32_t TICK_PERIOD_MS = 5000;
const time_t REPORT_SECONDS = 3600;             // dropped / too-big reports at most hourly
const uint32_t TICK_TASK_STACK = 5120;
const UBaseType_t TICK_TASK_PRIO = tskIDLE_PRIORITY + 1;

struct TextWriter {
    std::string kind;
    std::string dir;
    PreallocTextLog *log = nullptr;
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
};

SemaphoreHandle_t s_mutex = nullptr;
std::atomic<bool> s_ready{false};
std::atomic<uint32_t> s_lock_timeouts{0};
bool s_init_done = false;
// Fixed after init (only written before s_ready is set), so lookups need no lock.
std::vector<TextWriter *> s_text;
std::vector<ImageWriter *> s_image;
TextWriter *s_index = nullptr;
std::string s_log_manifest_state = "not read";
std::string s_img_manifest_state = "not read";

class Lock {
public:
    // take = false makes an empty guard (ok() false, nothing counted).
    explicit Lock(TickType_t ticks, bool take = true)
        : ok_(take && s_mutex && xSemaphoreTakeRecursive(s_mutex, ticks) == pdTRUE)
    {
        if (take && !ok_) {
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
    char num[24];
    snprintf(num, sizeof(num), "%" PRIu64, value);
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

// Reads a whole manifest (FatFS read only). Returns false if missing or too big.
bool read_manifest(const char *path, std::vector<ManifestEntry> &entries, std::string &state)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        state = "missing";
        return false;
    }
    char *buf = static_cast<char *>(malloc(MANIFEST_MAX_BYTES + 1));
    if (!buf) {
        fclose(f);
        state = "no memory";
        return false;
    }
    size_t got = fread(buf, 1, MANIFEST_MAX_BYTES + 1, f);
    bool read_error = ferror(f) != 0;
    fclose(f);
    if (read_error || got > MANIFEST_MAX_BYTES) {
        free(buf);
        state = read_error ? "read error" : "too big";
        return false;
    }
    std::string text(buf, got);
    free(buf);
    std::string err;
    if (!parse_manifest(text, entries, &err)) {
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
    if (!read_manifest(STORAGE_LOG_MANIFEST, entries, s_log_manifest_state)) {
        return;
    }
    for (const ManifestEntry &e : entries) {
        if (!e.ext.empty() && e.ext != "txt") {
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
        if (e.kind == INDEX_KIND) {
            s_index = w;
        }
    }
}

void create_image_writers(void)
{
    std::vector<ManifestEntry> entries;
    if (!read_manifest(STORAGE_IMG_MANIFEST, entries, s_img_manifest_state)) {
        return;
    }
    if (!s_index) {
        s_img_manifest_state = "no \"images\" text log on partition 2 (image index)";
        return;
    }
    for (const ManifestEntry &e : entries) {
        if (!e.ext.empty() && e.ext != "jpg") {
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

void report_counters(time_t now)
{
    // Counters only (atomics / plain reads), no card access; LogFile is called with no lock held.
    static time_t s_last_report = 0;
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

void tick_task(void *)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(TICK_PERIOD_MS));
        if (!s_ready || !part_ok(STORAGE_PART_LOG)) {
            continue;
        }
        time_t now = time(nullptr);
        {
            Lock lock(LOCK_TICK_TICKS);
            if (!lock.ok()) {
                continue;
            }
            for (TextWriter *w : s_text) {
                w->log->tick(now);
            }
            // Recover each ring position once the clock is set (save() would do it too, but
            // here it does not delay the first image of the flow).
            if (images_ok() && PreallocTextLog::clock_valid(now)) {
                for (ImageWriter *w : s_image) {
                    if (!w->store->started()) {
                        w->store->begin(now);
                    }
                }
            }
        }
        if (PreallocTextLog::clock_valid(now)) {
            report_counters(now);
        }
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

}  // namespace

bool storage_service_init(void)
{
    if (s_init_done) {
        return s_ready;
    }
    s_init_done = true;
    s_mutex = xSemaphoreCreateRecursiveMutex();
    if (!s_mutex) {
        ESP_LOGE(TAG, "no memory for the storage mutex");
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
    s_ready = !s_text.empty();

    if (xTaskCreate(tick_task, "storage_tick", TICK_TASK_STACK, nullptr, TICK_TASK_PRIO, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "cannot start the storage tick task (no block flush / pre-clear)");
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
    return s_ready;
}

bool storage_service_ready(void)
{
    return s_ready && part_ok(STORAGE_PART_LOG);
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
    for (TextWriter *w : s_text) {
        w->log->flush();
    }
}

bool storage_text_available(const char *kind)
{
    return part_ok(STORAGE_PART_LOG) && find_text(kind) != nullptr;
}

bool storage_text_append(const char *kind, const char *line, size_t len)
{
    if (!line || !part_ok(STORAGE_PART_LOG)) {
        return false;
    }
    TextWriter *w = find_text(kind);
    if (!w) {
        return false;
    }
    time_t now = time(nullptr);
    Lock lock(LOCK_IO_TICKS);
    return lock.ok() && w->log->append(now, line, len);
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
    time_t now = time(nullptr);
    Lock lock(LOCK_IO_TICKS);
    return lock.ok() && w->log->last_line(now, out);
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
    time_t now = time(nullptr);
    bool ok;
    {
        Lock lock(LOCK_IO_TICKS);
        ok = lock.ok() && w->store->save(now, name, jpeg, len, slot_out);
    }
    if (ok) {
        w->saved++;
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
        last = first - (long)s_index->log->slot_count() + 1;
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
    if (!w) {
        return false;
    }
    Lock lock(LOCK_IO_TICKS);
    return lock.ok() && w->store->read(slot, len, buf, buf_len, unix_time);
}

long storage_day_today(void)
{
    time_t now = time(nullptr);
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

void storage_service_stats_json(std::string &out)
{
    out += '{';
    json_kv_bool(out, "ready", storage_service_ready());
    out += ',';
    json_kv_u64(out, "lock_timeouts", s_lock_timeouts.load());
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
