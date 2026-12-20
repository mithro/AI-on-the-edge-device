#pragma once

/* Byte ring of variable-length log records. Not thread safe: the caller locks.
 * No ESP-IDF dependencies (host tested). The buffer is owned by the caller. */

#include <stddef.h>
#include <stdint.h>

/* Sequence numbers wrap at 2^32. a is before b if b - a is in 1 .. 2^31 - 1 (modular, no signed
 * overflow). */
inline bool seq_before(uint32_t a, uint32_t b)
{
    uint32_t d = b - a;
    return d != 0 && d < 0x80000000u;
}

struct LogRecord {
    uint32_t seq;        /* increases by one per appended record */
    uint8_t level;       /* esp_log_level_t value */
    bool time_valid;     /* wall clock was set when the line was logged */
    int64_t unix_ms;     /* wall clock at log time (raw, even if not valid) */
    int64_t uptime_ms;   /* since boot */
    const char *tag;     /* points into the caller's text buffer, not NUL terminated */
    size_t tag_len;
    const char *msg;     /* follows tag in the text buffer */
    size_t msg_len;
};

class LogRing {
public:
    static constexpr size_t kHeaderSize = 24;
    static constexpr size_t kMaxTag = 32;
    static constexpr size_t kMaxMsg = 1024;
    static constexpr size_t kMaxRecord = kHeaderSize + kMaxTag + kMaxMsg;

    LogRing() = default;

    /* Use buf[0..cap) as storage. cap must be at least kMaxRecord. Clears the ring; the first
     * record gets sequence number first_seq (tests use this to exercise the 2^32 wrap). */
    bool init(uint8_t *buf, size_t cap, uint32_t first_seq = 1);

    /* Append a record, evicting the oldest ones as needed. tag/msg are cut to kMaxTag/kMaxMsg
     * on a UTF-8 boundary. Returns the record's sequence number. */
    uint32_t append(uint8_t level, bool time_valid, int64_t unix_ms, int64_t uptime_ms,
                    const char *tag, size_t tag_len, const char *msg, size_t msg_len);

    /* Read the record with sequence number seq into rec; its text is copied to text
     * (capacity >= kMaxTag + kMaxMsg). Returns false if seq is not (or no longer) held.
     * Walks from the oldest record: use a Cursor for sequential reading. */
    bool read(uint32_t seq, LogRecord *rec, char *text, size_t text_cap) const;

    /* Sequential reading, oldest first: Cursor c = begin(); while (next(&c, ...)) {...}
     * A cursor stays valid while the ring is appended to (records never move). If the record it
     * points at has been evicted, next() moves it to the oldest record first (rec->seq then
     * differs from the cursor's seq before the call); no walk is needed for that. */
    struct Cursor {
        size_t pos;    /* byte position of the record with sequence number seq */
        uint32_t seq;  /* == next_seq() at the end */
    };
    Cursor begin() const { return Cursor{tail_, oldest_seq()}; }
    Cursor end() const { return Cursor{head_, next_seq_}; }
    bool at_end(const Cursor &c) const { return c.seq == next_seq_; }
    /* Cursor at seq, walking from the oldest record. A seq older than the oldest record gives
     * begin(); a seq at or after next_seq() gives end(). */
    Cursor seek(uint32_t seq) const;
    bool next(Cursor *c, LogRecord *rec, char *text, size_t text_cap) const;

    /* Where to start sending after the network came up: of the records from `from` (clamped to
     * the records held; a from "after" next_seq() is taken as stale and also gives the oldest)
     * to the newest, at most max_lines with level <= max_level are kept. *eligible receives the
     * number of records with level <= max_level from the clamped from, *skipped how many of
     * them are left out. Records above max_level are not counted (the caller skips them). */
    Cursor replay_start(uint32_t from, uint32_t max_lines, uint8_t max_level, uint32_t *eligible,
                        uint32_t *skipped) const;

    uint32_t next_seq() const { return next_seq_; }     /* seq the next append will get */
    uint32_t oldest_seq() const { return next_seq_ - count_; }
    uint32_t count() const { return count_; }
    size_t used() const { return used_; }
    size_t capacity() const { return cap_; }
    bool ready() const { return buf_ != nullptr; }

    /* Copy this ring's state and bytes into dst, using dst_buf (capacity >= capacity()). */
    bool snapshot_to(LogRing *dst, uint8_t *dst_buf, size_t dst_cap) const;

private:
    void put(size_t pos, const void *src, size_t n);
    void get(size_t pos, void *dst, size_t n) const;
    uint16_t record_len_at(size_t pos) const;
    uint8_t level_at(size_t pos) const;
    bool decode(size_t pos, LogRecord *rec, char *text, size_t text_cap) const;

    uint8_t *buf_ = nullptr;
    size_t cap_ = 0;
    size_t head_ = 0;   /* write position */
    size_t tail_ = 0;   /* oldest record */
    size_t used_ = 0;
    uint32_t count_ = 0;
    uint32_t next_seq_ = 1;
};
