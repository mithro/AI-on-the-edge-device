#include "log_ring.h"

#include <string.h>

#include "syslog_format.h"

/* Record layout (little endian host order, header kHeaderSize bytes):
 *   u16 total_len | u8 level | u8 (tag_len | time_valid << 7) | u32 seq | i64 unix_ms |
 *   i64 uptime_ms | tag bytes | msg bytes
 * Records may wrap around the end of the buffer. */

bool LogRing::init(uint8_t *buf, size_t cap)
{
    if (buf == nullptr || cap < kMaxRecord || cap > 0x7FFFFFFF) {
        return false;
    }
    buf_ = buf;
    cap_ = cap;
    head_ = tail_ = used_ = 0;
    count_ = 0;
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

bool LogRing::read(uint32_t seq, LogRecord *rec, char *text, size_t text_cap) const
{
    if (buf_ == nullptr || count_ == 0) {
        return false;
    }
    uint32_t idx = seq - oldest_seq();  /* unsigned: wraps to a huge value if seq is older */
    if (idx >= count_) {
        return false;
    }
    size_t pos = tail_;
    for (uint32_t i = 0; i < idx; i++) {
        pos = (pos + record_len_at(pos)) % cap_;
    }

    return decode(pos, rec, text, text_cap);
}

bool LogRing::next(Cursor *c, LogRecord *rec, char *text, size_t text_cap) const
{
    if (buf_ == nullptr || c->idx >= count_) {
        return false;
    }
    size_t pos = c->pos;
    c->pos = (pos + record_len_at(pos)) % cap_;
    c->idx++;
    return decode(pos, rec, text, text_cap);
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
