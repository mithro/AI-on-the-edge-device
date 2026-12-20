// Card init, MBR parsing, per-partition FatFS mounts and raw sector access.
#pragma once
#include <cstdint>
#include "esp_err.h"
#include "sdmmc_cmd.h"

enum storage_part_t {
    STORAGE_PART_RO = 0,   // partition 1, mounted at STORAGE_RO_MOUNT, write protected
    STORAGE_PART_LOG = 1,  // partition 2, mounted at STORAGE_LOG_MOUNT
    STORAGE_PART_IMG = 2,  // partition 3, mounted at STORAGE_IMG_MOUNT
    STORAGE_PART_COUNT = 3
};

struct storage_part_info_t {
    bool present;          // listed in the MBR
    bool mounted;          // FatFS mounted and registered with VFS
    uint32_t first_lba;    // absolute LBA on the card
    uint32_t sector_count;
    uint8_t pdrv;          // FatFS physical drive number used
};

// Initialise the card and mount every partition that is present. Never formats.
// Returns ESP_OK if the card answered, even if some partitions failed to mount.
esp_err_t sd_partitions_init(void);
bool sd_partitions_card_present(void);
bool sd_partitions_is_mounted(storage_part_t part);
const storage_part_info_t *sd_partitions_info(storage_part_t part);
sdmmc_card_t *sd_partitions_card(void);

// Raw sector I/O inside one partition (lba relative to the partition start).
// Writes to STORAGE_PART_RO are refused with ESP_ERR_INVALID_STATE.
esp_err_t sd_partitions_raw_read(storage_part_t part, uint32_t lba, void *buf, uint32_t count);
esp_err_t sd_partitions_raw_write(storage_part_t part, uint32_t lba, const void *buf, uint32_t count);

// Resolve a file on a mounted card partition to a contiguous sector range
// (lba relative to the partition start). Fails if the file is fragmented.
esp_err_t sd_partitions_file_extent(const char *vfs_path, storage_part_t *part,
                                    uint32_t *first_lba, uint32_t *sector_count);
