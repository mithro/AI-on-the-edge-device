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
// free blocks for its own metadata, and config.ini / reference images live there too).
static const size_t OTA_MODEL_MIN_FREE_BYTES = 32 * 1024;

esp_err_t handler_reboot(httpd_req_t *req);
static bool ota_update_task(std::string fn);

std::string _file_name_update;
bool initial_setup = false;


static void infinite_loop(void)
{
    int i = 0;
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "When a new firmware is available on the server, press the reset button to download it");
    while(1) {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Waiting for a new firmware... (" + to_string(++i) + ")");
        vTaskDelay(1000 / portTICK_PERIOD_MS);
    }
}


void task_do_Update_ZIP(void *pvParameter)
{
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
        ota_update_task(_file_name_update);
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Trigger reboot due to firmware update");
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
    if (ota_running_app_pending_verify()) {
        // esp_ota_begin() refuses while this app is not confirmed: keep update.txt for the boot after the confirmation
        if (FileExists("/sdcard/update.txt")) {
            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Pending update.txt left for the next boot: this firmware is not confirmed yet");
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
	LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Start update process (" + _file_name_update + ")");


    xTaskCreate(&task_do_Update_ZIP, "task_do_Update_ZIP", configMINIMAL_STACK_SIZE * 35, NULL, tskIDLE_PRIORITY+1, NULL);
    while(1) { // wait until reboot within task_do_Update_ZIP
        vTaskDelay(1000 / portTICK_PERIOD_MS);
    }
}


static bool ota_update_task(std::string fn)
{
    esp_err_t err;
    /* update handle : set by esp_ota_begin(), must be freed via esp_ota_end() */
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
    ESP_LOGI(TAG, "Writing to partition subtype %d at offset 0x%x",
             update_partition->subtype, (unsigned int)update_partition->address);
//    assert(update_partition != NULL);

    int binary_file_length = 0;

    // deal with all receive packet 
    bool image_header_was_checked = false;

    int data_read;     

    FILE* f = fopen(fn.c_str(), "rb");     // previously only "r

    if (f == NULL) { // File does not exist
        return false;
    }

    data_read = fread(ota_write_data, 1, SERVER_OTA_SCRATCH_BUFSIZE, f);

    while (data_read > 0) {
        if (data_read < 0) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Error: SSL data read error");
            return false;
        } else if (data_read > 0) {
            if (image_header_was_checked == false) {
                esp_app_desc_t new_app_info;
                if (data_read > sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t)) {
                    // check current version with downloading
                    memcpy(&new_app_info, &ota_write_data[sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t)], sizeof(esp_app_desc_t));
                    ESP_LOGI(TAG, "New firmware version: %s", new_app_info.version);

                    esp_app_desc_t running_app_info;
                    if (esp_ota_get_partition_description(running, &running_app_info) == ESP_OK) {
                        ESP_LOGI(TAG, "Running firmware version: %s", running_app_info.version);
                    }

                    const esp_partition_t* last_invalid_app = esp_ota_get_last_invalid_partition();
                    esp_app_desc_t invalid_app_info;
                    if (esp_ota_get_partition_description(last_invalid_app, &invalid_app_info) == ESP_OK) {
                        ESP_LOGI(TAG, "Last invalid firmware version: %s", invalid_app_info.version);
                    }

                    // check current version with last invalid partition
                    if (last_invalid_app != NULL) {
                        if (memcmp(invalid_app_info.version, new_app_info.version, sizeof(new_app_info.version)) == 0) {
                            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "New version is the same as invalid version");
                            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Previously, there was an attempt to launch the firmware with " + 
                                    string(invalid_app_info.version) + " version, but it failed");
                            LogFile.WriteToFile(ESP_LOG_WARN, TAG, "The firmware has been rolled back to the previous version");
                            infinite_loop();
                        }
                    }

/*
                    if (memcmp(new_app_info.version, running_app_info.version, sizeof(new_app_info.version)) == 0) {
                        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Current running version is the same as a new. We will not continue the update");
                        infinite_loop();
                    }
*/
                    image_header_was_checked = true;

                    err = esp_ota_begin(update_partition, OTA_SIZE_UNKNOWN, &update_handle);
                    if (err != ESP_OK) {
                        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "esp_ota_begin failed (" + string(esp_err_to_name(err)) + ")");
                        return false;
                    }
                    ESP_LOGI(TAG, "esp_ota_begin succeeded");
                } else {
                    LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "received package is not fit len");
                    return false;
                }
            }            
            err = esp_ota_write( update_handle, (const void *)ota_write_data, data_read);
            if (err != ESP_OK) {
                return false;
            }
            binary_file_length += data_read;
            ESP_LOGD(TAG, "Written image length %d", binary_file_length);
        } else if (data_read == 0) {
           //
           // * As esp_http_client_read never returns negative error code, we rely on
           // * `errno` to check for underlying transport connectivity closure if any
           //
            if (errno == ECONNRESET || errno == ENOTCONN) {
                LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Connection closed, errno = " + to_string(errno));
                break;
            }
        }
        data_read = fread(ota_write_data, 1, SERVER_OTA_SCRATCH_BUFSIZE, f);
    }
    fclose(f);  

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

    }
//    ESP_LOGI(TAG, "Prepare to restart system!");
//    esp_restart();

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
 * ESP_OTA_IMG_PENDING_VERIFY. task_ota_confirm() marks it valid only once WiFi has an IP address and the web server
 * runs (register_server_ota_sdcard_uri() was called), on both the card and the no-card path. If that does not happen
 * within OTA_ROLLBACK_CONFIRM_TIMEOUT_MS (e.g. the app panics in a loop, never joins WiFi or never starts httpd,
 * or app_main returned early), the app is marked invalid and the device restarts: the bootloader then starts the
 * previous app. A reset (panic, watchdog) while the state is still pending verify has the same effect, as the
 * bootloader marks a pending app as aborted on the next boot.
 * An app flashed over USB has state ESP_OTA_IMG_UNDEFINED (otadata erased or not changed): nothing to do. */
#define OTA_ROLLBACK_CONFIRM_TIMEOUT_MS (5 * 60 * 1000)     // From CheckOTAUpdate() (early in app_main)
#define OTA_ROLLBACK_POLL_MS            1000
#define OTA_ROLLBACK_TASK_STACK_SIZE    4096

static std::atomic<bool> ota_httpd_started(false);         // Set by register_server_ota_sdcard_uri()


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


static void task_ota_confirm(void *pvParameter)
{
    const TickType_t start = xTaskGetTickCount();

    while (true) {
        if (ota_httpd_started && ota_sta_has_ip()) {
            esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
            if (err == ESP_OK) {
                LogFile.WriteToFile(ESP_LOG_INFO, TAG, "New firmware confirmed (WiFi and web server are up), rollback cancelled");
            }
            else {
                LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Confirming the new firmware failed (" + std::string(esp_err_to_name(err)) +
                                                        "): the next restart goes back to the previous firmware");
            }
            break;
        }

        if ((xTaskGetTickCount() - start) >= pdMS_TO_TICKS(OTA_ROLLBACK_CONFIRM_TIMEOUT_MS)) {
            if (!esp_ota_check_rollback_is_possible()) {
                // No other valid app to go back to: restarting would not help, keep this one
                ESP_LOGE(TAG, "New firmware not confirmed in time (no WiFi IP or web server), but no previous firmware "
                              "to roll back to: keeping it");
                esp_ota_mark_app_valid_cancel_rollback();
                break;
            }
            // ESP_LOG only: no card or LogFile lock that could hang the restart
            ESP_LOGE(TAG, "New firmware not confirmed within %d s (no WiFi IP or web server): rolling back to the "
                          "previous firmware", OTA_ROLLBACK_CONFIRM_TIMEOUT_MS / 1000);
            esp_rom_printf("%s: rollback to the previous firmware\n", TAG);
            ota_arm_reset_backstop(OTA_DIRECT_BACKSTOP_RESTART_MS); // The restart may hang on a lock (WiFi, card)
            esp_ota_mark_app_invalid_rollback_and_reboot(); // Only returns on failure
            esp_restart();  // Still pending verify: the bootloader aborts this app and starts the previous one
        }

        vTaskDelay(pdMS_TO_TICKS(OTA_ROLLBACK_POLL_MS));
    }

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
        return; // Confirmed earlier, flashed over USB (ESP_OTA_IMG_UNDEFINED) or no otadata: nothing to do
    }

    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "New firmware: confirmed once WiFi has an IP address and the web server runs, "
                                           "else back to the previous firmware in " +
                                           std::to_string(OTA_ROLLBACK_CONFIRM_TIMEOUT_MS / 1000) + " s");
    if (xTaskCreate(&task_ota_confirm, "ota_confirm", OTA_ROLLBACK_TASK_STACK_SIZE, NULL, tskIDLE_PRIORITY + 2, NULL) != pdPASS) {
        // Without the task nothing confirms the app: the next restart would roll back. Keep the running app.
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Cannot create the firmware confirm task: confirming the new firmware now");
        esp_ota_mark_app_valid_cancel_rollback();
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
static esp_err_t ota_install_model(httpd_req_t *req, const std::string &staged)
{
    const std::string out = std::string(STORAGE_SETTINGS_MOUNT "/") + getFileFullFileName(staged);
    const std::string tmp = out + ".tmp";
    unlink(tmp.c_str()); // leftover of an interrupted earlier install

    struct stat st;
    if (stat(staged.c_str(), &st) != 0) {
        return ota_send_error(req, "404 Not Found", "Neural Network File install failed: " + staged + " not found.");
    }
    if (!settings_fs_mounted()) {
        DeleteFile(staged);
        return ota_send_error(req, "503 Service Unavailable",
                              "Neural Network File install failed: settings partition " STORAGE_SETTINGS_MOUNT " not mounted.");
    }
    size_t total = 0, used = 0;
    if (esp_littlefs_info(STORAGE_SETTINGS_LABEL, &total, &used) != ESP_OK || used > total) {
        DeleteFile(staged);
        return ota_send_error(req, "500 Internal Server Error",
                              "Neural Network File install failed: cannot read the settings partition size.");
    }
    const uint64_t free_bytes = total - used;
    if ((uint64_t)st.st_size + OTA_MODEL_MIN_FREE_BYTES > free_bytes) {
        DeleteFile(staged);
        return ota_send_error(req, "507 Insufficient Storage",
                              "Neural Network File not installed: " + std::to_string((long)st.st_size) +
                              " bytes would leave less than " + std::to_string(OTA_MODEL_MIN_FREE_BYTES / 1024) +
                              " KiB free in the settings partition (" + std::to_string((unsigned long)(free_bytes / 1024)) +
                              " KiB free). Delete an unused model from " STORAGE_SETTINGS_MOUNT " first, or put the model on "
                              "the card's read-only partition (" STORAGE_MODELS_DIR ") with tools/sdcard.");
    }

    if (!CopyFile(staged, tmp)) {
        unlink(tmp.c_str());
        DeleteFile(staged);
        return ota_send_error(req, "507 Insufficient Storage",
                              "Neural Network File copy to " + tmp + " FAILED (settings partition full?). Old model kept.");
    }
    if (rename(tmp.c_str(), out.c_str()) != 0) {
        int e = errno;
        unlink(tmp.c_str());
        DeleteFile(staged);
        return ota_send_error(req, "500 Internal Server Error",
                              "Neural Network File rename " + tmp + " -> " + out + " FAILED (errno " + std::to_string(e) +
                              "). Old model kept.");
    }
    DeleteFile(staged);
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Model installed: " + out);

    httpd_resp_sendstr_chunk(req, "Neural Network File copied.");
    return httpd_resp_sendstr_chunk(req, NULL);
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
            DeleteFile(fn);
            return ota_send_error(req, "409 Conflict", OTA_HTML_READONLY_MSG);
        }

        if (filetype == "BIN")
        {
           	FILE *pfile;
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Update for reboot");
            pfile = fopen("/sdcard/update.txt", "w");
            if (pfile == NULL) {
                DeleteFile(fn); // the staged firmware cannot be used without update.txt
                return ota_send_error(req, "503 Service Unavailable",
                                      "Update failed - cannot write /sdcard/update.txt (card partition 2 not available), so /ota "
                                      "cannot stage the update.\nUpload the firmware .bin directly to flash instead: POST it to "
                                      "/ota_direct, e.g.\ncurl -H \"Content-Type: application/octet-stream\" --data-binary "
                                      "@firmware.bin http://<host>/ota_direct\n");
            }
            bool written = fwrite(fn.c_str(), fn.length(), 1, pfile) == 1;
            written = (fclose(pfile) == 0) && written;
            if (!written) {
                DeleteFile("/sdcard/update.txt"); // a truncated name would fail at boot
                DeleteFile(fn);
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
        struct stat file_stat;
        int _result = stat(fn.c_str(), &file_stat);
        ESP_LOGD(TAG, "Ergebnis %d\n", _result);
        if (_result == 0) {
            ESP_LOGD(TAG, "Deleting file: %s", fn.c_str());
            /* Delete file */
            unlink(fn.c_str());
        }
        else
        {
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
    LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Reboot in 5sec");

    Camera.LightOnOff(false);
    StatusLEDOff();
    esp_camera_deinit();

    MarkPlannedReboot(); // an OTA reboot is planned too (upstream never marked it)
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
 * - The image must be an app for this chip and of this project (same project_name as the running firmware);
 *   ?force=1 skips the project name check (e.g. to go back to the upstream firmware).
 * - The Host header must be the device's IP address or hostname (basic_auth_host_ok(): no DNS rebinding).
 * - The new app is confirmed only once WiFi has an IP address and the web server runs, else the bootloader goes
 *   back to the previous app (see "App rollback" above). While the running app is not confirmed yet, an update
 *   is refused (503).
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
 * point, doRebootOTA() switches the light off and deinitialises the camera first (it also writes to the log,
 * so to the SD card if one is there, marks the reboot as planned and flushes the preallocated text logs). If it was suspended mid-round, restart directly: the round may be using
 * the camera, the SD card or the log. Does not return. */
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
    const size_t app_desc_offset = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
    const size_t image_min_len = app_desc_offset + sizeof(esp_app_desc_t);
    static_assert(OTA_DIRECT_BUFSIZE >= sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t),
                  "first chunk must hold the image header and app descriptor");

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
                "and the web server are up, within a few seconds); try again in a minute", req->content_len, false);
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

    // Copies: the buffer has no alignment guarantee for the 32 bit fields of esp_app_desc_t
    esp_image_header_t image_header;
    esp_app_desc_t app_desc;
    memcpy(&image_header, buf, sizeof(image_header));
    memcpy(&app_desc, buf + app_desc_offset, sizeof(app_desc));

    if ((image_header.magic != ESP_IMAGE_HEADER_MAGIC) || (app_desc.magic_word != ESP_APP_DESC_MAGIC_WORD)) {
        return ota_direct_fail(req, "400 Bad Request", "not an ESP32 app image (use firmware.bin, not the zip)", remaining, false);
    }

    if ((int)image_header.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
        return ota_direct_fail(req, "400 Bad Request", "image is for another chip (chip id " + std::to_string((int)image_header.chip_id) +
                ", this is " + std::to_string(CONFIG_IDF_FIRMWARE_CHIP_ID) + ")", remaining, false);
    }

    std::string new_project(app_desc.project_name, strnlen(app_desc.project_name, sizeof(app_desc.project_name)));
    const esp_app_desc_t *running_desc = esp_app_get_description();
    if (strncmp(app_desc.project_name, running_desc->project_name, sizeof(app_desc.project_name)) != 0) {
        if (!ota_direct_force(req)) {
            return ota_direct_fail(req, "400 Bad Request", "image is of another project ('" + new_project + "', this is '" +
                    std::string(running_desc->project_name, strnlen(running_desc->project_name, sizeof(running_desc->project_name))) +
                    "'); add ?force=1 to flash it anyway", remaining, false);
        }
        ota_direct_log(ESP_LOG_WARN, "ota_direct: flashing project '" + new_project + "' (force=1)");
    }

    ota_direct_log(ESP_LOG_INFO, "ota_direct: new firmware version: " +
            std::string(app_desc.version, strnlen(app_desc.version, sizeof(app_desc.version))));

    // Stop the flow at a safe point, so no round / camera / SD card access runs during the flash write.
    // If a round does not finish in time (e.g. hangs on a failing card), the flow task is suspended instead.
    bool flow_was_running = false;
    if (!StopMainFlowTaskAtSafePoint(OTA_DIRECT_FLOW_STOP_TIMEOUT_MS, &flow_was_running)) {
        ota_direct_flow_suspended = true;
        ota_arm_reset_backstop(OTA_DIRECT_BACKSTOP_UPDATE_MS); // From here on any lock may never be released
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
