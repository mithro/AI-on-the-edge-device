// Append-only text logs in preallocated, zero-filled slot files. See STORAGE_DESIGN.md
// ("Partition 2: text files") and prealloc_text.h.
//
// On-card format kept by this writer: a slot holds text bytes from its start up to some point
// and 0x00 bytes after it (lines never contain '\0'). Card faults or torn writes can leave short
// runs of 0x00 inside the text; the end search tolerates them (a zero sector only counts as the
// end when the VERIFY_SECTORS sectors after it are zero too) and readers skip them.
//
// Writes: the current block (block_size bytes, aligned to the slot) is held in RAM. A block is
// written once when it fills. In deferred mode (a stager is set) append() never writes: a block
// that fills is kept in a second RAM block until the tick task writes it (append_now(), tick(),
// flush()), and the next lines go into the next block; only when both are full are lines
// staged. flush() writes only the sectors that changed since the previous flush of the same
// block, so the only sector ever rewritten with new data is the one partial
// sector left by the previous flush (the bytes already there are written again unchanged).
// Non-zero bytes are only ever overwritten in two cases: crash garbage after the last complete
// line (found when a slot is reopened), and clearing a slot that holds an expired day. Clearing
// writes zero sectors from the old end backwards to sector 0 (the header goes last), so a crash
// in the middle still leaves "text then zeros". tick() does this for tomorrow's slot a few
// sectors at a time before midnight; the day change clears what is left, synchronously in
// append() without a stager, or a budget at a time in open_step() (storage_service).
#include "prealloc_text.h"
#include "storage_alloc.h"

#include <climits>
#include <cstdio>
#include <cstring>
#include <new>
#include <type_traits>

namespace {

const uint32_t SECTOR = 512;
const uint32_t MAX_LINE_SCAN_SECTORS = 64;     // look back this far for the last '\n'
const uint32_t VERIFY_SECTORS = 64;            // zero sectors that must follow the end
const uint32_t READ_CHUNK_SECTORS = 16;        // sectors per read in end searches / find_last
const uint32_t ZERO_SECTORS = 8;               // sectors per clearing write
const uint32_t MAX_BLOCK = 65536;
const size_t MAX_MATCH_LINE = 1024;
const size_t MAX_KIND_LEN = 64;
const char HEADER_PREFIX[] = "# aiote slot day=";
const char TRUNC_MARK[] = "#TRUNC\n";

// Source of zero sectors for clearing. Const, so it lives in flash and costs no RAM: the card
// driver copies non-DMA buffers through its internal bounce buffer (sd_partitions.cpp card_io).
const uint8_t s_zero[ZERO_SECTORS * SECTOR] = {};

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

// Copies n bytes from src to dst leaving out 0x00 bytes; returns the number copied. dst may
// equal src (in-place compaction).
size_t copy_skip_nul(uint8_t *dst, const uint8_t *src, size_t n)
{
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (src[i]) {
            dst[k++] = src[i];
        }
    }
    return k;
}

// End of the text in a slot: the first all-zero sector at or after lo that is followed by
// VERIFY_SECTORS more zero sectors (or by the end of the slot). Sector lo - 1, if any, must
// hold text. Sets z to e.sector_count when the slot is full. scratch must hold one sector;
// chunk (READ_CHUNK_SECTORS sectors, may be null) speeds up the check after the zero sector.
bool find_text_end(const Extent &e, uint8_t *scratch, uint32_t lo, uint32_t &z,
                   uint8_t *chunk = nullptr)
{
    const uint32_t hi0 = e.sector_count;
    for (;;) {
        uint32_t hi = hi0;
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
        if (lo >= hi0) {
            z = hi0;
            return true;
        }
        // lo is a zero sector after text. Text after a short zero run is a hole, not the end.
        uint32_t stop = hi0 - lo - 1 > VERIFY_SECTORS ? lo + 1 + VERIFY_SECTORS : hi0;
        uint32_t bad = UINT32_MAX;
        for (uint32_t s = lo + 1; s < stop && bad == UINT32_MAX;) {
            uint32_t n = chunk ? (stop - s < READ_CHUNK_SECTORS ? stop - s : READ_CHUNK_SECTORS) : 1;
            uint8_t *b = chunk ? chunk : scratch;
            if (!e.dev->read(e.first_lba + s, b, n)) {
                return false;
            }
            for (uint32_t i = 0; i < n; i++) {
                if (!all_zero(b + (size_t)i * SECTOR, SECTOR)) {
                    bad = s + i;
                    break;
                }
            }
            s += n;
        }
        if (bad == UINT32_MAX) {
            z = lo;
            return true;
        }
        lo = bad + 1;
    }
}

// Position just after the last '\n' in sectors [lower, z), searched backwards, buf_sectors
// sectors per read. found = false if there is none. False on a read error.
bool last_newline(const Extent &e, uint32_t z, uint32_t lower, uint8_t *buf, uint32_t buf_sectors,
                  uint64_t &pos, bool &found)
{
    found = false;
    for (uint32_t hi = z; hi > lower;) {
        uint32_t n = hi - lower < buf_sectors ? hi - lower : buf_sectors;
        uint32_t lo = hi - n;
        if (!e.dev->read(e.first_lba + lo, buf, n)) {
            return false;
        }
        for (size_t i = (size_t)n * SECTOR; i-- > 0;) {
            if (buf[i] == '\n') {
                pos = (uint64_t)lo * SECTOR + i + 1;
                found = true;
                return true;
            }
        }
        hi = lo;
    }
    return true;
}

// Byte reader over a slot with an optional RAM overlay for the block not yet on the card.
// Reads up to cap sectors at once, ending at the sector asked for (callers walk backwards).
struct SectorReader {
    const Extent *e = nullptr;
    uint32_t c0 = UINT32_MAX;   // first cached sector
    uint32_t cn = 0;            // cached sectors
    uint8_t *data = nullptr;    // cap sectors of scratch
    uint32_t cap = 1;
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
        if (c0 == UINT32_MAX || s < c0 || s >= c0 + cn) {
            uint32_t lo = s + 1 >= cap ? s + 1 - cap : 0;
            if (!e->dev->read(e->first_lba + lo, data, s + 1 - lo)) {
                c0 = UINT32_MAX;
                return false;
            }
            c0 = lo;
            cn = s + 1 - lo;
        }
        c = data[(size_t)(s - c0) * SECTOR + off % SECTOR];
        return true;
    }
};

// Try-lock on the object's busy flag (see "Thread-safety" in prealloc_text.h).
struct BusyGuard {
    std::atomic<bool> &flag;
    bool ok;
    explicit BusyGuard(std::atomic<bool> &f) : flag(f)
    {
        bool expected = false;
        ok = flag.compare_exchange_strong(expected, true, std::memory_order_acquire);
    }
    ~BusyGuard()
    {
        if (ok) {
            flag.store(false, std::memory_order_release);
        }
    }
};

bool match_any(const char *, size_t, void *) { return true; }

bool same_extent(const Extent &a, const Extent &b)
{
    return a.dev == b.dev && a.first_lba == b.first_lba && a.sector_count == b.sector_count;
}

enum LoadStatus { LOAD_OK, LOAD_NONE, LOAD_ERROR };

}  // namespace

struct PreallocTextLog::Impl {
    ExtentResolver *resolver = nullptr;
    std::string dir, kind;
    unsigned slot_count = 0;
    uint32_t bs = 4096;      // block size in bytes
    uint32_t spb = 8;        // sectors per block
    unsigned flush_seconds = 60;
    PreallocTextOptions opt;
    Extent *extents = nullptr;     // slot tables, one storage_big_alloc block (PSRAM) ...
    uint8_t *extent_ok = nullptr;  // ... right after extents[slot_count]; not freed on its own
    uint8_t *mem = nullptr;  // ram (two blocks), one scratch sector, the read chunk (PSRAM)
    uint8_t *ram = nullptr;  // RAM text: [full block if full_pending][current block]
    uint8_t *buf = nullptr;  // the current block: ram, or ram + bs while full_pending
    uint8_t *sec = nullptr;  // scratch sector for header checks and end searches
    uint8_t *chunk = nullptr; // READ_CHUNK_SECTORS sectors: end searches and SectorReader
    PreallocTextLog::LineStager *stager = nullptr;   // deferred mode (see prealloc_text.h)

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
    uint64_t nl_end = 0;       // after the last '\n' before an unfinished line (pending_newline)
    uint32_t unflushed_lines = 0;
    // Deferred mode: a full block that append() could not write (no card I/O in the logging
    // task) waits in ram[0, bs) for the tick task; the current block is then ram + bs.
    bool full_pending = false;
    uint32_t full_block = 0;    // its block index (always block - 1)
    uint32_t full_flushed = 0;  // its prefix already on the card
    uint32_t full_lines = 0;    // lines that ended in it, not on the card yet
    bool start_nl = true;       // the byte before ram[0] in the slot is '\n' (or ram[0] is byte 0)
    std::atomic<uint32_t> dropped{0};
    std::atomic<uint32_t> io_errors{0};
    std::atomic<bool> busy{false};

    // I/O back-off.
    time_t cur_now = 0;
    bool backoff = false;
    time_t fail_time = 0;
    bool need_revalidate = false;

    // Pre-clearing of tomorrow's slot.
    bool pc_known = false, pc_done = false;
    long pc_day = 0;
    unsigned pc_slot = 0;
    Extent pc_ext;
    uint32_t pc_pos = 0;       // sectors at and after pc_pos are zero

    // Opening a day step by step (open_step): an expired slot being cleared.
    bool op_active = false;
    long op_day = 0;
    uint32_t op_pos = 0;       // sectors at and after op_pos are zero

    // Clock-jump check.
    long ref_day = LONG_MIN;   // newest day in use (open, or found on the card)
    bool ref_scanned = false;
    bool pending = false;
    long pending_day = 0;
    time_t pending_since = 0;

    // End of the last closed day read (read_day_chunk is called many times per day).
    bool rc_valid = false;
    long rc_day = 0;
    Extent rc_ext;
    uint64_t rc_end = 0;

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
        // Padded with spaces to fill sector 0 exactly: the header sector is then written once
        // per day and never rewritten by a later flush (a torn rewrite cannot damage it).
        std::string h = std::string(HEADER_PREFIX) + date + " kind=" + k;
        h.resize(SECTOR - 1, ' ');
        h.push_back('\n');
        return h;
    }

    // Day of a slot header sector written by this log's kind, or LONG_MIN.
    long header_day(const uint8_t *s) const
    {
        const size_t pl = sizeof(HEADER_PREFIX) - 1;
        if (memcmp(s, HEADER_PREFIX, pl) != 0) {
            return LONG_MIN;
        }
        const char *p = (const char *)s + pl;
        unsigned v[3] = {0, 0, 0};
        const unsigned len[3] = {4, 2, 2};
        size_t at = 0;
        for (int f = 0; f < 3; f++) {
            for (unsigned i = 0; i < len[f]; i++, at++) {
                if (p[at] < '0' || p[at] > '9') {
                    return LONG_MIN;
                }
                v[f] = v[f] * 10 + (unsigned)(p[at] - '0');
            }
            if (f < 2 && p[at++] != '-') {
                return LONG_MIN;
            }
        }
        if (v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > 31) {
            return LONG_MIN;
        }
        long d = days_from_civil((long)v[0], v[1], v[2]);
        std::string h = make_header(d);
        if (h.size() > SECTOR || memcmp(s, h.data(), h.size()) != 0) {
            return LONG_MIN;
        }
        return d;
    }

    void drop_extent_cache()
    {
        if (extent_ok) {
            memset(extent_ok, 0, slot_count);
        }
    }

    bool get_extent(unsigned s, Extent &e, bool fresh)
    {
        if (s >= slot_count) {
            return false;
        }
        if (fresh) {
            extent_ok[s] = 0;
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

    // --- I/O failure handling ---------------------------------------------------------------

    bool io_blocked()
    {
        if (!backoff) {
            return false;
        }
        if (cur_now < fail_time ||
            (unsigned long long)(cur_now - fail_time) >= opt.retry_seconds) {
            backoff = false;   // allow one probe; a new failure starts a new back-off
            return false;
        }
        return true;
    }

    void io_failed()
    {
        io_errors++;
        backoff = true;
        fail_time = cur_now;
        drop_extent_cache();
        if (open) {
            need_revalidate = true;
        }
        pc_known = false;
        rc_valid = false;
        op_active = false;   // re-resolve before clearing more
    }

    // The open slot is gone (other file at that place, or another card): forget it.
    void lose_open()
    {
        dropped += unflushed_lines + full_lines;
        unflushed_lines = 0;
        drop_full();
        open = false;
        dirty = false;
        pending_newline = false;
        need_revalidate = false;
    }

    // Before writing after an I/O error or invalidate(): make sure ext still is the open
    // slot's file and still holds this day (or, before the first write, nothing).
    bool revalidate()
    {
        if (!need_revalidate) {
            return true;
        }
        Extent r;
        if (!resolver || !resolver->resolve(path(slot), r) || !r.dev || r.sector_count == 0) {
            io_failed();
            return false;
        }
        if (!same_extent(r, ext)) {
            lose_open();
            return false;
        }
        if (!ext.dev->read(ext.first_lba, sec, 1)) {
            io_failed();
            return false;
        }
        // Before the first write the header is still in RAM (block 0, maybe moved aside).
        uint32_t first_flushed = full_pending ? full_flushed : flushed;
        bool ok = memcmp(sec, hdr.data(), hdr.size()) == 0 ||
                  (ram_start() == 0 && first_flushed == 0 && all_zero(sec, SECTOR));
        if (!ok) {
            lose_open();
            return false;
        }
        extents[slot] = r;
        extent_ok[slot] = 1;
        need_revalidate = false;
        return true;
    }

    // --- writing ----------------------------------------------------------------------------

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

    // Forget a full block waiting for the tick task (RAM back to one block at ram).
    void drop_full()
    {
        full_pending = false;
        full_lines = 0;
        buf = ram;
    }

    // First slot byte held in RAM (the full block's start while one waits).
    uint64_t ram_start() const
    {
        return (uint64_t)(full_pending ? full_block : block) * bs;
    }

    void update_dirty(time_t now)
    {
        uint32_t end = fill > dirty_to ? fill : dirty_to;
        bool d = end > flushed || full_pending;
        if (d && !dirty) {
            dirty_since = now;
        }
        dirty = d;
    }

    // Write the full block that waits for the tick task (if any), then make the current block
    // the first one in RAM again. force: ignore the retry back-off.
    bool write_full(bool force)
    {
        if (!full_pending) {
            return true;
        }
        if (!force && io_blocked()) {
            return false;
        }
        if (!revalidate() || !full_pending) {
            return false;   // (lose_open() dropped it)
        }
        uint32_t s0 = full_flushed / SECTOR;
        if (spb > s0 && !ext.dev->write(ext.first_lba + full_block * spb + s0, ram + s0 * SECTOR, spb - s0)) {
            io_failed();
            return false;
        }
        start_nl = ram[bs - 1] == '\n';
        memmove(ram, ram + bs, bs);
        memset(ram + bs, 0, bs);
        full_pending = false;
        full_lines = 0;
        buf = ram;
        update_dirty(cur_now);
        return true;
    }

    // Move a full current block aside without writing it (deferred append(): no card I/O in
    // the logging task). Only when no other block waits and the slot has a next block.
    bool can_swap() const
    {
        return !full_pending && fill == bs && blen(block) == bs && (uint64_t)(block + 1) * bs < capacity;
    }

    void swap_full()
    {
        full_pending = true;
        full_block = block;
        full_flushed = flushed;
        full_lines = unflushed_lines;
        unflushed_lines = 0;
        block++;
        buf = ram + bs;
        memset(buf, 0, bs);
        fill = 0;
        flushed = 0;
        dirty_to = garbage_in_block(block);
    }

    // Write the sectors of the current block that changed since its last write (a full block
    // waiting in RAM first). force: ignore the retry back-off (explicit flush, destructor).
    bool flush_block(bool force)
    {
        if (!write_full(force)) {
            return false;
        }
        uint32_t end = fill > dirty_to ? fill : dirty_to;
        if (end <= flushed) {
            dirty = false;
            return true;
        }
        if (!force && io_blocked()) {
            return false;
        }
        if (!revalidate()) {
            return false;
        }
        uint32_t s0 = flushed / SECTOR;
        uint32_t s1 = (end + SECTOR - 1) / SECTOR;
        if (s1 > s0) {
            if (!ext.dev->write(ext.first_lba + block * spb + s0, buf + s0 * SECTOR, s1 - s0)) {
                io_failed();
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
        if (!flush_block(false)) {
            return false;
        }
        if ((uint64_t)(block + 1) * bs < capacity) {
            start_nl = fill > 0 && buf[fill - 1] == '\n';
            block++;
            fill = 0;
            flushed = 0;
            memset(buf, 0, bs);
            dirty_to = garbage_in_block(block);
        }
        return true;
    }

    // io false: no card I/O (deferred append()); a full block is only moved aside.
    bool put(char c, bool io)
    {
        if (!open) {
            return false;
        }
        if (fill >= blen(block)) {
            if (!io) {
                if (!can_swap()) {
                    return false;
                }
                swap_full();
            } else if (!advance() || !open || fill >= blen(block)) {
                return false;
            }
        }
        buf[fill++] = (uint8_t)c;
        return true;
    }

    void rollback(uint32_t start_block, uint32_t start_fill, time_t now)
    {
        if (full_pending && start_block == full_block && block == full_block + 1) {
            // The block was moved aside during this line (no I/O): move it back.
            block = full_block;
            flushed = full_flushed;
            unflushed_lines = full_lines;
            drop_full();
            memset(ram + bs, 0, bs);
            dirty_to = garbage_in_block(block);
            if (dirty_to <= flushed) {
                dirty_to = 0;
            }
        }
        if (block == start_block) {
            memset(buf + start_fill, 0, bs - start_fill);
            fill = start_fill;
        } else {
            // The head of the line is already on the card in an earlier block: end it there with
            // a marker, so it cannot be taken for a complete line.
            memset(buf, 0, bs);
            fill = 0;
            for (const char *p = TRUNC_MARK; *p && fill < blen(block); p++) {
                buf[fill++] = (uint8_t)*p;
            }
            pending_newline = false;
        }
        update_dirty(now);
    }

    bool read_block(uint32_t b)
    {
        uint32_t len = blen(b);
        memset(buf, 0, bs);
        if (!ext.dev->read(ext.first_lba + b * spb, buf, len / SECTOR)) {
            io_failed();
            return false;
        }
        return true;
    }

    // Same day as the header: find the end of the text and load the block holding it.
    bool find_end()
    {
        uint32_t z;
        if (!find_text_end(ext, sec, 1, z, chunk)) {
            io_failed();
            return false;
        }
        uint64_t pos = 0;
        bool found = false;
        uint32_t lower = z > MAX_LINE_SCAN_SECTORS ? z - MAX_LINE_SCAN_SECTORS : 0;
        if (!last_newline(ext, z, lower, chunk, READ_CHUNK_SECTORS, pos, found)) {
            io_failed();
            return false;
        }
        // Last non-zero byte of the text (sector z - 1 holds text by construction).
        uint64_t text_end = 0;
        if (z > 0) {
            if (!ext.dev->read(ext.first_lba + z - 1, sec, 1)) {
                io_failed();
                return false;
            }
            uint32_t i = SECTOR;
            while (i > 0 && sec[i - 1] == 0) {
                i--;
            }
            text_end = (uint64_t)(z - 1) * SECTOR + i;
        }
        // Bytes after the last '\n' are an unfinished line from a crash, overwritten by the next
        // write ("start writing at the last newline"). Only if they are one unbroken run,
        // though: a 0x00 among them means a hole (card fault) took the end of a real line, and
        // then nothing is overwritten.
        bool overwrite = found;
        nl_end = found ? pos : 0;
        if (!found) {
            // Readers stop after the last complete line while this unfinished one is open.
            bool f2 = false;
            uint64_t p2 = 0;
            if (!last_newline(ext, lower, 0, chunk, READ_CHUNK_SECTORS, p2, f2)) {
                io_failed();
                return false;
            }
            nl_end = f2 ? p2 : 0;
        }
        for (uint64_t s = pos / SECTOR; overwrite && pos < text_end && s * SECTOR < text_end; s++) {
            if (!ext.dev->read(ext.first_lba + (uint32_t)s, sec, 1)) {
                io_failed();
                return false;
            }
            uint64_t from = pos > s * SECTOR ? pos - s * SECTOR : 0;
            uint64_t to = text_end - s * SECTOR < SECTOR ? text_end - s * SECTOR : SECTOR;
            for (uint64_t i = from; i < to; i++) {
                if (sec[i] == 0) {
                    overwrite = false;
                    break;
                }
            }
        }
        pending_newline = false;
        garbage_end = 0;
        if (overwrite) {
            garbage_end = text_end;
        } else {
            // No '\n' in the scan window, or a hole in the unfinished line: keep every byte,
            // append right after the last one and end that line with "#TRUNC\n" first.
            pos = text_end;
            pending_newline = true;
        }
        block = (uint32_t)((pos >= capacity ? capacity - 1 : pos) / bs);
        drop_full();
        // Only used while nothing of this block is in RAM before pos (fill == 0).
        start_nl = !pending_newline;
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
        update_dirty(cur_now);
        unflushed_lines = 0;
        return true;
    }

    // Zero sectors [.., pos) backwards, at most budget sectors, down to sector 0. Sector 0 (the
    // header) is always written alone and last, so a torn write can never leave a zero header
    // in front of old text; inside a chunk a torn write leaves at most ZERO_SECTORS - 1 text
    // sectors behind zeros, which the end search treats as a hole.
    static bool clear_down(const Extent &e, uint32_t &pos, uint32_t budget)
    {
        while (pos > 1 && budget > 0) {
            uint32_t lo = pos - 1;
            lo -= lo % ZERO_SECTORS;
            if (lo < 1) {
                lo = 1;
            }
            if (pos - lo > budget) {
                lo = pos - budget;
            }
            if (!e.dev->write(e.first_lba + lo, s_zero, pos - lo)) {
                return false;
            }
            budget -= pos - lo;
            pos = lo;
        }
        if (pos == 1 && budget > 0) {
            if (!e.dev->write(e.first_lba, s_zero, 1)) {
                return false;
            }
            pos = 0;
        }
        return true;
    }

    void start_empty()
    {
        drop_full();
        start_nl = true;
        memset(buf, 0, bs);
        memcpy(buf, hdr.data(), hdr.size());
        block = 0;
        fill = (uint32_t)hdr.size();
        flushed = 0;
        dirty_to = 0;
        garbage_end = 0;
        pending_newline = false;
        dirty = false;
        unflushed_lines = 0;
        update_dirty(cur_now);
    }

    // Close the open day (writing its RAM block) before another one is opened.
    void close_open()
    {
        if (open && dirty && !flush_block(false)) {
            dropped += unflushed_lines + full_lines;
        }
        drop_full();
        open = false;
        dirty = false;
        pending_newline = false;
        garbage_end = 0;
        dirty_to = 0;
        unflushed_lines = 0;
        need_revalidate = false;
        rc_valid = false;
    }

    void finish_open(long d)
    {
        if (pc_known && pc_slot == slot) {
            pc_known = false;
        }
        op_active = false;
        open = true;
        day = d;
        if (ref_day == LONG_MIN || d > ref_day) {
            ref_day = d;
        }
    }

    // Open day d, clearing an expired slot at most budget sectors per call. Returns OPEN_READY
    // once d is open, OPEN_BUSY while clearing (call again with the same day), OPEN_FAILED on
    // an error. Starting (or switching to another day) closes the open day first.
    PreallocTextLog::OpenStatus open_day_step(long d, uint32_t budget)
    {
        if (!op_active || op_day != d) {
            op_active = false;
            close_open();
            // Always resolve afresh when opening a day (once per day): a cached extent could be
            // from another card, and opening may clear the slot.
            unsigned s = slot_of(d);
            Extent e;
            if (!get_extent(s, e, true)) {
                io_failed();
                return PreallocTextLog::OPEN_FAILED;
            }
            hdr = make_header(d);
            ext = e;
            slot = s;
            capacity = (uint64_t)e.sector_count * SECTOR;
            if (hdr.size() >= capacity || hdr.size() > SECTOR) {
                return PreallocTextLog::OPEN_FAILED;
            }
            if (!ext.dev->read(ext.first_lba, sec, 1)) {
                io_failed();
                return PreallocTextLog::OPEN_FAILED;
            }
            if (all_zero(sec, SECTOR)) {
                uint32_t z;
                if (!find_text_end(ext, sec, 0, z, chunk)) {
                    io_failed();
                    return PreallocTextLog::OPEN_FAILED;
                }
                if (z == 0) {
                    start_empty();
                } else {
                    // The header sector was lost (card fault) but text follows. Write the header
                    // into the zero sector and append after the existing text: nothing is
                    // overwritten, the old text just shows up under this day.
                    memset(sec, 0, SECTOR);
                    memcpy(sec, hdr.data(), hdr.size());
                    if (!ext.dev->write(ext.first_lba, sec, 1)) {
                        io_failed();
                        return PreallocTextLog::OPEN_FAILED;
                    }
                    if (!find_end()) {
                        return PreallocTextLog::OPEN_FAILED;
                    }
                }
                finish_open(d);
                return PreallocTextLog::OPEN_READY;
            }
            if (memcmp(sec, hdr.data(), hdr.size()) == 0) {
                if (!find_end()) {
                    return PreallocTextLog::OPEN_FAILED;
                }
                finish_open(d);
                return PreallocTextLog::OPEN_READY;
            }
            // Another day (or a damaged header) is in the slot: clear it (below, budgeted).
            uint32_t z;
            if (!find_text_end(ext, sec, 1, z, chunk)) {
                io_failed();
                return PreallocTextLog::OPEN_FAILED;
            }
            op_active = true;
            op_day = d;
            op_pos = z;
        }
        if (!clear_down(ext, op_pos, budget)) {
            io_failed();
            return PreallocTextLog::OPEN_FAILED;
        }
        if (op_pos > 0) {
            return PreallocTextLog::OPEN_BUSY;
        }
        start_empty();
        finish_open(d);
        return PreallocTextLog::OPEN_READY;
    }

    bool open_day(long d)
    {
        op_active = false;   // synchronous: start afresh and clear without a budget
        return open_day_step(d, UINT32_MAX) == PreallocTextLog::OPEN_READY;
    }

    // Newest day in any slot header (once per card), the reference for the clock-jump check.
    bool scan_ref()
    {
        long best = LONG_MIN;
        unsigned resolved = 0;
        for (unsigned s = 0; s < slot_count; s++) {
            Extent e;
            if (!get_extent(s, e, false)) {
                continue;   // a missing slot file cannot be opened anyway
            }
            resolved++;
            if (!e.dev->read(e.first_lba, sec, 1)) {
                io_failed();
                return false;
            }
            long h = header_day(sec);
            if (h != LONG_MIN && h > best) {
                best = h;
            }
        }
        if (resolved == 0) {
            io_failed();
            return false;
        }
        if (best != LONG_MIN && (ref_day == LONG_MIN || best > ref_day)) {
            ref_day = best;
        }
        ref_scanned = true;
        return true;
    }

    // Day to write a line of day d to. A day more than one day after the newest day in use, or
    // older than the retained window, is taken only once seen on appends jump_confirm_seconds
    // apart; until then the day already in use is kept.
    bool choose_day(long d, time_t now, long &target)
    {
        target = d;
        if (!open && !ref_scanned && (io_blocked() || !scan_ref())) {
            return false;
        }
        long ref = ref_day;
        if (open && (ref == LONG_MIN || day > ref)) {
            ref = day;
        }
        if (ref == LONG_MIN || opt.jump_confirm_seconds == 0) {
            pending = false;
            return true;
        }
        bool odd = d > ref + 1 || d < ref - (long)(slot_count - 1);
        if (!odd) {
            pending = false;
            return true;
        }
        if (!pending || pending_day != d || now < pending_since) {
            pending = true;
            pending_day = d;
            pending_since = now;
        } else if ((unsigned long long)(now - pending_since) >= opt.jump_confirm_seconds) {
            pending = false;
            ref_day = d;   // confirmed: the new date becomes the reference
            return true;
        }
        target = open ? day : ref;
        return true;
    }

    // A line of the day before the open day, at most MIDNIGHT_GRACE_SECONDS before the open
    // day's midnight: it goes into the open day instead of reopening yesterday.
    bool in_midnight_grace(long d, time_t now) const
    {
        return open && d == day - 1 &&
               PreallocTextLog::day_number(now + (time_t)PreallocTextLog::MIDNIGHT_GRACE_SECONDS) == day;
    }

    bool append(time_t now, const char *line, size_t n)
    {
        cur_now = now;
        long d = PreallocTextLog::day_number(now);
        if (d < MIN_VALID_DAY || !buf || slot_count == 0) {
            dropped++;
            return false;
        }
        if ((!open || d != day) && !in_midnight_grace(d, now)) {
            long target;
            if (!choose_day(d, now, target)) {
                dropped++;
                return false;
            }
            if (!open || target != day) {
                if (io_blocked() || !open_day(target)) {
                    dropped++;
                    return false;
                }
            }
        }
        return write_line(now, line, n, true) == PreallocTextLog::APPEND_OK;
    }

    // Deferred mode: no scan, resolve, open or clear here (see prealloc_text.h). io false
    // (append() from the logging task): no card I/O at all; APPEND_NEED_OPEN then also means
    // "both RAM blocks are full" (the tick task must write first).
    PreallocTextLog::AppendStatus append_now(time_t now, const char *line, size_t n, bool io)
    {
        cur_now = now;
        long d = PreallocTextLog::day_number(now);
        if (d < MIN_VALID_DAY || !buf || slot_count == 0) {
            dropped++;
            return PreallocTextLog::APPEND_DROPPED;
        }
        if (!open || need_revalidate) {
            return PreallocTextLog::APPEND_NEED_OPEN;
        }
        if (d != day && !in_midnight_grace(d, now)) {
            long target;
            // With a day open, choose_day() is pure bookkeeping (no I/O).
            if (!choose_day(d, now, target) || target != day) {
                return PreallocTextLog::APPEND_NEED_OPEN;
            }
        }
        return write_line(now, line, n, io);
    }

    PreallocTextLog::OpenStatus open_step(time_t now, uint32_t budget)
    {
        cur_now = now;
        long d = PreallocTextLog::day_number(now);
        if (d < MIN_VALID_DAY || !buf || slot_count == 0) {
            return PreallocTextLog::OPEN_FAILED;
        }
        if (open && need_revalidate) {
            if (io_blocked()) {
                return PreallocTextLog::OPEN_FAILED;
            }
            if (!revalidate() && open) {
                return PreallocTextLog::OPEN_FAILED;
            }
            // revalidate() either confirmed the open slot or forgot it (lose_open): go on.
        }
        if (open && (d == day || in_midnight_grace(d, now))) {
            return PreallocTextLog::OPEN_READY;
        }
        long target;
        if (!choose_day(d, now, target)) {
            return PreallocTextLog::OPEN_FAILED;
        }
        if (open && target == day) {
            return PreallocTextLog::OPEN_READY;
        }
        if (io_blocked()) {
            return PreallocTextLog::OPEN_FAILED;
        }
        return open_day_step(target, budget ? budget : 1);
    }

    // io false: RAM only (see append_now()); APPEND_NEED_OPEN when the line does not fit the
    // RAM that is free without writing.
    PreallocTextLog::AppendStatus write_line(time_t now, const char *line, size_t n, bool io)
    {
        if (n > 0 && line[n - 1] == '\n') {
            n--;
        }
        uint64_t pos = (uint64_t)block * bs + fill;
        uint64_t need = (uint64_t)n + 1 + (pending_newline ? sizeof(TRUNC_MARK) - 1 : 0);
        if (pos + need > capacity) {
            dropped++;
            return PreallocTextLog::APPEND_DROPPED;
        }
        if (!io) {
            uint64_t room = blen(block) - fill;
            if (!full_pending && blen(block) == bs && (uint64_t)(block + 1) * bs < capacity) {
                room += blen(block + 1);   // the current block can be moved aside once
            }
            if (need > room) {
                return PreallocTextLog::APPEND_NEED_OPEN;   // the tick task writes first
            }
        }
        const uint32_t start_block = block, start_fill = fill;
        bool ok = true;
        for (const char *p = TRUNC_MARK; ok && pending_newline && *p; p++) {
            ok = put(*p, io);   // ends the unfinished line found at resume
        }
        for (size_t i = 0; ok && i < n; i++) {
            char c = line[i];
            ok = put((c == '\0' || c == '\n') ? ' ' : c, io);
        }
        if (ok) {
            ok = put('\n', io);
        }
        if (!ok) {
            if (open) {
                rollback(start_block, start_fill, now);
            }
            dropped++;
            return PreallocTextLog::APPEND_DROPPED;
        }
        pending_newline = false;
        unflushed_lines++;
        update_dirty(now);
        if (fill == blen(block) && dirty) {
            if (io) {
                advance();   // write a full block at once; on failure it stays in RAM and dirty
            } else if (can_swap()) {
                swap_full();   // the tick task writes it
            }
        }
        return PreallocTextLog::APPEND_OK;
    }

    // Clear tomorrow's slot a bounded number of sectors per call, close to midnight.
    void preclear(time_t now)
    {
        if (!open || slot_count < 2 || opt.preclear_window_seconds == 0 ||
            opt.preclear_sectors_per_tick == 0) {
            return;
        }
        long nd = day + 1;
        unsigned ns = slot_of(nd);
        if (ns == slot) {
            return;
        }
        long today = PreallocTextLog::day_number(now);
        if (today < day) {
            return;
        }
        if (today == day) {
            struct tm tm;
            if (!localtime_r(&now, &tm)) {
                return;
            }
            long left = 86400L - (tm.tm_hour * 3600L + tm.tm_min * 60L + tm.tm_sec);
            if (left > (long)opt.preclear_window_seconds) {
                return;
            }
        }
        if (pc_known && pc_day == nd && pc_done) {
            return;
        }
        if (io_blocked()) {
            return;
        }
        if (!pc_known || pc_day != nd) {
            pc_known = false;
            Extent e;
            // A fresh resolve before clearing anything: the cache may be from another card.
            if (!get_extent(ns, e, true)) {
                io_failed();
                return;
            }
            if (!e.dev->read(e.first_lba, sec, 1)) {
                io_failed();
                return;
            }
            pc_day = nd;
            pc_slot = ns;
            pc_ext = e;
            pc_pos = 0;
            pc_done = true;
            if (!all_zero(sec, SECTOR)) {
                long h = header_day(sec);
                // Leave the slot if it already is tomorrow's, or holds a later day (the clock
                // went back): opening that day decides.
                if (h == LONG_MIN || h < nd) {
                    uint32_t z;
                    if (!find_text_end(e, sec, 1, z, chunk)) {
                        io_failed();
                        return;
                    }
                    pc_pos = z;
                    pc_done = false;
                    if (rc_valid && same_extent(rc_ext, e)) {
                        rc_valid = false;
                    }
                }
            }
            pc_known = true;
        }
        if (!pc_done) {
            if (!clear_down(pc_ext, pc_pos, opt.preclear_sectors_per_tick)) {
                io_failed();
                return;
            }
            if (pc_pos == 0) {
                pc_done = true;
            }
        }
    }

    // --- reading ----------------------------------------------------------------------------

    LoadStatus load_day(long d, Extent &e)
    {
        if (slot_count == 0 || !get_extent(slot_of(d), e, false)) {
            return LOAD_NONE;
        }
        std::string h = make_header(d);
        if (!e.dev->read(e.first_lba, sec, 1)) {
            io_failed();
            return LOAD_ERROR;
        }
        if (h.size() <= SECTOR && memcmp(sec, h.data(), h.size()) == 0) {
            return LOAD_OK;
        }
        return LOAD_NONE;
    }

    // Where a day's text ends (after its last complete line on the card, or the RAM end for the
    // day open for writing).
    LoadStatus day_end(long d, Extent &e, uint64_t &end, bool &live)
    {
        live = open && d == day;
        if (live) {
            e = ext;
            // While an unfinished line found at resume is still open (its "#TRUNC" comes with
            // the next append), readers stop after the last complete line before it.
            end = pending_newline ? nl_end : (uint64_t)block * bs + fill;
            return LOAD_OK;
        }
        LoadStatus st = load_day(d, e);
        if (st != LOAD_OK) {
            return st;
        }
        if (rc_valid && rc_day == d && same_extent(rc_ext, e)) {
            end = rc_end;
            return LOAD_OK;
        }
        uint32_t z;
        if (!find_text_end(e, sec, 1, z, chunk)) {
            io_failed();
            return LOAD_ERROR;
        }
        // After the last complete line (the header line ends in sector 0, so one is found).
        bool found = false;
        end = 0;
        if (!last_newline(e, z, 0, chunk, READ_CHUNK_SECTORS, end, found)) {
            io_failed();
            return LOAD_ERROR;
        }
        rc_valid = true;
        rc_day = d;
        rc_ext = e;
        rc_end = end;
        return LOAD_OK;
    }

    bool read_chunk(long d, uint64_t offset, char *outc, size_t out_max, size_t *out_len,
                    uint64_t *next_offset, bool *eof)
    {
        Extent e;
        uint64_t end;
        bool live;
        if (day_end(d, e, end, live) != LOAD_OK) {
            return false;
        }
        uint8_t *out = (uint8_t *)outc;
        uint64_t card_end = live ? ram_start() : end;
        uint64_t pos = offset;
        size_t n = 0;
        while (n < out_max && pos < end) {
            if (pos >= card_end) {
                uint64_t avail = end - pos;
                size_t take = avail < out_max - n ? (size_t)avail : out_max - n;
                n += copy_skip_nul(out + n, ram + (pos - card_end), take);
                pos += take;
                continue;
            }
            uint64_t lim = end < card_end ? end : card_end;
            uint32_t s = (uint32_t)(pos / SECTOR);
            uint32_t off = (uint32_t)(pos % SECTOR);
            if (off == 0 && out_max - n >= SECTOR && lim - pos >= SECTOR) {
                uint64_t k = (out_max - n) / SECTOR;
                if ((lim - pos) / SECTOR < k) {
                    k = (lim - pos) / SECTOR;
                }
                if (k > READ_CHUNK_SECTORS) {
                    k = READ_CHUNK_SECTORS;
                }
                if (!e.dev->read(e.first_lba + s, out + n, (uint32_t)k)) {
                    io_failed();
                    return false;
                }
                n += copy_skip_nul(out + n, out + n, (size_t)k * SECTOR);
                pos += k * SECTOR;
            } else {
                if (!e.dev->read(e.first_lba + s, sec, 1)) {
                    io_failed();
                    return false;
                }
                uint64_t avail = SECTOR - off;
                if (lim - pos < avail) {
                    avail = lim - pos;
                }
                size_t take = avail < out_max - n ? (size_t)avail : out_max - n;
                n += copy_skip_nul(out + n, sec + off, take);
                pos += take;
            }
        }
        *out_len = n;
        *next_offset = pos;
        *eof = pos >= end;
        return true;
    }

    PreallocTextLog::FindResult find_last(long d, LineMatch match, void *ctx, std::string &out)
    {
        Extent e;
        uint64_t end;
        bool live;
        LoadStatus st = day_end(d, e, end, live);
        if (st != LOAD_OK) {
            return st == LOAD_NONE ? FIND_NONE : FIND_ERROR;
        }
        SectorReader rd;
        rd.e = &e;
        rd.data = chunk;
        rd.cap = READ_CHUNK_SECTORS;
        if (live) {
            rd.ram = ram;
            rd.ram_start = ram_start();
            rd.ram_len = (uint64_t)block * bs + fill - rd.ram_start;
        }
        // Step back over an unfinished line to just after the last '\n'.
        uint64_t p = end;
        while (p > 0) {
            uint8_t c;
            if (!rd.byte_at(p - 1, c)) {
                io_failed();
                return FIND_ERROR;
            }
            if (c == '\n') {
                break;
            }
            p--;
        }
        std::string line;
        line.reserve(MAX_MATCH_LINE);
        while (p > 0) {
            // [q, p - 1) is a line; p - 1 holds its '\n'. NUL bytes (holes) are skipped.
            uint64_t q = p - 1;
            bool too_long = false;
            line.clear();
            while (q > 0) {
                uint8_t c;
                if (!rd.byte_at(q - 1, c)) {
                    io_failed();
                    return FIND_ERROR;
                }
                if (c == '\n') {
                    break;
                }
                if (c != 0) {
                    if (line.size() < MAX_MATCH_LINE) {
                        line.push_back((char)c);
                    } else {
                        too_long = true;
                    }
                }
                q--;
            }
            if (q == 0) {
                return FIND_NONE;   // reached the header line
            }
            if (!too_long) {
                std::string fwd(line.rbegin(), line.rend());
                if (match(fwd.data(), fwd.size(), ctx)) {
                    out.swap(fwd);
                    return FIND_FOUND;
                }
            }
            p = q;
        }
        return FIND_NONE;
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
    m.bs = (block_size >= SECTOR && block_size <= MAX_BLOCK && block_size % SECTOR == 0)
               ? block_size
               : 4096;
    m.spb = m.bs / SECTOR;
    m.flush_seconds = flush_seconds;
    // A bad manifest must not crash-loop the device: too many slots disables the log.
    unsigned n = slot_count <= MAX_SLOTS ? slot_count : 0;
    if (n) {
        // The slot tables (12 + 1 bytes a slot, ~5.2 KiB at 400 slots) in one PSRAM block
        // (storage_alloc.h), extents first, then extent_ok; freed with the one pointer.
        static_assert(std::is_trivially_destructible<Extent>::value, "freed without destructors");
        const size_t ext_bytes = (size_t)n * sizeof(Extent);
        void *tables = storage_big_alloc(ext_bytes + n);
        if (tables) {
            m.extents = static_cast<Extent *>(tables);
            for (unsigned i = 0; i < n; i++) {
                new (&m.extents[i]) Extent();
            }
            m.extent_ok = static_cast<uint8_t *>(tables) + ext_bytes;
        }
        m.mem = static_cast<uint8_t *>(storage_big_alloc(2 * m.bs + (1 + READ_CHUNK_SECTORS) * SECTOR));
        if (!m.extents || !m.extent_ok || !m.mem) {
            n = 0;
        }
    }
    if (n) {
        memset(m.extent_ok, 0, n);
        memset(m.mem, 0, 2 * m.bs + (1 + READ_CHUNK_SECTORS) * SECTOR);
        m.ram = m.mem;
        m.buf = m.ram;
        m.sec = m.mem + 2 * m.bs;
        m.chunk = m.sec + SECTOR;
    }
    m.slot_count = n;
}

PreallocTextLog::~PreallocTextLog()
{
    if (!impl_) {
        return;
    }
    Impl &m = *impl_;
    {
        BusyGuard guard(m.busy);
        if (guard.ok && m.open && (m.dirty || m.full_pending)) {
            m.flush_block(true);
        }
    }
    storage_big_free(m.extents);   // extent_ok lives in the same block (trivially destructible)
    storage_big_free(m.mem);
    delete impl_;
}

void PreallocTextLog::set_options(const PreallocTextOptions &opts)
{
    if (!impl_) {
        return;
    }
    BusyGuard guard(impl_->busy);
    if (guard.ok) {
        impl_->opt = opts;
    }
}

bool PreallocTextLog::append(time_t now, const std::string &line)
{
    return append(now, line.data(), line.size());
}

bool PreallocTextLog::append(time_t now, const char *line, size_t len)
{
    if (!impl_) {
        return false;
    }
    Impl &m = *impl_;
    BusyGuard guard(m.busy);
    if (!guard.ok || (!line && len)) {
        m.dropped++;
        return false;
    }
    if (!m.stager) {
        return m.append(now, line, len);
    }
    // Deferred mode: keep the order of staged lines, and leave all card I/O to the tick task
    // (open_step(), append_now(), tick()): RAM only here.
    if (!m.stager->pending()) {
        AppendStatus st = m.append_now(now, line, len, false);
        if (st != APPEND_NEED_OPEN) {
            return st == APPEND_OK;
        }
    }
    if (m.slot_count == 0 || !m.stager->stage(now, line, len)) {
        m.dropped++;
        return false;
    }
    return true;
}

void PreallocTextLog::set_stager(LineStager *stager)
{
    if (!impl_) {
        return;
    }
    BusyGuard guard(impl_->busy);
    if (guard.ok) {
        impl_->stager = stager;
    }
}

PreallocTextLog::AppendStatus PreallocTextLog::append_now(time_t now, const char *line, size_t len)
{
    if (!impl_) {
        return APPEND_DROPPED;
    }
    BusyGuard guard(impl_->busy);
    if (!guard.ok || (!line && len)) {
        impl_->dropped++;
        return APPEND_DROPPED;
    }
    return impl_->append_now(now, line, len, true);
}

PreallocTextLog::OpenStatus PreallocTextLog::open_step(time_t now, uint32_t clear_budget)
{
    if (!impl_) {
        return OPEN_FAILED;
    }
    BusyGuard guard(impl_->busy);
    if (!guard.ok) {
        return OPEN_FAILED;
    }
    return impl_->open_step(now, clear_budget);
}

bool PreallocTextLog::unflushed(long *day, uint64_t *pos, const uint8_t **data, size_t *len,
                                bool *line_start) const
{
    if (!impl_ || !impl_->open || !impl_->buf) {
        return false;
    }
    const Impl &m = *impl_;
    // Offset in ram of the first byte not on the card. RAM is contiguous: a full block waiting
    // for the tick task is ram[0, bs), the current block follows it.
    uint32_t from = m.full_pending ? m.full_flushed : (m.flushed < m.fill ? m.flushed : m.fill);
    uint32_t end = (uint32_t)((uint64_t)m.block * m.bs + m.fill - m.ram_start());
    if (day) {
        *day = m.day;
    }
    if (pos) {
        *pos = m.ram_start() + from;
    }
    if (data) {
        *data = m.ram + from;
    }
    if (len) {
        *len = end - from;
    }
    if (line_start) {
        *line_start = from > 0 ? m.ram[from - 1] == '\n' : m.start_nl;
    }
    return true;
}

bool PreallocTextLog::dirty() const
{
    return impl_ && impl_->open && (impl_->dirty || impl_->full_pending);
}

bool PreallocTextLog::block_pending() const
{
    return impl_ && impl_->open && impl_->full_pending;
}

bool PreallocTextLog::flush()
{
    if (!impl_) {
        return false;
    }
    BusyGuard guard(impl_->busy);
    if (!guard.ok) {
        return false;
    }
    if (!impl_->open) {
        return true;
    }
    return impl_->flush_block(true);
}

void PreallocTextLog::tick(time_t now)
{
    if (!impl_) {
        return;
    }
    Impl &m = *impl_;
    BusyGuard guard(m.busy);
    if (!guard.ok || m.slot_count == 0) {
        return;
    }
    m.cur_now = now;
    if (m.open && m.full_pending) {
        m.write_full(false);   // a block deferred append() filled: write it now
    }
    if (m.open && m.dirty &&
        (now < m.dirty_since || (unsigned long long)(now - m.dirty_since) >= m.flush_seconds)) {
        m.flush_block(false);
    }
    m.preclear(now);
}

uint32_t PreallocTextLog::dropped() const
{
    return impl_ ? impl_->dropped.load() : 0;
}

uint32_t PreallocTextLog::io_errors() const
{
    return impl_ ? impl_->io_errors.load() : 0;
}

unsigned PreallocTextLog::slot_count() const
{
    return impl_ ? impl_->slot_count : 0;
}

std::string PreallocTextLog::slot_path(unsigned slot) const
{
    return impl_ ? impl_->path(slot) : std::string();
}

long PreallocTextLog::current_day() const
{
    return impl_ && impl_->open ? impl_->day : LONG_MIN;
}

long PreallocTextLog::day_number(time_t t)
{
    struct tm tm;
    if (!localtime_r(&t, &tm)) {
        return LONG_MIN;
    }
    return days_from_civil((long)tm.tm_year + 1900, (unsigned)tm.tm_mon + 1, (unsigned)tm.tm_mday);
}

bool PreallocTextLog::read_day_chunk(long day, uint64_t offset, char *buf, size_t buf_len,
                                     size_t *out_len, uint64_t *next_offset, bool *eof)
{
    if (out_len) {
        *out_len = 0;
    }
    if (next_offset) {
        *next_offset = offset;
    }
    if (eof) {
        *eof = false;
    }
    if (!impl_ || !out_len || !next_offset || !eof || (!buf && buf_len)) {
        return false;
    }
    BusyGuard guard(impl_->busy);
    if (!guard.ok || impl_->slot_count == 0) {
        return false;
    }
    return impl_->read_chunk(day, offset, buf, buf_len, out_len, next_offset, eof);
}

bool PreallocTextLog::read_day(long day, std::string &out, size_t max_bytes)
{
    out.clear();
    if (!impl_) {
        return false;
    }
    BusyGuard guard(impl_->busy);
    if (!guard.ok || impl_->slot_count == 0) {
        return false;
    }
    if (max_bytes > READ_DAY_MAX) {
        max_bytes = READ_DAY_MAX;
    }
    out.resize(max_bytes + 1);   // + 1: never pass an empty buffer
    size_t got = 0;
    uint64_t off = 0;
    bool eof = false;
    while (got < max_bytes && !eof) {
        size_t n = 0;
        if (!impl_->read_chunk(day, off, &out[got], max_bytes - got, &n, &off, &eof)) {
            out.clear();
            return false;
        }
        got += n;
    }
    if (max_bytes == 0) {
        // Still tell "slot holds this day" from "it does not".
        size_t n;
        if (!impl_->read_chunk(day, 0, &out[0], 0, &n, &off, &eof)) {
            out.clear();
            return false;
        }
    }
    out.resize(got);
    size_t nl = out.rfind('\n');
    out.resize(nl == std::string::npos ? 0 : nl + 1);
    return true;
}

PreallocTextLog::FindResult PreallocTextLog::find_last_status(long day, LineMatch match,
                                                              void *ctx, std::string &out)
{
    out.clear();
    if (!impl_ || !match) {
        return FIND_ERROR;
    }
    BusyGuard guard(impl_->busy);
    if (!guard.ok) {
        return FIND_ERROR;
    }
    if (impl_->slot_count == 0) {
        return FIND_NONE;
    }
    return impl_->find_last(day, match, ctx, out);
}

bool PreallocTextLog::find_last(long day, LineMatch match, void *ctx, std::string &out)
{
    return find_last_status(day, match, ctx, out) == FIND_FOUND;
}

PreallocTextLog::FindResult PreallocTextLog::day_text_end(long day, uint64_t *end)
{
    if (!impl_ || !end) {
        return FIND_ERROR;
    }
    BusyGuard guard(impl_->busy);
    if (!guard.ok) {
        return FIND_ERROR;
    }
    if (impl_->slot_count == 0) {
        return FIND_NONE;
    }
    Extent e;
    uint64_t z = 0;
    bool live = false;
    LoadStatus st = impl_->day_end(day, e, z, live);
    if (st == LOAD_OK) {
        *end = z;
        return FIND_FOUND;
    }
    return st == LOAD_NONE ? FIND_NONE : FIND_ERROR;
}

PreallocTextLog::FindResult PreallocTextLog::slot_day(unsigned slot, long *day)
{
    if (!impl_ || !day) {
        return FIND_ERROR;
    }
    *day = LONG_MIN;
    Impl &m = *impl_;
    BusyGuard guard(m.busy);
    if (!guard.ok) {
        return FIND_ERROR;
    }
    if (slot >= m.slot_count) {
        return FIND_NONE;
    }
    if (m.open && m.slot == slot) {
        *day = m.day;
        return FIND_FOUND;
    }
    Extent e;
    if (!m.get_extent(slot, e, false)) {
        return FIND_NONE;   // missing slot file
    }
    if (!e.dev->read(e.first_lba, m.sec, 1)) {
        m.io_failed();
        return FIND_ERROR;
    }
    long h = m.header_day(m.sec);
    if (h == LONG_MIN) {
        return FIND_NONE;
    }
    *day = h;
    return FIND_FOUND;
}

bool PreallocTextLog::last_line(time_t now, std::string &out)
{
    return find_last(day_number(now), match_any, nullptr, out);
}

void PreallocTextLog::invalidate()
{
    if (!impl_) {
        return;
    }
    Impl &m = *impl_;
    BusyGuard guard(m.busy);
    if (!guard.ok) {
        return;
    }
    m.drop_extent_cache();
    m.need_revalidate = m.open;
    m.pc_known = false;
    m.rc_valid = false;
    m.ref_scanned = false;
    m.op_active = false;
}

void PreallocTextLog::reset()
{
    if (!impl_) {
        return;
    }
    Impl &m = *impl_;
    BusyGuard guard(m.busy);
    if (!guard.ok) {
        return;
    }
    m.open = false;
    m.dirty = false;
    m.pending_newline = false;
    m.drop_full();
    m.fill = m.flushed = m.dirty_to = 0;
    m.garbage_end = 0;
    m.unflushed_lines = 0;
    m.need_revalidate = false;
    m.backoff = false;
    m.pc_known = false;
    m.rc_valid = false;
    m.ref_scanned = false;
    m.pending = false;
    m.op_active = false;
    m.drop_extent_cache();
}
