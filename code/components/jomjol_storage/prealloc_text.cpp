// Append-only text logs in preallocated, zero-filled slot files. See STORAGE_DESIGN.md
// ("Partition 2: text files") and prealloc_text.h.
//
// On-card invariant kept by this writer: a slot holds non-zero text bytes from its start up to
// some point and only 0x00 bytes after it (lines never contain '\0'). This lets the end be found
// with a binary search for the first all-zero sector, and keeps the format readable on a PC.
//
// Writes: the current block (block_size bytes, aligned to the slot) is held in RAM. A block is
// written once when it fills. flush() writes only the sectors that changed since the previous
// flush of the same block, so the only sector ever rewritten with new data is the one partial
// sector left by the previous flush. Reusing a slot for a new day clears it once, writing zero
// sectors from the old end backwards to the start (so the invariant also holds after a crash in
// the middle of clearing), and writes the new header with the first block.
#include "prealloc_text.h"

#include <climits>
#include <cstdio>
#include <cstring>
#include <new>

namespace {

const uint32_t SECTOR = 512;
const long MIN_VALID_DAY = 18262;              // 2020-01-01: earlier clocks are not set yet
const uint32_t MAX_LINE_SCAN_SECTORS = 64;     // look back this far for the last '\n'
const uint32_t READ_CHUNK_SECTORS = 16;
const size_t MAX_MATCH_LINE = 1024;
const size_t MAX_KIND_LEN = 64;
const char HEADER_PREFIX[] = "# aiote slot day=";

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
    y += (m <= 2);
}

bool all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0) {
            return false;
        }
    }
    return true;
}

// First all-zero sector at or after lo (binary search; relies on the slot invariant).
// Returns e.sector_count when there is none. scratch must hold one sector.
bool first_zero_sector(const Extent &e, uint8_t *scratch, uint32_t lo, uint32_t &z)
{
    uint32_t hi = e.sector_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (!e.dev->read(e.first_lba + mid, scratch, 1)) {
            return false;
        }
        if (all_zero(scratch, SECTOR)) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    z = lo;
    return true;
}

// Byte reader over a slot with an optional RAM overlay for the block not yet on the card.
struct SectorReader {
    const Extent *e = nullptr;
    uint32_t cached = UINT32_MAX;
    uint8_t data[SECTOR];
    const uint8_t *ram = nullptr;
    uint64_t ram_start = UINT64_MAX;
    uint64_t ram_len = 0;

    bool byte_at(uint64_t off, uint8_t &c)
    {
        if (ram && off >= ram_start) {
            c = (off - ram_start < ram_len) ? ram[off - ram_start] : 0;
            return true;
        }
        uint32_t s = (uint32_t)(off / SECTOR);
        if (s != cached) {
            if (!e->dev->read(e->first_lba + s, data, 1)) {
                cached = UINT32_MAX;
                return false;
            }
            cached = s;
        }
        c = data[off % SECTOR];
        return true;
    }
};

struct BusyGuard {
    bool &flag;
    explicit BusyGuard(bool &f) : flag(f) { flag = true; }
    ~BusyGuard() { flag = false; }
};

bool match_any(const char *, size_t, void *) { return true; }

}  // namespace

struct PreallocTextLog::Impl {
    ExtentResolver *resolver = nullptr;
    std::string dir, kind;
    unsigned slot_count = 0;
    uint32_t bs = 4096;      // block size in bytes
    uint32_t spb = 8;        // sectors per block
    unsigned flush_seconds = 60;
    std::vector<Extent> extents;
    std::vector<uint8_t> extent_ok;
    uint8_t *buf = nullptr;  // one block

    bool open = false;
    long day = 0;
    unsigned slot = 0;
    Extent ext;
    uint64_t capacity = 0;     // slot size in bytes
    std::string hdr;           // header of the open day
    uint32_t block = 0;        // current block index within the slot
    uint32_t fill = 0;         // bytes of buf holding text
    uint32_t flushed = 0;      // prefix of buf known to be on the card
    uint32_t dirty_to = 0;     // crash garbage in this block to overwrite at the next write
    uint64_t garbage_end = 0;  // byte offset where crash garbage ends (found at resume)
    bool dirty = false;
    time_t dirty_since = 0;
    bool pending_newline = false;
    uint32_t unflushed_lines = 0;
    uint32_t dropped = 0;
    bool busy = false;

    unsigned slot_of(long d) const
    {
        long n = (long)slot_count;
        return (unsigned)(((d % n) + n) % n);
    }

    std::string path(unsigned s) const
    {
        char name[32];
        snprintf(name, sizeof(name), "/slot_%02u.txt", s);
        return dir + name;
    }

    std::string make_header(long d) const
    {
        long y;
        unsigned m, dd;
        civil_from_days(d, y, m, dd);
        char date[24];
        snprintf(date, sizeof(date), "%04ld-%02u-%02u", y, m, dd);
        std::string k = kind.substr(0, MAX_KIND_LEN);
        for (size_t i = 0; i < k.size(); i++) {
            unsigned char c = (unsigned char)k[i];
            if (c <= ' ' || c >= 0x7f) {
                k[i] = '_';
            }
        }
        return std::string(HEADER_PREFIX) + date + " kind=" + k + "\n";
    }

    bool get_extent(unsigned s, Extent &e)
    {
        if (s >= slot_count) {
            return false;
        }
        if (extent_ok[s]) {
            e = extents[s];
            return true;
        }
        if (!resolver) {
            return false;
        }
        Extent r;
        if (!resolver->resolve(path(s), r) || !r.dev || r.sector_count == 0) {
            return false;
        }
        extents[s] = r;
        extent_ok[s] = 1;
        e = r;
        return true;
    }

    uint32_t blen(uint32_t b) const
    {
        uint64_t start = (uint64_t)b * bs;
        uint64_t left = capacity > start ? capacity - start : 0;
        return left < bs ? (uint32_t)left : bs;
    }

    uint32_t garbage_in_block(uint32_t b) const
    {
        uint64_t start = (uint64_t)b * bs;
        if (garbage_end <= start) {
            return 0;
        }
        uint64_t g = garbage_end - start;
        return g < blen(b) ? (uint32_t)g : blen(b);
    }

    void update_dirty(time_t now)
    {
        uint32_t end = fill > dirty_to ? fill : dirty_to;
        bool d = end > flushed;
        if (d && !dirty) {
            dirty_since = now;
        }
        dirty = d;
    }

    // Write the sectors of the current block that changed since its last write.
    bool flush_block()
    {
        uint32_t end = fill > dirty_to ? fill : dirty_to;
        if (end <= flushed) {
            dirty = false;
            return true;
        }
        uint32_t s0 = flushed / SECTOR;
        uint32_t s1 = (end + SECTOR - 1) / SECTOR;
        if (s1 > s0) {
            if (!ext.dev->write(ext.first_lba + block * spb + s0, buf + s0 * SECTOR, s1 - s0)) {
                return false;
            }
        }
        flushed = fill;
        dirty_to = 0;
        dirty = false;
        unflushed_lines = 0;
        return true;
    }

    // The current block is full: write it and move to the next block (if the slot has one).
    bool advance()
    {
        if (!flush_block()) {
            return false;
        }
        if ((uint64_t)(block + 1) * bs < capacity) {
            block++;
            fill = 0;
            flushed = 0;
            memset(buf, 0, bs);
            dirty_to = garbage_in_block(block);
        }
        return true;
    }

    bool put(char c)
    {
        if (fill >= blen(block)) {
            if (!advance() || fill >= blen(block)) {
                return false;
            }
        }
        buf[fill++] = (uint8_t)c;
        return true;
    }

    void rollback(uint32_t start_block, uint32_t start_fill, time_t now)
    {
        if (block == start_block) {
            memset(buf + start_fill, 0, bs - start_fill);
            fill = start_fill;
        } else {
            // The head of the line is already on the card in an earlier block: end it there.
            memset(buf, 0, bs);
            fill = 0;
            buf[fill++] = '\n';
            pending_newline = false;
        }
        update_dirty(now);
    }

    bool read_block(uint32_t b)
    {
        uint32_t len = blen(b);
        memset(buf, 0, bs);
        return ext.dev->read(ext.first_lba + b * spb, buf, len / SECTOR);
    }

    // Same day as the header: find the end of the text and load the block holding it.
    bool find_end(time_t now)
    {
        uint32_t z;
        if (!first_zero_sector(ext, buf, 1, z)) {
            return false;
        }
        uint64_t pos = 0;
        bool found = false;
        uint32_t lower = z > MAX_LINE_SCAN_SECTORS ? z - MAX_LINE_SCAN_SECTORS : 0;
        for (uint32_t s = z; s-- > lower;) {
            if (!ext.dev->read(ext.first_lba + s, buf, 1)) {
                return false;
            }
            for (uint32_t i = SECTOR; i-- > 0;) {
                if (buf[i] == '\n') {
                    pos = (uint64_t)s * SECTOR + i + 1;
                    found = true;
                    break;
                }
            }
            if (found) {
                break;
            }
        }
        pending_newline = false;
        if (!found) {
            // A crash left a line longer than the scan window: append right after its last
            // byte and end it with '\n' first, so no 0x00 is left inside the text.
            pos = (uint64_t)z * SECTOR;
            if (z > 0) {
                if (!ext.dev->read(ext.first_lba + z - 1, buf, 1)) {
                    return false;
                }
                uint32_t i = SECTOR;
                while (i > 0 && buf[i - 1] == 0) {
                    i--;
                }
                pos = (uint64_t)(z - 1) * SECTOR + i;
            }
            pending_newline = true;
        }
        garbage_end = (uint64_t)z * SECTOR;
        block = (uint32_t)((pos >= capacity ? capacity - 1 : pos) / bs);
        if (!read_block(block)) {
            return false;
        }
        fill = (uint32_t)(pos - (uint64_t)block * bs);
        memset(buf + fill, 0, bs - fill);
        flushed = fill;
        dirty_to = garbage_in_block(block);
        if (dirty_to <= fill) {
            dirty_to = 0;
        }
        dirty = false;
        update_dirty(now);
        unflushed_lines = 0;
        return true;
    }

    // The slot holds another day: zero it from the old end backwards, then write the header.
    bool clear_and_start()
    {
        uint32_t z;
        if (!first_zero_sector(ext, buf, 1, z)) {
            return false;
        }
        memset(buf, 0, bs);
        for (uint32_t b = (z - 1) / spb; b >= 1; --b) {
            uint32_t s0 = b * spb;
            uint32_t s1 = s0 + spb < z ? s0 + spb : z;
            if (!ext.dev->write(ext.first_lba + s0, buf, s1 - s0)) {
                return false;
            }
        }
        memcpy(buf, hdr.data(), hdr.size());
        uint32_t s1 = spb < z ? spb : z;
        uint32_t hs = (uint32_t)((hdr.size() + SECTOR - 1) / SECTOR);
        if (s1 < hs) {
            s1 = hs;
        }
        if (!ext.dev->write(ext.first_lba, buf, s1)) {
            return false;
        }
        block = 0;
        fill = (uint32_t)hdr.size();
        flushed = fill;
        dirty_to = 0;
        dirty = false;
        unflushed_lines = 0;
        return true;
    }

    bool open_day(long d, time_t now)
    {
        if (open && dirty && !flush_block()) {
            dropped += unflushed_lines;
        }
        open = false;
        dirty = false;
        pending_newline = false;
        garbage_end = 0;
        dirty_to = 0;
        unflushed_lines = 0;

        unsigned s = slot_of(d);
        Extent e;
        if (!get_extent(s, e)) {
            return false;
        }
        ext = e;
        slot = s;
        capacity = (uint64_t)e.sector_count * SECTOR;
        hdr = make_header(d);
        if (hdr.size() >= capacity) {
            return false;
        }
        if (!ext.dev->read(ext.first_lba, buf, 1)) {
            return false;
        }
        if (all_zero(buf, SECTOR)) {
            memset(buf, 0, bs);
            memcpy(buf, hdr.data(), hdr.size());
            block = 0;
            fill = (uint32_t)hdr.size();
            flushed = 0;
            dirty = false;
            update_dirty(now);
        } else if (memcmp(buf, hdr.data(), hdr.size()) == 0) {
            if (!find_end(now)) {
                return false;
            }
        } else if (!clear_and_start()) {
            return false;
        }
        open = true;
        day = d;
        return true;
    }

    bool load_day(long d, Extent &e, uint8_t *scratch)
    {
        if (slot_count == 0 || !get_extent(slot_of(d), e)) {
            return false;
        }
        std::string h = make_header(d);
        if (!e.dev->read(e.first_lba, scratch, 1)) {
            return false;
        }
        return h.size() < SECTOR && memcmp(scratch, h.data(), h.size()) == 0;
    }
};

PreallocTextLog::PreallocTextLog(ExtentResolver *resolver, const std::string &dir,
                                 const std::string &kind, unsigned slot_count,
                                 unsigned block_size, unsigned flush_seconds)
    : impl_(new (std::nothrow) Impl)
{
    if (!impl_) {
        return;
    }
    Impl &m = *impl_;
    m.resolver = resolver;
    m.dir = dir;
    m.kind = kind;
    m.slot_count = slot_count;
    m.bs = (block_size >= SECTOR && block_size % SECTOR == 0) ? block_size : 4096;
    m.spb = m.bs / SECTOR;
    m.flush_seconds = flush_seconds;
    m.extents.resize(slot_count);
    m.extent_ok.assign(slot_count, 0);
    m.buf = new (std::nothrow) uint8_t[m.bs];
    if (m.buf) {
        memset(m.buf, 0, m.bs);
    }
}

PreallocTextLog::~PreallocTextLog()
{
    if (!impl_) {
        return;
    }
    if (impl_->open && impl_->dirty && !impl_->busy) {
        impl_->flush_block();
    }
    delete[] impl_->buf;
    delete impl_;
}

bool PreallocTextLog::append(time_t now, const std::string &line)
{
    if (!impl_) {
        return false;
    }
    Impl &m = *impl_;
    if (m.busy) {
        m.dropped++;
        return false;
    }
    BusyGuard guard(m.busy);
    long d = day_number(now);
    if (d < MIN_VALID_DAY || !m.buf || m.slot_count == 0) {
        m.dropped++;
        return false;
    }
    if (!m.open || d != m.day) {
        if (!m.open_day(d, now)) {
            m.dropped++;
            return false;
        }
    }
    size_t n = line.size();
    if (n > 0 && line[n - 1] == '\n') {
        n--;
    }
    uint64_t pos = (uint64_t)m.block * m.bs + m.fill;
    uint64_t need = (uint64_t)n + 1 + (m.pending_newline ? 1 : 0);
    if (pos + need > m.capacity) {
        m.dropped++;
        return false;
    }
    const uint32_t start_block = m.block, start_fill = m.fill;
    bool ok = true;
    if (m.pending_newline) {
        ok = m.put('\n');
    }
    for (size_t i = 0; ok && i < n; i++) {
        char c = line[i];
        ok = m.put((c == '\0' || c == '\n') ? ' ' : c);
    }
    if (ok) {
        ok = m.put('\n');
    }
    if (!ok) {
        m.rollback(start_block, start_fill, now);
        m.dropped++;
        return false;
    }
    m.pending_newline = false;
    m.unflushed_lines++;
    m.update_dirty(now);
    if (m.fill == m.blen(m.block) && m.dirty) {
        m.advance();   // write a full block at once; on failure it stays in RAM and dirty
    }
    return true;
}

bool PreallocTextLog::flush()
{
    if (!impl_ || impl_->busy) {
        return false;
    }
    BusyGuard guard(impl_->busy);
    if (!impl_->open) {
        return true;
    }
    return impl_->flush_block();
}

void PreallocTextLog::tick(time_t now)
{
    if (!impl_ || impl_->busy) {
        return;
    }
    Impl &m = *impl_;
    BusyGuard guard(m.busy);
    if (m.open && m.dirty &&
        (now < m.dirty_since || (unsigned long long)(now - m.dirty_since) >= m.flush_seconds)) {
        m.flush_block();
    }
}

uint32_t PreallocTextLog::dropped() const
{
    return impl_ ? impl_->dropped : 0;
}

std::string PreallocTextLog::slot_path(unsigned slot) const
{
    return impl_ ? impl_->path(slot) : std::string();
}

long PreallocTextLog::day_number(time_t t)
{
    struct tm tm;
    if (!localtime_r(&t, &tm)) {
        return LONG_MIN;
    }
    return days_from_civil((long)tm.tm_year + 1900, (unsigned)tm.tm_mon + 1, (unsigned)tm.tm_mday);
}

bool PreallocTextLog::read_day(long day, std::string &out, size_t max_bytes)
{
    out.clear();
    if (!impl_ || impl_->busy) {
        return false;
    }
    Impl &m = *impl_;
    BusyGuard guard(m.busy);
    Extent e;
    uint32_t limit;
    bool from_ram = m.open && day == m.day;
    if (from_ram) {
        e = m.ext;
        limit = m.block * m.spb;
    } else {
        uint8_t sector[SECTOR];
        if (!m.load_day(day, e, sector)) {
            return false;
        }
        limit = e.sector_count;
    }
    bool hit_nul = false;
    for (uint32_t s = 0; s < limit && out.size() < max_bytes;) {
        uint32_t n = limit - s < READ_CHUNK_SECTORS ? limit - s : READ_CHUNK_SECTORS;
        size_t at = out.size();
        out.resize(at + (size_t)n * SECTOR);
        if (!e.dev->read(e.first_lba + s, &out[at], n)) {
            out.clear();
            return false;
        }
        const void *nul = memchr(&out[at], 0, (size_t)n * SECTOR);
        if (nul) {
            out.resize((const char *)nul - out.data());
            hit_nul = true;
            break;
        }
        s += n;
    }
    if (from_ram && !hit_nul && out.size() < max_bytes) {
        out.append((const char *)m.buf, m.fill);
    }
    if (out.size() > max_bytes) {
        out.resize(max_bytes);
    }
    size_t nul = out.find('\0');
    if (nul != std::string::npos) {
        out.resize(nul);
    }
    size_t nl = out.rfind('\n');
    out.resize(nl == std::string::npos ? 0 : nl + 1);
    return true;
}

bool PreallocTextLog::find_last(long day, LineMatch match, void *ctx, std::string &out)
{
    out.clear();
    if (!impl_ || impl_->busy || !match) {
        return false;
    }
    Impl &m = *impl_;
    BusyGuard guard(m.busy);
    Extent e;
    SectorReader rd;
    uint64_t end;
    if (m.open && day == m.day) {
        e = m.ext;
        rd.ram = m.buf;
        rd.ram_start = (uint64_t)m.block * m.bs;
        rd.ram_len = m.fill;
        end = rd.ram_start + m.fill;
    } else {
        if (!m.load_day(day, e, rd.data)) {
            return false;
        }
        uint32_t z;
        if (!first_zero_sector(e, rd.data, 1, z)) {
            return false;
        }
        end = (uint64_t)z * SECTOR;
    }
    rd.e = &e;
    // Step back over padding or an unfinished line to just after the last '\n'.
    uint64_t p = end;
    while (p > 0) {
        uint8_t c;
        if (!rd.byte_at(p - 1, c)) {
            return false;
        }
        if (c == '\n') {
            break;
        }
        p--;
    }
    std::string line;
    line.reserve(MAX_MATCH_LINE);
    while (p > 0) {
        // [q, p - 1) is a line; p - 1 holds its '\n'.
        uint64_t q = p - 1;
        bool too_long = false;
        line.clear();
        while (q > 0) {
            uint8_t c;
            if (!rd.byte_at(q - 1, c)) {
                return false;
            }
            if (c == '\n') {
                break;
            }
            if (line.size() < MAX_MATCH_LINE) {
                line.push_back((char)c);
            } else {
                too_long = true;
            }
            q--;
        }
        if (q == 0) {
            return false;   // reached the header line
        }
        if (!too_long) {
            std::string fwd(line.rbegin(), line.rend());
            if (match(fwd.data(), fwd.size(), ctx)) {
                out.swap(fwd);
                return true;
            }
        }
        p = q;
    }
    return false;
}

bool PreallocTextLog::last_line(time_t now, std::string &out)
{
    return find_last(day_number(now), match_any, nullptr, out);
}

void PreallocTextLog::reset()
{
    if (!impl_ || impl_->busy) {
        return;
    }
    Impl &m = *impl_;
    m.open = false;
    m.dirty = false;
    m.pending_newline = false;
    m.fill = m.flushed = m.dirty_to = 0;
    m.garbage_end = 0;
    m.unflushed_lines = 0;
    m.extent_ok.assign(m.slot_count, 0);
}
