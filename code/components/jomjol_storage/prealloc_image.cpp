// Images in preallocated fixed-size slot files. See STORAGE_DESIGN.md ("Partition 3: images").
// Each JPEG is written once from the start of its slot in whole sectors, followed in the same
// write order by a 20-byte trailer at the end of the last sector written; the rest of that sector
// is 0x00. Whatever follows in the slot is left untouched ("extra garbage").
#include "prealloc_image.h"

#include <climits>
#include <cstdio>
#include <cstring>

#include "fmt_int64.h"

namespace {

const uint32_t SECTOR = 512;
const uint32_t IO_CHUNK_SECTORS = 32;         // 16 KiB per read/write call
const unsigned MAX_BEGIN_ERRORS = 3;
const char TRAILER_MAGIC[4] = {'A', 'I', 'M', 'G'};
const char TRUNC_SUFFIX[] = "#TRUNC";

struct CrcTable {
    uint32_t t[256];
    constexpr CrcTable() : t()
    {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) {
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            }
            t[i] = c;
        }
    }
};
constexpr CrcTable kCrc;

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

void put_le(uint8_t *p, uint64_t v, int n)
{
    for (int i = 0; i < n; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

uint64_t get_le(const uint8_t *p, int n)
{
    uint64_t v = 0;
    for (int i = n; i-- > 0;) {
        v = (v << 8) | p[i];
    }
    return v;
}

bool parse_u64(const char *p, size_t n, unsigned long long max, unsigned long long &v)
{
    if (n == 0 || n > 20) {
        return false;
    }
    v = 0;
    for (size_t i = 0; i < n; i++) {
        if (p[i] < '0' || p[i] > '9') {
            return false;
        }
        unsigned d = (unsigned)(p[i] - '0');
        if (v > (max - d) / 10) {
            return false;
        }
        v = v * 10 + d;
    }
    return true;
}

struct MatchCtx {
    const std::string *kind;
    uint32_t slot_count;
    uint32_t slot;
};

bool match_kind(const char *line, size_t len, void *ctx)
{
    MatchCtx *c = (MatchCtx *)ctx;
    std::string kind;
    uint32_t slot;
    if (!PreallocImageStore::parse_index_line(line, len, &kind, &slot, nullptr, nullptr)) {
        return false;
    }
    if (kind != *c->kind || slot >= c->slot_count) {
        return false;
    }
    c->slot = slot;
    return true;
}

void sanitize_field(std::string &s)
{
    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (c == ',' || c == '\n' || c == '\r' || c == '\0') {
            s[i] = '_';
        }
    }
}

bool is_jpeg(const uint8_t *p, size_t len)
{
    return len >= 4 && p[0] == 0xFF && p[1] == 0xD8 && p[len - 2] == 0xFF && p[len - 1] == 0xD9;
}

}  // namespace

uint32_t PreallocImageStore::crc32(const uint8_t *data, size_t len, uint32_t crc)
{
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc = kCrc.t[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
    }
    return ~crc;
}

PreallocImageStore::PreallocImageStore(ExtentResolver *resolver, const std::string &root,
                                       const std::string &kind, uint32_t slot_count,
                                       uint32_t slot_bytes, PreallocTextLog *index,
                                       const std::string &dir)
    : resolver_(resolver), root_(root), kind_(kind), slot_count_(slot_count),
      slot_bytes_(slot_bytes), index_(index), dir_(dir.empty() ? kind : dir)
{
    sanitize_field(kind_);
    // A bad manifest disables the store (no clamping: that would change the slot mapping).
    if (slot_count_ > MAX_SLOTS || slot_bytes_ > MAX_SLOT_BYTES || slot_bytes_ < MIN_SLOT_BYTES) {
        slot_count_ = 0;
        slot_bytes_ = 0;
    }
}

bool PreallocImageStore::parse_index_line(const char *line, size_t len, std::string *kind,
                                          uint32_t *slot, uint32_t *length, long long *unix_time)
{
    // <unix_time>,<kind>,<slot>,<length>,<name>
    const size_t tl = sizeof(TRUNC_SUFFIX) - 1;
    if (len >= tl && memcmp(line + len - tl, TRUNC_SUFFIX, tl) == 0) {
        return false;   // the line was cut short by a write failure
    }
    size_t comma[4];
    size_t found = 0;
    for (size_t i = 0; i < len && found < 4; i++) {
        if (line[i] == ',') {
            comma[found++] = i;
        }
    }
    if (found < 4) {
        return false;
    }
    unsigned long long t, s, l;
    if (!parse_u64(line, comma[0], 0x7fffffffffffffffULL, t) ||
        !parse_u64(line + comma[1] + 1, comma[2] - comma[1] - 1, 0xffffffffULL, s) ||
        !parse_u64(line + comma[2] + 1, comma[3] - comma[2] - 1, 0xffffffffULL, l)) {
        return false;
    }
    if (comma[1] == comma[0] + 1) {
        return false;   // empty kind
    }
    if (kind) {
        kind->assign(line + comma[0] + 1, comma[1] - comma[0] - 1);
    }
    if (slot) {
        *slot = (uint32_t)s;
    }
    if (length) {
        *length = (uint32_t)l;
    }
    if (unix_time) {
        *unix_time = (long long)t;
    }
    return true;
}

bool PreallocImageStore::begin(time_t now)
{
    BusyGuard guard(busy_);
    if (!guard.ok) {
        return false;
    }
    return begin_locked(now);
}

PreallocImageStore::BeginStatus PreallocImageStore::begin_step(time_t now)
{
    BusyGuard guard(busy_);
    if (!guard.ok) {
        return BEGIN_NOT_READY;
    }
    return begin_step_locked(now);
}

bool PreallocImageStore::begin_locked(time_t now)
{
    begin_active_ = false;   // a whole begin() starts afresh
    BeginStatus st;
    do {
        st = begin_step_locked(now);
    } while (st == BEGIN_MORE);
    return st == BEGIN_DONE && begin_found_;
}

PreallocImageStore::BeginStatus PreallocImageStore::begin_step_locked(time_t now)
{
    if (!PreallocTextLog::clock_valid(now)) {
        return BEGIN_NOT_READY;   // images and index days need a set clock; call again after sync
    }
    unsigned days = index_ ? index_->slot_count() : 0;
    if (slot_count_ == 0 || days == 0) {
        next_slot_ = 0;
        started_ = slot_count_ != 0;
        begin_found_ = false;
        begin_active_ = false;
        return started_ ? BEGIN_DONE : BEGIN_NOT_READY;
    }
    if (!begin_active_) {
        begin_active_ = true;
        begin_today_ = PreallocTextLog::day_number(now);
        begin_back_ = 0;
        begin_error_ = false;
    }
    MatchCtx ctx = {&kind_, slot_count_, 0};
    std::string line;
    bool found = false;
    switch (index_->find_last_status(begin_today_ - (long)begin_back_, match_kind, &ctx, line)) {
    case PreallocTextLog::FIND_FOUND:
        found = true;
        break;
    case PreallocTextLog::FIND_ERROR:
        begin_error_ = true;   // a newer line may be in that day: keep looking, but do not trust
        break;
    default:
        break;
    }
    begin_back_++;
    if (!found && begin_back_ < days) {
        return BEGIN_MORE;
    }
    begin_active_ = false;
    // A found line is the newest of this kind only if no newer day failed to read (and with
    // nothing found, a day that failed may hold one): retry; after MAX_BEGIN_ERRORS rounds go
    // with what was found.
    if (begin_error_ && ++begin_errors_ < MAX_BEGIN_ERRORS) {
        return BEGIN_NOT_READY;
    }
    begin_errors_ = 0;
    begin_found_ = found;
    next_slot_ = found ? (ctx.slot + 1) % slot_count_ : 0;
    started_ = true;
    return BEGIN_DONE;
}

std::string PreallocImageStore::slot_path(uint32_t slot) const
{
    char name[32];
    snprintf(name, sizeof(name), "/%03u/%06u.jpg", (unsigned)(slot / 1000), (unsigned)slot);
    return root_ + "/" + dir_ + name;
}

bool PreallocImageStore::check_jpeg(const uint8_t *jpeg, size_t len) const
{
    return slot_count_ != 0 && jpeg && len <= max_image_bytes() && is_jpeg(jpeg, len);
}

bool PreallocImageStore::save(time_t now, const std::string &name, const uint8_t *jpeg,
                              size_t len, uint32_t *slot_out)
{
    BusyGuard guard(busy_);
    if (!guard.ok) {
        return false;
    }
    if (!resolver_ || !check_jpeg(jpeg, len)) {
        return false;
    }
    if (!PreallocTextLog::clock_valid(now)) {
        return false;
    }
    if (!started_) {
        begin_locked(now);
        if (!started_) {
            return false;
        }
    }
    uint32_t slot = next_slot_ % slot_count_;
    Extent e;
    if (!slot_extent(slot, e) && !resolve_slot(slot, e)) {
        return false;
    }
    next_slot_ = (slot + 1) % slot_count_;
    if (slot_out) {
        *slot_out = slot;
    }
    return write_locked(now, slot, e, name, jpeg, len);
}

bool PreallocImageStore::reserve(time_t now, const uint8_t *jpeg, size_t len, uint32_t *slot)
{
    BusyGuard guard(busy_);
    if (!guard.ok || !slot || !check_jpeg(jpeg, len) || !PreallocTextLog::clock_valid(now) ||
        !started_) {
        return false;
    }
    *slot = next_slot_ % slot_count_;
    next_slot_ = (*slot + 1) % slot_count_;
    return true;
}

bool PreallocImageStore::write_reserved(time_t now, uint32_t slot, const Extent &e,
                                        const std::string &name, const uint8_t *jpeg, size_t len)
{
    BusyGuard guard(busy_);
    if (!guard.ok || slot >= slot_count_ || !check_jpeg(jpeg, len) ||
        !PreallocTextLog::clock_valid(now)) {
        return false;
    }
    return write_locked(now, slot, e, name, jpeg, len);
}

bool PreallocImageStore::resolve_slot(uint32_t slot, Extent &e) const
{
    return resolver_ && slot < slot_count_ && resolver_->resolve(slot_path(slot), e) && e.dev;
}

bool PreallocImageStore::slot_extent(uint32_t slot, Extent &e) const
{
    if (!layout_known_ || slot >= slot_count_) {
        return false;
    }
    uint32_t rel = slot >= verify_from_ ? slot - verify_from_ : slot + slot_count_ - verify_from_;
    if (rel >= verified_) {
        return false;
    }
    e.dev = layout_.dev;
    e.first_lba = layout_.first_lba + slot * layout_.stride;   // probe_layout() checked the range
    e.sector_count = slot_sectors();
    return true;
}

bool PreallocImageStore::write_locked(time_t now, uint32_t slot, const Extent &e,
                                      const std::string &name, const uint8_t *jpeg, size_t len)
{
    if (!e.dev) {
        return false;
    }
    const uint32_t sectors = (uint32_t)((len + TRAILER_BYTES + SECTOR - 1) / SECTOR);
    if (sectors > e.sector_count) {
        return false;   // slot file smaller than the manifest says
    }
    const uint32_t full = (uint32_t)(len / SECTOR);
    for (uint32_t s = 0; s < full;) {
        uint32_t n = full - s < IO_CHUNK_SECTORS ? full - s : IO_CHUNK_SECTORS;
        if (!e.dev->write(e.first_lba + s, jpeg + (size_t)s * SECTOR, n)) {
            layout_known_ = false;   // re-probe before computing extents again
            return false;
        }
        s += n;
    }
    // The JPEG's last partial sector and the trailer (last 20 bytes of the last sector).
    uint8_t tail[SECTOR];
    for (uint32_t s = full; s < sectors; s++) {
        memset(tail, 0, sizeof(tail));
        size_t at = (size_t)s * SECTOR;
        if (at < len) {
            size_t n = len - at < SECTOR ? len - at : SECTOR;
            memcpy(tail, jpeg + at, n);
        }
        if (s == sectors - 1) {
            uint8_t *t = tail + SECTOR - TRAILER_BYTES;
            memcpy(t, TRAILER_MAGIC, 4);
            put_le(t + 4, (uint64_t)len, 4);
            put_le(t + 8, (uint64_t)(int64_t)now, 8);
            put_le(t + 16, crc32(jpeg, len), 4);
        }
        if (!e.dev->write(e.first_lba + s, tail, 1)) {
            layout_known_ = false;
            return false;
        }
    }
    if (!index_) {
        return true;
    }
    std::string n = name;
    sanitize_field(n);
    // fmt_int64.h: "%lld" printed "ld" with the ROM printf, so index lines written by earlier
    // builds of this fork start with "ld," and are skipped by parse_index_line().
    char head[FMT_INT64_LEN + 1];
    fmt_i64(head, (int64_t)now);
    strcat(head, ",");
    char nums[32];
    snprintf(nums, sizeof(nums), ",%u,%u,", (unsigned)slot, (unsigned)len);
    return index_->append(now, std::string(head) + kind_ + nums + n);
}

// ---- computed layout ---------------------------------------------------------------------

bool PreallocImageStore::layout_matches(const Layout &l, uint32_t slot, const Extent &e) const
{
    return e.dev == l.dev && e.sector_count >= slot_sectors() &&
           (uint64_t)e.first_lba == (uint64_t)l.first_lba + (uint64_t)slot * l.stride;
}

bool PreallocImageStore::probe_layout(Layout &out) const
{
    if (!resolver_ || slot_count_ == 0) {
        return false;
    }
    Extent e0;
    if (!resolve_slot(0, e0) || e0.sector_count < slot_sectors()) {
        return false;
    }
    Layout l;
    l.dev = e0.dev;
    l.first_lba = e0.first_lba;
    l.stride = slot_sectors();
    if (slot_count_ > 1) {
        Extent e1;
        if (!resolve_slot(1, e1) || e1.dev != e0.dev || e1.first_lba <= e0.first_lba ||
            e1.first_lba - e0.first_lba < slot_sectors()) {
            return false;
        }
        l.stride = e1.first_lba - e0.first_lba;
    }
    // The last slot's sectors must stay in 32-bit LBAs (slot_extent() computes in 32 bits).
    const uint64_t last_end = (uint64_t)l.first_lba + (uint64_t)(slot_count_ - 1) * l.stride + slot_sectors();
    if (last_end > 0xffffffffULL) {
        return false;
    }
    const uint32_t samples[3] = {1, slot_count_ / 2, slot_count_ - 1};
    for (uint32_t s : samples) {
        if (s == 0 || s >= slot_count_) {
            continue;
        }
        Extent e;
        if (!resolve_slot(s, e) || !layout_matches(l, s, e)) {
            return false;
        }
    }
    out = l;
    return true;
}

PreallocImageStore::ProbeResult PreallocImageStore::probe_range_status(const Layout &l, uint32_t first,
                                                                       uint32_t count) const
{
    if (slot_count_ == 0 || !resolver_) {
        return PROBE_MISMATCH;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t s = (uint32_t)(((uint64_t)first + i) % slot_count_);
        Extent e;
        ExtentResolver::Status st = resolver_->resolve_status(slot_path(s), e);
        if (st == ExtentResolver::RESOLVE_ERROR) {
            return PROBE_ERROR;   // card busy or I/O error: says nothing about the layout
        }
        if (st != ExtentResolver::RESOLVE_OK || !e.dev || !layout_matches(l, s, e)) {
            return PROBE_MISMATCH;
        }
    }
    return PROBE_MATCH;
}

void PreallocImageStore::set_layout(const Layout &l)
{
    if (layout_failed_ || slot_count_ == 0 || !l.dev || l.stride < slot_sectors()) {
        return;
    }
    layout_ = l;
    layout_known_ = true;
    verify_from_ = next_slot_ % slot_count_;
    verified_ = 0;
}

bool PreallocImageStore::verify_range(Layout &l, uint32_t &first, uint32_t &count, uint32_t max) const
{
    if (!layout_known_ || verified_ >= slot_count_ || max == 0) {
        return false;
    }
    l = layout_;
    first = (uint32_t)(((uint64_t)verify_from_ + verified_) % slot_count_);
    count = slot_count_ - verified_ < max ? slot_count_ - verified_ : max;
    return true;
}

void PreallocImageStore::verify_done(const Layout &l, uint32_t first, uint32_t count, ProbeResult r)
{
    if (!layout_known_ || l.dev != layout_.dev || l.first_lba != layout_.first_lba ||
        l.stride != layout_.stride ||
        first != (uint32_t)(((uint64_t)verify_from_ + verified_) % slot_count_)) {
        return;   // the layout was dropped or set again meanwhile
    }
    if (r == PROBE_ERROR) {
        return;   // nothing learnt: the window stays, verify_range() offers the range again
    }
    if (r != PROBE_MATCH) {
        layout_known_ = false;
        layout_failed_ = true;   // not laid out as the prep tool does: resolve every slot
        return;
    }
    verified_ = verified_ + count > slot_count_ ? slot_count_ : verified_ + count;
}

void PreallocImageStore::drop_layout()
{
    layout_known_ = false;
}

bool PreallocImageStore::read(uint32_t slot, size_t len, std::vector<uint8_t> &out,
                              long long unix_time)
{
    out.clear();
    BusyGuard guard(busy_);
    if (!guard.ok || len == 0 || len > max_image_bytes()) {
        return false;
    }
    out.resize(len);
    if (!read_locked(slot, len, out.data(), unix_time)) {
        out.clear();
        return false;
    }
    return true;
}

bool PreallocImageStore::read(uint32_t slot, size_t len, uint8_t *buf, size_t buf_len,
                              long long unix_time)
{
    BusyGuard guard(busy_);
    if (!guard.ok || !buf || buf_len < len) {
        return false;
    }
    return read_locked(slot, len, buf, unix_time);
}

bool PreallocImageStore::read_extent(uint32_t slot, const Extent &e, size_t len, uint8_t *buf,
                                     size_t buf_len, long long unix_time)
{
    BusyGuard guard(busy_);
    if (!guard.ok || !buf || buf_len < len || slot >= slot_count_ || len < 4 ||
        len > max_image_bytes()) {
        return false;
    }
    return read_extent_locked(e, len, buf, unix_time);
}

bool PreallocImageStore::read_locked(uint32_t slot, size_t len, uint8_t *buf, long long unix_time)
{
    if (!resolver_ || slot >= slot_count_ || len < 4 || len > max_image_bytes()) {
        return false;
    }
    Extent e;
    if (!slot_extent(slot, e) && !resolve_slot(slot, e)) {
        return false;
    }
    return read_extent_locked(e, len, buf, unix_time);
}

bool PreallocImageStore::read_extent_locked(const Extent &e, size_t len, uint8_t *buf, long long unix_time)
{
    if (!e.dev || len < 4 || len > max_image_bytes()) {
        return false;
    }
    const uint32_t sectors = (uint32_t)((len + TRAILER_BYTES + SECTOR - 1) / SECTOR);
    if (sectors > e.sector_count) {
        return false;
    }
    const uint32_t full = (uint32_t)(len / SECTOR);
    for (uint32_t s = 0; s < full;) {
        uint32_t n = full - s < IO_CHUNK_SECTORS ? full - s : IO_CHUNK_SECTORS;
        if (!e.dev->read(e.first_lba + s, buf + (size_t)s * SECTOR, n)) {
            return false;
        }
        s += n;
    }
    uint8_t tail[SECTOR];
    for (uint32_t s = full; s < sectors; s++) {
        if (!e.dev->read(e.first_lba + s, tail, 1)) {
            return false;
        }
        size_t at = (size_t)s * SECTOR;
        if (at < len) {
            size_t n = len - at < SECTOR ? len - at : SECTOR;
            memcpy(buf + at, tail, n);
        }
    }
    // tail now holds the last sector: check the trailer against the index line.
    const uint8_t *t = tail + SECTOR - TRAILER_BYTES;
    if (memcmp(t, TRAILER_MAGIC, 4) != 0 || get_le(t + 4, 4) != (uint64_t)len) {
        return false;
    }
    if (unix_time >= 0 && (long long)(int64_t)get_le(t + 8, 8) != unix_time) {
        return false;
    }
    if (!is_jpeg(buf, len) || (uint32_t)get_le(t + 16, 4) != crc32(buf, len)) {
        return false;
    }
    return true;
}
