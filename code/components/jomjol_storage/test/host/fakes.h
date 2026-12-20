// Fakes for the host tests: an in-memory block device with fault injection and write
// accounting, and a path -> extent resolver.
#pragma once
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <string>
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
    // Append-only check: a write may only turn 0x00 bytes into other bytes, or clear a whole
    // sector to zeros. Anything else is counted in violations.
    bool check_monotonic = true;
    uint32_t violations = 0, clear_sector_writes = 0;
    std::function<void()> on_write;    // called inside write (re-entrancy tests)

    bool read(uint32_t lba, void *buf, uint32_t count) override
    {
        read_calls++;
        if (fail_all_reads || read_calls == fail_read_at) {
            return false;
        }
        if ((uint64_t)lba + count > wcount.size()) {
            return false;
        }
        memcpy(buf, &data[(size_t)lba * 512], (size_t)count * 512);
        return true;
    }

    bool write(uint32_t lba, const void *buf, uint32_t count) override
    {
        write_calls++;
        if (on_write) {
            on_write();
        }
        if (fail_all_writes || write_calls == fail_write_at) {
            return false;
        }
        if ((uint64_t)lba + count > wcount.size()) {
            return false;
        }
        const uint8_t *src = (const uint8_t *)buf;
        for (uint32_t s = 0; s < count; s++) {
            uint8_t *dst = &data[(size_t)(lba + s) * 512];
            const uint8_t *in = src + (size_t)s * 512;
            bool zero = true;
            for (int i = 0; i < 512; i++) {
                if (in[i]) {
                    zero = false;
                    break;
                }
            }
            bool changed_existing = false;
            for (int i = 0; i < 512; i++) {
                if (dst[i] != 0 && dst[i] != in[i]) {
                    changed_existing = true;
                    break;
                }
            }
            if (zero && changed_existing) {
                clear_sector_writes++;
            } else if (changed_existing && check_monotonic) {
                violations++;
            }
            memcpy(dst, in, 512);
            wcount[lba + s]++;
        }
        write_log.push_back(std::make_pair(lba, count));
        return true;
    }

    void reset_counts()
    {
        std::fill(wcount.begin(), wcount.end(), 0);
        write_log.clear();
        violations = clear_sector_writes = 0;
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
    bool resolve(const std::string &path, Extent &out) override
    {
        calls++;
        if (fail) {
            return false;
        }
        auto it = map.find(path);
        if (it == map.end()) {
            return false;
        }
        out = it->second;
        return true;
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
