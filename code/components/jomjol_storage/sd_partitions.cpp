// Card init, MBR parsing, one FatFS volume per card partition, raw sector I/O.
// See STORAGE_DESIGN.md ("Card layout") and sd_partitions.h.
//
// FatFS sees every partition as a whole "super floppy" volume: our diskio driver adds the
// partition's start LBA and range-checks every access. Partition 1 is write protected in the
// driver itself (STA_PROTECT / RES_WRPRT), so neither FatFS nor raw I/O can change it.
// The card is never formatted here.

#include "sd_partitions.h"

#include <cstring>
#include <cstdlib>
#include <cinttypes>
#include <cstdio>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_vfs_fat.h"
#include "diskio_impl.h"
#include "ff.h"
#include "driver/sdmmc_host.h"
#include "driver/gpio.h"

#include "fmt_int64.h"
#include "storage_paths.h"
#include "../../include/defines.h"

static const char *TAG = "SD_PARTS";

namespace {

struct part_state_t {
    storage_part_info_t info;  // public view
    bool valid;                // geometry checked: raw I/O and mounting allowed
    bool read_only;
    FATFS *fs;                 // owned by the VFS FAT context once registered
    char drive[4];             // "N:"
};

const char *const k_mounts[STORAGE_PART_COUNT] = {STORAGE_RO_MOUNT, STORAGE_LOG_MOUNT, STORAGE_IMG_MOUNT};
// Upstream used max_files = 12 for the single /sdcard mount.
const int k_max_files[STORAGE_PART_COUNT] = {8, 12, 4};

constexpr uint32_t k_bounce_sectors = STORAGE_BLOCK_SIZE / STORAGE_SECTOR_SIZE;

sdmmc_card_t *s_card = nullptr;
esp_err_t s_init_err = ESP_ERR_INVALID_STATE;
part_state_t s_parts[STORAGE_PART_COUNT];
uint8_t s_pdrv_part[FF_VOLUMES];     // pdrv -> storage_part_t, 0xFF = not ours
SemaphoreHandle_t s_card_mutex = nullptr;
StaticSemaphore_t s_card_mutex_buf;
// Internal DMA buffer (4 KiB) for PSRAM, flash (const) and unaligned buffers: the writers keep
// their blocks in PSRAM (storage_alloc.h) and clear from a const zero block in flash.
uint8_t *s_bounce = nullptr;

// Runtime card failure. A card that stops answering makes every sdmmc command run its full
// timeout while holding s_card_mutex, which would stall the web server and the flow on each
// access. After k_fail_limit consecutive timeouts / bad responses the card is marked failed:
// FatFS sees STA_NOINIT, partitions read as unmounted and raw I/O is refused immediately.
// Sticky until reboot (a reboot re-runs sd_partitions_init()).
constexpr int k_fail_limit = 3;
volatile bool s_card_failed = false;
int s_consecutive_errors = 0;        // protected by s_card_mutex

// Bench diagnostics (sd_partitions_host_diag / sd_partitions_diag_shutdown, GET /api/v1/diag): the host
// and slot settings init_card() used, and whether the SDMMC host driver is running.
sdmmc_host_t s_host_cfg = {};
sdmmc_slot_config_t s_slot_cfg = {};
bool s_host_cfg_set = false;
bool s_host_up = false;              // host and slot initialised and the card answered (not deinit since)
bool s_diag_shutdown = false;        // sd_partitions_diag_shutdown() ran

bool part_ok(storage_part_t part)
{
    return (unsigned)part < (unsigned)STORAGE_PART_COUNT;
}

// A dying card makes every command run its full timeout while holding the mutex; without a
// limit here the web server (FatFS readers of the web pages, the log and image file server,
// image reads) and the status page would wait behind it until k_fail_limit errors latch
// s_card_failed. A take that times out fails the access with ESP_ERR_TIMEOUT and is not counted
// as a card error (the card did not answer badly, it was busy). Reads keep the short limit.
// Writes get a long one: a write that fails only because the card was busy can leave a FatFS
// file half written (firmware staging, the wlan.ini scrub on partition 2), and the raw writers
// would count it as an I/O error. The long limit covers a few full sdmmc timeouts (about 10 s
// per write command on a dying card) and still ends if a holder never comes back.
// Reads take the long limit only in a task inside an SdLongWaitScope (writing work: the storage
// tick task, image saves, OTA staging, the wlan.ini import and scrub): FatFS reads FAT and
// directory sectors in the middle of a write, and the raw text writers read back what they
// append, and the diskio driver cannot tell those from a plain read. Every other task (httpd,
// MQTT) never waits more than k_lock_ticks for one card access.
constexpr TickType_t k_lock_ticks = pdMS_TO_TICKS(1500);
constexpr TickType_t k_write_lock_ticks = pdMS_TO_TICKS(30000);

// Per task (ESP-IDF gives every FreeRTOS task its own copy of a thread_local; constant
// initialised, so no TLS init function): nesting depth of SdLongWaitScope in this task.
thread_local uint16_t s_long_wait_depth = 0;

bool lock_card(TickType_t ticks = k_lock_ticks)
{
    if (!s_card_mutex) {
        return false;
    }
    return xSemaphoreTake(s_card_mutex, ticks) == pdTRUE;
}

void unlock_card()
{
    xSemaphoreGive(s_card_mutex);
}

bool needs_bounce(const void *buf)
{
    return !esp_ptr_dma_capable(buf) || (reinterpret_cast<uintptr_t>(buf) & 3) != 0;
}

// Count the result of one card command sequence. Caller holds s_card_mutex.
void note_card_result(esp_err_t err)
{
    if (err == ESP_OK) {
        s_consecutive_errors = 0;
        return;
    }
    if (err != ESP_ERR_TIMEOUT && err != ESP_ERR_INVALID_RESPONSE) {
        return;   // e.g. a CRC error: not a sign that the card is gone
    }
    if (++s_consecutive_errors >= k_fail_limit && !s_card_failed) {
        s_card_failed = true;
        ESP_LOGE(TAG, "SD card stopped answering (%d errors in a row, last 0x%x): card marked failed, "
                 "all card access disabled until reboot", s_consecutive_errors, err);
        // card_io() refuses every access from now on, so the bounce buffer is unused.
        heap_caps_free(s_bounce);
        s_bounce = nullptr;
    }
}

// Card access by absolute LBA. Caller has range-checked. Takes the card mutex, waiting up to
// k_write_lock_ticks when long_wait (writes, and reads in an SdLongWaitScope), else k_lock_ticks.
esp_err_t card_io(bool write, uint32_t abs_lba, void *buf, uint32_t count, bool long_wait)
{
    if (!s_card || s_card_failed) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!lock_card(long_wait ? k_write_lock_ticks : k_lock_ticks)) {
        return s_card_mutex ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;   // not counted
    }
    if (s_card_failed) {   // another task gave up while we waited for the mutex
        unlock_card();
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = ESP_OK;
    if (s_bounce && needs_bounce(buf)) {
        uint8_t *p = static_cast<uint8_t *>(buf);
        while (count > 0 && err == ESP_OK) {
            uint32_t n = count < k_bounce_sectors ? count : k_bounce_sectors;
            if (write) {
                memcpy(s_bounce, p, n * STORAGE_SECTOR_SIZE);
                err = sdmmc_write_sectors(s_card, s_bounce, abs_lba, n);
            } else {
                err = sdmmc_read_sectors(s_card, s_bounce, abs_lba, n);
                if (err == ESP_OK) {
                    memcpy(p, s_bounce, n * STORAGE_SECTOR_SIZE);
                }
            }
            abs_lba += n;
            p += n * STORAGE_SECTOR_SIZE;
            count -= n;
        }
    } else if (write) {
        err = sdmmc_write_sectors(s_card, buf, abs_lba, count);
    } else {
        err = sdmmc_read_sectors(s_card, buf, abs_lba, count);
    }
    note_card_result(err);
    unlock_card();
    return err;
}

bool range_ok(const part_state_t &p, uint32_t lba, uint32_t count)
{
    return count > 0 && (uint64_t)lba + count <= p.info.sector_count;
}

part_state_t *part_for_pdrv(BYTE pdrv)
{
    if (pdrv >= FF_VOLUMES || s_pdrv_part[pdrv] >= STORAGE_PART_COUNT) {
        return nullptr;
    }
    return &s_parts[s_pdrv_part[pdrv]];
}

// ---- FatFS diskio driver ----

DSTATUS dio_status(BYTE pdrv)
{
    part_state_t *p = part_for_pdrv(pdrv);
    if (!p || !p->valid || !s_card || s_card_failed) {
        return STA_NOINIT;
    }
    return p->read_only ? STA_PROTECT : 0;
}

DSTATUS dio_init(BYTE pdrv)
{
    return dio_status(pdrv);
}

DRESULT dio_read(BYTE pdrv, BYTE *buff, uint32_t sector, unsigned count)
{
    part_state_t *p = part_for_pdrv(pdrv);
    if (!p || !p->valid) {
        return RES_NOTRDY;
    }
    if (!range_ok(*p, sector, count)) {
        ESP_LOGE(TAG, "read out of range: drive %d lba %" PRIu32 " count %u", pdrv, sector, count);
        return RES_PARERR;
    }
    // Long wait only for writing work (SdLongWaitScope): this read may be part of a FatFS write.
    esp_err_t err = card_io(false, p->info.first_lba + sector, buff, count, sd_partitions_long_wait());
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "card read failed (0x%x)", err);
        return RES_ERROR;
    }
    return RES_OK;
}

DRESULT dio_write(BYTE pdrv, const BYTE *buff, uint32_t sector, unsigned count)
{
    part_state_t *p = part_for_pdrv(pdrv);
    if (!p || !p->valid) {
        return RES_NOTRDY;
    }
    if (p->read_only) {
        return RES_WRPRT;
    }
    if (!range_ok(*p, sector, count)) {
        ESP_LOGE(TAG, "write out of range: drive %d lba %" PRIu32 " count %u", pdrv, sector, count);
        return RES_PARERR;
    }
    esp_err_t err = card_io(true, p->info.first_lba + sector, const_cast<BYTE *>(buff), count, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "card write failed (0x%x)", err);
        return RES_ERROR;
    }
    return RES_OK;
}

DRESULT dio_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    part_state_t *p = part_for_pdrv(pdrv);
    if (!p || !p->valid) {
        return RES_NOTRDY;
    }
    switch (cmd) {
    case CTRL_SYNC:
        return RES_OK;
    case GET_SECTOR_COUNT:
        *static_cast<DWORD *>(buff) = p->info.sector_count;
        return RES_OK;
    case GET_SECTOR_SIZE:
        *static_cast<WORD *>(buff) = STORAGE_SECTOR_SIZE;
        return RES_OK;
    case GET_BLOCK_SIZE:
        return RES_ERROR;   // as ESP-IDF's sdmmc diskio (only used by f_mkfs, never called)
#if FF_USE_TRIM
    case CTRL_TRIM:
        // Cards are prepared on a PC with every file preallocated, so the firmware never
        // frees clusters that would need trimming. Erasing here could also hold the card
        // mutex for seconds. Report success and erase nothing.
        return p->read_only ? RES_WRPRT : RES_OK;
#endif
    }
    return RES_PARERR;
}

const ff_diskio_impl_t k_diskio = {
    .init = &dio_init,
    .status = &dio_status,
    .read = &dio_read,
    .write = &dio_write,
    .ioctl = &dio_ioctl,
};

// ---- card init (same host / slot setup as upstream main.cpp Init_NVS_SDCard) ----

esp_err_t init_card(sdmmc_host_t &host)
{
    host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;

#ifdef CONFIG_SOC_SDMMC_USE_GPIO_MATRIX
    sdmmc_slot_config_t slot_config = {
        .cd = SDMMC_SLOT_NO_CD,
        .wp = SDMMC_SLOT_NO_WP,
    };
#else
    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
#endif

#ifdef __SD_USE_ONE_LINE_MODE__
    slot_config.width = 1;
#ifdef CONFIG_SOC_SDMMC_USE_GPIO_MATRIX
    slot_config.clk = GPIO_SDCARD_CLK;
    slot_config.cmd = GPIO_SDCARD_CMD;
    slot_config.d0 = GPIO_SDCARD_D0;
#endif
#else
    slot_config.width = 4;
#ifdef CONFIG_SOC_SDMMC_USE_GPIO_MATRIX
    slot_config.d1 = GPIO_SDCARD_D1;
    slot_config.d2 = GPIO_SDCARD_D2;
    slot_config.d3 = GPIO_SDCARD_D3;
#endif
#endif

    // Internal pull-ups, plus the manual GPIO13 (D3) pull-up upstream adds for poor
    // AI-Thinker clones (it prevents init failures and reboot loops on those boards).
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    gpio_set_pull_mode(GPIO_SDCARD_D3, GPIO_PULLUP_ONLY);
    s_host_cfg = host;
    s_slot_cfg = slot_config;
    s_host_cfg_set = true;

    esp_err_t err = (*host.init)();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SDMMC host init failed (0x%x)", err);
        return err;
    }
    err = sdmmc_host_init_slot(host.slot, &slot_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SDMMC slot init failed (0x%x)", err);
        (*host.deinit)();
        return err;
    }

    sdmmc_card_t *card = static_cast<sdmmc_card_t *>(calloc(1, sizeof(sdmmc_card_t)));
    if (!card) {
        (*host.deinit)();
        return ESP_ERR_NO_MEM;
    }
    err = sdmmc_card_init(&host, card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD card init failed (0x%x)", err);
        free(card);
        (*host.deinit)();
        return err;
    }
    if (card->csd.sector_size != STORAGE_SECTOR_SIZE) {
        ESP_LOGE(TAG, "unsupported card sector size %d", card->csd.sector_size);
        free(card);
        (*host.deinit)();
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_card = card;
    s_host_up = true;
    return ESP_OK;
}

uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool fat_type_ok(uint8_t type)
{
    return type == 0x04 || type == 0x06 || type == 0x0E ||   // FAT16
           type == 0x0B || type == 0x0C;                     // FAT32
}

// Parse the MBR in sector 0 and fill s_parts[].info / valid.
esp_err_t parse_mbr()
{
    uint8_t *mbr = static_cast<uint8_t *>(heap_caps_malloc(STORAGE_SECTOR_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!mbr) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = card_io(false, 0, mbr, 1, false);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "reading the MBR failed (0x%x)", err);
        free(mbr);
        return err;
    }
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) {
        ESP_LOGE(TAG, "sector 0 has no 0x55AA signature: not an MBR card");
        free(mbr);
        return ESP_ERR_INVALID_RESPONSE;
    }

    struct entry_t { uint8_t boot, type; uint32_t start, count; bool ok; };
    entry_t e[4];
    for (int i = 0; i < 4; i++) {
        const uint8_t *pe = mbr + 446 + 16 * i;
        e[i] = {pe[0], pe[4], le32(pe + 8), le32(pe + 12), false};
        if (e[i].boot != 0x00 && e[i].boot != 0x80) {
            // A FAT boot sector (card formatted without a partition table) lands here.
            ESP_LOGE(TAG, "sector 0 is not an MBR (entry %d boot flag 0x%02x)", i + 1, e[i].boot);
            free(mbr);
            return ESP_ERR_INVALID_RESPONSE;
        }
    }
    free(mbr);

    const uint64_t capacity = (uint64_t)s_card->csd.capacity;
    for (int i = 0; i < 4; i++) {
        if (e[i].type == 0) {
            continue;
        }
        if (e[i].start == 0 || e[i].count == 0 || (uint64_t)e[i].start + e[i].count > capacity) {
            char cap_str[FMT_INT64_LEN];   // no PRIu64 in the ROM printf (fmt_int64.h)
            ESP_LOGE(TAG, "partition %d out of range (start %" PRIu32 ", %" PRIu32 " sectors, card %s)",
                     i + 1, e[i].start, e[i].count, fmt_u64(cap_str, capacity));
            continue;
        }
        e[i].ok = true;
    }
    // Overlapping entries: reject both, we cannot tell which one is right.
    bool overlap[4] = {false, false, false, false};
    for (int i = 0; i < 4; i++) {
        for (int j = i + 1; j < 4; j++) {
            if (!e[i].ok || !e[j].ok) {
                continue;
            }
            uint64_t a0 = e[i].start, a1 = a0 + e[i].count;
            uint64_t b0 = e[j].start, b1 = b0 + e[j].count;
            if (a0 < b1 && b0 < a1) {
                ESP_LOGE(TAG, "partitions %d and %d overlap", i + 1, j + 1);
                overlap[i] = overlap[j] = true;
            }
        }
    }

    for (int i = 0; i < STORAGE_PART_COUNT; i++) {
        part_state_t &p = s_parts[i];
        p.info.present = e[i].type != 0;
        p.info.first_lba = e[i].start;
        p.info.sector_count = e[i].count;
        p.valid = e[i].ok && !overlap[i];
        if (p.info.present && !fat_type_ok(e[i].type)) {
            ESP_LOGE(TAG, "partition %d has type 0x%02x, expected FAT16 (0x04/0x06/0x0E) or FAT32 (0x0B/0x0C)",
                     i + 1, e[i].type);
            p.valid = false;
        }
        if (p.info.present) {
            ESP_LOGI(TAG, "partition %d: type 0x%02x start %" PRIu32 " sectors %" PRIu32 "%s", i + 1, e[i].type,
                     e[i].start, e[i].count, p.valid ? "" : " (rejected)");
        }
    }
    return ESP_OK;
}

void unmount_part(part_state_t &p, storage_part_t part)
{
    if (p.drive[0]) {
        f_mount(nullptr, p.drive, 0);
    }
    if (p.fs) {
        esp_vfs_fat_unregister_path(k_mounts[part]);
        p.fs = nullptr;
    }
    if (p.info.pdrv != FF_DRV_NOT_USED) {
        ff_diskio_unregister(p.info.pdrv);
        s_pdrv_part[p.info.pdrv] = 0xFF;
        p.info.pdrv = FF_DRV_NOT_USED;
    }
    p.drive[0] = 0;
    p.info.mounted = false;
}

void mount_part(storage_part_t part)
{
    part_state_t &p = s_parts[part];
    if (!p.valid) {
        return;
    }
    BYTE pdrv = FF_DRV_NOT_USED;
    if (ff_diskio_get_drive(&pdrv) != ESP_OK || pdrv == FF_DRV_NOT_USED) {
        ESP_LOGE(TAG, "no free FatFS drive for partition %d (raise CONFIG_FATFS_VOLUME_COUNT)", part + 1);
        return;
    }
    p.info.pdrv = pdrv;
    s_pdrv_part[pdrv] = (uint8_t)part;
    ff_diskio_register(pdrv, &k_diskio);
    p.drive[0] = (char)('0' + pdrv);
    p.drive[1] = ':';
    p.drive[2] = 0;

    esp_vfs_fat_conf_t conf = {};
    conf.base_path = k_mounts[part];
    conf.fat_drive = p.drive;
    conf.max_files = k_max_files[part];
    esp_err_t err = esp_vfs_fat_register_cfg(&conf, &p.fs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "VFS register of %s failed (0x%x)", k_mounts[part], err);
        p.fs = nullptr;
        unmount_part(p, part);
        return;
    }
    FRESULT fr = f_mount(p.fs, p.drive, 1);
    if (fr != FR_OK) {
        ESP_LOGE(TAG, "mounting partition %d at %s failed (FatFS error %d); not formatting", part + 1,
                 k_mounts[part], fr);
        unmount_part(p, part);
        return;
    }
    p.info.mounted = true;
    ESP_LOGI(TAG, "partition %d mounted at %s (drive %s%s)", part + 1, k_mounts[part], p.drive,
             p.read_only ? ", read only" : "");
}

// Split a VFS path into partition and the FatFS path "N:/rest".
bool fatfs_path(const char *vfs_path, storage_part_t *part, char *out, size_t out_len)
{
    storage_part_t pt;
    if (!sd_partitions_path_part(vfs_path, &pt) || !sd_partitions_is_mounted(pt)) {
        return false;
    }
    const char *rest = vfs_path + strlen(k_mounts[pt]);
    int n = snprintf(out, out_len, "%s%s", s_parts[pt].drive, *rest ? rest : "/");
    if (n < 0 || (size_t)n >= out_len) {
        return false;
    }
    *part = pt;
    return true;
}

} // namespace

void sd_partitions_long_wait_enter(void)
{
    if (s_long_wait_depth < UINT16_MAX) {
        s_long_wait_depth++;
    }
}

void sd_partitions_long_wait_exit(void)
{
    if (s_long_wait_depth > 0) {
        s_long_wait_depth--;
    }
}

bool sd_partitions_long_wait(void)
{
    return s_long_wait_depth != 0;
}

esp_err_t sd_partitions_init(void)
{
    if (s_diag_shutdown) {
        return ESP_ERR_INVALID_STATE;   // shut down for a bench test: only a reboot brings the card back
    }
    if (s_card) {
        return ESP_OK;   // already done
    }
    memset(s_pdrv_part, 0xFF, sizeof(s_pdrv_part));
    for (int i = 0; i < STORAGE_PART_COUNT; i++) {
        s_parts[i] = {};
        s_parts[i].info.pdrv = FF_DRV_NOT_USED;
        s_parts[i].read_only = (i == STORAGE_PART_RO);
    }
    if (!s_card_mutex) {
        s_card_mutex = xSemaphoreCreateMutexStatic(&s_card_mutex_buf);
    }
    s_card_failed = false;
    s_consecutive_errors = 0;

    sdmmc_host_t host;
    s_init_err = init_card(host);
    if (s_init_err != ESP_OK) {
        return s_init_err;
    }
    if (!s_bounce) {
        // Only once a card answered: no card, no 4 KiB of internal RAM spent.
        // Without it, sdmmc_read/write_sectors falls back to one command per sector.
        s_bounce = static_cast<uint8_t *>(heap_caps_malloc(STORAGE_BLOCK_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    }

    if (parse_mbr() != ESP_OK) {
        // The card answered; leave every partition unavailable (never format). Nothing will
        // do card I/O, so give the bounce buffer back.
        if (lock_card()) {
            heap_caps_free(s_bounce);
            s_bounce = nullptr;
            unlock_card();
        }
        return ESP_OK;
    }
    for (int i = 0; i < STORAGE_PART_COUNT; i++) {
        mount_part((storage_part_t)i);
    }
    return ESP_OK;
}

esp_err_t sd_partitions_init_error(void)
{
    return s_init_err;
}

bool sd_partitions_card_present(void)
{
    return s_card != nullptr;
}

bool sd_partitions_card_failed(void)
{
    return s_card_failed;
}

esp_err_t sd_partitions_card_status(void)
{
    if (!s_card || s_card_failed) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!lock_card()) {
        return s_card_mutex ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;   // busy: not counted
    }
    esp_err_t err = s_card_failed ? ESP_ERR_INVALID_STATE : sdmmc_get_status(s_card);
    if (err != ESP_ERR_INVALID_STATE) {
        note_card_result(err);
    }
    unlock_card();
    return err;
}

bool sd_partitions_is_mounted(storage_part_t part)
{
    return part_ok(part) && s_parts[part].info.mounted && !s_card_failed;
}

const storage_part_info_t *sd_partitions_info(storage_part_t part)
{
    if (!part_ok(part)) {
        return nullptr;
    }
    return &s_parts[part].info;
}

sdmmc_card_t *sd_partitions_card(void)
{
    return s_card;
}

const char *sd_partitions_mount_point(storage_part_t part)
{
    if (!part_ok(part)) {
        return "";
    }
    return k_mounts[part];
}

bool sd_partitions_path_part(const char *vfs_path, storage_part_t *part)
{
    if (!vfs_path) {
        return false;
    }
    // Same rule as get_vfs_for_path() in esp-idf/components/vfs/vfs.c: the longest mount
    // point that is a prefix and is followed by '/' or the end of the path.
    static const char *const settings = STORAGE_SETTINGS_MOUNT;
    const char *mounts[STORAGE_PART_COUNT + 1] = {k_mounts[0], k_mounts[1], k_mounts[2], settings};
    size_t len = strlen(vfs_path);
    int best = -1;
    size_t best_len = 0;
    for (int i = 0; i < STORAGE_PART_COUNT + 1; i++) {
        size_t ml = strlen(mounts[i]);
        if (len < ml || memcmp(vfs_path, mounts[i], ml) != 0) {
            continue;
        }
        if (len > ml && vfs_path[ml] != '/') {
            continue;
        }
        if (best < 0 || ml > best_len) {
            best = i;
            best_len = ml;
        }
    }
    if (best < 0 || best == STORAGE_PART_COUNT) {
        return false;   // not on the card (or the settings LittleFS)
    }
    if (part) {
        *part = (storage_part_t)best;
    }
    return true;
}

esp_err_t sd_partitions_raw_read(storage_part_t part, uint32_t lba, void *buf, uint32_t count)
{
    if (!part_ok(part) || !buf) {
        return ESP_ERR_INVALID_ARG;
    }
    const part_state_t &p = s_parts[part];
    if (!s_card || s_card_failed || !p.valid) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!range_ok(p, lba, count)) {
        return ESP_ERR_INVALID_SIZE;
    }
    return card_io(false, p.info.first_lba + lba, buf, count, sd_partitions_long_wait());
}

esp_err_t sd_partitions_raw_write(storage_part_t part, uint32_t lba, const void *buf, uint32_t count)
{
    if (!part_ok(part) || !buf) {
        return ESP_ERR_INVALID_ARG;
    }
    const part_state_t &p = s_parts[part];
    if (!s_card || s_card_failed || !p.valid || p.read_only) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!range_ok(p, lba, count)) {
        return ESP_ERR_INVALID_SIZE;
    }
    return card_io(true, p.info.first_lba + lba, const_cast<void *>(buf), count, true);
}

esp_err_t sd_partitions_file_extent(const char *vfs_path, storage_part_t *part,
                                    uint32_t *first_lba, uint32_t *sector_count)
{
    char path[160];
    storage_part_t pt;
    if (!fatfs_path(vfs_path, &pt, path, sizeof(path))) {
        return ESP_ERR_INVALID_STATE;
    }
    FIL *fp = static_cast<FIL *>(calloc(1, sizeof(FIL)));
    if (!fp) {
        return ESP_ERR_NO_MEM;
    }
    FRESULT fr = f_open(fp, path, FA_READ | FA_OPEN_EXISTING);   // read only: nothing is written
    if (fr != FR_OK) {
        free(fp);
        return fr == FR_NO_FILE || fr == FR_NO_PATH ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }

    esp_err_t ret = ESP_OK;
    const FATFS *fs = fp->obj.fs;
    const FSIZE_t size = f_size(fp);
    const DWORD sclust = fp->obj.sclust;
    const DWORD clsz = (DWORD)fs->csize * STORAGE_SECTOR_SIZE;

    if (size == 0 || sclust < 2) {
        ESP_LOGE(TAG, "%s is empty, not preallocated", vfs_path);
        ret = ESP_ERR_INVALID_SIZE;
    } else {
        // Walk the cluster chain one cluster at a time (as FatFS's test_contiguous_file
        // example, but on a read-only handle); every cluster must follow the previous one.
        DWORD prev = sclust - 1;
        FSIZE_t left = size;
        while (left > 0) {
            DWORD step = left >= clsz ? clsz : (DWORD)left;
            fr = f_lseek(fp, f_tell(fp) + step);
            if (fr != FR_OK) {
                ret = ESP_FAIL;
                break;
            }
            if (fp->clust != prev + 1) {
                ESP_LOGE(TAG, "%s is fragmented; preallocated files must be contiguous", vfs_path);
                ret = ESP_ERR_NOT_SUPPORTED;
                break;
            }
            prev = fp->clust;
            left -= step;
        }
    }

    if (ret == ESP_OK) {
        uint64_t lba = (uint64_t)fs->database + (uint64_t)(sclust - 2) * fs->csize;
        uint64_t sectors = (size + STORAGE_SECTOR_SIZE - 1) / STORAGE_SECTOR_SIZE;
        if (lba + sectors > s_parts[pt].info.sector_count) {
            ESP_LOGE(TAG, "%s extent beyond the partition end", vfs_path);
            ret = ESP_ERR_INVALID_SIZE;
        } else {
            if (part) {
                *part = pt;
            }
            if (first_lba) {
                *first_lba = (uint32_t)lba;
            }
            if (sector_count) {
                *sector_count = (uint32_t)sectors;
            }
        }
    }
    f_close(fp);
    free(fp);
    return ret;
}

esp_err_t sd_partitions_fs_info(storage_part_t part, uint64_t *total_bytes, uint64_t *free_bytes,
                                uint32_t *cluster_bytes)
{
    if (!sd_partitions_is_mounted(part)) {
        return ESP_ERR_INVALID_STATE;
    }
    FATFS *fs = nullptr;
    DWORD free_clusters = 0;
    FRESULT fr = f_getfree(s_parts[part].drive, &free_clusters, &fs);
    if (fr != FR_OK || !fs) {
        return ESP_FAIL;
    }
    const uint64_t clbytes = (uint64_t)fs->csize * STORAGE_SECTOR_SIZE;
    if (total_bytes) {
        *total_bytes = (uint64_t)(fs->n_fatent - 2) * clbytes;
    }
    if (free_bytes) {
        *free_bytes = (uint64_t)free_clusters * clbytes;
    }
    if (cluster_bytes) {
        *cluster_bytes = (uint32_t)clbytes;
    }
    return ESP_OK;
}

// ---- Bench diagnostics (GET /api/v1/diag) ----

void sd_partitions_host_diag(sd_partitions_host_diag_t *out)
{
    if (!out) {
        return;
    }
    *out = {};
    out->config_known = s_host_cfg_set;
    out->host_up = s_host_up;
    out->diag_shutdown = s_diag_shutdown;
    out->card_present = s_card != nullptr;
    out->card_failed = s_card_failed;
    out->init_err = s_init_err;
    out->real_freq_khz = -1;
    out->card_max_freq_khz = -1;
    out->card_bus_width = -1;
    out->slot_width_in_use = -1;
    if (s_host_cfg_set) {
        out->slot = s_host_cfg.slot;
        out->host_max_freq_khz = s_host_cfg.max_freq_khz;
        out->host_flags = s_host_cfg.flags;
        out->slot_width = s_slot_cfg.width;
        out->slot_flags = s_slot_cfg.flags;
        out->internal_pullup = (s_slot_cfg.flags & SDMMC_SLOT_FLAG_INTERNAL_PULLUP) != 0;
    }
    out->gpio_clk = GPIO_SDCARD_CLK;
    out->gpio_cmd = GPIO_SDCARD_CMD;
    out->gpio_d0 = GPIO_SDCARD_D0;
    out->gpio_d1 = GPIO_SDCARD_D1;
    out->gpio_d2 = GPIO_SDCARD_D2;
    out->gpio_d3 = GPIO_SDCARD_D3;
    if (s_host_up && s_host_cfg_set) {
        out->slot_width_in_use = (int)sdmmc_host_get_slot_width(s_host_cfg.slot);
        int khz = 0;
        if (sdmmc_host_get_real_freq(s_host_cfg.slot, &khz) == ESP_OK) {
            out->real_freq_khz = khz;
        }
    }
    const sdmmc_card_t *card = s_card;
    if (card) {
        out->card_max_freq_khz = card->max_freq_khz;
        out->card_bus_width = 1 << card->log_bus_width;
        out->card_is_ddr = card->is_ddr != 0;
    }
}

esp_err_t sd_partitions_diag_shutdown(int *disabled, esp_err_t *host_deinit_err, int *pins_reset)
{
    if (disabled) {
        *disabled = 0;
    }
    if (host_deinit_err) {
        *host_deinit_err = ESP_ERR_INVALID_STATE;
    }
    if (pins_reset) {
        *pins_reset = 0;
    }
    // Wait (as a write would) for a card access in progress: card_io() and sd_partitions_card_status() check
    // s_card_failed after taking the lock, so once it is set under the lock no new card command starts.
    if (!lock_card(k_write_lock_ticks)) {
        // A card command still runs (or the mutex is missing): touch nothing it may be using. Only refuse every
        // further access; the host stays up. A later call can finish the shutdown.
        s_card_failed = true;
        ESP_LOGW(TAG, "bench shutdown: card busy for %lu ms, card access disabled, SDMMC host left running",
                 (unsigned long)pdTICKS_TO_MS(k_write_lock_ticks));
        return ESP_ERR_TIMEOUT;
    }
    if (s_diag_shutdown) {
        unlock_card();
        return ESP_OK;   // done before: the host is already down
    }
    for (int i = 0; i < STORAGE_PART_COUNT; i++) {
        if (s_parts[i].info.mounted && !s_card_failed && disabled) {
            (*disabled)++;
        }
    }
    // Every user now sees no card. The FatFS volumes, their VFS paths, the diskio registrations and s_card stay
    // as they are (another task may be inside FatFS or hold a FIL / FATFS pointer, e.g. the storage service's
    // preallocated slots): diskio reports STA_NOINIT and refuses I/O, so FatFS calls fail with an error instead
    // of using freed memory. No flush, no card write. Data not yet written is lost.
    s_card_failed = true;
    s_diag_shutdown = true;
    // Only card_io() uses the bounce buffer, under the lock and after checking s_card_failed (as in
    // note_card_result()).
    heap_caps_free(s_bounce);
    s_bounce = nullptr;

    esp_err_t herr = ESP_ERR_INVALID_STATE;   // the host was not running (no card at boot)
    if (s_host_up) {
        // No command can be in flight (lock held, card failed). Frees the host interrupt and its queues, stops
        // the card clock and the SDMMC module clock: no more CLK / CMD / DAT activity.
        herr = sdmmc_host_deinit();
        s_host_up = false;
    }
    if (host_deinit_err) {
        *host_deinit_err = herr;
    }
    // Take the slot's pins away from the SDMMC IO MUX function: plain GPIO inputs (gpio_reset_pin: input,
    // pull-up, output off). D1 / D2 only in 4-line mode (in 1-line mode GPIO4 / GPIO12 belong to the flash
    // LED / others, not to the card).
    if (s_host_cfg_set) {
        gpio_num_t pins[6] = {GPIO_SDCARD_CLK, GPIO_SDCARD_CMD, GPIO_SDCARD_D0, GPIO_SDCARD_D3, GPIO_NUM_NC,
                              GPIO_NUM_NC};
        if (s_slot_cfg.width >= 4) {
            pins[4] = (gpio_num_t)GPIO_SDCARD_D1;
            pins[5] = (gpio_num_t)GPIO_SDCARD_D2;
        }
        for (gpio_num_t pin : pins) {
            if (pin != GPIO_NUM_NC && gpio_reset_pin(pin) == ESP_OK && pins_reset) {
                (*pins_reset)++;
            }
        }
    }
    unlock_card();
    ESP_LOGW(TAG, "SD card disabled and SDMMC host shut down for a bench test (until reboot)");
    return ESP_OK;
}
