#include "log_ring.h"

#include <string.h>

#include "syslog_format.h"

/* Record layout (little endian host order, header kHeaderSize bytes):
 *   u16 total_len | u8 level | u8 (tag_len | time_valid << 7) | u32 seq | i64 unix_ms |
 *   i64 uptime_ms | tag bytes | msg bytes
 * Records may wrap around the end of the buffer. */

bool LogRing::init(uint8_t *buf, size_t cap, uint32_t first_seq)
{
    if (buf == nullptr || cap < kMaxRecord || cap > 0x7FFFFFFF) {
        return false;
    }
    buf_ = buf;
    cap_ = cap;
    head_ = tail_ = used_ = 0;
    count_ = 0;
    next_seq_ = first_seq;
    return true;
}

void LogRing::put(size_t pos, const void *src, size_t n)
{
    if (n == 0) {
        return;
    }
    const uint8_t *s = static_cast<const uint8_t *>(src);
    size_t first = cap_ - pos;
    if (first > n) {
        first = n;
    }
    memcpy(buf_ + pos, s, first);
    if (n > first) {
        memcpy(buf_, s + first, n - first);
    }
}

void LogRing::get(size_t pos, void *dst, size_t n) const
{
    if (n == 0) {
        return;
    }
    uint8_t *d = static_cast<uint8_t *>(dst);
    size_t first = cap_ - pos;
    if (first > n) {
        first = n;
    }
    memcpy(d, buf_ + pos, first);
    if (n > first) {
        memcpy(d + first, buf_, n - first);
    }
}

uint16_t LogRing::record_len_at(size_t pos) const
{
    uint16_t len;
    get(pos, &len, sizeof(len));
    return len;
}

uint32_t LogRing::append(uint8_t level, bool time_valid, int64_t unix_ms, int64_t uptime_ms,
                         const char *tag, size_t tag_len, const char *msg, size_t msg_len)
{
    if (buf_ == nullptr) {
        return 0;
    }
    if (tag == nullptr) {
        tag_len = 0;
    }
    if (msg == nullptr) {
        msg_len = 0;
    }
    tag_len = syslogfmt::utf8_safe_len(tag, tag_len, kMaxTag);
    msg_len = syslogfmt::utf8_safe_len(msg, msg_len, kMaxMsg);

    size_t total = kHeaderSize + tag_len + msg_len;

    while (cap_ - used_ < total && count_ > 0) {
        uint16_t old = record_len_at(tail_);
        tail_ = (tail_ + old) % cap_;
        used_ -= old;
        count_--;
    }

    uint8_t hdr[kHeaderSize];
    uint16_t len16 = (uint16_t)total;
    uint8_t tl = (uint8_t)(tag_len | (time_valid ? 0x80 : 0));
    uint32_t seq = next_seq_;
    memcpy(hdr + 0, &len16, 2);
    hdr[2] = level;
    hdr[3] = tl;
    memcpy(hdr + 4, &seq, 4);
    memcpy(hdr + 8, &unix_ms, 8);
    memcpy(hdr + 16, &uptime_ms, 8);

    put(head_, hdr, kHeaderSize);
    put((head_ + kHeaderSize) % cap_, tag, tag_len);
    put((head_ + kHeaderSize + tag_len) % cap_, msg, msg_len);
    head_ = (head_ + total) % cap_;
    used_ += total;
    count_++;
    next_seq_++;
    return seq;
}

uint8_t LogRing::level_at(size_t pos) const
{
    uint8_t level;
    get((pos + 2) % cap_, &level, 1);
    return level;
}

LogRing::Cursor LogRing::seek(uint32_t seq) const
{
    if (buf_ == nullptr || count_ == 0) {
        return end();
    }
    uint32_t oldest = oldest_seq();
    if (seq_before(seq, oldest)) {
        return begin();
    }
    uint32_t idx = seq - oldest;
    if (idx >= count_) {
        return end();
    }
    size_t pos = tail_;
    for (uint32_t i = 0; i < idx; i++) {
        pos = (pos + record_len_at(pos)) % cap_;
    }
    return Cursor{pos, seq};
}

bool LogRing::read(uint32_t seq, LogRecord *rec, char *text, size_t text_cap) const
{
    if (buf_ == nullptr || count_ == 0) {
        return false;
    }
    uint32_t idx = seq - oldest_seq();  /* unsigned: wraps to a huge value if seq is older */
    if (idx >= count_) {
        return false;
    }
    Cursor c = seek(seq);
    return decode(c.pos, rec, text, text_cap);
}

bool LogRing::next(Cursor *c, LogRecord *rec, char *text, size_t text_cap) const
{
    if (buf_ == nullptr || count_ == 0) {
        *c = end();
        return false;
    }
    if (c->seq == next_seq_) {
        return false;
    }
    if (seq_before(c->seq, oldest_seq())) {
        *c = begin();  /* the record was evicted: continue at the oldest one */
    }
    else if (c->seq - oldest_seq() >= count_) {
        *c = end();  /* not a cursor of this ring (or stale by 2^31 records) */
        return false;
    }
    size_t pos = c->pos;
    c->pos = (pos + record_len_at(pos)) % cap_;
    c->seq++;
    return decode(pos, rec, text, text_cap);
}

LogRing::Cursor LogRing::replay_start(uint32_t from, uint32_t max_lines, uint8_t max_level,
                                      uint32_t *eligible, uint32_t *skipped) const
{
    *eligible = 0;
    *skipped = 0;
    if (buf_ == nullptr || count_ == 0) {
        return end();
    }
    if (seq_before(from, oldest_seq()) || seq_before(next_seq_, from)) {
        from = oldest_seq();
    }
    Cursor start = seek(from);

    uint32_t n = 0;
    size_t pos = start.pos;
    for (uint32_t s = start.seq; s != next_seq_; s++) {
        if (level_at(pos) <= max_level) {
            n++;
        }
        pos = (pos + record_len_at(pos)) % cap_;
    }
    *eligible = n;
    if (n <= max_lines) {
        return start;
    }
    uint32_t skip = n - max_lines;
    *skipped = skip;
    while (skip > 0) {
        if (level_at(start.pos) <= max_level) {
            skip--;
        }
        start.pos = (start.pos + record_len_at(start.pos)) % cap_;
        start.seq++;
    }
    return start;
}

bool LogRing::decode(size_t pos, LogRecord *rec, char *text, size_t text_cap) const
{
    uint8_t hdr[kHeaderSize];
    get(pos, hdr, kHeaderSize);
    uint16_t len16;
    memcpy(&len16, hdr, 2);
    size_t tag_len = hdr[3] & 0x7F;
    size_t msg_len = (size_t)len16 - kHeaderSize - tag_len;
    if (tag_len + msg_len > text_cap) {
        return false;
    }
    rec->level = hdr[2];
    rec->time_valid = (hdr[3] & 0x80) != 0;
    memcpy(&rec->seq, hdr + 4, 4);
    memcpy(&rec->unix_ms, hdr + 8, 8);
    memcpy(&rec->uptime_ms, hdr + 16, 8);
    get((pos + kHeaderSize) % cap_, text, tag_len + msg_len);
    rec->tag = text;
    rec->tag_len = tag_len;
    rec->msg = text + tag_len;
    rec->msg_len = msg_len;
    return true;
}

bool LogRing::snapshot_to(LogRing *dst, uint8_t *dst_buf, size_t dst_cap) const
{
    if (buf_ == nullptr || dst_buf == nullptr || dst_cap < cap_) {
        return false;
    }
    memcpy(dst_buf, buf_, cap_);
    *dst = *this;
    dst->buf_ = dst_buf;
    return true;
}
