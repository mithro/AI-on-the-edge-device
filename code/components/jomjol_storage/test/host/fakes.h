// Fakes for the host tests: an in-memory block device with fault injection (failed, torn and
// power-cut writes) and write accounting, and a path -> extent resolver.
#pragma once
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "block_device.h"

struct FakeDev : BlockDevice {
    explicit FakeDev(uint32_t sectors, uint8_t fill_byte = 0)
        : data((size_t)sectors * 512, fill_byte), wcount(sectors, 0) {}

    std::vector<uint8_t> data;
    std::vector<uint32_t> wcount;      // writes per sector
    std::vector<std::pair<uint32_t, uint32_t>> write_log;   // (lba, count) of each good write
    long write_calls = 0, read_calls = 0;
    long fail_write_at = -1;           // fail the Nth write call (1-based)
    long fail_read_at = -1;            // fail the Nth read call (1-based)
    bool fail_all_writes = false, fail_all_reads = false;

    // Power cut: write call number crash_at is torn (the first torn_sectors sectors are written,
    // then torn_bytes bytes of the next one, whose rest becomes zeros if torn_zero_rest, else
    // keeps its old bytes); from then on every read and write fails until power_on().
    long crash_at = -1;
    uint32_t torn_sectors = 0, torn_bytes = 0;
    bool torn_zero_rest = false;
    bool dead = false;
    bool crash_was_zero = false;      // the torn write was an all-zero (clearing) write
    bool torn_zeroed_text = false;    // the torn sector lost non-zero bytes
    uint32_t torn_lba = 0;
    uint32_t crash_lba = 0;           // first sector of the torn write
    void power_on()
    {
        dead = false;
        crash_at = -1;
        crash_was_zero = torn_zeroed_text = false;
    }

    // Append-only check. A write may turn 0x00 bytes into other bytes and rewrite bytes with
    // the same value. Any other change of a non-zero byte is a violation, unless
    //  - the sector is one rewrite_ok() allows (crash garbage the test knows about), or
    //  - the new sector is all zeros and lies in clear_ranges or clear_ok() allows it (clearing
    //    an expired slot).
    bool check_monotonic = true;
    std::vector<std::pair<uint32_t, uint32_t>> clear_ranges;   // [lo, hi) sectors
    std::function<bool(uint32_t)> clear_ok;
    std::function<bool(uint32_t)> rewrite_ok;
    uint32_t violations = 0, clear_sector_writes = 0, garbage_rewrites = 0;
    std::vector<uint32_t> violation_lbas;
    std::function<void()> on_write;    // called inside write (re-entrancy tests)
    std::function<void()> on_read;     // called inside read (card-mutex wait tests)

    bool in_clear_range(uint32_t lba) const
    {
        for (auto &r : clear_ranges) {
            if (lba >= r.first && lba < r.second) {
                return true;
            }
        }
        return false;
    }

    bool read(uint32_t lba, void *buf, uint32_t count) override
    {
        read_calls++;
        if (on_read) {
            on_read();
        }
        if (dead || fail_all_reads || read_calls == fail_read_at) {
            return false;
        }
        if ((uint64_t)lba + count > wcount.size()) {
            return false;
        }
        memcpy(buf, &data[(size_t)lba * 512], (size_t)count * 512);
        return true;
    }

    void check_sector(uint32_t lba, const uint8_t *in)
    {
        const uint8_t *dst = &data[(size_t)lba * 512];
        bool zero = true, changed = false;
        for (int i = 0; i < 512; i++) {
            if (in[i]) {
                zero = false;
            }
            if (dst[i] != 0 && dst[i] != in[i]) {
                changed = true;
            }
        }
        if (!changed) {
            return;
        }
        if (rewrite_ok && rewrite_ok(lba)) {
            garbage_rewrites++;
        } else if (zero && (in_clear_range(lba) || (clear_ok && clear_ok(lba)))) {
            clear_sector_writes++;
        } else if (check_monotonic) {
            violations++;
            violation_lbas.push_back(lba);
        }
    }

    bool write(uint32_t lba, const void *buf, uint32_t count) override
    {
        write_calls++;
        if (on_write) {
            on_write();
        }
        if (dead || fail_all_writes || write_calls == fail_write_at) {
            return false;
        }
        if ((uint64_t)lba + count > wcount.size()) {
            return false;
        }
        const uint8_t *src = (const uint8_t *)buf;
        if (write_calls == crash_at) {
            dead = true;
            crash_lba = lba;
            crash_was_zero = true;
            for (size_t i = 0; i < (size_t)count * 512; i++) {
                if (src[i]) {
                    crash_was_zero = false;
                    break;
                }
            }
            uint32_t full = torn_sectors < count ? torn_sectors : count;
            for (uint32_t s = 0; s < full; s++) {
                check_sector(lba + s, src + (size_t)s * 512);
                memcpy(&data[(size_t)(lba + s) * 512], src + (size_t)s * 512, 512);
                wcount[lba + s]++;
            }
            if (full < count && torn_bytes) {
                uint8_t mixed[512];
                uint8_t *dst = &data[(size_t)(lba + full) * 512];
                uint32_t nb = torn_bytes < 512 ? torn_bytes : 512;
                memcpy(mixed, src + (size_t)full * 512, nb);
                for (uint32_t i = nb; i < 512; i++) {
                    mixed[i] = torn_zero_rest ? 0 : dst[i];
                    if (torn_zero_rest && dst[i] && src[(size_t)full * 512 + i]) {
                        torn_zeroed_text = true;   // bytes the writer meant to keep are gone
                        torn_lba = lba + full;
                    }
                }
                check_sector(lba + full, src + (size_t)full * 512);   // judge the intended write
                memcpy(dst, mixed, 512);
                wcount[lba + full]++;
            }
            return false;
        }
        for (uint32_t s = 0; s < count; s++) {
            check_sector(lba + s, src + (size_t)s * 512);
            memcpy(&data[(size_t)(lba + s) * 512], src + (size_t)s * 512, 512);
            wcount[lba + s]++;
        }
        write_log.push_back(std::make_pair(lba, count));
        return true;
    }

    void reset_counts()
    {
        std::fill(wcount.begin(), wcount.end(), 0);
        write_log.clear();
        violation_lbas.clear();
        violations = clear_sector_writes = garbage_rewrites = 0;
    }
    uint64_t total_sector_writes(uint32_t lo, uint32_t hi) const
    {
        uint64_t t = 0;
        for (uint32_t s = lo; s < hi; s++) {
            t += wcount[s];
        }
        return t;
    }
    uint32_t distinct_written(uint32_t lo, uint32_t hi) const
    {
        uint32_t n = 0;
        for (uint32_t s = lo; s < hi; s++) {
            n += wcount[s] ? 1 : 0;
        }
        return n;
    }
    uint32_t max_writes(uint32_t lo, uint32_t hi) const
    {
        uint32_t m = 0;
        for (uint32_t s = lo; s < hi; s++) {
            m = wcount[s] > m ? wcount[s] : m;
        }
        return m;
    }
    // Text of a range up to the first NUL.
    std::string text(uint32_t lba, uint32_t sectors) const
    {
        std::string s((const char *)&data[(size_t)lba * 512], (size_t)sectors * 512);
        size_t nul = s.find('\0');
        return nul == std::string::npos ? s : s.substr(0, nul);
    }
};

struct FakeResolver : ExtentResolver {
    std::map<std::string, Extent> map;
    long calls = 0;
    bool fail = false;
    long transient_fails = 0;   // the next N resolves fail with RESOLVE_ERROR (card busy, I/O)
    std::function<void()> on_resolve;   // called inside resolve_status (card-mutex wait tests)
    bool resolve(const std::string &path, Extent &out) override
    {
        return resolve_status(path, out) == RESOLVE_OK;
    }
    Status resolve_status(const std::string &path, Extent &out) override
    {
        calls++;
        if (on_resolve) {
            on_resolve();
        }
        if (transient_fails > 0) {
            transient_fails--;
            return RESOLVE_ERROR;
        }
        if (fail) {
            return RESOLVE_NONE;
        }
        auto it = map.find(path);
        if (it == map.end()) {
            return RESOLVE_NONE;
        }
        out = it->second;
        return RESOLVE_OK;
    }
    void add(const std::string &path, BlockDevice *dev, uint32_t lba, uint32_t sectors)
    {
        Extent e;
        e.dev = dev;
        e.first_lba = lba;
        e.sector_count = sectors;
        map[path] = e;
    }
};
