// Abstract block device so the preallocated writers build and test on the host.
#pragma once
#include <cstdint>
#include <string>

class BlockDevice {
public:
    virtual ~BlockDevice() {}
    // Sector size is STORAGE_SECTOR_SIZE (512). LBAs are relative to the device.
    virtual bool read(uint32_t lba, void *buf, uint32_t count) = 0;
    virtual bool write(uint32_t lba, const void *buf, uint32_t count) = 0;
};

// A contiguous run of sectors that backs one preallocated file.
struct Extent {
    BlockDevice *dev = nullptr;
    uint32_t first_lba = 0;
    uint32_t sector_count = 0;
};

// Maps a preallocated file path to its extent. The ESP implementation uses
// sd_partitions_file_extent(); host tests use a fake.
class ExtentResolver {
public:
    virtual ~ExtentResolver() {}
    virtual bool resolve(const std::string &path, Extent &out) = 0;
    // resolve() that tells a file that is missing, empty, fragmented or out of range (NONE: the
    // card really is laid out that way) from a failure that may pass (ERROR: card busy or I/O
    // error, no memory). The default cannot tell them apart and reports NONE.
    enum Status { RESOLVE_OK, RESOLVE_NONE, RESOLVE_ERROR };
    virtual Status resolve_status(const std::string &path, Extent &out)
    {
        return resolve(path, out) ? RESOLVE_OK : RESOLVE_NONE;
    }
};
