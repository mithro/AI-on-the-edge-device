// Images in preallocated fixed-size slot files; only the front part is written.
#pragma once
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>
#include "block_device.h"
#include "prealloc_text.h"

class PreallocImageStore {
public:
    // root: e.g. "/sdcard/img"; slot files are root/kind/DDD/NNNNNN.jpg (1000 per directory).
    PreallocImageStore(ExtentResolver *resolver, const std::string &root, const std::string &kind,
                       uint32_t slot_count, uint32_t slot_bytes, PreallocTextLog *index);

    // Recover the next slot from the newest matching index line.
    bool begin(time_t now);
    // Write the JPEG to the next slot and append an index line
    // "<unix_time>,<kind>,<slot>,<length>,<name>". Skips (returns false) if too big.
    bool save(time_t now, const std::string &name, const uint8_t *jpeg, size_t len,
              uint32_t *slot_out = nullptr);
    bool read(uint32_t slot, size_t len, std::vector<uint8_t> &out);
    std::string slot_path(uint32_t slot) const;
    uint32_t slot_count() const { return slot_count_; }
    uint32_t slot_bytes() const { return slot_bytes_; }

private:
    ExtentResolver *resolver_;
    std::string root_, kind_;
    uint32_t slot_count_, slot_bytes_;
    PreallocTextLog *index_;
    uint32_t next_slot_ = 0;
};
