// Append-only text logs in preallocated, zero-filled slot files. See STORAGE_DESIGN.md.
//
// API changes since the first merge (bc20c78), for the integration work:
// - read_day_chunk() is new and is the way to stream a day (fixed caller buffer, NUL runs from
//   card faults skipped). read_day() stays as a convenience, now capped at READ_DAY_MAX bytes.
// - find_last_status() is new (tells "not found" from "I/O error"); find_last() is unchanged.
// - append(now, const char *, size_t) overload (no std::string needed by the logger).
// - set_options() (I/O retry back-off, midnight pre-clear, clock-jump confirmation),
//   io_errors(), slot_count(), current_day(), invalidate(), clock_valid(), MAX_SLOTS,
//   MIN_VALID_DAY are new.
// - slot_count above MAX_SLOTS (400) now disables the log (every append is dropped) instead of
//   allocating per-slot state for it; block_size above 65536 falls back to 4096.
// - tick() now also pre-clears tomorrow's slot a few sectors at a time (call it often, e.g.
//   every second or every flow round); midnight no longer clears a whole slot synchronously
//   unless tick() was not called enough.
// - After a resolve or I/O failure, writes are not retried for retry_seconds (default 30 s):
//   lines in that time are dropped and counted (a dead card is not probed for every line).
// - A day more than one day after the newest day in use (or older than the retained window) is
//   only opened once it has been seen on appends at least jump_confirm_seconds apart (default
//   600 s); until then lines go to the day already in use. See STORAGE_DESIGN.md.
// - A line whose head reached the card before a write failure is ended with "#TRUNC\n"; so is an
//   unfinished line found at resume that cannot be overwritten (hole in it, or > 64 sectors).
// - day_text_end() and slot_day() are new (HTTP readers: tail of a day, list of retained days).
// - Format: the slot header line is padded with spaces to exactly 512 bytes (sector 0 is written
//   once per day, never rewritten). Readers that match "...kind=<kind>\s*$" are unaffected.
// - Card holes (zeroed sectors inside the text) are tolerated: the end search looks past them and
//   nothing after them is overwritten.
// - Round 2 (r2-A): deferred opening for the device. set_stager() makes append() never scan,
//   resolve, open or clear: a line that needs any of that (or that arrives while earlier lines
//   are still staged) goes to the LineStager, and the storage tick task feeds staged lines back
//   with append_now() after open_step() has opened the day a bounded number of sectors at a
//   time. Without a stager append() keeps the old synchronous behaviour (host tests, tools).
// - A line whose day is the day before the open day, and that is at most MIDNIGHT_GRACE_SECONDS
//   before the open day's midnight, goes into the open day (a clock a second behind, or a line
//   that waited for the lock across midnight, no longer reopens yesterday's slot).
// - Reads go through 16-sector chunks (end searches, find_last backwards); buffers are PSRAM
//   (storage_alloc.h); the zero source for clearing is const (flash).
// - read_day_chunk()/day_text_end() of the open day stop after the last complete line while an
//   unfinished line found at resume is still open (it gets "#TRUNC" with the next append).
// - unflushed() and dirty() let the service mirror RAM-only text (RTC memory, see
//   STORAGE_DESIGN.md "Crash recovery").
// - Round 3 (r3-A): in deferred mode append() does no card I/O at all. A block that fills is
//   moved aside into a second RAM block (PSRAM) and written by the tick task (append_now(),
//   tick(), flush()); lines are staged only when both RAM blocks are full. block_pending() tells
//   the service that such a block waits. LineStager::stage() gets the line's time.
//   unflushed() also says whether the RAM text starts at a line start (it does not when a block
//   write cut a line), so a crash replay can drop a headless tail.
//
// Thread-safety: callers must serialize all calls on one object with one external mutex. When
// the object is also the index of a PreallocImageStore, the SAME mutex must also guard every
// call on that store (the store calls into this object). As a backstop every public call is a
// try-lock on an internal std::atomic flag: a call made while another call on the same object
// is still running (another thread, or a log hook inside a BlockDevice error path) returns
// false (or does nothing) at once, and an append refused that way is counted in dropped().
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string>
#include "block_device.h"

struct PreallocTextOptions {
    // After a resolve or I/O error, wait this long before touching the card again (appends in
    // the meantime are dropped and counted). 0 = retry on every call.
    unsigned retry_seconds = 30;
    // tick() clears at most this many sectors of tomorrow's slot per call...
    unsigned preclear_sectors_per_tick = 128;
    // ...starting this long before local midnight. 0 disables pre-clearing.
    unsigned preclear_window_seconds = 6 * 3600;
    // A suspicious day change must be seen on appends at least this far apart. 0 = accept at once.
    unsigned jump_confirm_seconds = 600;
};

class PreallocTextLog {
public:
    static constexpr unsigned MAX_SLOTS = 400;        // more than this disables the log
    static constexpr long MIN_VALID_DAY = 18262;      // 2020-01-01: earlier clocks are not set
    static constexpr size_t READ_DAY_MAX = 16384;  // cap of the read_day() convenience

    // dir: e.g. "/sdcard/log/message"; slot files are dir + "/slot_NN.txt".
    // block_size must be a multiple of 512 and at most 65536 (otherwise 4096 is used).
    PreallocTextLog(ExtentResolver *resolver, const std::string &dir, const std::string &kind,
                    unsigned slot_count, unsigned block_size = 4096,
                    unsigned flush_seconds = 60);
    ~PreallocTextLog();   // best-effort flush
    PreallocTextLog(const PreallocTextLog &) = delete;
    PreallocTextLog &operator=(const PreallocTextLog &) = delete;

    void set_options(const PreallocTextOptions &opts);

    // ---- Deferred opening (storage_service) ----
    static constexpr unsigned MIDNIGHT_GRACE_SECONDS = 120;
    class LineStager {
    public:
        virtual ~LineStager() {}
        // True while lines of this log are staged and not yet fed back (keeps their order).
        virtual bool pending() = 0;
        // Keep a line for later; false if there is no room (the line is then counted as dropped).
        // now: the time append() was called with (used to choose the line's day later).
        virtual bool stage(time_t now, const char *line, size_t len) = 0;
    };
    // Non-null: deferred mode (see the top of this file). The stager must outlive the log.
    void set_stager(LineStager *stager);
    enum AppendStatus { APPEND_OK, APPEND_DROPPED, APPEND_NEED_OPEN };
    // Append without opening, scanning, resolving or clearing anything: only RAM work and, when
    // a block fills, block writes into the day that is already open (a block that deferred
    // append() moved aside first). APPEND_NEED_OPEN: the line's day is not open (or the open
    // slot must be re-checked after an error): call open_step() and try again. Never stages.
    // For the tick task only (it writes to the card).
    AppendStatus append_now(time_t now, const char *line, size_t len);
    enum OpenStatus { OPEN_READY, OPEN_BUSY, OPEN_FAILED };
    // Make the day a line at `now` goes to ready for append_now(): first-time scan of the slot
    // headers, re-check after an error, flush of the previous day, opening, and clearing an
    // expired slot at most clear_budget sectors per call (OPEN_BUSY: call again).
    // OPEN_FAILED: card error / back-off or clock not set (drop the line).
    OpenStatus open_step(time_t now, uint32_t clear_budget);
    // RAM text of the open day that is not on the card yet: day, byte position in the slot and
    // bytes (up to two blocks while block_pending()). *line_start: the text starts at the start
    // of a line (false when a block write cut a line: its head is on the card, or was in a
    // block written since). False when nothing is open. The pointer is valid until the next
    // call on this log.
    bool unflushed(long *day, uint64_t *pos, const uint8_t **data, size_t *len,
                   bool *line_start = nullptr) const;
    bool dirty() const;        // RAM lines not yet written
    // Deferred mode: a full block waits in RAM for append_now(), tick() or flush() to write it.
    bool block_pending() const;

    // Append one line (a '\n' is added if missing; embedded '\0' and '\n' become spaces).
    // Switches slot on day change. Lines with a clock before 2020-01-01 (time not set yet)
    // are refused and counted as dropped. With a stager (deferred mode) it never touches the
    // card: the line goes into RAM, or to the stager when it cannot (see set_stager()).
    bool append(time_t now, const std::string &line);
    bool append(time_t now, const char *line, size_t len);
    bool flush();              // write the partly filled block now (ignores the retry back-off)
    // Flush if the block is older than flush_seconds, and pre-clear tomorrow's slot a bounded
    // number of sectors per call in the last preclear_window_seconds before midnight.
    void tick(time_t now);
    uint32_t dropped() const;    // lines dropped (slot full, I/O failure, back-off, busy)
    uint32_t io_errors() const;  // resolve and I/O failures seen

    unsigned slot_count() const;   // 0 when the log is disabled
    std::string slot_path(unsigned slot) const;
    long current_day() const;      // day open for writing, or LONG_MIN
    static long day_number(time_t t);   // local-time day count since 1970-01-01
    static bool clock_valid(time_t t) { return day_number(t) >= MIN_VALID_DAY; }

    // Stream a day's text. offset is a byte position in the slot: start with 0, then pass
    // *next_offset back. Copies up to buf_len bytes to buf and sets *out_len; NUL bytes (holes
    // left by card faults) are skipped, so *out_len can be less than the bytes consumed. *eof is
    // set when the end of the day's text has been reached (the output then ends with the last
    // complete line). Includes the slot header line, and lines still held in RAM when day is the
    // day open for writing. Returns false if the slot holds another day or on an I/O error.
    bool read_day_chunk(long day, uint64_t offset, char *buf, size_t buf_len, size_t *out_len,
                        uint64_t *next_offset, bool *eof);
    // Convenience: the first min(max_bytes, READ_DAY_MAX) bytes of the day's text, cut after the
    // last complete line. False if the slot holds another day.
    bool read_day(long day, std::string &out, size_t max_bytes);
    // Newest complete line of the current day's slot, header excluded. Returns true and sets
    // out when there is one; returns false with out empty otherwise.
    bool last_line(time_t now, std::string &out);

    // Newest complete line of a day (header excluded) for which match() returns true,
    // searching backwards from the end. Lines longer than 1024 bytes are skipped.
    typedef bool (*LineMatch)(const char *line, size_t len, void *ctx);
    enum FindResult { FIND_FOUND, FIND_NONE, FIND_ERROR };
    // FIND_NONE: no such line, or the slot holds another day / cannot be resolved.
    // FIND_ERROR: a read failed or the object is busy.
    FindResult find_last_status(long day, LineMatch match, void *ctx, std::string &out);
    // Chunked backward search (16 sectors per read) is used by both.
    bool find_last(long day, LineMatch match, void *ctx, std::string &out);

    // End of a day's text: the byte position in the slot just after its last complete line
    // (RAM lines included for the day open for writing), i.e. what read_day_chunk() stops at.
    // FIND_FOUND sets *end; FIND_NONE: the slot holds another day; FIND_ERROR: read failed/busy.
    FindResult day_text_end(long day, uint64_t *end);
    // Day named by a slot's header (the open day for the slot open for writing, whose header may
    // still be in RAM). FIND_FOUND sets *day; FIND_NONE: no valid header, or the slot file does
    // not exist; FIND_ERROR: read failed or busy. One sector read per call.
    FindResult slot_day(unsigned slot, long *day);

    // Drop every cached extent (card swapped or remounted, or an I/O error elsewhere). The open
    // slot is re-resolved and its header re-checked before the next write; RAM lines are kept
    // if it is still the same file, otherwise they are counted as dropped.
    void invalidate();
    // Forget the open slot and every cached extent without writing anything (card removed or
    // remounted). Call flush() first to keep RAM lines.
    void reset();

private:
    struct Impl;
    Impl *impl_;
};
