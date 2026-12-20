// Images in preallocated fixed-size slot files; only the front part is written.
// Thread-safety: callers serialize calls on one object and on its index log.
#pragma once
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>
#include "block_device.h"
#include "prealloc_text.h"

class PreallocImageStore {
public:
    // root: e.g. "/sdcard/img"; slot files are root/dir/DDD/NNNNNN.jpg (1000 per directory).
    // dir defaults to kind (the manifest's dir= value relative to root).
    // slot_count must be 1..1000000; slot_bytes is the preallocated size of each slot file.
    PreallocImageStore(ExtentResolver *resolver, const std::string &root, const std::string &kind,
                       uint32_t slot_count, uint32_t slot_bytes, PreallocTextLog *index,
                       const std::string &dir = std::string());

    // Recover the next slot from the newest index line of this kind in the current or the
    // previous day. Returns true if one was found; otherwise the next slot is 0.
    bool begin(time_t now);
    // Write the JPEG to the next slot and append an index line
    // "<unix_time>,<kind>,<slot>,<length>,<name>". Skips (returns false) if too big or empty.
    // The ring advances once the slot was resolved, even if a write then fails.
    bool save(time_t now, const std::string &name, const uint8_t *jpeg, size_t len,
              uint32_t *slot_out = nullptr);
    // Read exactly len bytes from the start of a slot (len from the index line).
    bool read(uint32_t slot, size_t len, std::vector<uint8_t> &out);
    std::string slot_path(uint32_t slot) const;
    uint32_t slot_count() const { return slot_count_; }
    uint32_t slot_bytes() const { return slot_bytes_; }
    uint32_t next_slot() const { return next_slot_; }

    // Parse an index line. Returns false if it is malformed.
    static bool parse_index_line(const char *line, size_t len, std::string *kind,
                                 uint32_t *slot, uint32_t *length, long long *unix_time);

private:
    ExtentResolver *resolver_;
    std::string root_, kind_;
    uint32_t slot_count_, slot_bytes_;
    PreallocTextLog *index_;
    uint32_t next_slot_ = 0;
    std::string dir_;
};
