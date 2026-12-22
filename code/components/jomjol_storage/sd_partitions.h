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
// (lba relative to the partition start). Errors that describe the file itself:
// ESP_ERR_NOT_FOUND (no such file), ESP_ERR_INVALID_SIZE (empty, or beyond the partition end),
// ESP_ERR_NOT_SUPPORTED (fragmented). Any other error may pass (ESP_ERR_INVALID_STATE: the
// partition is not mounted; ESP_ERR_NO_MEM; ESP_FAIL: FatFS or card error, card mutex timeout).
esp_err_t sd_partitions_file_extent(const char *vfs_path, storage_part_t *part,
                                    uint32_t *first_lba, uint32_t *sector_count);

// ---- Additions by WP-B (helpers used by the web server, sdcard_check and Helper) ----

// Error from the last sd_partitions_init() card init (ESP_OK if the card answered).
esp_err_t sd_partitions_init_error(void);
// True once the card stopped answering at runtime (several timeouts / bad responses in a
// row). From then on until reboot every partition reads as unmounted, FatFS gets
// STA_NOINIT and raw I/O fails at once with ESP_ERR_INVALID_STATE. Cheap: no card access.
bool sd_partitions_card_failed(void);
// Ask the card for its status (CMD13). ESP_OK if it answers. ESP_ERR_TIMEOUT if another card
// access held the card for more than 1.5 s (not counted as a card error). Reads (raw, and FatFS
// on any partition) fail the same way instead of waiting without limit, unless the calling task
// is inside an SdLongWaitScope; writes (raw and FatFS) always wait up to 30 s, so a slow card
// does not fail a write partway.
esp_err_t sd_partitions_card_status(void);

// Long card-mutex wait (30 s instead of 1.5 s) for the reads of the calling task, while at least
// one SdLongWaitScope is alive in it (per FreeRTOS task, nests). For writing work only, whose
// reads may be part of a FatFS write or a raw writer's read-back. The users:
// - storage_service.cpp: the tick task's rounds (tick_once), image saves (storage_image_save, the
//   flow task), the pre-reboot flush (storage_service_flush_all) and, when there is no tick task,
//   the fallback card work in storage_text_append() (in the caller's task, httpd included; the
//   scope ends with that append);
// - server_ota.cpp: the install task (task_do_Update_ZIP), the boot update.txt check
//   (CheckUpdate), the confirm task (task_ota_confirm, ota_staged_update_needs_reboot) and, in
//   handler_ota_update, the model install, the staged image check, the update.txt write and the
//   deletes of staged files (ota_delete_card_file and the _file_del path);
// - server_file.cpp: upload_post_handler, delete_post_handler, delete_all_in_directory, unzip and
//   unzip_new;
// - softAP.cpp (setup AP): upload_post_handlerAP, config_ini_handler's wlan.ini write on the card,
//   and the boot wlan.ini recovery in CheckStartAPMode();
// - main.cpp: the boot wlan.ini recovery around LoadWlanConfig();
// - connect_wlan.cpp: the wlan.ini import and scrub task (task_wlan_card_import).
// httpd takes the long wait only around writing work, scoped to that card work, never for plain
// reads (downloads, image and log reads, stats): a busy or dying card must not stall the API for
// 30 s per access.
void sd_partitions_long_wait_enter(void);
void sd_partitions_long_wait_exit(void);
bool sd_partitions_long_wait(void);

class SdLongWaitScope {
public:
    SdLongWaitScope() { sd_partitions_long_wait_enter(); }
    ~SdLongWaitScope() { sd_partitions_long_wait_exit(); }
    SdLongWaitScope(const SdLongWaitScope &) = delete;
    SdLongWaitScope &operator=(const SdLongWaitScope &) = delete;
};
// VFS mount point of a card partition (STORAGE_RO_MOUNT etc.).
const char *sd_partitions_mount_point(storage_part_t part);
// Which card partition a VFS path belongs to (longest matching mount point, the same rule
// ESP-IDF's VFS uses). Returns false for paths that are not on the card, e.g. the
// settings LittleFS at STORAGE_SETTINGS_MOUNT.
bool sd_partitions_path_part(const char *vfs_path, storage_part_t *part);
// FatFS size information of a mounted partition (f_getfree; may scan the FAT once).
esp_err_t sd_partitions_fs_info(storage_part_t part, uint64_t *total_bytes, uint64_t *free_bytes,
                                uint32_t *cluster_bytes);

// ---- Bench diagnostics (GET /api/v1/diag) ----

struct sd_partitions_host_diag_t {
    bool config_known;       // init_card() ran (the settings below are what it used)
    bool host_up;            // SDMMC host driver running (card answered at boot, not shut down since)
    bool diag_shutdown;      // sd_partitions_diag_shutdown() ran
    bool card_present;
    bool card_failed;        // card marked failed (or shut down): no card access
    esp_err_t init_err;      // sd_partitions_init_error()
    int slot;
    int host_max_freq_khz;   // sdmmc_host_t.max_freq_khz requested
    uint32_t host_flags;     // sdmmc_host_t.flags (SDMMC_HOST_FLAG_*)
    int slot_width;          // sdmmc_slot_config_t.width requested
    uint32_t slot_flags;     // sdmmc_slot_config_t.flags (SDMMC_SLOT_FLAG_*)
    bool internal_pullup;    // SDMMC_SLOT_FLAG_INTERNAL_PULLUP (plus the manual D3 pull-up)
    int slot_width_in_use;   // sdmmc_host_get_slot_width(), -1: host not running
    int real_freq_khz;       // sdmmc_host_get_real_freq(), -1: host not running
    int card_max_freq_khz;   // sdmmc_card_t.max_freq_khz, -1: no card
    int card_bus_width;      // 1 << sdmmc_card_t.log_bus_width, -1: no card
    bool card_is_ddr;
    int gpio_clk, gpio_cmd, gpio_d0, gpio_d1, gpio_d2, gpio_d3;   // -1: not used
};
void sd_partitions_host_diag(sd_partitions_host_diag_t *out);

// Bench tests of what the card costs WiFi: stop all SDMMC activity on the pins until reboot.
// Takes the card lock (waits up to 30 s for a card access in progress), then: marks the card failed (every
// partition reads as unmounted, diskio returns STA_NOINIT, raw I/O and status checks are refused; no flush,
// no card write, unwritten data is lost), frees the bounce buffer, sdmmc_host_deinit() (host interrupt and
// queues freed, card clock and SDMMC module clock stopped) and gpio_reset_pin() on the slot's pins (CLK, CMD,
// D0, D3, plus D1 / D2 in 4-line mode: GPIO inputs with pull-up). The FatFS volumes, VFS paths, diskio
// registrations and the sdmmc_card_t stay allocated, so a task inside FatFS gets errors, not freed memory.
// ESP_ERR_TIMEOUT: the lock was not free; then only the card is marked failed (no access from now on), the
// host keeps running, and a later call can finish the shutdown. A second call after a shutdown: ESP_OK,
// nothing done. *disabled: partitions that were usable before; *host_deinit_err: sdmmc_host_deinit()
// (ESP_ERR_INVALID_STATE: the host was not running or not reached); *pins_reset: pins given back.
esp_err_t sd_partitions_diag_shutdown(int *disabled, esp_err_t *host_deinit_err, int *pins_reset);
