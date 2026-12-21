// ESP glue between the preallocated writers (block_device.h) and the card partitions.
#pragma once
#include "block_device.h"
#include "sd_partitions.h"

// Raw sector access to one card partition (LBAs relative to the partition start).
class SdPartitionBlockDevice : public BlockDevice {
public:
    explicit SdPartitionBlockDevice(storage_part_t part) : part_(part) {}
    bool read(uint32_t lba, void *buf, uint32_t count) override;
    bool write(uint32_t lba, const void *buf, uint32_t count) override;
    storage_part_t part() const { return part_; }

private:
    storage_part_t part_;
};

// One shared device per partition (never null for a valid part).
SdPartitionBlockDevice *sd_block_device(storage_part_t part);

// Resolves "/sdcard/..." VFS paths of preallocated files with sd_partitions_file_extent().
class SdExtentResolver : public ExtentResolver {
public:
    bool resolve(const std::string &path, Extent &out) override;
    // NONE: missing, empty, fragmented or beyond the partition end. ERROR: card busy (mutex
    // timeout), I/O error, no memory or partition not mounted.
    Status resolve_status(const std::string &path, Extent &out) override;
};

// Shared resolver instance.
SdExtentResolver *sd_extent_resolver(void);
