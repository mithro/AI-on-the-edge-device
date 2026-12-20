// Images in preallocated fixed-size slot files. See STORAGE_DESIGN.md ("Partition 3: images").
// Each JPEG is written once from the start of its slot in whole sectors; only the last sector
// is padded (with 0x00). Whatever follows in the slot is left untouched ("extra garbage").
#include "prealloc_image.h"

#include <climits>
#include <cstdio>
#include <cstring>

namespace {

const uint32_t SECTOR = 512;
const uint32_t MAX_SLOTS = 1000000;           // NNNNNN has six digits
const uint32_t WRITE_CHUNK_SECTORS = 32;      // 16 KiB per write call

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

}  // namespace

PreallocImageStore::PreallocImageStore(ExtentResolver *resolver, const std::string &root,
                                       const std::string &kind, uint32_t slot_count,
                                       uint32_t slot_bytes, PreallocTextLog *index,
                                       const std::string &dir)
    : resolver_(resolver), root_(root), kind_(kind),
      slot_count_(slot_count > MAX_SLOTS ? MAX_SLOTS : slot_count), slot_bytes_(slot_bytes),
      index_(index), dir_(dir.empty() ? kind : dir)
{
    sanitize_field(kind_);
}

bool PreallocImageStore::parse_index_line(const char *line, size_t len, std::string *kind,
                                          uint32_t *slot, uint32_t *length, long long *unix_time)
{
    // <unix_time>,<kind>,<slot>,<length>,<name>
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
    next_slot_ = 0;
    if (!index_ || slot_count_ == 0) {
        return false;
    }
    MatchCtx ctx = {&kind_, slot_count_, 0};
    long day = PreallocTextLog::day_number(now);
    if (day == LONG_MIN) {
        return false;
    }
    std::string line;
    for (long back = 0; back <= 1; back++) {
        if (index_->find_last(day - back, match_kind, &ctx, line)) {
            next_slot_ = (ctx.slot + 1) % slot_count_;
            return true;
        }
    }
    return false;
}

std::string PreallocImageStore::slot_path(uint32_t slot) const
{
    char name[32];
    snprintf(name, sizeof(name), "/%03u/%06u.jpg", (unsigned)(slot / 1000), (unsigned)slot);
    return root_ + "/" + dir_ + name;
}

bool PreallocImageStore::save(time_t now, const std::string &name, const uint8_t *jpeg,
                              size_t len, uint32_t *slot_out)
{
    if (!resolver_ || slot_count_ == 0 || !jpeg || len == 0 || len > slot_bytes_) {
        return false;
    }
    uint32_t slot = next_slot_ % slot_count_;
    Extent e;
    if (!resolver_->resolve(slot_path(slot), e) || !e.dev) {
        return false;
    }
    next_slot_ = (slot + 1) % slot_count_;
    if (slot_out) {
        *slot_out = slot;
    }
    if ((uint64_t)e.sector_count * SECTOR < len) {
        return false;   // slot file smaller than the manifest says
    }
    uint32_t full = (uint32_t)(len / SECTOR);
    for (uint32_t s = 0; s < full;) {
        uint32_t n = full - s < WRITE_CHUNK_SECTORS ? full - s : WRITE_CHUNK_SECTORS;
        if (!e.dev->write(e.first_lba + s, jpeg + (size_t)s * SECTOR, n)) {
            return false;
        }
        s += n;
    }
    size_t rem = len % SECTOR;
    if (rem) {
        uint8_t tail[SECTOR];
        memset(tail, 0, sizeof(tail));
        memcpy(tail, jpeg + (size_t)full * SECTOR, rem);
        if (!e.dev->write(e.first_lba + full, tail, 1)) {
            return false;
        }
    }
    if (!index_) {
        return true;
    }
    std::string n = name;
    sanitize_field(n);
    char head[64];
    snprintf(head, sizeof(head), "%lld,", (long long)now);
    char nums[32];
    snprintf(nums, sizeof(nums), ",%u,%u,", (unsigned)slot, (unsigned)len);
    return index_->append(now, std::string(head) + kind_ + nums + n);
}

bool PreallocImageStore::read(uint32_t slot, size_t len, std::vector<uint8_t> &out)
{
    out.clear();
    if (!resolver_ || slot >= slot_count_ || len == 0 || len > slot_bytes_) {
        return false;
    }
    Extent e;
    if (!resolver_->resolve(slot_path(slot), e) || !e.dev) {
        return false;
    }
    uint32_t sectors = (uint32_t)((len + SECTOR - 1) / SECTOR);
    if (sectors > e.sector_count) {
        return false;
    }
    out.resize((size_t)sectors * SECTOR);
    if (!e.dev->read(e.first_lba, out.data(), sectors)) {
        out.clear();
        return false;
    }
    out.resize(len);
    return true;
}
