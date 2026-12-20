// Images in preallocated fixed-size slot files; only the front part is written.
//
// API changes since the first merge (bc20c78), for the integration work:
// - Each saved image ends with a 20-byte trailer (magic "AIMG", length, unix time, CRC-32 of the
//   JPEG) in the last 20 bytes of the last sector written (one extra sector when the JPEG's last
//   sector has no room). So the largest image is slot_bytes - TRAILER_BYTES, and save() refuses
//   data that does not start with FF D8 and end with FF D9.
// - read() checks the trailer (and FF D8 / FF D9) and fails on a stale index line or a torn
//   write. Pass the index line's unix time to also check it. A new read() overload takes a
//   caller buffer, so a failed allocation can be handled (the vector overload would abort with
//   -fno-exceptions).
// - begin() searches every retained index day (newest first), not just today and yesterday.
// - begin() and save() refuse a clock before 2020-01-01. save() calls begin() itself when it
//   has not run since the clock became valid; begin() may be called again at any time (for
//   example after the first time sync).
// - The class is no longer copyable (it holds a std::atomic); keep it by pointer or in place.
// - slot_count above MAX_SLOTS or slot_bytes above MAX_SLOT_BYTES (or below 1024) disables the
//   store instead of clamping.
//
// Thread-safety: one external mutex must serialize every call on this store AND every call on
// its index PreallocTextLog (other users of the index log included, such as HTTP readers):
// save() and begin() call into the index. As a backstop each public call here is a try-lock on
// an internal std::atomic flag, so an overlapping call fails at once instead of racing.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>
#include "block_device.h"
#include "prealloc_text.h"

class PreallocImageStore {
public:
    static constexpr uint32_t MAX_SLOTS = 1000000;              // NNNNNN has six digits
    static constexpr uint32_t MAX_SLOT_BYTES = 8u * 1024 * 1024;
    static constexpr uint32_t MIN_SLOT_BYTES = 1024;
    static constexpr uint32_t TRAILER_BYTES = 20;

    // root: e.g. "/sdcard/img"; slot files are root/dir/DDD/NNNNNN.jpg (1000 per directory).
    // dir defaults to kind (the manifest's dir= value relative to root).
    PreallocImageStore(ExtentResolver *resolver, const std::string &root, const std::string &kind,
                       uint32_t slot_count, uint32_t slot_bytes, PreallocTextLog *index,
                       const std::string &dir = std::string());

    // Recover the next slot from the newest index line of this kind, searching every day the
    // index retains, newest first. Returns true if one was found; otherwise the next slot is 0.
    // Returns false without starting when the clock is not set or an index day could not be
    // read (save() then tries again; after 3 such failures it starts with what it found).
    bool begin(time_t now);
    // Write the JPEG to the next slot and append an index line
    // "<unix_time>,<kind>,<slot>,<length>,<name>". Skips (returns false) if too big, empty, not
    // a JPEG, or the clock is not set. The ring advances once the slot was resolved, even if a
    // write then fails.
    bool save(time_t now, const std::string &name, const uint8_t *jpeg, size_t len,
              uint32_t *slot_out = nullptr);
    // Read the image of a slot; len (and unix_time, if >= 0) from its index line. Fails if the
    // slot no longer holds that image (trailer, CRC, FF D8 / FF D9 checks).
    bool read(uint32_t slot, size_t len, std::vector<uint8_t> &out, long long unix_time = -1);
    // Same into a caller buffer of at least len bytes.
    bool read(uint32_t slot, size_t len, uint8_t *buf, size_t buf_len, long long unix_time = -1);
    std::string slot_path(uint32_t slot) const;
    uint32_t slot_count() const { return slot_count_; }
    uint32_t slot_bytes() const { return slot_bytes_; }
    uint32_t next_slot() const { return next_slot_; }
    uint32_t max_image_bytes() const { return slot_bytes_ > TRAILER_BYTES ? slot_bytes_ - TRAILER_BYTES : 0; }
    bool started() const { return started_; }

    // Parse an index line. Returns false if it is malformed (or was cut short: "#TRUNC").
    static bool parse_index_line(const char *line, size_t len, std::string *kind,
                                 uint32_t *slot, uint32_t *length, long long *unix_time);
    static uint32_t crc32(const uint8_t *data, size_t len, uint32_t crc = 0);

private:
    bool begin_locked(time_t now);
    bool read_locked(uint32_t slot, size_t len, uint8_t *buf, long long unix_time);

    ExtentResolver *resolver_;
    std::string root_, kind_;
    uint32_t slot_count_, slot_bytes_;
    PreallocTextLog *index_;
    uint32_t next_slot_ = 0;
    std::string dir_;
    bool started_ = false;
    unsigned begin_errors_ = 0;
    std::atomic<bool> busy_{false};
};
