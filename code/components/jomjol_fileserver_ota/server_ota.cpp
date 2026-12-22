#include "server_ota.h"

#include <string>
#include "string.h"

/* TODO Rethink the usage of the int watchdog. It is no longer to be used, see
https://docs.espressif.com/projects/esp-idf/en/latest/esp32/migration-guides/release-5.x/5.0/system.html?highlight=esp_int_wdt */
#include "esp_private/esp_int_wdt.h"

#include <esp_task_wdt.h>


#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_log.h"
#include <esp_ota_ops.h>
#include "esp_http_client.h"
#include "esp_flash_partitions.h"
#include "esp_partition.h"
#include <nvs.h>
#include "esp_app_format.h"
#include "esp_rom_sys.h"
#include "hal/wdt_hal.h"
#include "soc/rtc.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
// #include "protocol_examples_common.h"
#include "errno.h"

#include <sys/stat.h>
#include <atomic>
#include <mutex>
#include "esp_netif.h"

#include "MainFlowControl.h"
#include "server_file.h"
#include "server_GPIO.h"
#ifdef ENABLE_MQTT
    #include "interface_mqtt.h"
#endif //ENABLE_MQTT
#include "ClassControllCamera.h"
#include "connect_wlan.h"


#include "ClassLogFile.h"

#include "Helper.h"
#include "statusled.h"
#include "basic_auth.h"
#include "storage_paths.h"
#include "esp_littlefs.h"
#include "settings_fs.h"
#include "storage_service.h"
#include "sd_partitions.h"
#include <unistd.h>
#include "../../include/defines.h"

/*an ota data write buffer ready to write to the flash*/
static char ota_write_data[SERVER_OTA_SCRATCH_BUFSIZE + 1] = { 0 };

static const char *TAG = "OTA";

// Web pages live on the write-protected card partition 1 (STORAGE_HTML_DIR); they are
// never changed from the device.
static const char *const OTA_HTML_READONLY_MSG =
    "Update failed - web pages are on the read-only card partition; "
    "update them on a PC with tools/sdcard. Firmware-only updates (.bin) still work.";

// A model upload must leave at least this much free in the settings partition (LittleFS needs
// free blocks for its own metadata, and config.ini / the marker images live there too), plus room to replace the
// reference image (ota_model_reserve_bytes).
static const size_t OTA_MODEL_MIN_FREE_BYTES = 32 * 1024;

// Room kept for replacing the reference image is never less than this: also with no reference image yet (the first
// one still has to fit) or a small one (a later one at a higher resolution / quality is larger). 96 KiB is about a
// VGA (640x480) JPEG at quality 12 with a busy picture.
static const uint64_t OTA_REFERENCE_ROOM_MIN_BYTES = 96 * 1024;

// The reference image in the settings partition. Saving a new one (edit_reference.html, /editflow?task=copy:
// CopyFileReplace) needs room for reference.jpg and reference.jpg.tmp at the same time until the rename.
static const char *const OTA_REFERENCE_IMAGE = STORAGE_SETTINGS_MOUNT "/reference.jpg";

// Free space a model install must leave in the settings partition:
//   OTA_MODEL_MIN_FREE_BYTES + max(size of the current reference image * 5/4, OTA_REFERENCE_ROOM_MIN_BYTES)
// so that the reference image can still be replaced afterwards (its temporary copy needs about as much room as the
// image itself). The current size follows the camera resolution / quality the image was taken with (a new image is
// about as large); the 5/4 margin covers a new image of the same scene being somewhat larger (JPEG size varies with
// the picture), and the floor covers a missing or small current image.
static uint64_t ota_model_reserve_bytes(void)
{
    struct stat st;
    uint64_t room = OTA_REFERENCE_ROOM_MIN_BYTES;
    if (stat(OTA_REFERENCE_IMAGE, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        const uint64_t with_margin = (uint64_t)st.st_size + (uint64_t)st.st_size / 4;
        if (with_margin > room) {
            room = with_margin;
        }
    }
    return (uint64_t)OTA_MODEL_MIN_FREE_BYTES + room;
}

esp_err_t handler_reboot(httpd_req_t *req);
static bool ota_update_task(std::string fn);

std::string _file_name_update;
bool initial_setup = false;


/* Fork marker (custom app description, ESP-IDF "Adding a Custom Structure to an Application")
 * ========================================================================================
 * This fork keeps the upstream project name (AI-on-the-edge, so the output files keep their names), so the project
 * name alone cannot tell its images from stock AI-on-the-Edge-Device images. Stock firmware on a camera flashed with
 * this fork's partition table would start its setup access point and drop off WiFi (docs/FLASHING.md), so every OTA
 * path checks this marker. The linker puts .rodata_custom_desc right after esp_app_desc_t, at a fixed offset in the
 * image (ota_fork_desc_offset); "-u aiote_fork_app_desc" in CMakeLists.txt keeps it in the image.
 * Change OTA_FORK_APP_DESC_TAG only if OTA between the old and the new layout must be refused. */
#define OTA_FORK_APP_DESC_MAGIC 0x4B524F46u                 // "FORK" (little endian)
#define OTA_FORK_APP_DESC_TAG   "aiote-fork/storage-split/1"

typedef struct {
    uint32_t magic;     // OTA_FORK_APP_DESC_MAGIC
    char tag[28];       // OTA_FORK_APP_DESC_TAG, zero padded
} ota_fork_app_desc_t;

static_assert(sizeof(OTA_FORK_APP_DESC_TAG) <= sizeof(((ota_fork_app_desc_t *)0)->tag), "fork tag too long");

extern "C" const __attribute__((section(".rodata_custom_desc"), used)) ota_fork_app_desc_t aiote_fork_app_desc = {
    OTA_FORK_APP_DESC_MAGIC,
    OTA_FORK_APP_DESC_TAG,
};

static constexpr size_t ota_app_desc_offset  = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
static constexpr size_t ota_fork_desc_offset = ota_app_desc_offset + sizeof(esp_app_desc_t);
static constexpr size_t ota_image_check_len  = ota_fork_desc_offset + sizeof(ota_fork_app_desc_t);
static_assert(SERVER_OTA_SCRATCH_BUFSIZE >= ota_image_check_len, "first chunk must hold the image header and both descriptions");


/* Check the start of a firmware image (at least ota_image_check_len bytes) before writing it.
 * hard_err: not an app image for this chip (never flashed). soft_err: an app image, but not of this fork (other
 * project name, or no fork marker, e.g. stock AI-on-the-Edge-Device or a build of this fork from before the marker);
 * /ota_direct flashes it only with ?force=1, the card path never. Both empty: OK. version gets the image's version. */
static void ota_check_image(const char *buf, size_t len, std::string &hard_err, std::string &soft_err, std::string &version)
{
    hard_err.clear();
    soft_err.clear();
    version.clear();
    if (len < ota_image_check_len) {
        hard_err = "image too small to be a firmware image";
        return;
    }
    // Copies: the buffer has no alignment guarantee for the 32 bit fields
    esp_image_header_t image_header;
    esp_app_desc_t app_desc;
    ota_fork_app_desc_t fork_desc;
    memcpy(&image_header, buf, sizeof(image_header));
    memcpy(&app_desc, buf + ota_app_desc_offset, sizeof(app_desc));
    memcpy(&fork_desc, buf + ota_fork_desc_offset, sizeof(fork_desc));

    if ((image_header.magic != ESP_IMAGE_HEADER_MAGIC) || (app_desc.magic_word != ESP_APP_DESC_MAGIC_WORD)) {
        hard_err = "not an ESP32 app image (use the firmware .bin, not the zip)";
        return;
    }
    if ((int)image_header.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
        hard_err = "image is for another chip (chip id " + std::to_string((int)image_header.chip_id) + ", this is " +
                   std::to_string(CONFIG_IDF_FIRMWARE_CHIP_ID) + ")";
        return;
    }
    version.assign(app_desc.version, strnlen(app_desc.version, sizeof(app_desc.version)));

    const esp_app_desc_t *running_desc = esp_app_get_description();
    if (strncmp(app_desc.project_name, running_desc->project_name, sizeof(app_desc.project_name)) != 0) {
        soft_err = "image is of another project ('" +
                   std::string(app_desc.project_name, strnlen(app_desc.project_name, sizeof(app_desc.project_name))) +
                   "', this is '" +
                   std::string(running_desc->project_name, strnlen(running_desc->project_name, sizeof(running_desc->project_name))) +
                   "')";
        return;
    }
    if ((fork_desc.magic != aiote_fork_app_desc.magic) ||
        (strncmp(fork_desc.tag, aiote_fork_app_desc.tag, sizeof(fork_desc.tag)) != 0)) {
        soft_err = "image has no '" OTA_FORK_APP_DESC_TAG "' fork marker: stock AI-on-the-Edge-Device firmware (or another "
                   "fork layout) would not find its settings on this camera and would start its setup access point";
        return;
    }
}


/* ota_check_image() on the start of a firmware image staged on the card (fn). Returns true if the card path would
 * install it; otherwise err says why (unreadable, too small, not an app image, not this fork). desc (optional) gets the
 * image's app description when the image is an app image for this chip. Reads only the first ota_image_check_len bytes. */
static bool ota_check_staged_image(const std::string &fn, std::string &err, esp_app_desc_t *desc = NULL)
{
    err.clear();
    char buf[ota_image_check_len];
    FILE *f = fopen(fn.c_str(), "rb");
    if (f == NULL) {
        err = "cannot open " + fn;
        return false;
    }
    size_t len = 0;
    while (len < sizeof(buf)) {
        size_t n = fread(buf + len, 1, sizeof(buf) - len, f);
        if (n == 0) {
            break;
        }
        len += n;
    }
    bool read_error = ferror(f) != 0;
    fclose(f);
    if (read_error) {
        err = "read error on " + fn;
        return false;
    }
    std::string hard_err, soft_err, version;
    ota_check_image(buf, len, hard_err, soft_err, version);
    if (!hard_err.empty()) {
        err = hard_err;
        return false;
    }
    if (desc != NULL) {
        memcpy(desc, buf + ota_app_desc_offset, sizeof(*desc));
    }
    err = soft_err;
    return soft_err.empty();
}


void task_do_Update_ZIP(void *pvParameter)
{
    // Writing work (reads the staged image off card partition 2, deletes it): a slow card must not fail the install
    // halfway. Never returns (doRebootOTA()).
    SdLongWaitScope long_wait;
    StatusLED(AP_OR_OTA, 1, true);  // Signaling an OTA update
    
    std::string filetype = toUpper(getFileType(_file_name_update));

  	LogFile.WriteToFile(ESP_LOG_INFO, TAG, "File: " + _file_name_update + " Filetype: " + filetype);

    if (filetype == "ZIP")
    {
        // Upstream unzipped html into /sdcard/html_tmp and renamed it over /sdcard/html.
        // The web pages are now on the read-only card partition 1, so ZIP updates are refused.
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string(OTA_HTML_READONLY_MSG) + " Ignoring " + _file_name_update);
        DeleteFile(_file_name_update); // do not leave the staged ZIP on the card
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Trigger reboot (update.txt already removed, no loop)");
        doRebootOTA();
    } else if (filetype == "BIN")
    {
       	LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Do firmware update - file: " + _file_name_update);
        if (ota_update_task(_file_name_update)) {
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Trigger reboot due to firmware update");
        }
        else {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Firmware update failed: rebooting with the current firmware");
        }
        doRebootOTA();
    }
    else
    {
    	LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Only .bin firmware files can be installed during startup, ignoring " + _file_name_update);
        // CheckUpdate() waits for a reboot: without one the boot would hang here (update.txt is already removed)
        doRebootOTA();
    }
}


static bool ota_running_app_pending_verify(void);

void CheckUpdate()
{
 	FILE *pfile;
    // Boot, main task (not httpd): reading and deleting update.txt is writing work. The scope ends on return; with an
    // update the main task only waits for the reboot below (task_do_Update_ZIP has its own scope).
    SdLongWaitScope long_wait;
    if (ota_running_app_pending_verify()) {
        // esp_ota_begin() refuses while this app is not confirmed: keep update.txt for the boot after the confirmation
        if (FileExists("/sdcard/update.txt")) {
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Pending update.txt left for later: this firmware is not confirmed yet; the "
                                                   "camera reboots to install it once it is");
        }
        return;
    }
    if ((pfile = fopen("/sdcard/update.txt", "r")) == NULL)
    {
		LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "No pending update");
        return;
	}

	char zw[1024] = "";
	fgets(zw, 1024, pfile);
    _file_name_update = std::string(zw);
    if (fgets(zw, 1024, pfile))
	{
		std::string _szw = std::string(zw);
        if (_szw == "init")
        {
       		LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Inital Setup triggered");
        }
	}

    fclose(pfile);
    DeleteFile("/sdcard/update.txt");   // Prevent Boot Loop!!!
    if (FileExists("/sdcard/update.txt")) {
        /* Not deleted (card error, read-only card): installing now would install the same image again at every boot
         * (install, reboot, update.txt still there, install, ...), writing the whole app slot each time. Skip it; this
         * boot logs it once. Delete update.txt (or re-prepare the card) and use /ota_direct for the update. */
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "/sdcard/update.txt could not be deleted: card update (" + _file_name_update +
                                                ") not installed, to avoid installing it at every boot. Use /ota_direct");
        _file_name_update.clear();
        return;
    }
	LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Start update process (" + _file_name_update + ")");


    xTaskCreate(&task_do_Update_ZIP, "task_do_Update_ZIP", configMINIMAL_STACK_SIZE * 35, NULL, tskIDLE_PRIORITY+1, NULL);
    while(1) { // wait until reboot within task_do_Update_ZIP
        vTaskDelay(1000 / portTICK_PERIOD_MS);
    }
}


/* Install a firmware image staged on the card (update.txt path, at boot before WiFi). Returns false on any error;
 * the caller reboots either way (update.txt is already removed), so a failure never hangs the boot. */
static bool ota_update_task(std::string fn)
{
    esp_err_t err;
    /* update handle : set by esp_ota_begin(), must be freed via esp_ota_end() or esp_ota_abort() */
    esp_ota_handle_t update_handle = 0 ;
    const esp_partition_t *update_partition = NULL;

    ESP_LOGI(TAG, "Starting OTA update");

    const esp_partition_t *configured = esp_ota_get_boot_partition();
    const esp_partition_t *running = esp_ota_get_running_partition();

    if (configured != running) {        
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Configured OTA boot partition at offset " + to_string(configured->address) + 
                ", but running from offset " + to_string(running->address));
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "(This can happen if either the OTA boot data or preferred boot image become somehow corrupted.)");
    }
    ESP_LOGI(TAG, "Running partition type %d subtype %d (offset 0x%08x)",
             running->type, running->subtype, (unsigned int)running->address);

    update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Firmware update failed: no OTA app partition to write to");
        return false;
    }
    ESP_LOGI(TAG, "Writing to partition subtype %d at offset 0x%x",
             update_partition->subtype, (unsigned int)update_partition->address);

    FILE* f = fopen(fn.c_str(), "rb");
    if (f == NULL) { // File does not exist
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Firmware update failed: cannot open " + fn);
        return false;
    }

    // Read the image start (header + app description + fork marker) completely before checking it
    size_t first_len = 0;
    while (first_len < ota_image_check_len) {
        size_t n = fread(ota_write_data + first_len, 1, SERVER_OTA_SCRATCH_BUFSIZE - first_len, f);
        if (n == 0) {
            break;
        }
        first_len += n;
    }

    std::string hard_err, soft_err, new_version;
    ota_check_image(ota_write_data, first_len, hard_err, soft_err, new_version);
    if (!hard_err.empty() || !soft_err.empty()) {
        fclose(f);
        // No force here (nobody to ask at boot): /ota_direct?force=1 is the only way to flash such an image
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Firmware update refused, " + fn + " not installed: " +
                            (hard_err.empty() ? soft_err : hard_err));
        DeleteFile(fn);
        return false;
    }
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "New firmware version: " + new_version);

    esp_app_desc_t running_app_info;
    if (esp_ota_get_partition_description(running, &running_app_info) == ESP_OK) {
        ESP_LOGI(TAG, "Running firmware version: %s", running_app_info.version);
    }

    // After a rollback the slot written next is the one that failed. Installing the same version again is allowed
    // (e.g. WiFi was down during the confirm window): just say so.
    const esp_partition_t* last_invalid_app = esp_ota_get_last_invalid_partition();
    esp_app_desc_t invalid_app_info;
    if ((last_invalid_app != NULL) && (esp_ota_get_partition_description(last_invalid_app, &invalid_app_info) == ESP_OK)) {
        std::string invalid_version(invalid_app_info.version, strnlen(invalid_app_info.version, sizeof(invalid_app_info.version)));
        ESP_LOGI(TAG, "Last invalid firmware version: %s", invalid_version.c_str());
        if (invalid_version == new_version) {
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Firmware version " + new_version + " was rolled back before (it was not "
                                "confirmed in time); installing it again");
        }
    }

    err = esp_ota_begin(update_partition, OTA_SIZE_UNKNOWN, &update_handle);
    if (err != ESP_OK) {
        fclose(f);
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_ota_begin failed (" + string(esp_err_to_name(err)) + ")");
        return false;
    }
    ESP_LOGI(TAG, "esp_ota_begin succeeded");

    int binary_file_length = 0;
    size_t data_read = first_len;
    while (data_read > 0) {
        err = esp_ota_write(update_handle, (const void *)ota_write_data, data_read);
        if (err != ESP_OK) {
            fclose(f);
            esp_ota_abort(update_handle);
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_ota_write failed (" + string(esp_err_to_name(err)) + ")");
            return false;
        }
        binary_file_length += data_read;
        ESP_LOGD(TAG, "Written image length %d", binary_file_length);
        data_read = fread(ota_write_data, 1, SERVER_OTA_SCRATCH_BUFSIZE, f);
    }
    bool read_error = ferror(f);
    fclose(f);
    if (read_error) {
        esp_ota_abort(update_handle);
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Firmware update failed: read error on " + fn);
        return false;
    }

    ESP_LOGI(TAG, "Total Write binary data length: %d", binary_file_length);

    err = esp_ota_end(update_handle);
    if (err != ESP_OK) {
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Image validation failed, image is corrupted");
        }
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_ota_end failed (" + string(esp_err_to_name(err)) + ")!");
        return false;
    }

    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_ota_set_boot_partition failed (" + string(esp_err_to_name(err)) + ")!");
        return false;
    }

    return true ;
}


static void print_sha256 (const uint8_t *image_hash, const char *label)
{
    char hash_print[HASH_LEN * 2 + 1];
    hash_print[HASH_LEN * 2] = 0;
    for (int i = 0; i < HASH_LEN; ++i) {
        sprintf(&hash_print[i * 2], "%02x", image_hash[i]);
    }
    ESP_LOGI(TAG, "%s: %s", label, hash_print);
}


#define OTA_DIRECT_BACKSTOP_UPDATE_MS   (5 * 60 * 1000) // Flow task suspended: hard reset if update + restart take longer
#define OTA_DIRECT_BACKSTOP_RESTART_MS  (15 * 1000)     // Hard reset if a restart itself hangs (flow suspended, rollback)

/* Arm (or re-arm) the RTC watchdog as a hard-reset backstop: it resets the chip after timeout_ms, whatever the
 * tasks and locks do. Used by the rollback restart (task_ota_confirm) and by /ota_direct once the flow task was
 * suspended at an unknown point: it may hold a lock (console / stdout, SD card, LogFile, WiFi) that the update
 * (ESP_LOG in esp_ota_end, httpd) or esp_restart() (shutdown handlers, e.g. esp_wifi_stop) then waits on forever. Never disarmed: every such path restarts, and
 * esp_restart() reprograms the RTC watchdog itself. A reset during the flash write keeps the old firmware
 * (the boot partition is only changed after the image is verified). */
static void ota_arm_reset_backstop(uint32_t timeout_ms)
{
    wdt_hal_context_t rtc_wdt_ctx;
    wdt_hal_init(&rtc_wdt_ctx, WDT_RWDT, 0, false); // Disables the RTC WDT and all its stages first
    uint32_t stage_timeout_ticks = (uint32_t)((uint64_t)timeout_ms * rtc_clk_slow_freq_get_hz() / 1000ULL);
    wdt_hal_write_protect_disable(&rtc_wdt_ctx);
    wdt_hal_config_stage(&rtc_wdt_ctx, WDT_STAGE0, stage_timeout_ticks, WDT_STAGE_ACTION_RESET_SYSTEM);
    wdt_hal_enable(&rtc_wdt_ctx);
    wdt_hal_write_protect_enable(&rtc_wdt_ctx);
}


/* App rollback (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE, needs the bootloader of this firmware, see docs/FLASHING.md)
 * ==========================================================================================================
 * After an OTA update (/ota_direct, or /ota via the card and update.txt) the bootloader starts the new app in state
 * ESP_OTA_IMG_PENDING_VERIFY. task_ota_confirm() marks it valid (ota_try_confirm()) only when all of these hold:
 *   - WiFi has an IP address and the web server runs (register_server_ota_sdcard_uri() was called), and
 *   - the flow start has settled (OtaConfirmFlowSettled(): first flow round finished, flow autostart off, or the
 *     no-flow start path of app_main finished), or OTA_CONFIRM_FALLBACK_MS passed since WiFi + web server were first
 *     seen up (flow delayed, slow or hung: the camera can still be updated over WiFi).
 * If that does not happen by the rollback deadline (OTA_ROLLBACK_CONFIRM_TIMEOUT_MS after CheckOTAUpdate(), or after
 * WiFi + web server were first seen up, whichever is later; so always after the fallback), e.g. the app never joins
 * WiFi, never starts httpd or app_main returned early, the app is marked invalid and the device restarts: the
 * bootloader then starts the previous app. Any reset while the state is still pending verify (panic, watchdog,
 * doReboot(), power loss, brownout) has the same effect, as the bootloader marks a pending app as aborted on the next
 * boot: doReboot() / doRebootOTA() confirm first if the conditions hold, else log that the reboot rolls back, and
 * /reboot and /ota (firmware) answer 503 while the app is pending verify and the conditions do not hold.
 * An app flashed over USB together with ota_data_initial.bin (otadata all 0xFF) is set to ESP_OTA_IMG_VALID by the
 * bootloader on its first boot (set_actual_ota_seq()): nothing to confirm. */
#define OTA_ROLLBACK_CONFIRM_TIMEOUT_MS (5 * 60 * 1000)     // From CheckOTAUpdate() and from WiFi + web server first up
#define OTA_CONFIRM_FALLBACK_MS         (120 * 1000)        // Confirm without a settled flow this long after WiFi + httpd
#define OTA_ROLLBACK_POLL_MS            1000
#define OTA_ROLLBACK_TASK_STACK_SIZE    6144                // Also reads the staged card image start (update.txt)
#define OTA_CONFIRM_MARK_TRIES          5                   // esp_ota_mark_app_valid_cancel_rollback() attempts in a row
#define OTA_CONFIRM_MARK_RETRY_MS       500
#define OTA_CONFIRM_RETRY_AFTER_FAIL_MS (30 * 1000)         // Next round of attempts after all of them failed

static_assert(OTA_ROLLBACK_CONFIRM_TIMEOUT_MS > OTA_CONFIRM_FALLBACK_MS + 60 * 1000,
              "the rollback deadline must come well after the confirm fallback");

static std::atomic<bool> ota_httpd_started(false);         // Set by register_server_ota_sdcard_uri()
static std::atomic<bool> ota_flow_settled(false);          // Set by OtaConfirmFlowSettled()
static std::atomic<bool> ota_up_seen(false);               // WiFi IP + web server seen up by task_ota_confirm
static std::atomic<uint32_t> ota_up_since_tick(0);         // xTaskGetTickCount() when ota_up_seen was set
static std::mutex ota_confirm_mutex;                       // One otadata write at a time (confirm task, reboot, handlers)

typedef enum {
    OTA_CONFIRM_NOT_PENDING,    // Nothing to confirm (confirmed earlier, USB flash, no otadata)
    OTA_CONFIRM_DONE_NOW,       // Confirmed by this call
    OTA_CONFIRM_NOT_READY,      // Pending verify, the confirm conditions do not hold yet
    OTA_CONFIRM_FAILED,         // Conditions hold, but writing otadata failed (all attempts)
} ota_confirm_result_t;


/* True if the running app waits to be confirmed (ESP_OTA_IMG_PENDING_VERIFY). esp_ota_begin() refuses an update
 * then (ESP_ERR_OTA_ROLLBACK_INVALID_STATE) */
static bool ota_running_app_pending_verify(void)
{
    esp_ota_img_states_t ota_state;
    return (esp_ota_get_state_partition(esp_ota_get_running_partition(), &ota_state) == ESP_OK) &&
           (ota_state == ESP_OTA_IMG_PENDING_VERIFY);
}


/* True once the WiFi station is connected and has an IP address (a static IP is set before the connection, so
 * the interface must also be up, which it is from WIFI_EVENT_STA_CONNECTED on) */
static bool ota_sta_has_ip(void)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if ((netif == NULL) || !esp_netif_is_netif_up(netif)) {
        return false;
    }
    esp_netif_ip_info_t ip_info;
    return (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) && (ip_info.ip.addr != 0);
}


void OtaConfirmFlowSettled(const char *why)
{
    if (!ota_flow_settled.exchange(true) && ota_running_app_pending_verify()) {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, std::string("New firmware: flow start settled (") + why + ")");
    }
}


/* True if the confirm conditions hold now (see "App rollback" above). why_not (optional) gets what is missing. */
static bool ota_confirm_conditions_hold(std::string *why_not)
{
    std::string missing;
    if (!ota_sta_has_ip()) {
        missing = "WiFi has no IP address";
    }
    else if (!ota_httpd_started) {
        missing = "web server not started";
    }
    else if (!ota_flow_settled) {
        if (!ota_up_seen) {
            missing = "first flow round not finished";
        }
        else {
            uint32_t up_ms = pdTICKS_TO_MS(xTaskGetTickCount() - ota_up_since_tick.load());
            if (up_ms < OTA_CONFIRM_FALLBACK_MS) {
                missing = "first flow round not finished (or " + std::to_string((OTA_CONFIRM_FALLBACK_MS - up_ms + 999) / 1000) +
                          " s more with WiFi and web server up)";
            }
        }
    }
    if (why_not != NULL) {
        *why_not = missing;
    }
    return missing.empty();
}


/* esp_ota_mark_app_valid_cancel_rollback() with a few retries (an otadata flash write can fail once) */
static esp_err_t ota_mark_valid_with_retries(void)
{
    esp_err_t err = ESP_FAIL;
    for (int i = 1; i <= OTA_CONFIRM_MARK_TRIES; i++) {
        err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            break;
        }
        ESP_LOGW(TAG, "Marking the firmware valid failed (%s), attempt %d of %d", esp_err_to_name(err), i, OTA_CONFIRM_MARK_TRIES);
        if (i < OTA_CONFIRM_MARK_TRIES) {
            vTaskDelay(pdMS_TO_TICKS(OTA_CONFIRM_MARK_RETRY_MS));
        }
    }
    return err;
}


/* Confirm the running app if it is pending verify and the confirm conditions hold. context: who asks (log). */
static ota_confirm_result_t ota_try_confirm(const char *context, std::string *why_not = NULL)
{
    std::lock_guard<std::mutex> lock(ota_confirm_mutex);
    if (!ota_running_app_pending_verify()) {
        return OTA_CONFIRM_NOT_PENDING;
    }
    if (!ota_confirm_conditions_hold(why_not)) {
        return OTA_CONFIRM_NOT_READY;
    }
    esp_err_t err = ota_mark_valid_with_retries();
    if (err != ESP_OK) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string("Confirming the new firmware failed (") + esp_err_to_name(err) + ", " +
                                                context + "): a restart now goes back to the previous firmware");
        if (why_not != NULL) {
            *why_not = std::string("marking the firmware valid failed (") + esp_err_to_name(err) + ")";
        }
        return OTA_CONFIRM_FAILED;
    }
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, std::string("New firmware confirmed (WiFi, web server and flow start are up; ") + context +
                                           "), rollback cancelled");
    return OTA_CONFIRM_DONE_NOW;
}


/* Before a planned reboot: confirm the app if it is pending verify and the conditions hold, else say that the reboot
 * makes the bootloader go back to the previous firmware. */
static void ota_before_reboot(const char *context)
{
    std::string why_not;
    ota_confirm_result_t r = ota_try_confirm(context, &why_not);
    if ((r == OTA_CONFIRM_NOT_READY) || (r == OTA_CONFIRM_FAILED)) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, std::string("Reboot (") + context + ") while the new firmware is not confirmed (" +
                                               why_not + "): the bootloader goes back to the previous firmware");
    }
}


/* For handlers that would reboot (/reboot, /ota firmware): true if the app is not pending verify (any more).
 * Otherwise the reply text for a 503 goes to msg. */
static bool ota_reboot_allowed(const char *context, std::string &msg)
{
    std::string why_not;
    ota_confirm_result_t r = ota_try_confirm(context, &why_not);
    if ((r == OTA_CONFIRM_NOT_PENDING) || (r == OTA_CONFIRM_DONE_NOW)) {
        return true;
    }
    msg = "The running firmware was just updated and is not confirmed yet (" + why_not + "). A reboot now would make the "
          "bootloader go back to the previous firmware, so it is refused. Try again in a minute or two (the log says "
          "\"New firmware confirmed\" once it is). If it is never confirmed, the previous firmware comes back by itself "
          "within " + std::to_string(OTA_ROLLBACK_CONFIRM_TIMEOUT_MS / 60000) + " minutes.\n";
    return false;
}


/* After the confirmation, with /sdcard/update.txt present: is a reboot to install the staged image worth it?
 * No if the staged image is the running firmware (same ELF SHA-256): that is the update just installed, whose update.txt
 * the boot could not delete; a reboot would only install it again (and again, at every confirmation). Its update.txt is
 * deleted once more here. No either if update.txt or the image cannot be read or the card path would refuse the image:
 * CheckUpdate() deals with it at the next boot, whenever that comes. At most one reboot per staged image this way. */
static bool ota_staged_update_needs_reboot(void)
{
    SdLongWaitScope long_wait;   // confirm task (not httpd): reads update.txt and the staged image, may delete update.txt
    std::string fn;
    FILE *pfile = fopen("/sdcard/update.txt", "r");
    if (pfile != NULL) {
        char zw[256] = "";     // /sdcard/firmware/ + a name of up to 100 characters (handler_ota_update)
        if (fgets(zw, sizeof(zw), pfile) != NULL) {
            fn = zw;
        }
        fclose(pfile);
    }
    if (fn.empty()) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "/sdcard/update.txt is unreadable or empty: no reboot for it");
        return false;
    }

    std::string err;
    esp_app_desc_t staged;
    if (!ota_check_staged_image(fn, err, &staged)) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Card update " + fn + " would be refused (" + err + "): no reboot for it");
        return false;
    }
    if (memcmp(staged.app_elf_sha256, esp_app_get_description()->app_elf_sha256, sizeof(staged.app_elf_sha256)) == 0) {
        DeleteFile("/sdcard/update.txt");
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Card update " + fn + " is the running firmware (its update.txt was not deleted "
                                               "at boot): no reboot for it" +
                                               (FileExists("/sdcard/update.txt") ? ", and update.txt still cannot be deleted"
                                                                                 : ", update.txt deleted now"));
        return false;
    }
    return true;
}


static void task_ota_confirm(void *pvParameter)
{
    const TickType_t start = xTaskGetTickCount();
    TickType_t next_try = start;

    while (true) {
        const TickType_t now = xTaskGetTickCount();
        if (!ota_up_seen && ota_httpd_started && ota_sta_has_ip()) {
            ota_up_since_tick = now;
            ota_up_seen = true;
            if (!ota_flow_settled) {
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "New firmware: WiFi and web server are up, confirmed once the first flow "
                                                       "round finishes (at most " + std::to_string(OTA_CONFIRM_FALLBACK_MS / 1000) +
                                                       " s from now)");
            }
        }

        // Conditions first: ota_try_confirm() reads otadata from flash. Nothing else can confirm before they hold.
        if (((int32_t)(now - next_try) >= 0) && ota_confirm_conditions_hold(NULL)) {
            ota_confirm_result_t r = ota_try_confirm("confirm task");
            if (r == OTA_CONFIRM_NOT_PENDING) {
                break; // Confirmed by a reboot or a handler in the meantime
            }
            if (r == OTA_CONFIRM_DONE_NOW) {
                SdLongWaitScope long_wait;   // confirm task (not httpd): the update.txt check reads the card
                // An update staged on the card before (update.txt) waits for a boot of a confirmed firmware (CheckUpdate()):
                // nothing else reboots, so reboot now to install it (only if it is another, installable image)
                if (!isSetSystemStatusFlag(SYSTEM_STATUS_SDCARD_MISSING) && FileExists("/sdcard/update.txt") &&
                    ota_staged_update_needs_reboot()) {
                    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "A card update (update.txt) was left for the boot after the "
                                                           "confirmation: rebooting to install it");
                    doReboot();
                }
                break;
            }
            if (r == OTA_CONFIRM_FAILED) {
                next_try = now + pdMS_TO_TICKS(OTA_CONFIRM_RETRY_AFTER_FAIL_MS);
            }
        }

        TickType_t deadline = start + pdMS_TO_TICKS(OTA_ROLLBACK_CONFIRM_TIMEOUT_MS);
        if (ota_up_seen) {
            TickType_t up_deadline = ota_up_since_tick.load() + pdMS_TO_TICKS(OTA_ROLLBACK_CONFIRM_TIMEOUT_MS);
            if ((int32_t)(up_deadline - deadline) > 0) {
                deadline = up_deadline;
            }
        }
        if ((int32_t)(now - deadline) >= 0) {
            if (!esp_ota_check_rollback_is_possible()) {
                // No other valid app to go back to: restarting would not help, keep this one
                ESP_LOGE(TAG, "New firmware not confirmed in time, but no previous firmware to roll back to: keeping it");
                std::lock_guard<std::mutex> lock(ota_confirm_mutex);
                ota_mark_valid_with_retries();
                break;
            }
            // ESP_LOG only: no card or LogFile lock that could hang the restart
            ESP_LOGE(TAG, "New firmware not confirmed in time (no WiFi IP, no web server, or a write error): rolling back "
                          "to the previous firmware");
            esp_rom_printf("%s: rollback to the previous firmware\n", TAG);
            // Planned (RTC RAM only, no lock): a backstop watchdog reset is not taken for a crash (camera wake
            // reboot-loop guard, panic log level)
            MarkPlannedReboot();
            ota_arm_reset_backstop(OTA_DIRECT_BACKSTOP_RESTART_MS); // The restart may hang on a lock (WiFi, card)
            esp_ota_mark_app_invalid_rollback_and_reboot(); // Only returns on failure
            esp_restart();  // Still pending verify: the bootloader aborts this app and starts the previous one
        }

        vTaskDelay(pdMS_TO_TICKS(OTA_ROLLBACK_POLL_MS));
    }

    // Once, the work done: stack headroom for the bench (bytes never used)
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Confirm task stack: " + std::to_string(uxTaskGetStackHighWaterMark(NULL)) + " of " +
                                           std::to_string(OTA_ROLLBACK_TASK_STACK_SIZE) + " bytes never used");
    vTaskDelete(NULL);
}


void CheckOTAUpdate(void)
{
    ESP_LOGI(TAG, "Start CheckOTAUpdateCheck...");

    uint8_t sha_256[HASH_LEN] = { 0 };
    esp_partition_t partition;

    // get sha256 digest for the partition table
    partition.address   = ESP_PARTITION_TABLE_OFFSET;
    partition.size      = ESP_PARTITION_TABLE_MAX_LEN;
    partition.type      = ESP_PARTITION_TYPE_DATA;
    esp_partition_get_sha256(&partition, sha_256);
    print_sha256(sha_256, "SHA-256 for the partition table: ");

    // get sha256 digest for bootloader
    partition.address   = ESP_BOOTLOADER_OFFSET;
    partition.size      = ESP_PARTITION_TABLE_OFFSET;
    partition.type      = ESP_PARTITION_TYPE_APP;
    esp_partition_get_sha256(&partition, sha_256);
    print_sha256(sha_256, "SHA-256 for bootloader: ");

    // get sha256 digest for running partition
    esp_partition_get_sha256(esp_ota_get_running_partition(), sha_256);
    print_sha256(sha_256, "SHA-256 for current firmware: ");

    if (!ota_running_app_pending_verify()) {
        return; // Confirmed earlier, flashed over USB (made valid by the bootloader) or no otadata: nothing to do
    }

    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "New firmware: confirmed once WiFi has an IP address, the web server runs and the first "
                                           "flow round finished (or " + std::to_string(OTA_CONFIRM_FALLBACK_MS / 1000) +
                                           " s after WiFi and web server are up), else back to the previous firmware after " +
                                           std::to_string(OTA_ROLLBACK_CONFIRM_TIMEOUT_MS / 1000) + " s. Do not reboot or "
                                           "power it off until then: that also goes back");
    if (xTaskCreate(&task_ota_confirm, "ota_confirm", OTA_ROLLBACK_TASK_STACK_SIZE, NULL, tskIDLE_PRIORITY + 2, NULL) != pdPASS) {
        // Without the task nothing confirms the app: the next restart would roll back. Keep the running app.
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Cannot create the firmware confirm task: confirming the new firmware now");
        std::lock_guard<std::mutex> lock(ota_confirm_mutex);
        ota_mark_valid_with_retries();
    }
}


// Reply with an HTTP error status and a plain text message. ota_page.html shows the text
// as an error for any status other than 200.
static esp_err_t ota_send_error(httpd_req_t *req, const char *status, const std::string &msg)
{
    LogFile.WriteToFile(ESP_LOG_ERROR, TAG, msg);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, msg.c_str(), msg.length());
}

// Install an uploaded model (.tflite/.tfl) from the staging file into the settings partition
// in flash. The old model stays in place until the new one is complete: copy to <dest>.tmp,
// then rename over <dest> (LittleFS replaces the destination atomically).
// The file work only, without the HTTP reply: returns NULL on success, else the HTTP status and msg.
static const char *ota_install_model_files(const std::string &staged, std::string &out, std::string &msg)
{
    out = std::string(STORAGE_SETTINGS_MOUNT "/") + getFileFullFileName(staged);
    const std::string tmp = out + ".tmp";
    unlink(tmp.c_str()); // leftover of an interrupted earlier install

    struct stat st;
    if (stat(staged.c_str(), &st) != 0) {
        msg = "Neural Network File install failed: " + staged + " not found.";
        return "404 Not Found";
    }
    if (!settings_fs_mounted()) {
        DeleteFile(staged);
        msg = "Neural Network File install failed: settings partition " STORAGE_SETTINGS_MOUNT " not mounted.";
        return "503 Service Unavailable";
    }
    size_t total = 0, used = 0;
    if (esp_littlefs_info(STORAGE_SETTINGS_LABEL, &total, &used) != ESP_OK || used > total) {
        DeleteFile(staged);
        msg = "Neural Network File install failed: cannot read the settings partition size.";
        return "500 Internal Server Error";
    }
    const uint64_t free_bytes = total - used;
    const uint64_t reserve = ota_model_reserve_bytes();
    if ((uint64_t)st.st_size + reserve > free_bytes) {
        DeleteFile(staged);
        msg = "Neural Network File not installed: " + std::to_string((long)st.st_size) +
              " bytes would leave less than " + std::to_string((unsigned long)((reserve + 1023) / 1024)) +
              " KiB free in the settings partition (" + std::to_string((unsigned long)(free_bytes / 1024)) +
              " KiB free; " + std::to_string(OTA_MODEL_MIN_FREE_BYTES / 1024) +
              " KiB plus room to replace the reference image). Delete an unused model from " STORAGE_SETTINGS_MOUNT
              " first, or put the model on the card's read-only partition (" STORAGE_MODELS_DIR ") with tools/sdcard.";
        return "507 Insufficient Storage";
    }

    if (!CopyFile(staged, tmp)) {
        unlink(tmp.c_str());
        DeleteFile(staged);
        msg = "Neural Network File copy to " + tmp + " FAILED (settings partition full?). Old model kept.";
        return "507 Insufficient Storage";
    }
    if (rename(tmp.c_str(), out.c_str()) != 0) {
        int e = errno;
        unlink(tmp.c_str());
        DeleteFile(staged);
        msg = "Neural Network File rename " + tmp + " -> " + out + " FAILED (errno " + std::to_string(e) +
              "). Old model kept.";
        return "500 Internal Server Error";
    }
    DeleteFile(staged);
    return NULL;
}


static esp_err_t ota_install_model(httpd_req_t *req, const std::string &staged)
{
    std::string out, msg;
    const char *status;
    {
        // Writing work: reads the staged model off card partition 2 (and deletes it), so a slow card does not fail the
        // copy halfway. Only the file work: the scope ends before the reply is sent.
        SdLongWaitScope long_wait;
        status = ota_install_model_files(staged, out, msg);
    }
    if (status != NULL) {
        return ota_send_error(req, status, msg);
    }
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Model installed: " + out);

    httpd_resp_sendstr_chunk(req, "Neural Network File copied.");
    return httpd_resp_sendstr_chunk(req, NULL);
}


// Delete a staged upload (or update.txt) on card partition 2 from the httpd handler: FatFS unlink is writing work
// (it reads FAT and directory sectors), see upload_post_handler. Only the delete is in the scope.
static void ota_delete_card_file(const std::string &fn)
{
    SdLongWaitScope long_wait;
    DeleteFile(fn);
}


// Write /sdcard/update.txt naming the staged firmware fn (writing work, so in an SdLongWaitScope; the httpd handler
// sends its reply after). On failure update.txt and fn are deleted. Returns 0 on success, 1 if update.txt cannot be
// created, 2 if writing it failed.
static int ota_write_update_txt(const std::string &fn)
{
    SdLongWaitScope long_wait;
    FILE *pfile = fopen("/sdcard/update.txt", "w");
    if (pfile == NULL) {
        DeleteFile(fn); // the staged firmware cannot be used without update.txt
        return 1;
    }
    bool written = fwrite(fn.c_str(), fn.length(), 1, pfile) == 1;
    written = (fclose(pfile) == 0) && written;
    if (!written) {
        DeleteFile("/sdcard/update.txt"); // a truncated name would fail at boot
        DeleteFile(fn);
        return 2;
    }
    return 0;
}


// /ota stages every upload (firmware, model) in /sdcard/firmware on card partition 2
static bool ota_sdcard_firmware_dir_available(void)
{
    if (isSetSystemStatusFlag(SYSTEM_STATUS_SDCARD_MISSING) || isSetSystemStatusFlag(SYSTEM_STATUS_SDCARD_CHECK_BAD)) {
        return false; // No card, or a card with a missing partition / failed card check: do not stage an update on it
    }
    struct stat st; // Card mounted, but the folder may still be unusable (e.g. a failing card)
    return (stat(STORAGE_LOG_MOUNT "/firmware", &st) == 0) && S_ISDIR(st.st_mode);
}


static esp_err_t ota_send_sdcard_missing(httpd_req_t *req)
{
    LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "/ota: SD card (/sdcard/firmware) not available, use /ota_direct");
    std::string msg = "Error: SD card not available (/sdcard/firmware is not accessible), so /ota cannot stage an update.\n"
                      "Upload the firmware .bin directly to flash instead: POST it to /ota_direct, e.g.\n"
                      "curl -H \"Content-Type: application/octet-stream\" --data-binary @firmware.bin http://<host>/ota_direct\n"
                      "Model files (.tflite) can only be installed through /ota with a usable card (staged there, then copied into "
                      "the settings partition in flash).\n";
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_send(req, msg.c_str(), msg.length());
    return ESP_OK;
}


esp_err_t handler_ota_update(httpd_req_t *req)
{
#ifdef DEBUG_DETAIL_ON     
    LogFile.WriteHeapInfo("handler_ota_update - Start");    
#endif

    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "handler_ota_update");
    if (!ota_sdcard_firmware_dir_available()) {
        return ota_send_sdcard_missing(req);
    }
    char _query[200];
    char _filename[100];
    char _valuechar[30];    
    std::string fn = "/sdcard/firmware/";
    bool _file_del = false;
    std::string _task = "";

    if (httpd_req_get_url_query_str(req, _query, 200) == ESP_OK)
    {
        ESP_LOGD(TAG, "Query: %s", _query);
        
        if (httpd_query_key_value(_query, "task", _valuechar, 30) == ESP_OK)
        {
            ESP_LOGD(TAG, "task is found: %s", _valuechar);
            _task = std::string(_valuechar);
        }

        if (httpd_query_key_value(_query, "file", _filename, 100) == ESP_OK)
        {
            fn.append(_filename);
            ESP_LOGD(TAG, "File: %s", fn.c_str());
        }
        if (httpd_query_key_value(_query, "delete", _filename, 100) == ESP_OK)
        {
            fn.append(_filename);
            _file_del = true;
            ESP_LOGD(TAG, "Delete Default File: %s", fn.c_str());
        }

    }

    if (_task.compare("emptyfirmwaredir") == 0)
    {
        ESP_LOGD(TAG, "Start empty directory /firmware");
        delete_all_in_directory("/sdcard/firmware");
        std::string zw = "firmware directory deleted - v2\n";
        ESP_LOGD(TAG, "%s", zw.c_str());
        printf("Ausgabe: %s\n", zw.c_str());
    
        httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
        httpd_resp_send(req, zw.c_str(), strlen(zw.c_str())); 
        /* Respond with an empty chunk to signal HTTP response completion */
        httpd_resp_send_chunk(req, NULL, 0);  

        ESP_LOGD(TAG, "Done empty directory /firmware");
        return ESP_OK;
    }

    if (_task.compare("update") == 0)
    {
        std::string filetype = toUpper(getFileType(fn));
        if (filetype.length() == 0)
        {
            return ota_send_error(req, "400 Bad Request", "Update failed - no file specified (zip, bin, tfl, tlite)");
        }

        if ((filetype == "TFLITE") || (filetype == "TFL"))
        {
            // Lands in the LittleFS settings partition (448 KB in flash): it can run out of space.
            return ota_install_model(req, fn);
        }

        if (filetype == "ZIP")
        {
            // Web pages are on the read-only card partition 1: refuse and drop the staged ZIP
            // from /sdcard/firmware/ so it does not sit on the card.
            ota_delete_card_file(fn);
            return ota_send_error(req, "409 Conflict", OTA_HTML_READONLY_MSG);
        }

        if (filetype == "BIN")
        {
            // The same image checks as at boot (ota_update_task(), which has no force): say so now instead of rebooting
            // into a refusal that only the log shows
            std::string image_err;
            bool image_ok;
            {
                SdLongWaitScope long_wait;   // reads the staged image start off the card; only the card work
                image_ok = ota_check_staged_image(fn, image_err);
                if (!image_ok) {
                    DeleteFile(fn);
                }
            }
            if (!image_ok) {
                return ota_send_error(req, "409 Conflict", "Update refused, " + fn + " deleted: " + image_err +
                                      ". /ota only installs firmware images of this fork (an ESP32 "
                                      "app image of another AI-on-the-edge build can still be flashed with POST "
                                      "/ota_direct?force=1).\n");
            }

            // The web page reboots after this to install the update: refuse while this firmware is not confirmed, as that
            // reboot would go back to the previous firmware (and CheckUpdate() would not install it before the confirmation)
            std::string pending_msg;
            if (!ota_reboot_allowed("/ota", pending_msg)) {
                ota_delete_card_file(fn);
                return ota_send_error(req, "503 Service Unavailable", "Update refused: " + pending_msg);
            }

            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Update for reboot");
            int update_txt = ota_write_update_txt(fn);
            if (update_txt == 1) {
                return ota_send_error(req, "503 Service Unavailable",
                                      "Update failed - cannot write /sdcard/update.txt (card partition 2 not available), so /ota "
                                      "cannot stage the update.\nUpload the firmware .bin directly to flash instead: POST it to "
                                      "/ota_direct, e.g.\ncurl -H \"Content-Type: application/octet-stream\" --data-binary "
                                      "@firmware.bin http://<host>/ota_direct\n");
            }
            if (update_txt != 0) {
                return ota_send_error(req, "503 Service Unavailable",
                                      "Update failed - writing /sdcard/update.txt failed (card error?). Use /ota_direct "
                                      "to write the firmware .bin directly to flash.");
            }

            std::string zw = "reboot\n";
            httpd_resp_sendstr_chunk(req, zw.c_str());
            httpd_resp_sendstr_chunk(req, NULL);  
            ESP_LOGD(TAG, "Send reboot");
            return ESP_OK;                

        }

/*
        if (filetype == "BIN")
        {
            const char* resp_str; 

            DeleteMainFlowTask();
            gpio_handler_deinit();
            if (ota_update_task(fn))
            {
                std::string zw = "reboot\n";
                httpd_resp_sendstr_chunk(req, zw.c_str());
                httpd_resp_sendstr_chunk(req, NULL);  
                ESP_LOGD(TAG, "Send reboot");
                return ESP_OK;                
            }

            resp_str = "Error during Firmware Update!!!\nPlease check output of console.";
            httpd_resp_send(req, resp_str, strlen(resp_str));  

            #ifdef DEBUG_DETAIL_ON 
                LogFile.WriteHeapInfo("handler_ota_update - Done");    
            #endif

            return ESP_OK;
        }
*/

        return ota_send_error(req, "400 Bad Request", "Update failed - no valid file specified (zip, bin, tfl, tlite)!");
    }


    if (_task.compare("unziphtml") == 0)
    {
        ESP_LOGD(TAG, "Task unziphtml");
        // Upstream emptied /sdcard/html and unzipped /sdcard/firmware/html.zip into it.
        // The web pages are on the read-only card partition 1 now: refuse.
        return ota_send_error(req, "409 Conflict", OTA_HTML_READONLY_MSG);
    }

    if (_file_del && isWlanSecretFile(fn.c_str())) // WiFi settings (passwords) can't be deleted this way
    {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Not allowed to delete wlan.ini");
        return ESP_FAIL;
    }

    if (_file_del)
    {
        ESP_LOGD(TAG, "Delete !! _file_del: %s", fn.c_str());
        int _result;
        {
            SdLongWaitScope long_wait;   // writing work (FatFS unlink on the card); only the card work
            struct stat file_stat;
            _result = stat(fn.c_str(), &file_stat);
            if (_result == 0) {
                ESP_LOGD(TAG, "Deleting file: %s", fn.c_str());
                /* Delete file */
                unlink(fn.c_str());
            }
        }
        ESP_LOGD(TAG, "Ergebnis %d\n", _result);
        if (_result != 0) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "File does not exist: " + fn);
        }
        /* Respond with an empty chunk to signal HTTP response completion */
        std::string zw = "file deleted\n";
        ESP_LOGD(TAG, "%s", zw.c_str());
        httpd_resp_send(req, zw.c_str(), strlen(zw.c_str()));
        httpd_resp_send_chunk(req, NULL, 0);
        return ESP_OK;
    }

    string zw = "ota without parameter - should not be the case!";
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_send(req, zw.c_str(), strlen(zw.c_str())); 
    httpd_resp_send_chunk(req, NULL, 0);  

    LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "ota without parameter - should not be the case!");

/*  
    const char* resp_str;    

    DeleteMainFlowTask();
    gpio_handler_deinit();
    if (ota_update_task(fn))
    {
        resp_str = "Firmware Update Successfull! You can restart now.";
    }
    else
    {
        resp_str = "Error during Firmware Update!!! Please check console output.";
    }

    httpd_resp_send(req, resp_str, strlen(resp_str));  
*/

    #ifdef DEBUG_DETAIL_ON 
        LogFile.WriteHeapInfo("handler_ota_update - Done");    
    #endif

    return ESP_OK;
}


void hard_restart() 
{
  esp_task_wdt_config_t twdt_config = {
    .timeout_ms = 1,
    .idle_core_mask = (1 << portNUM_PROCESSORS) - 1,    // Bitmask of all cores
    .trigger_panic = true,
  };
  ESP_ERROR_CHECK(esp_task_wdt_init(&twdt_config));

  esp_task_wdt_add(NULL);
  while(true);
}


void task_reboot(void *DeleteMainFlow)
{
    // Mark the reboot as planned (RTC RAM, survives esp_restart; nothing written to the card)
    MarkPlannedReboot();

    vTaskDelay(3000 / portTICK_PERIOD_MS);

    if ((bool)DeleteMainFlow) {
        DeleteMainFlowTask();  // Kill autoflow task if executed in extra task, if not don't kill parent task
    }

    Camera.LightOnOff(false);
    StatusLEDOff();

    /* Stop service tasks */
    #ifdef ENABLE_MQTT
        MQTTdestroy_client(true);
    #endif //ENABLE_MQTT
    gpio_handler_destroy();
    esp_camera_deinit();
    WIFIDestroy();

    vTaskDelay(3000 / portTICK_PERIOD_MS);
    storage_service_flush_all(); // write the text logs' RAM blocks (last lines before the reboot)
    esp_restart();      // Reset type: CPU reset (Reset both CPUs)

    vTaskDelay(5000 / portTICK_PERIOD_MS);
    hard_restart();     // Reset type: System reset (Triggered by watchdog), if esp_restart stalls (WDT needs to be activated)

    LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Reboot failed!");
    vTaskDelete(NULL); //Delete this task if it comes to this point
}


void doReboot()
{
    ota_before_reboot("reboot"); // A not yet confirmed firmware: confirm now if possible, else the reboot rolls back
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Reboot triggered by Software (5s)");
    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Reboot in 5sec");

    BaseType_t xReturned = xTaskCreate(&task_reboot, "task_reboot", configMINIMAL_STACK_SIZE * 4, (void*) true, 10, NULL);
    if( xReturned != pdPASS )
    {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "task_reboot not created -> force reboot without killing flow");
        task_reboot((void*) false);
    }
    vTaskDelay(10000 / portTICK_PERIOD_MS); // Prevent serving web client fetch response until system is shuting down
}


void doRebootOTA()
{
    // An OTA reboot is planned too (upstream never marked it). Marked first (RTC RAM only), as this path always
    // restarts: a crash or watchdog in the confirm attempt, the log write or the camera de-init below is part of the
    // planned reboot, not a crash
    MarkPlannedReboot();
    ota_before_reboot("OTA reboot"); // A not yet confirmed firmware: confirm now if possible, else the reboot rolls back
    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Reboot in 5sec");

    Camera.LightOnOff(false);
    StatusLEDOff();
    esp_camera_deinit();

    vTaskDelay(5000 / portTICK_PERIOD_MS);
    storage_service_flush_all(); // write the text logs' RAM blocks (last lines before the reboot)
    esp_restart();      // Reset type: CPU reset (Reset both CPUs)

    vTaskDelay(5000 / portTICK_PERIOD_MS);
    hard_restart();     // Reset type: System reset (Triggered by watchdog), if esp_restart stalls (WDT needs to be activated)
}


esp_err_t handler_reboot(httpd_req_t *req)
{
    #ifdef DEBUG_DETAIL_ON     
        LogFile.WriteHeapInfo("handler_reboot - Start");
    #endif    

    LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "handler_reboot");

    std::string pending_msg;
    if (!ota_reboot_allowed("/reboot", pending_msg)) {
        return ota_send_error(req, "503 Service Unavailable", "Reboot refused: " + pending_msg);
    }

    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "!!! System will restart within 5 sec!!!");

    std::string response = 
        "<html><head><script>"
            "function m(h) {"
                "document.getElementById('t').innerHTML=h;"
                "setInterval(function (){h +='.'; document.getElementById('t').innerHTML=h;"
                "fetch('reboot_page.html',{mode: 'no-cors'}).then(r=>{parent.location.href=('index.html');})}, 1000);"
            "}</script></head></html><body style='font-family: arial'><h3 id=t></h3>"
            "<script>m('Rebooting!<br>The page will automatically reload in around 25..60s.<br><br>');</script>"
            "</body></html>";

    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_send(req, response.c_str(), strlen(response.c_str()));
    
    doReboot();

    #ifdef DEBUG_DETAIL_ON 
        LogFile.WriteHeapInfo("handler_reboot - Done");    
    #endif

    return ESP_OK;
}


/* Direct firmware update to flash, no SD card needed (a separate endpoint for scripts; /ota without a card
 * answers 503 and points here). The POST body is the raw firmware .bin (firmware.bin from the release zip).
 * Usage (add -u user:pass if basic auth is set):
 *   curl -H "Content-Type: application/octet-stream" --data-binary @firmware.bin http://<host>/ota_direct
 * - Content-Type must be application/octet-stream. A web page on another site can only send that with a CORS
 *   preflight, which this server does not answer, so it cannot flash the device (basic auth is off by default).
 * - The image must be an app for this chip, of this project (same project_name) and carry this fork's marker
 *   (aiote_fork_app_desc, see ota_check_image()); ?force=1 skips the project name and marker checks (e.g. to go back
 *   to the upstream firmware, which then needs the stock partition table and card: see docs/FLASHING.md).
 * - The Host header must be the device's IP address or hostname (basic_auth_host_ok(): no DNS rebinding).
 * - The new app is confirmed only once WiFi has an IP address, the web server runs and the flow start settled (or
 *   OTA_CONFIRM_FALLBACK_MS later), else the bootloader goes back to the previous app (see "App rollback" above).
 *   While the running app is not confirmed yet, an update is refused (503).
 */
#define OTA_DIRECT_BUFSIZE              SERVER_OTA_SCRATCH_BUFSIZE  // Chunk size; reuses ota_write_data (see handler)
#define OTA_DIRECT_MAX_RECV_TIMEOUTS    6               // Consecutive recv timeouts (recv_wait_timeout each) before giving up
#define OTA_DIRECT_FLOW_STOP_TIMEOUT_MS (60 * 1000)     // Max wait for a running flow round to finish (blocks the web server)
#define OTA_DIRECT_MAX_DRAIN_LEN        (16 * 1024)     // A rejected body up to this size is read before replying

/* Set once the flow task was suspended at an unknown point (StopMainFlowTaskAtSafePoint timed out). It may hold
 * the SD card, LogFile or console (stdout) locks, so from then on only esp_rom_printf is used for logging and the
 * device restarts with esp_restart() directly. Never cleared: every such path restarts. */
static bool ota_direct_flow_suspended = false;

/* Set once the flow was stopped at a safe point for the update. Until then ota_direct_log() does not use LogFile:
 * a running flow round may hold its lock on a hanging card, which would stall the web server task. Never cleared:
 * every path after the stop restarts. */
static bool ota_direct_flow_stopped = false;

/* True while the OTA LED code (StatusLED(AP_OR_OTA, 1, true)) of /ota_direct blinks */
static bool ota_direct_led_on = false;

/* Stop the OTA LED code after a failed /ota_direct that does not restart, so later LED codes show again */
static void ota_direct_led_off(void)
{
    if (ota_direct_led_on) {
        StatusLEDOff();
        ota_direct_led_on = false;
    }
}


static void ota_direct_log(esp_log_level_t level, const std::string &msg)
{
    if (ota_direct_flow_suspended) {
        esp_rom_printf("%s: %s\n", TAG, msg.c_str());   // No locks (console, SD card, LogFile)
    }
    else if (!ota_direct_flow_stopped) {
        ESP_LOG_LEVEL(level, TAG, "%s", msg.c_str());   // Console and syslog only, no card (see ota_direct_flow_stopped)
    }
    else {
        LogFile.WriteToFile(level, TAG, msg);
    }
}


static void ota_direct_send(httpd_req_t *req, const char *status, const std::string &msg)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_send(req, msg.c_str(), msg.length());
}


/* Restart after the flow was stopped for the update (successful or not). If the flow task is parked at a safe
 * point, doRebootOTA() first marks the reboot as planned (it always restarts), then switches the light off and
 * deinitialises the camera (it also writes to the log, so to the SD card if one is there, and flushes the
 * preallocated text logs). If it was suspended mid-round, restart directly: the round may be using the camera, the
 * SD card or the log. Does not return. */
static void ota_direct_restart(void)
{
    if (ota_direct_flow_suspended) {
        ota_arm_reset_backstop(OTA_DIRECT_BACKSTOP_RESTART_MS); // esp_restart() may hang on a lock
        MarkPlannedReboot(); // RTC RAM only, no lock. No storage_service_flush_all(): the suspended flow may hold its lock
        vTaskDelay(5000 / portTICK_PERIOD_MS); // Let the response go out
        esp_restart();
    }
    doRebootOTA();
}


/* Receive up to len bytes, retrying on socket timeouts.
 * Returns the number of bytes received (> 0), or -1 if the connection failed or was closed. */
static int ota_direct_recv(httpd_req_t *req, char *buf, size_t len)
{
    int timeouts = 0;
    while (true) {
        int ret = httpd_req_recv(req, buf, len);
        if (ret > 0) {
            return ret;
        }
        if ((ret == HTTPD_SOCK_ERR_TIMEOUT) && (++timeouts <= OTA_DIRECT_MAX_RECV_TIMEOUTS)) {
            ota_direct_log(ESP_LOG_WARN, "ota_direct: receive timeout, retrying (" + std::to_string(timeouts) + ")");
            continue;
        }
        ota_direct_log(ESP_LOG_ERROR, "ota_direct: receive failed (" + std::to_string(ret) + ")");
        return -1;
    }
}


/* Log and report a failed direct update. unread: request body bytes not read yet.
 * reboot (the flow was stopped for the update): reply, then restart, so the device comes back to normal
 * operation; the boot partition was not changed, so the old firmware starts again. Does not return.
 * Otherwise: a small unread body is read first, so the client gets the reply on a clean connection (ESP_OK).
 * A larger one is left unread: the reply says "Connection: close" and ESP_FAIL makes the server close the socket. */
static esp_err_t ota_direct_fail(httpd_req_t *req, const char *status, const std::string &msg, size_t unread, bool reboot)
{
    ota_direct_log(ESP_LOG_ERROR, "ota_direct: " + msg);
    std::string body = "Firmware update failed: " + msg + "\n";
    if (!reboot) {
        ota_direct_led_off(); // No restart follows: let later LED codes show again
    }

    bool drain = !reboot && (unread <= OTA_DIRECT_MAX_DRAIN_LEN);
    while (drain && (unread > 0)) {
        int n = ota_direct_recv(req, ota_write_data, (unread < OTA_DIRECT_BUFSIZE) ? unread : OTA_DIRECT_BUFSIZE);
        if (n < 0) {
            return ESP_FAIL; // Connection is gone, no reply possible
        }
        unread -= n;
    }

    if (unread > 0) {
        httpd_resp_set_hdr(req, "Connection", "close");
    }
    if (reboot) {
        body += "The flow was stopped for the update, so the device reboots now with the old firmware.\n";
    }
    ota_direct_send(req, status, body);

    if (reboot) {
        ota_direct_restart(); // Does not return
    }
    return (unread > 0) ? ESP_FAIL : ESP_OK;
}


/* True if the request's Content-Type is application/octet-stream (parameters after ';' allowed) */
static bool ota_direct_content_type_ok(httpd_req_t *req)
{
    char value[64];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", value, sizeof(value)) != ESP_OK) {
        return false; // Missing or too long
    }
    std::string type = toLower(std::string(value));
    size_t end = type.find_first_of("; \t");
    if (end != std::string::npos) {
        type.resize(end);
    }
    return (type == "application/octet-stream");
}


/* True if the query has force=1 */
static bool ota_direct_force(httpd_req_t *req)
{
    char query[64];
    char value[8];
    return (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) &&
           (httpd_query_key_value(query, "force", value, sizeof(value)) == ESP_OK) &&
           (strcmp(value, "1") == 0);
}


/* Runs on the web server task. ota_write_data is shared with ota_update_task() (the /ota path on this same task
 * and the boot-time update.txt path, which never returns before the web server starts), so it is never used
 * concurrently: httpd runs one handler at a time and no handler here is asynchronous. */
static esp_err_t handler_ota_direct(httpd_req_t *req)
{
    const size_t image_min_len = ota_image_check_len;
    static_assert(OTA_DIRECT_BUFSIZE >= ota_image_check_len, "first chunk must hold the image header and both descriptions");

    ota_direct_log(ESP_LOG_INFO, "ota_direct: firmware upload, " + std::to_string(req->content_len) + " bytes");

    if (!ota_direct_content_type_ok(req)) {
        return ota_direct_fail(req, "415 Unsupported Media Type", "Content-Type must be application/octet-stream, e.g. "
                "curl -H \"Content-Type: application/octet-stream\" --data-binary @firmware.bin http://<host>/ota_direct",
                req->content_len, false);
    }

    if (req->content_len == 0) {
        return ota_direct_fail(req, "411 Length Required", "empty body or no Content-Length; POST the raw firmware .bin, e.g. "
                "curl -H \"Content-Type: application/octet-stream\" --data-binary @firmware.bin http://<host>/ota_direct",
                0, false);
    }

    if (ota_running_app_pending_verify()) { // esp_ota_begin() would refuse (ESP_ERR_OTA_ROLLBACK_INVALID_STATE)
        return ota_direct_fail(req, "503 Service Unavailable", "the running firmware is not confirmed yet (it is once WiFi "
                "and the web server are up and the first flow round finished, at most " +
                std::to_string(OTA_CONFIRM_FALLBACK_MS / 1000) + " s after WiFi and the web server are up); try again in a "
                "minute or two", req->content_len, false);
    }

    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        return ota_direct_fail(req, "500 Internal Server Error", "no OTA app partition to write to", req->content_len, false);
    }

    if (req->content_len > update_partition->size) {
        return ota_direct_fail(req, "413 Payload Too Large", "image (" + std::to_string(req->content_len) +
                " bytes) is larger than the OTA partition (" + std::to_string(update_partition->size) + " bytes)",
                req->content_len, false);
    }

    if (req->content_len < image_min_len) {
        return ota_direct_fail(req, "400 Bad Request", "body too small to be a firmware image", req->content_len, false);
    }

    char *buf = ota_write_data;

    // Receive the first chunk and check the image before stopping anything
    size_t remaining = req->content_len;
    size_t filled = 0;
    size_t first_len = (remaining < OTA_DIRECT_BUFSIZE) ? remaining : OTA_DIRECT_BUFSIZE;
    while (filled < first_len) {
        int n = ota_direct_recv(req, buf + filled, first_len - filled);
        if (n < 0) {
            return ESP_FAIL; // Connection is gone, no reply possible
        }
        filled += n;
    }
    remaining -= filled;

    std::string hard_err, soft_err, new_version;
    ota_check_image(buf, filled, hard_err, soft_err, new_version);
    if (!hard_err.empty()) {
        return ota_direct_fail(req, "400 Bad Request", hard_err, remaining, false);
    }
    if (!soft_err.empty()) {
        if (!ota_direct_force(req)) {
            return ota_direct_fail(req, "400 Bad Request", soft_err + "; add ?force=1 to flash it anyway (then the camera "
                    "may need a USB flash to come back)", remaining, false);
        }
        ota_direct_log(ESP_LOG_WARN, "ota_direct: flashing it anyway (force=1): " + soft_err);
    }

    ota_direct_log(ESP_LOG_INFO, "ota_direct: new firmware version: " + new_version);

    // Stop the flow at a safe point, so no round / camera / SD card access runs during the flash write.
    // If a round does not finish in time (e.g. hangs on a failing card), the flow task is suspended instead.
    bool flow_was_running = false;
    if (!StopMainFlowTaskAtSafePoint(OTA_DIRECT_FLOW_STOP_TIMEOUT_MS, &flow_was_running)) {
        ota_direct_flow_suspended = true;
        ota_arm_reset_backstop(OTA_DIRECT_BACKSTOP_UPDATE_MS); // From here on any lock may never be released
        // The suspended flow may be stopped mid camera wake: its wake-in-progress marker would make a backstop
        // watchdog reset count as a crash in a wake (camera wake reboot-loop guard). Clear only that marker now
        // (RTC RAM only, no lock). Not MarkPlannedReboot() yet: the upload can take minutes, and a real crash in
        // that time must still be seen as one (panic log level; with the wake-failure reboot count at 2 or more the
        // guard's crash backstop). Trade-off: a backstop reset during the upload is an unplanned watchdog reset, so
        // with that count it boots into the fallback instead of probation. ota_direct_restart() marks the restart
        // itself as planned.
        Camera.AbandonWakeMarker();
        ota_direct_log(ESP_LOG_WARN, "ota_direct: flow round did not finish in time, flow task suspended for the update");
    }
    else {
        ota_direct_flow_stopped = true; // No flow round runs any more: LogFile can be used
        if (flow_was_running) {
            ota_direct_log(ESP_LOG_INFO, "ota_direct: flow stopped for the update");
        }
    }

    StatusLED(AP_OR_OTA, 1, true);  // Signaling an OTA update
    ota_direct_led_on = true;

    ota_direct_log(ESP_LOG_INFO, "ota_direct: writing to partition " + std::string(update_partition->label) +
            " at offset " + std::to_string(update_partition->address));

    esp_ota_handle_t update_handle = 0;
    esp_err_t err = esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &update_handle);
    if (err != ESP_OK) {
        return ota_direct_fail(req, "500 Internal Server Error", "esp_ota_begin failed (" + std::string(esp_err_to_name(err)) + ")",
                remaining, flow_was_running);
    }

    bool recv_failed = false;
    size_t written = 0;
    err = esp_ota_write(update_handle, buf, filled);
    if (err == ESP_OK) {
        written += filled;
    }

    while ((err == ESP_OK) && (remaining > 0)) {
        int n = ota_direct_recv(req, buf, (remaining < OTA_DIRECT_BUFSIZE) ? remaining : OTA_DIRECT_BUFSIZE);
        if (n < 0) {
            recv_failed = true;
            break;
        }
        remaining -= n;
        err = esp_ota_write(update_handle, buf, n);
        if (err == ESP_OK) {
            written += n;
        }
    }

    if (recv_failed || (err != ESP_OK)) {
        esp_ota_abort(update_handle);
        std::string reason = recv_failed ? "connection lost after " + std::to_string(written) + " bytes"
                                         : "esp_ota_write failed (" + std::string(esp_err_to_name(err)) + ")";
        if (recv_failed && !flow_was_running) {
            ota_direct_log(ESP_LOG_ERROR, "ota_direct: " + reason);
            ota_direct_led_off(); // No restart follows: let later LED codes show again
            return ESP_FAIL; // Connection is gone, no reply possible
        }
        return ota_direct_fail(req, "500 Internal Server Error", reason, remaining, flow_was_running);
    }

    err = esp_ota_end(update_handle); // Validates the image (checksum / hash, chip id)
    if (err != ESP_OK) {
        std::string reason = (err == ESP_ERR_OTA_VALIDATE_FAILED) ? "image validation failed, image is corrupted"
                                                                    : "esp_ota_end failed (" + std::string(esp_err_to_name(err)) + ")";
        return ota_direct_fail(req, "400 Bad Request", reason, 0, flow_was_running);
    }

    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        return ota_direct_fail(req, "500 Internal Server Error",
                "esp_ota_set_boot_partition failed (" + std::string(esp_err_to_name(err)) + ")", 0, flow_was_running);
    }

    ota_direct_log(ESP_LOG_INFO, "ota_direct: " + std::to_string(written) + " bytes written and verified, rebooting");
    ota_direct_send(req, "200 OK", "Firmware update successful (" + std::to_string(written) + " bytes). Rebooting in 5s.\n");
    ota_direct_restart(); // Waits 5s (response goes out), then restarts
    return ESP_OK;
}


void register_server_ota_sdcard_uri(httpd_handle_t server)
{
    ESP_LOGI(TAG, "Registering URI handlers");
    
    httpd_uri_t camuri = { };
    // State-changing GET endpoints: also check the Host header (DNS rebinding), see basic_auth_host_ok()
    camuri.method    = HTTP_GET;
    camuri.uri       = "/ota";
    camuri.handler = APPLY_HOST_CHECK_AND_BASIC_AUTH_FILTER(handler_ota_update);
    camuri.user_ctx  = (void*) "Do OTA";    
    httpd_register_uri_handler(server, &camuri);

    camuri.method    = HTTP_GET;
    camuri.uri       = "/reboot";
    camuri.handler = APPLY_HOST_CHECK_AND_BASIC_AUTH_FILTER(handler_reboot);
    camuri.user_ctx  = (void*) "Reboot";    
    httpd_register_uri_handler(server, &camuri);

    camuri.method    = HTTP_POST;   // POST: the Host header is always checked (basic_auth_request_filter)
    camuri.uri       = "/ota_direct";
    camuri.handler = APPLY_BASIC_AUTH_FILTER(handler_ota_direct);
    camuri.user_ctx  = (void*) "Direct OTA";
    if ((server != NULL) && (httpd_register_uri_handler(server, &camuri) == ESP_OK)) {
        ota_httpd_started = true;   // The web server runs (with /ota_direct): task_ota_confirm may confirm the app
    }
    else {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Cannot register /ota_direct (web server not running?)");
    }

}
