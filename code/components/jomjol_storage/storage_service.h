// Device-side glue between the firmware and the preallocated card writers.
// See STORAGE_DESIGN.md ("Partition 2", "Partition 3", "Manifests").
//
// storage_service_init() (called once in app_main right after sd_partitions_init()) reads
//   /sdcard/log/manifest.txt  -> one PreallocTextLog per text kind   (default: message, data, images)
//   /sdcard/img/manifest.txt  -> one PreallocImageStore per image kind (default: roi, raw)
// The text kind "images" is the index of every image store; without it no image store is made.
// A low-priority task (only made with a usable card) does all slow card work: see "Who touches
// the card when" below.
//
// Thread safety: every function here may be called from any task. One global recursive mutex
// serialises every call into the writers (the image stores and their index log must share one
// mutex, see prealloc_image.h). Re-entry from the same task (e.g. a log line written from inside
// a card error path) does not deadlock: the writer that is already busy refuses the nested call.
//
// Who touches the card when (round 3; STORAGE_DESIGN.md "storage_service"):
// - With the tick task running, storage_text_append() never waits more than ~30 ms for the mutex
//   and never touches the card (no scan, resolve, open, clear or write). In the fallback (no tick
//   task, see the last point) the append writes from the caller's task, waiting up to 2 s for
//   the mutex and as long as the card writes take. Normally it copies the line into the open
//   day's RAM block;
//   a block that fills waits in a second RAM block for the tick task. A line that cannot go
//   there now (clock not set yet, before init, mutex busy, its day not open, earlier lines still
//   queued, both RAM blocks full) goes into an 8 KiB RAM line queue (PSRAM) with the time it was
//   logged and returns true; if the queue is full it is counted as dropped. The syslog and the
//   RAM log ring get every line anyway.
// - The tick task (every 5 s; at once when an append filled a block or queued a line; every
//   200 ms while lines wait) feeds the queue back in order (a line's logged time chooses its day
//   within the 120 s midnight grace), opening days a bounded number of sectors at a time
//   (first-time header scan, clearing an expired slot after a power cut across midnight), writes
//   the blocks appends filled, flushes blocks after 60 s, pre-clears tomorrow's slot, recovers
//   each image ring one index day per tick and checks the image slot layout. The mutex is taken
//   per step (the queue with at most one open step, then each log on its own), never across
//   days, logs or stores.
// - Image saves and the HTTP readers wait up to 2 s for the mutex (false and "lock_timeouts"
//   on timeout); stats 200 ms. A slot file that must be resolved through FatFS is resolved
//   without the mutex.
// - Lines logged before the clock is set wait in the queue (their text keeps the uptime marker
//   and the 1970 time ClassLogFile put in) and are written with the first lines after the sync.
// - The message log's RAM text that is not on the card yet is mirrored in RTC memory; after a
//   crash or watchdog reset it is added to the log at the next boot (once the clock is set),
//   without the part the card already has and without a line whose head was lost.
// - Without the tick task (it could not be created) appends do the card work themselves.
//
// No card / failed card: every function first checks sd_partitions_card_failed() and
// sd_partitions_is_mounted() (no card access) and returns false at once, so a dead card is
// never probed from here. Lines and images are then simply not stored (syslog and the RAM log
// ring still get the log lines).
//
// Time: writers use time(nullptr), read after the mutex is taken, and need a clock after
// 2020-01-01 (lines before that wait in the queue, images are refused).
//
// Days: a "day" is the local-time day number since 1970-01-01 (PreallocTextLog::day_number).
// Use storage_day_today(), storage_day_parse("2026-12-21", &day) and storage_day_format(day).
//
// Examples
// --------
// Logging (ClassLogFile):
//     std::string line = "2026-12-21T08:30:00 [MAIN] Start";
//     storage_text_append("message", line.c_str(), line.size());   // '\n' added if missing
//
// Data CSV (one line per round):
//     storage_text_append("data", csv.c_str(), csv.size());
//
// Saving an image (index line "<unix_time>,<kind>,<slot>,<length>,<name>" is appended to the
// "images" text log by the store itself):
//     uint32_t slot;
//     if (storage_image_save("roi", "20261221-083000_dig1.jpg", jpeg, len, &slot)) { ... }
//     size_t max = storage_image_max_bytes("raw");   // skip (and do not encode bigger) above this
//
// Streaming a day to HTTP (GET /api/v1/log?kind=data&day=2026-12-21):
//     long day;
//     if (!storage_day_parse(day_str, &day)) -> 400
//     char *buf = (char *)malloc(4096);
//     uint64_t off = 0, next = 0; size_t got = 0; bool eof = false;
//     do {
//         if (!storage_text_read_chunk("data", day, off, buf, 4096, &got, &next, &eof)) break;
//         if (got) httpd_resp_send_chunk(req, buf, got);
//         off = next;
//     } while (!eof);
//     httpd_resp_send_chunk(req, NULL, 0);
//   The mutex is held per chunk only, so logging continues between chunks. The first line is
//   the slot header "# aiote slot day=YYYY-MM-DD kind=<kind>" (padded with spaces).
//
// Reading an image (GET /api/v1/image?kind=roi&slot=N[&day=YYYY-MM-DD]):
//     storage_image_entry_t e;
//     if (!storage_image_find("roi", slot, day_or_LONG_MIN, &e)) -> 404
//     uint8_t *jpg = (uint8_t *)heap_caps_malloc(e.length, MALLOC_CAP_SPIRAM);
//     if (storage_image_read("roi", slot, e.length, e.unix_time, jpg, e.length)) -> send image/jpeg
//   storage_image_find() scans the "images" index backwards, one day at a time (mutex taken per
//   day, 16-sector reads). With a day hint it scans that day only; with LONG_MIN it scans today
//   and yesterday only: pass the day when you know it (e.g. from /api/v1/images). When the
//   listing already gave the time and length, storage_image_read_known() reads the slot without
//   any index search.
//
// Listing images (GET /api/v1/images?day=YYYY-MM-DD): stream the "images" text kind with
// storage_text_read_chunk() and parse each line with PreallocImageStore::parse_index_line();
// the name is everything after the fourth comma.
//
// Status: storage_service_stats_json() fills the "writers" object of GET /api/v1/storage.
#pragma once
#include <climits>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Once at boot, after sd_partitions_init() (also with no card: then it only creates the mutex,
// frees the line queue and every call below returns false; no tick task is started). Returns
// true if at least one writer was created. Later calls return the first result.
bool storage_service_init(void);
// True once init found at least one usable text log and the card has not failed since.
bool storage_service_ready(void);

// Write every text log's RAM block to the card now (queued lines first). Call right before a
// planned reboot or an OTA restart (waits up to 5 s for the mutex). No-op with no card or a
// failed card. Clears the RTC copy once everything is on the card.
void storage_service_flush_all(void);
// Lines queued before storage_service_init() are freed (call when the card is found unusable
// and init will not run). No-op after init.
void storage_service_discard_pending(void);

// ---- Text logs (card partition 2) ----
bool storage_text_available(const char *kind);
// Append one line (embedded '\n' / '\0' become spaces; a '\n' is added). True when the line
// is in the RAM block or in the RAM line queue (see "Who touches the card when"). False when
// the kind is unknown, the card or partition is absent/failed, the queue is full, the slot is
// full or an I/O error happened (back-off 30 s). Lines queued before init or before the clock
// is set are written later (queued lines longer than 1024 bytes are cut).
bool storage_text_append(const char *kind, const char *line, size_t len);
// Wraps PreallocTextLog::read_day_chunk(): offset starts at 0, then pass *next_offset back
// until *eof. False if the slot holds another day (not retained) or on an I/O error.
bool storage_text_read_chunk(const char *kind, long day, uint64_t offset, char *buf,
                             size_t buf_len, size_t *out_len, uint64_t *next_offset, bool *eof);
// Newest complete line of today's slot (header excluded). False if none.
bool storage_text_last_line(const char *kind, std::string &out);

// For the HTTP readers (GET /api/v1/log, /api/v1/log/days).
enum storage_day_status_t { STORAGE_DAY_FOUND, STORAGE_DAY_NONE, STORAGE_DAY_ERROR };
// Byte position just after the last complete line of a day (what storage_text_read_chunk()
// stops at; the 512-byte slot header counts). FOUND sets *end; NONE: the day is not on the card
// (never written or no longer retained); ERROR: unavailable, I/O error or mutex timeout.
storage_day_status_t storage_text_day_end(const char *kind, long day, uint64_t *end);
// Days held by the slot headers (and the day open for writing), newest first. One sector read
// per slot, the mutex is taken per slot. False if unavailable or a read failed.
bool storage_text_days(const char *kind, std::vector<long> &days);
// Number of slots (= days retained) of a text kind, 0 if unknown or unavailable.
unsigned storage_text_slots(const char *kind);
// Day open for writing (LONG_MIN if none yet), e.g. "today" while the clock is not set.
long storage_text_current_day(const char *kind);

// ---- Images (card partition 3, index in the "images" text log) ----
struct storage_image_entry_t {
    uint32_t slot;
    uint32_t length;      // JPEG bytes (the slot holds more: the tail is garbage)
    long long unix_time;  // when it was saved
    long day;             // index day the line was found in
    std::string name;     // upstream file name, e.g. 20261221-083000_dig1.jpg
};

bool storage_image_available(const char *kind);
// Largest JPEG a slot of this kind can hold (0 for an unknown/unavailable kind).
size_t storage_image_max_bytes(const char *kind);
// Count an image that was not saved because it is bigger than storage_image_max_bytes() (the
// caller skipped the save). Shows as "too_big" in the stats and in the hourly report.
void storage_image_note_too_big(const char *kind);
// Write the JPEG to the next slot of the ring and append its index line. False if the kind is
// unavailable, the JPEG is too big / not a JPEG, the clock is not set, or the write failed.
bool storage_image_save(const char *kind, const std::string &name, const uint8_t *jpeg,
                        size_t len, uint32_t *slot_out = nullptr);
// Newest index line for (kind, slot). day = LONG_MIN searches today and yesterday (see above).
bool storage_image_find(const char *kind, uint32_t slot, long day, storage_image_entry_t *out);
// Read a slot whose index line is already known (e.g. from GET /api/v1/images): no index
// search. Checks the trailer (magic, length, unix_time), FF D8 / FF D9 and the CRC, so a slot
// overwritten since, or a torn write, is refused. unix_time must be >= 0.
bool storage_image_read_known(const char *kind, uint32_t slot, long long unix_time, size_t length,
                              uint8_t *buf, size_t buf_len);
// Read a slot's JPEG into buf (buf_len >= len). len and unix_time come from the index line
// (unix_time < 0 skips the time check). Fails if the slot was overwritten since (trailer/CRC).
bool storage_image_read(const char *kind, uint32_t slot, size_t len, long long unix_time,
                        uint8_t *buf, size_t buf_len);

// ---- Days ----
long storage_day_today(void);                          // LONG_MIN if the clock is not set
bool storage_day_parse(const char *ymd, long *day);    // "YYYY-MM-DD" -> day number
std::string storage_day_format(long day);              // day number -> "YYYY-MM-DD"

// ---- Paths ----
// True for card paths the firmware's file handlers must not write, upload or delete through
// FatFS: /sdcard/ro/** (partition 1), /sdcard/log/** (text slots and their manifest),
// /sdcard/img/** except /sdcard/img/tmp and the work files below it, ALIGNPAD.SYS in any folder,
// the card root itself (/sdcard: no "DELETE ALL!" there; its files are judged one by one), and
// any path with a ".." component or that is not absolute. Case-insensitive (FAT).
// /sdcard/config/** (settings in flash) and other card paths (e.g. /sdcard/wlan.ini) are false.
// This is the one source of the slot / read-only rules. The web server's server_path_protected()
// (server_help.h) calls it after its own checks (wlan.ini, names FAT may resolve to another file).
bool storage_path_protected(const char *vfs_path);

// ---- Status ----
// Appends a JSON object (no leading comma), e.g.
// {"ready":true,"lock_timeouts":0,"deferred":0,"queued":0,"queue_dropped":0,"rtc_dropped":0,
//  "tick_task":true,
//  "log_manifest":"ok","img_manifest":"ok","rtc_recovery_pending":0,
//  "text":[{"kind":"message","dir":"/sdcard/log/message","slots":32,"current_day":"2026-12-21",
//           "current_slot":17,"dropped":0,"io_errors":0}, ...],
//  "image":[{"kind":"roi","dir":"/sdcard/img/roi","slots":65536,"slot_bytes":16384,
//            "max_image_bytes":16364,"started":true,"next_slot":1234,"layout":"computed",
//            "layout_verified":4096,"saved":10,"failed":0,
//            "too_big":0}, ...]}
void storage_service_stats_json(std::string &out);

#ifdef STORAGE_HOST_TEST
// Host tests only: one round of the tick task, the global mutex, and a reset of all state
// except the RTC copy (simulates a reboot).
bool storage_service_test_tick(void);
void storage_service_test_reset(void);
// Copy of the RTC mirror kept aside and put back (simulates a reset at a chosen moment).
void storage_service_test_rtc_save(void);
void storage_service_test_rtc_restore(void);
// A full block of this text kind waits in RAM for the tick task.
bool storage_service_test_block_pending(const char *kind);
#endif
