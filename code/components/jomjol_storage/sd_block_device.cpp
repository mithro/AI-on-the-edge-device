#include "sd_block_device.h"

#include "esp_log.h"

static const char *TAG = "SD_BLKDEV";

bool SdPartitionBlockDevice::read(uint32_t lba, void *buf, uint32_t count)
{
    esp_err_t err = sd_partitions_raw_read(part_, lba, buf, count);
    if (err != ESP_OK && !sd_partitions_card_failed()) {   // a failed card was logged once already
        ESP_LOGE(TAG, "read part %d lba %lu x%lu failed (0x%x)", (int)part_ + 1, (unsigned long)lba,
                 (unsigned long)count, err);
    }
    return err == ESP_OK;
}

bool SdPartitionBlockDevice::write(uint32_t lba, const void *buf, uint32_t count)
{
    esp_err_t err = sd_partitions_raw_write(part_, lba, buf, count);
    if (err != ESP_OK && !sd_partitions_card_failed()) {   // a failed card was logged once already
        ESP_LOGE(TAG, "write part %d lba %lu x%lu failed (0x%x)", (int)part_ + 1, (unsigned long)lba,
                 (unsigned long)count, err);
    }
    return err == ESP_OK;
}

SdPartitionBlockDevice *sd_block_device(storage_part_t part)
{
    static SdPartitionBlockDevice devs[STORAGE_PART_COUNT] = {
        SdPartitionBlockDevice(STORAGE_PART_RO),
        SdPartitionBlockDevice(STORAGE_PART_LOG),
        SdPartitionBlockDevice(STORAGE_PART_IMG),
    };
    if ((unsigned)part >= (unsigned)STORAGE_PART_COUNT) {
        return nullptr;
    }
    return &devs[part];
}

bool SdExtentResolver::resolve(const std::string &path, Extent &out)
{
    return resolve_status(path, out) == RESOLVE_OK;
}

ExtentResolver::Status SdExtentResolver::resolve_status(const std::string &path, Extent &out)
{
    storage_part_t part;
    uint32_t first = 0, count = 0;
    esp_err_t err = sd_partitions_file_extent(path.c_str(), &part, &first, &count);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no extent for %s (0x%x)", path.c_str(), err);
        // See sd_partitions_file_extent(): these say how the file is laid out on the card.
        return err == ESP_ERR_NOT_FOUND || err == ESP_ERR_INVALID_SIZE || err == ESP_ERR_NOT_SUPPORTED
                   ? RESOLVE_NONE
                   : RESOLVE_ERROR;
    }
    out.dev = sd_block_device(part);
    out.first_lba = first;
    out.sector_count = count;
    return out.dev != nullptr ? RESOLVE_OK : RESOLVE_ERROR;
}

SdExtentResolver *sd_extent_resolver(void)
{
    static SdExtentResolver resolver;
    return &resolver;
}
