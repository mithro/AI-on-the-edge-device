#include <iostream>
#include <string>
#include <vector>
#include <memory>
#include <regex>

#include "esp_psram.h"
#include "esp_pm.h"

#include "psram.h"

#include "esp_chip_info.h"

// Storage: settings LittleFS in flash + three card partitions (see STORAGE_DESIGN.md) ////
#include "nvs_flash.h"
#include "sd_partitions.h"
#include "settings_fs.h"
#include "storage_paths.h"
#include "storage_service.h"
///////////////////////////////

#include "ClassLogFile.h"

#include "connect_wlan.h"
#include "read_wlanini.h"

#include "server_main.h"
#include "MainFlowControl.h"
#include "server_file.h"
#include "server_ota.h"
#include "time_sntp.h"
#include "configFile.h"
#include "server_main.h"
#include "server_camera.h"
#include "basic_auth.h"

#ifdef ENABLE_MQTT
    #include "server_mqtt.h"
#endif //ENABLE_MQTT
#include "Helper.h"
#include "file_copy.h"
#include "statusled.h"
#include "sdcard_check.h"
#include "syslog.h"
#include "wlan_secret_path.h"
#include <dirent.h>

#include "../../include/defines.h"

#ifdef ENABLE_SOFTAP
    #include "softAP.h"
#endif //ENABLE_SOFTAP

#ifdef DISABLE_BROWNOUT_DETECTOR
    #include "soc/soc.h" 
    #include "soc/rtc_cntl_reg.h" 
#endif

#ifdef DEBUG_ENABLE_SYSINFO
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL( 4, 0, 0 )
    #include "esp_sys.h"
#endif
#endif //DEBUG_ENABLE_SYSINFO

// define `gpio_pad_select_gpip` for newer versions of IDF
#if (ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(4, 3, 0))
#include "esp_rom_gpio.h"
#define gpio_pad_select_gpio esp_rom_gpio_pad_select_gpio
#endif

#ifdef USE_HIMEM_IF_AVAILABLE
    #include "esp32/himem.h"
    #ifdef DEBUG_HIMEM_MEMORY_CHECK
        #include "himem_memory_check.h"
    #endif
#endif

//#ifdef CONFIG_HEAP_TRACING_STANDALONE
#if defined HEAP_TRACING_MAIN_WIFI || defined HEAP_TRACING_MAIN_START
    #include <esp_heap_trace.h>
    #define NUM_RECORDS 300
    static heap_trace_record_t trace_record[NUM_RECORDS]; // This buffer must be in internal RAM
#endif

extern const char *GIT_TAG;
extern const char *GIT_REV;
extern const char *GIT_BRANCH;
extern const char *BUILD_TIME;

extern std::string getFwVersion(void);
extern std::string getHTMLversion(void);
extern std::string getHTMLcommit(void);

std::vector<std::string> splitString(const std::string& str);
void migrateConfiguration(void);
bool setCpuFrequency(void);

static const char *TAG = "MAIN";

static esp_err_t nvsInitStatus = ESP_OK; // Logged to the log file later in app_main (the log file is not available yet here)

/* app_main runs on the main task (CONFIG_ESP_MAIN_TASK_STACK_SIZE). Its own frame stays on that stack for the whole boot,
 * below every deep call it makes (wlan.ini parsing on LittleFS, WiFi init, the setup access point). Boot steps with large
 * locals (line buffers, settings structs) are kept out of line, so their locals only use the stack while they run and do
 * not add to app_main's frame (inlined, they made it 992 instead of 336 bytes and the main task overflowed). */
#define BOOT_STEP __attribute__((noinline))

// sdkconfig.defaults sets 8192. A code/sdkconfig made before that keeps the old value (3584, overflows at boot): delete
// it (it is generated) or set Component config > ESP System Settings > Main task stack size in menuconfig.
#if CONFIG_ESP_MAIN_TASK_STACK_SIZE < 8192
#error "CONFIG_ESP_MAIN_TASK_STACK_SIZE must be at least 8192 (see sdkconfig.defaults): delete code/sdkconfig to regenerate it"
#endif

BOOT_STEP static void Init_NVS(void)
{
    esp_err_t ret = nvs_flash_init();

    // NVS unusable (no free pages, new version, corrupted, ...): erase it and try again. The WiFi driver needs NVS.
    // Skip the retry if there is no NVS partition at all or memory ran out (erasing cannot help).
    if (ret != ESP_OK && ret != ESP_ERR_NOT_FOUND && ret != ESP_ERR_NVS_PART_NOT_FOUND && ret != ESP_ERR_NO_MEM) {
        ESP_LOGW(TAG, "NVS init failed (%s), erasing NVS and retrying", esp_err_to_name(ret));
        esp_err_t eraseRet = nvs_flash_erase();
        if (eraseRet == ESP_OK) {
            ret = nvs_flash_init();
        }
        else {
            ESP_LOGE(TAG, "NVS erase failed (%s)", esp_err_to_name(eraseRet));
        }
    }

    nvsInitStatus = ret;
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed (%s)", esp_err_to_name(ret));
    }
}

// Settings partition first, then the card (one init, MBR, one FatFS volume per partition;
// never formatted), then seed the settings from the card's read-only partition if empty.
// Returns false if the card or any partition is unavailable (sd_partitions_card_present()
// tells which). Boot continues either way. The card error LED codes blink a finite number of
// times: boot goes on (WiFi + API), later codes (WiFi, access point) must still show.
BOOT_STEP static bool Init_Storage(void)
{
    if (!settings_fs_init()) {
        ESP_LOGE(TAG, "Settings partition (" STORAGE_SETTINGS_MOUNT ") not available");
    }

    esp_err_t ret = sd_partitions_init();
    if (ret != ESP_OK) {
        if (ret == ESP_ERR_TIMEOUT) { // Error code: 0x107 --> usually: SD not found
            ESP_LOGE(TAG, "SD card init failed. Check if SD card is properly inserted into SD card slot or try another card");
            StatusLED(SDCARD_INIT, 2, false);
        }
        else {
            ESP_LOGE(TAG, "SD card init failed (0x%x). Check error code or try another card", ret);
            StatusLED(SDCARD_INIT, 3, false);
        }
        return false;
    }

    //sdmmc_card_print_info(stdout, card);  // With activated CONFIG_NEWLIB_NANO_FORMAT --> capacity not printed correctly anymore
    SaveSDCardInfo(sd_partitions_card());

    bool all_mounted = true;
    for (int i = 0; i < STORAGE_PART_COUNT; i++) {
        if (!sd_partitions_is_mounted((storage_part_t)i)) {
            ESP_LOGE(TAG, "SD card partition %d (%s) not available. Prepare the card with tools/sdcard", i + 1,
                     sd_partitions_mount_point((storage_part_t)i));
            all_mounted = false;
        }
    }
    if (!all_mounted) {
        StatusLED(SDCARD_INIT, 1, false); // same code upstream used for "failed to mount FAT filesystem"; finite, boot continues
    }

    // Stock (unprepared) card: one FAT partition with the upstream config/ folder. Not usable for the flow or the
    // web pages (partitions 2 and 3 missing), but its settings still give WiFi + API: seeded / imported from it
    // read only (settings partition present), or, without the settings partition (stock partition table after an
    // OTA from stock firmware), the card is mounted read only at /sdcard the upstream way.
    if (settings_fs_legacy_card()) {
        ESP_LOGE(TAG, "Stock (unprepared) SD card: WiFi + API only. Prepare the card with tools/sdcard (docs/FLASHING.md)");
        settings_fs_mount_legacy_card();
    }

    settings_fs_seed_from_card();
    return all_mounted;
}

// A wlan.ini that can only be read from the card's read-only partition 1: the seed of a card made by an older
// tools/sdcard/prepare_sdcard.py (config_seed/wlan.ini, never seeded), or the top of a stock card. If the card has no
// wlan.ini on partition 2 (the normal import source, tried first and imported after a successful connection), copy it
// into flash, marked unconfirmed (it never connected; see wlan_confirm.h), so the camera still joins WiFi:
// - if flash has no WiFi settings yet, or
// - if the flash settings are unconfirmed (setup access point form, an earlier read-only copy that never connected) and
//   this file was not copied over unconfirmed settings before (so settings entered in the setup access point after it
//   failed are not overwritten again at every boot). Settings typed into the setup form are only replaced once they had
//   their try (a boot without IP for WLAN_UNCONFIRMED_AP_TIMEOUT_MS), and not on the boot that starts the setup access
//   point for them (its page shows the settings that failed). Confirmed flash settings are never replaced from here.
// It cannot be deleted there (read only), so its password stays on the card: re-prepare the card. Never written to or
// deleted from the card.
BOOT_STEP static void ImportWlanFromReadOnlyCard(void)
{
    if (!WlanFlashCopyAvailable()) {
        return; // no settings partition: a stock card's wlan.ini is read in place (settings_fs_mount_legacy_card)
    }
    if (WlanCardCopyAccessible() && FileExists(WLAN_CONFIG_FILE_CARD)) {
        return; // the normal card import source goes first (never read on a failed card)
    }
    if ((FileExists(WLAN_CONFIG_FILE) || FileExists(WLAN_CONFIG_FILE ".bak")) && !WlanFlashCopyUnconfirmed()) {
        return; // confirmed flash settings (or ones LoadWlanConfig restores): the card is not read at all
    }
#ifdef ENABLE_SOFTAP
    if (SetupAPRequestPending() && WlanFlashCopyUnconfirmed()) {
        return; // this boot starts the setup access point for the unconfirmed flash settings that just failed: keep them
    }
#endif

    const char *source = nullptr;
    if (FileExists(STORAGE_SEED_WLAN_FILE)) {
        source = STORAGE_SEED_WLAN_FILE;
    }
    else if (settings_fs_legacy_card() && FileExists(STORAGE_LEGACY_WLAN_FILE)) {
        source = STORAGE_LEGACY_WLAN_FILE;
    }
    if (source == nullptr) {
        return;
    }

    std::string content;
    FILE *f = fopen(source, "r");
    if (f == NULL) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string("WiFi settings: unable to read ") + source);
        return;
    }
    char buf[64];   // Boot step on the main task: a small chunk, the content goes into the std::string
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && content.size() < 16384) {
        content.append(buf, n);
    }
    bool readError = ferror(f) != 0;
    fclose(f);
    if (readError || content.empty() || content.size() >= 16384) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string("WiFi settings: ") + source + " unreadable, empty or too large, not imported");
        return;
    }

    ImportWlanReadOnlyContent(content, source); // decides (flash copy missing or unconfirmed), writes and logs
}

// True if dir (a folder on the read-only card partition 1) holds a wlan.ini or a copy of it (isWlanSecretFile)
BOOT_STEP static bool ReadOnlyDirHoldsWlanSecret(const char *dir)
{
    DIR *d = opendir(dir);
    if (d == NULL) {
        return false;
    }
    bool found = false;
    struct dirent *entry;
    while (!found && ((entry = readdir(d)) != NULL)) {
        found = (entry->d_type != DT_DIR) && isWlanSecretFile(entry->d_name);
    }
    closedir(d);
    return found;
}

// A WiFi password that stays on the read-only card partition 1 (the firmware cannot delete it there): found
// once at boot (the partition is never written while mounted) and shown in /api/v1/storage and /sysinfo as
// "wlan_secret_on_readonly_card", so it is not only a log line.
BOOT_STEP static void CheckWlanSecretOnReadOnlyCard(void)
{
    bool found = false;
    if (sd_partitions_is_mounted(STORAGE_PART_RO) && !sd_partitions_card_failed()) {
        found = ReadOnlyDirHoldsWlanSecret(STORAGE_SEED_DIR) ||          // older prep tool: config_seed/wlan.ini
                ReadOnlyDirHoldsWlanSecret(STORAGE_RO_MOUNT) ||          // stock card: top-level wlan.ini
                ReadOnlyDirHoldsWlanSecret(STORAGE_LEGACY_CONFIG_DIR);   // stock card: config/wlan.ini
    }
    set_wlan_secret_on_readonly_card(found);
    if (found) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "A wlan.ini (WiFi password) is on the read-only card partition 1, where it "
                                               "can never be deleted: re-prepare the card with tools/sdcard");
    }
}

// Apply the [Syslog] section of config.ini (settings partition in flash) right after storage
// init, so remote syslog also works on a boot with no card, where InitFlow() never runs.
// Same rules as ClassFlowControll::ReadParameter: a missing or commented-out ";[Syslog]"
// section means off. InitFlow() applies the section again when the flow starts.
BOOT_STEP static void Init_Syslog_From_Config(void)
{
    syslog_config_t cfg;
    syslog_config_defaults(&cfg);

    FILE *f = fopen(CONFIG_FILE, "r");
    if (f == NULL) {
        syslog_configure(&cfg);
        return;
    }

    const size_t bufSize = 256;
    std::unique_ptr<char[]> buf(new char[bufSize]);     // Heap, not the main task stack
    bool inSection = false;
    while (fgets(buf.get(), bufSize, f) != NULL) {
        std::string line = trim(std::string(buf.get()));
        if (line.empty() || line[0] == ';' || line[0] == '#') {
            if (line.size() > 1 && line[0] == ';' && line[1] == '[') {
                inSection = false; // commented-out section header
            }
            continue;
        }
        if (line[0] == '[') {
            inSection = (toUpper(line) == "[SYSLOG]");
            continue;
        }
        if (!inSection) {
            continue;
        }
        std::vector<std::string> splitted = ZerlegeZeile(line, " =");
        if (splitted.empty()) {
            continue;
        }
        if (splitted.size() > 2) { // ZerlegeZeile splits on spaces too: "Host = my host"
            ESP_LOGW(TAG, "[Syslog] %s ignored: value must not contain spaces", splitted[0].c_str());
            continue;
        }
        std::string value = splitted.size() > 1 ? splitted[1] : "";
        char err[96];
        if (syslog_config_set(&cfg, splitted[0].c_str(), value.c_str(), err, sizeof(err)) == SYSLOG_CFG_INVALID) {
            ESP_LOGW(TAG, "[Syslog] %s ignored: %s", splitted[0].c_str(), err);
        }
    }
    fclose(f);

    syslog_configure(&cfg);
}

// Apply [System] AllowedHosts of config.ini (settings partition in flash): extra names the Host header check
// accepts (basic_auth_host_ok()), also on a boot with no card, where InitFlow() never runs. InitFlow() applies
// it again when the flow starts (and after a reload). A missing key or a commented-out ";[System]" section
// means no extra names.
BOOT_STEP static void Init_AllowedHosts_From_Config(void)
{
    std::string value;
    FILE *f = fopen(CONFIG_FILE, "r");
    if (f != NULL) {
        const size_t bufSize = 512;
        std::unique_ptr<char[]> buf(new char[bufSize]);     // Heap, not the main task stack
        bool inSection = false;
        while (fgets(buf.get(), bufSize, f) != NULL) {
            std::string line = trim(std::string(buf.get()));
            if (line.empty() || line[0] == ';' || line[0] == '#') {
                if (line.size() > 1 && line[0] == ';' && line[1] == '[') {
                    inSection = false; // commented-out section header
                }
                continue;
            }
            if (line[0] == '[') {
                inSection = (toUpper(line) == "[SYSTEM]");
                continue;
            }
            size_t eq = line.find('=');
            if (inSection && (eq != std::string::npos) && (toUpper(trim(line.substr(0, eq))) == "ALLOWEDHOSTS")) {
                value = trim(line.substr(eq + 1));
            }
        }
        fclose(f);
    }

    std::string rejected = basic_auth_set_allowed_hosts(value);
    if (!rejected.empty()) {
        ESP_LOGW(TAG, "[System] AllowedHosts: ignored invalid names: %s", rejected.c_str());
    }
    if (basic_auth_allowed_host_count() > 0) {
        ESP_LOGI(TAG, "[System] AllowedHosts: %u extra host name(s) for the Host header check", (unsigned)basic_auth_allowed_host_count());
    }
}

extern "C" void app_main(void)
{
    // Planned-reboot marker (RTC RAM): read and clear it before anything else, so that a crash in any
    // later init step (card, camera, WiFi) cannot reboot with the marker still set and look planned.
    CheckIsPlannedReboot();
    // Camera wake reboot-loop guard: guard-reboot flag and wake-in-progress marker (RTC RAM) read and cleared now
    // for the same reason. After CheckIsPlannedReboot(): it reads getIsPlannedReboot() (only an unplanned crash in a
    // camera wake raises the wake-failure reboot count).
    Camera.ReadWakeGuardBootState();

    //#ifdef CONFIG_HEAP_TRACING_STANDALONE
    #if defined HEAP_TRACING_MAIN_WIFI || defined HEAP_TRACING_MAIN_START
        //register a buffer to record the memory trace
        ESP_ERROR_CHECK( heap_trace_init_standalone(trace_record, NUM_RECORDS) );
    #endif
        
    TickType_t xDelay;
        
    #ifdef DISABLE_BROWNOUT_DETECTOR
        WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0); //disable brownout detector
    #endif

    #ifdef HEAP_TRACING_MAIN_START
        ESP_ERROR_CHECK( heap_trace_start(HEAP_TRACE_LEAKS) );
    #endif

    // ********************************************
    // Highlight start of app_main 
    // ********************************************
    ESP_LOGI(TAG, "\n\n\n\n================ Start app_main =================");

    // RAM log ring + syslog sender, before anything logs through LogFile (fork: jomjol_syslog)
    syslog_init();
 
    // Init NVS, settings partition and SD card
    // Without a usable SD card the device still starts camera, WiFi and the API endpoints
    // (camera-only device). Card-only steps and the flow (scheduled capture + AI reading) are skipped.
    // - no card / card does not answer: SYSTEM_STATUS_SDCARD_MISSING (never together with SDCARD_CHECK_BAD)
    // - card answers, but a partition is missing or fails the card check: SYSTEM_STATUS_SDCARD_CHECK_BAD
    // Both are critical: the flow task does not start, the reduced web interface is served.
    // ********************************************
    Init_NVS();
    bool bStorageOK = Init_Storage();
    bool bSDCardMissing = !sd_partitions_card_present();
    if (bSDCardMissing) {
        ESP_LOGE(TAG, "SD card not usable. Continuing without SD card: flow and web UI disabled, API only");
        setSystemStatusFlag(SYSTEM_STATUS_SDCARD_MISSING); // critical: flow task will not be started
    }
    else if (!bStorageOK) {
        setSystemStatusFlag(SYSTEM_STATUS_SDCARD_CHECK_BAD); // a card partition is missing or not mountable
    }
    if (settings_fs_mounted() || settings_fs_legacy_mounted()) {
        Init_Syslog_From_Config(); // remote syslog with or without a card
        Init_AllowedHosts_From_Config(); // Host header check names, with or without a card
    }
    ImportWlanFromReadOnlyCard(); // no wlan.ini on partition 2, and flash has no WiFi settings or unconfirmed ones that had their try (see there)
    CheckWlanSecretOnReadOnlyCard();

    // fork (storage split): no log directories are created any more. The message log and the
    // data CSV are preallocated slot files on partition 2 (made by tools/sdcard/prepare_sdcard.py).
    // storage_service_init() runs below, once the card check says the card is usable.

    // ********************************************
    // Highlight start of logfile logging
    // Default Log Level: INFO -> Everything which needs to be logged during boot should be have level INFO, WARN OR ERROR
    // ********************************************
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "=================================================");
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "==================== Start ======================");
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "=================================================");

    if (nvsInitStatus != ESP_OK) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string("NVS init failed (") + esp_err_to_name(nvsInitStatus) + "): WiFi init will most likely fail");
    }

    // SD card: basic check (read only, see sdcard_check.cpp). Runs whenever a card answered,
    // also when a partition failed to mount, so the log says which partition is missing.
    // Skipped without a card: SDCARD_MISSING already says it all (never also set SDCARD_CHECK_BAD).
    // ********************************************
    int iSDCardStatus = bSDCardMissing ? 0 : SDCardCheckRW();
    if (!bSDCardMissing && iSDCardStatus < 0) {
        // Finite blink: boot continues (WiFi + API), later codes (WiFi, AP) must still show
        if (iSDCardStatus <= -1 && iSDCardStatus >= -2) { // card / partition missing
            StatusLED(SDCARD_CHECK, 1, false);
        }
        else if (iSDCardStatus <= -3 && iSDCardStatus >= -5) { // read error
            StatusLED(SDCARD_CHECK, 2, false);
        }
        setSystemStatusFlag(SYSTEM_STATUS_SDCARD_CHECK_BAD); // reduced web interface going to be loaded
    }

    // A card that answers but has a missing partition or fails the check (e.g. a dying card) is treated
    // like a missing card for the card-only boot steps below: no writes to it, no update from it, no AP
    // because of it. The settings partition (config.ini, wlan.ini) is in flash and does not depend on it.
    bool bSDCardUsable = !bSDCardMissing && bStorageOK && (iSDCardStatus >= 0);

    // Preallocated text logs and image stores on card partitions 2 and 3 (manifests), plus
    // their tick task (block flush, pre-midnight slot clearing). Only on a usable card: like
    // LogFile, nothing is written to a missing card or one that failed the card check. Not
    // started, every storage_* call is a cheap no-op (the RAM log ring and syslog still work).
    // ********************************************
    if (bSDCardUsable) {
        storage_service_init();
    }
    else {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Preallocated text logs / image stores not started: no usable SD card");
    }

    // Create further mandatory writable directories (if not already existing)
    // Correct creation of these folders will be checked with function "SDCardCheckFolderFilePresence"
    // Read-only content (html, models, demo, config seed) is on card partition 1 and is never created here.
    // ********************************************
    if (bSDCardUsable) {
        MakeDir(STORAGE_LOG_MOUNT "/firmware");  // partition 2: mandatory for OTA firmware update (upload staging)
        MakeDir(STORAGE_IMG_TMP_DIR);            // partition 3: work files of the setup pages (alignment marks)
    }
    if (settings_fs_mounted()) {
        MakeDir(STORAGE_SETTINGS_MOUNT "/certs"); // settings LittleFS (flash): mandatory for mqtt certificates
        // Leftover "<name>.jpg.tmp" of a marker copy cut short by a reboot (/editflow?task=copy, CopyFileReplace):
        // the old marker is still in place, the half copy only takes room. wlan.ini.tmp is left to RecoverWlanFile.
        const int removed = RemoveLeftoverJpgTmpFiles(STORAGE_SETTINGS_MOUNT);
        if (removed > 0) {
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Removed " + std::to_string(removed) + " leftover *.jpg.tmp file(s) from "
                                STORAGE_SETTINGS_MOUNT);
        }
    }

    // Check for updates
    // CheckOTAUpdate does not use the SD card, so it always runs: for a freshly flashed firmware it starts task_ota_confirm,
    // which marks it valid only once WiFi has an IP address, the web server runs and the flow start settled (first round
    // finished, or OtaConfirmFlowSettled() from the no-flow paths below; else 120 s later). Otherwise the bootloader rolls back.
    // ********************************************
    CheckOTAUpdate();
    if (bSDCardUsable) {
        CheckUpdate(); // update.txt / zip update from SD card
    }

    // Init external PSRAM
    // ********************************************
    esp_err_t PSRAMStatus = esp_psram_init();
    if (PSRAMStatus == ESP_FAIL) {  // ESP_FAIL -> Failed to init PSRAM
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "PSRAM init failed (" + std::to_string(PSRAMStatus) + ")! PSRAM not found or defective");
        setSystemStatusFlag(SYSTEM_STATUS_PSRAM_BAD);
        StatusLED(PSRAM_INIT, 1, true);
    }
    else { // ESP_OK -> PSRAM init OK --> continue to check PSRAM size
        size_t psram_size = esp_psram_get_size(); // size_t psram_size = esp_psram_get_size(); // comming in IDF 5.0
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "PSRAM size: " + std::to_string(psram_size) + " byte (" + std::to_string(psram_size/1024/1024) + 
                                               "MB / " + std::to_string(psram_size/1024/1024*8) + "MBit)");

        // Check PSRAM size
        // ********************************************
        if (psram_size < (4*1024*1024)) { // PSRAM is below 4 MBytes (32Mbit)
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "PSRAM size >= 4MB (32Mbit) is mandatory to run this application");
            setSystemStatusFlag(SYSTEM_STATUS_PSRAM_BAD);
            StatusLED(PSRAM_INIT, 2, true);
        }
        else { // PSRAM size OK --> continue to check heap size
            size_t _hsize = getESPHeapSize();
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Total heap: " + std::to_string(_hsize) + " byte");

            // Check heap memory
            // ********************************************
            if (_hsize < 4000000) { // Check available Heap memory for a bit less than 4 MB (a test on a good device showed 4187558 bytes to be available)
                LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Total heap >= 4000000 byte is mandatory to run this application");
                setSystemStatusFlag(SYSTEM_STATUS_HEAP_TOO_SMALL);
                StatusLED(PSRAM_INIT, 3, true);
            }
            else { // HEAP size OK --> continue to reserve shared memory block and check camera init
                /* Allocate static PSRAM memory regions */
                if (! reserve_psram_shared_region()) {
                    setSystemStatusFlag(SYSTEM_STATUS_HEAP_TOO_SMALL);
                    StatusLED(PSRAM_INIT, 3, true);
                }
                else { // PSRAM OK
                    // Init camera
                    // ********************************************
                    // Camera wake reboot-loop guard (RTC memory): after repeated reboots caused by failed camera
                    // wakes the camera stays on at 10 MHz (CAMERA_XCLK_MHZ_FALLBACK) for this boot (one warning)
                    Camera.CheckWakeRebootGuard();

                    PowerResetCamera();
                    esp_err_t camStatus = Camera.InitCam();
                    Camera.LightOnOff(false);

                    xDelay = 2000 / portTICK_PERIOD_MS;
                    ESP_LOGD(TAG, "After camera initialization: sleep for: %ldms", (long) xDelay * CONFIG_FREERTOS_HZ/portTICK_PERIOD_MS);
                    vTaskDelay( xDelay );

                    // Check camera init
                    // ********************************************
                    if (camStatus != ESP_OK) { // Camera init failed, retry to init
                        char camStatusHex[33];
                        sprintf(camStatusHex,"0x%02x", camStatus);
                        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Camera init failed (" + std::string(camStatusHex) + "), retrying...");

                        PowerResetCamera();
                        camStatus = Camera.InitCam();
                        Camera.LightOnOff(false);

                        xDelay = 2000 / portTICK_PERIOD_MS;
                        ESP_LOGD(TAG, "After camera initialization: sleep for: %ldms", (long) xDelay * CONFIG_FREERTOS_HZ/portTICK_PERIOD_MS);
                        vTaskDelay( xDelay ); 

                        if (camStatus != ESP_OK) { // Camera init failed again
                            sprintf(camStatusHex,"0x%02x", camStatus);
                            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Camera init failed (" + std::string(camStatusHex) +
                                                                    ")! Check camera module and/or proper electrical connection");
                            setSystemStatusFlag(SYSTEM_STATUS_CAM_BAD);
                            Camera.LightOnOff(false);   // make sure flashlight is off
                            StatusLED(CAM_INIT, 1, true);
                        }
                    }

                    if (camStatus == ESP_OK) { // ESP_OK -> Camera init OK --> continue to perform camera framebuffer check
                        // Camera framebuffer check
                        // ********************************************
                        if (!Camera.testCamera()) {
                            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Camera framebuffer check failed");
                            // Easiest would be to simply restart here and try again,
                            // how ever there seem to be systems where it fails at startup but still work correctly later.
                            // Therefore we treat it still as successed! */
                            setSystemStatusFlag(SYSTEM_STATUS_CAM_FB_BAD);
                            StatusLED(CAM_INIT, 2, false);
                        }
                        Camera.LightOnOff(false);   // make sure flashlight is off before start of flow

                        // Print camera infos
                        // ********************************************
                        char caminfo[50];
                        sensor_t * s = esp_camera_sensor_get();
                        sprintf(caminfo, "PID: 0x%02x, VER: 0x%02x, MIDL: 0x%02x, MIDH: 0x%02x", s->id.PID, s->id.VER, s->id.MIDH, s->id.MIDL);
                        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Camera info: " + std::string(caminfo));

                        // Idle power-down until the first capture (or until config.ini is read): the running
                        // camera disturbs WiFi (docs-fork/wifi-in-flash.md "Camera idle power-down")
                        Camera.IdlePowerDown();
                    }
                }
            }
        }
    }

    // Migrate parameter in config.ini to new naming (firmware 15.0 and newer)
    // config.ini is in the settings partition in flash, so this does not depend on the card. Skipped if
    // that partition is not mounted: /sdcard/config/config.ini would then resolve to card partition 2.
    // ********************************************
    if (settings_fs_mounted()) {
        migrateConfiguration();
    }

    // Init time (as early as possible, but SD card needs to be initialized)
    // ********************************************
    setupTime();    // NTP time service: Status of time synchronization will be checked after every round (server_tflite.cpp)

    // Set CPU Frequency
    // ********************************************
    setCpuFrequency();

    // Start SoftAP for initial remote setup
    // Only if there are no usable WiFi settings at all (no usable wlan.ini in flash or on the card: an empty file, an
    // empty / too long SSID or a bad password counts as none; nothing stored by the WiFi driver), with or without a
    // card; then the function does not return until reboot. A missing config.ini alone does not start it, with or
    // without a card: the device joins WiFi, the API runs and the flow is not started (see below).
    // ********************************************
    #ifdef ENABLE_SOFTAP
        CheckStartAPMode();
        // Unconfirmed WiFi settings (setup form, read-only card copy) without IP in time: reboot into the setup access point
        WlanSetUnconfirmedTimeoutHandler(RequestSetupAPAfterReboot);
    #endif

    // SD card: Check presence of some mandatory folders / files
    // ********************************************
    if (bSDCardUsable && !SDCardCheckFolderFilePresence()) {
        StatusLED(SDCARD_CHECK, 4, true);
        setSystemStatusFlag(SYSTEM_STATUS_FOLDER_CHECK_BAD); // reduced web interface going to be loaded
    }

    // Check version information
    // ********************************************
    std::string versionFormated = getFwVersion() + ", Date/Time: " + std::string(BUILD_TIME) + \
        ", Web UI: " + getHTMLversion();

    if (std::string(GIT_TAG) != "") { // We are on a tag, add it as prefix
        versionFormated = "Tag: '" + std::string(GIT_TAG) + "', " + versionFormated;
    }
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, versionFormated);

    // Web UI version file lives on the SD card: skip the checks without card
    if (bSDCardUsable && (getHTMLcommit().substr(0, 7) == "?"))
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, std::string("Failed to read file html/version.txt to parse Web UI version"));
 
    if (bSDCardUsable && (getHTMLcommit().substr(0, 7) != std::string(GIT_REV).substr(0, 7))) { // Compare the first 7 characters of both hashes
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Web UI version (" + getHTMLcommit() + ") does not match firmware version (" + std::string(GIT_REV) + ")");
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Recommendation: Repeat installation using AI-on-the-edge-device__update__*.zip");    
    }

    // Check reboot reason
    // ********************************************
    // (marker read and cleared at the top of app_main)
    if (getIsPlannedReboot()) {
        LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Planned reboot");
    }
    if (!getIsPlannedReboot() && (esp_reset_reason() == ESP_RST_PANIC)) {  // If system reboot was not triggered by user and reboot was caused by execption 
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Reset reason: " + getResetReason());
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Device was rebooted due to a software exception! Log level is set to DEBUG until the next reboot. "
                                               "Flow init is delayed by 5 minutes to check the logs or do an OTA update"); 
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Keep device running until crash occurs again and check logs after device is up again");
        LogFile.setLogLevel(ESP_LOG_DEBUG);
    }
    else {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Reset reason: " + getResetReason());
    }

    #ifdef HEAP_TRACING_MAIN_START
        ESP_ERROR_CHECK( heap_trace_stop() );
        heap_trace_dump(); 
    #endif
    
    #ifdef HEAP_TRACING_MAIN_WIFI
        ESP_ERROR_CHECK( heap_trace_start(HEAP_TRACE_LEAKS) );
    #endif

    // Read WLAN parameter and start WIFI
    // Order: wlan.ini on SD card (imported into flash after a successful connection), wlan.ini in flash,
    // settings stored by the WiFi driver (fallback inside wifi_init_sta)
    // ********************************************
    int iWLANStatus;
    {
        // Boot, main task (not httpd): the recovery of the card's leftover wlan.ini.tmp / .bak (RecoverWlanFile) renames
        // and deletes on card partition 2, so its reads may wait like a write (see sd_partitions.h)
        SdLongWaitScope long_wait;
        iWLANStatus = LoadWlanConfig();
    }
    if (iWLANStatus == 0) {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "WLAN config loaded, init WIFI...");
    }

    int iWLANInitStatus = wifi_init_sta();
    if (iWLANInitStatus == ESP_OK) {
        init_basic_auth();
    }
    else if (iWLANInitStatus == ESP_ERR_NOT_FOUND) { // No WiFi settings at all
        if (iWLANStatus == -2) { // SSID or password not configured
            StatusLED(WLAN_INIT, 2, true);
            return; // No way to continue with empty SSID or password!
        }
        StatusLED(WLAN_INIT, 1, true);  // wlan.ini not available, potentially empty or content not readable
        return; // No way to continue without WiFi settings
    }
    else {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "WIFI init failed. Device init aborted!");
        StatusLED(WLAN_INIT, 3, true);
        return;
    }

    xDelay = 2000 / portTICK_PERIOD_MS;
    ESP_LOGD(TAG, "main: sleep for: %ldms", (long) xDelay * CONFIG_FREERTOS_HZ/portTICK_PERIOD_MS);
    vTaskDelay( xDelay );

    // manual reset the time
    // ********************************************
    if (!time_manual_reset_sync())
    {
        LogFile.WriteToFile(ESP_LOG_DEBUG, TAG, "Manual Time Sync failed during startup" );
    }

    // Set log level for wifi component to WARN level (default: INFO; only relevant for serial console)
    // ********************************************
    esp_log_level_set("wifi", ESP_LOG_WARN);
  
    #ifdef HEAP_TRACING_MAIN_WIFI
        ESP_ERROR_CHECK( heap_trace_stop() );
        heap_trace_dump(); 
    #endif   

    #ifdef DEBUG_ENABLE_SYSINFO
        #if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL( 4, 0, 0 )
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Device Info : " + get_device_info() );
            ESP_LOGD(TAG, "Device infos %s", get_device_info().c_str());
        #endif
    #endif //DEBUG_ENABLE_SYSINFO

    #ifdef USE_HIMEM_IF_AVAILABLE
        #ifdef DEBUG_HIMEM_MEMORY_CHECK
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Himem mem check : " + himem_memory_check() );
            ESP_LOGD(TAG, "Himem mem check %s", himem_memory_check().c_str());
        #endif
    #endif
   
    // Print Device info
    // ********************************************
    esp_chip_info_t chipInfo;
    esp_chip_info(&chipInfo);
    
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Device info: CPU cores: " + std::to_string(chipInfo.cores) + 
                                           ", Chip revision: " + std::to_string(chipInfo.revision));
    
    // Print SD-Card info
    // ********************************************
    if (bSDCardMissing) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "SD card info: no usable SD card. Running without flow and web UI (API only)");
    }
    else {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "SD card info: Name: " + getSDCardName() + ", Capacity: " + 
                            getSDCardCapacity() + "MB, Free: " + getSDCardFreePartitionSpace() + "MB");
    }

    xDelay = 2000 / portTICK_PERIOD_MS;
    ESP_LOGD(TAG, "main: sleep for: %ldms", (long) xDelay * CONFIG_FREERTOS_HZ/portTICK_PERIOD_MS);
    vTaskDelay( xDelay ); 

    // Start webserver + register handler
    // ********************************************
    ESP_LOGD(TAG, "starting servers");

    server = start_webserver();   
    register_server_camera_uri(server); 
    register_server_main_flow_task_uri(server);
    register_server_file_uri(server, "/sdcard");
    register_server_ota_sdcard_uri(server);
    #ifdef ENABLE_MQTT
        register_server_mqtt_uri(server);
    #endif //ENABLE_MQTT

    gpio_handler_create(server);

    ESP_LOGD(TAG, "Before reg server main");
    register_server_main_uri(server, "/sdcard");

    // Only for testing purpose
    //setSystemStatusFlag(SYSTEM_STATUS_CAM_FB_BAD);
    //setSystemStatusFlag(SYSTEM_STATUS_PSRAM_BAD);

    // Check main init + start TFlite task
    // Without config.ini (in flash) the flow is not started: WiFi and the API run, config.ini can be uploaded
    // to /config/ (file server) and the device rebooted. No access point for this (see CheckStartAPMode).
    // ********************************************
    // A missing config.ini normally also sets SYSTEM_STATUS_FOLDER_CHECK_BAD (the folder check includes it, with a usable
    // card), so the hint is logged whatever else is set; the branches below then decide what runs.
    bool bConfigMissing = !FileExists(CONFIG_FILE);
    if (bConfigMissing) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "No " + std::string(CONFIG_FILE) + ": flow (scheduled capture + AI reading) not started. "
                                                "WiFi and the API run; upload config.ini to /config/ and reboot");
    }
    if (bConfigMissing && ((getSystemStatus() & 0xFF) == 0)) {
        OtaConfirmFlowSettled("no config.ini, no flow");
    }
    else if (getSystemStatus() == 0) { // No error flag is set
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Initialization completed successfully");
        InitializeFlowTask();
    }
    else if (((getSystemStatus() & 0xFF) == 0) && // No critical error (first byte) set, e.g. SYSTEM_STATUS_SDCARD_MISSING
             (isSetSystemStatusFlag(SYSTEM_STATUS_CAM_FB_BAD) || // Non critical errors occured, we try to continue...
              isSetSystemStatusFlag(SYSTEM_STATUS_NTP_BAD))) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Initialization completed with non-critical errors!");
        InitializeFlowTask();
    }
    else { // Any other error is critical and makes running the flow impossible. Init is going to abort.
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Initialization failed. Flow task start aborted. Loading reduced web interface...");
        #ifdef ENABLE_MQTT
            MQTTStartWithoutFlow(); // The flow normally owns MQTT: start it from config.ini so Home Assistant sees the state
        #endif //ENABLE_MQTT
        OtaConfirmFlowSettled("no flow (init errors or no card)");
        // TODO(fork): /capture, /capture_with_flashlight, /stream and /img_tmp/raw.jpg use the built-in camera defaults here
        // (VGA, quality 12, LED intensity 4096): the [TakeImage] camera settings are only applied by ClassFlowTakeImage::ReadParameter,
        // which also allocates the raw image buffer and may switch to demo mode from card files. Applying them without the flow
        // (when config.ini is readable) needs that parsing split out of ClassFlowTakeImage. See docs-fork/wifi-in-flash.md.
    }

    // Main task stack headroom after the boot steps (bytes never used of CONFIG_ESP_MAIN_TASK_STACK_SIZE), for the bench
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Main task stack: " + std::to_string(uxTaskGetStackHighWaterMark(NULL)) + " of " +
                                           std::to_string(CONFIG_ESP_MAIN_TASK_STACK_SIZE) + " bytes never used");
}

void migrateConfiguration(void) {
    std::vector<string> splitted;
    bool migrated = false;

    bool CamZoom_found = false;
    int CamZoom_lines = 0;
    bool CamZoom_value = false;
    int CamZoomSize_lines = 0;
    int CamZoomSize_value = 0;
    int CamZoomOffsetX_lines = 0;
    int CamZoomOffsetX_value = 0;
    int CamZoomOffsetY_lines = 0;
    int CamZoomOffsetY_value = 0;

    if (!FileExists(CONFIG_FILE)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Config file seems to be missing!");
        return;
    }

    std::string section = "";
    std::ifstream ifs(CONFIG_FILE);
    std::string content((std::istreambuf_iterator<char>(ifs)), (std::istreambuf_iterator<char>()));

    /* Split config file it array of lines */
    std::vector<std::string> configLines = splitString(content);

    /* Process each line */
    for (int i = 0; i < configLines.size(); i++) {
        // ESP_LOGI(TAG, "Line %d: %s", i, configLines[i].c_str());

        if (configLines[i].find("[") != std::string::npos) {
            // Start of new section
            section = configLines[i];
            replaceString(section, ";", "", false); // Remove possible semicolon (just for the string comparison)
            // ESP_LOGI(TAG, "New section: %s", section.c_str());
        }
        else {
            splitted = ZerlegeZeile(configLines[i]);
        }

        /* Migrate parameters as needed
         * For the boolean parameters, we make them enabled all the time now:
         *  1. If they where disabled, set them to their default value
         *  2. Enable them
         * Notes:
         * The migration has some simplifications:
         *  - Case Sensitiveness must be like in the initial config.ini
         *  - No Whitespace after a semicollon
         *  - Only one whitespace before/after the equal sign
         */
        if (section == "[MakeImage]") {
            migrated = migrated | replaceString(configLines[i], "[MakeImage]", "[TakeImage]"); // Rename the section itself
        }

        if (section == "[MakeImage]" || section == "[TakeImage]") {
            if ((isInString(configLines[i], "Brightness")) && (!isInString(configLines[i], "CamBrightness"))) {
                migrated = migrated | replaceString(configLines[i], "Brightness", "CamBrightness");
            }
            else if ((isInString(configLines[i], "Contrast")) && (!isInString(configLines[i], "CamContrast"))) {
                migrated = migrated | replaceString(configLines[i], "Contrast", "CamContrast");
            }
            else if ((isInString(configLines[i], "Saturation")) && (!isInString(configLines[i], "CamSaturation"))) {
                migrated = migrated | replaceString(configLines[i], "Saturation", "CamSaturation");
            }
            else if ((isInString(configLines[i], "Sharpness")) && (!isInString(configLines[i], "CamSharpness")) && (!isInString(configLines[i], "CamAutoSharpness"))) {
                migrated = migrated | replaceString(configLines[i], "Sharpness", "CamSharpness");
            }
            else if ((isInString(configLines[i], "Aec2")) && (!isInString(configLines[i], "CamAec")) && (!isInString(configLines[i], "CamAec2"))) {
                migrated = migrated | replaceString(configLines[i], "Aec2", "CamAec2");
            }
            else if ((isInString(configLines[i], "Zoom")) && (!isInString(configLines[i], "CamZoom")) && (!isInString(configLines[i], "ZoomMode")) && (!isInString(configLines[i], "ZoomOffsetX")) && (!isInString(configLines[i], "ZoomOffsetY"))) {
                CamZoom_lines = i;
                if (splitted.size() < 2) {
                    CamZoom_value = false;
                }
                else {
                    // ESP_LOGI(TAG, "splitted[1]: %s", splitted[1].c_str());
                    CamZoom_value = alphanumericToBoolean(splitted[1]);
                }
                CamZoom_found = true;
            }
            else if ((isInString(configLines[i], "ZoomMode")) && (!isInString(configLines[i], "CamZoom"))) {
                CamZoomSize_lines = i;
                if (splitted.size() < 2) {
                    CamZoomSize_value = 0;
                }
                else {
                    if (isStringNumeric(splitted[1])) {
                        CamZoomSize_value = std::stof(splitted[1]);
                    }
                    else {
                        CamZoomSize_value = 0;
                    }
                }
                CamZoom_found = true;
            }
            else if ((isInString(configLines[i], "ZoomOffsetX")) && (!isInString(configLines[i], "CamZoom")) && (!isInString(configLines[i], "ZoomOffsetY"))) {
                CamZoomOffsetX_lines = i;
                if (splitted.size() < 2) {
                    CamZoomOffsetX_value = 0;
                }
                else {
                    if (isStringNumeric(splitted[1])) {
                        CamZoomOffsetX_value = std::stof(splitted[1]);
                    }
                    else {
                        CamZoomOffsetX_value = 0;
                    }
                }
                CamZoom_found = true;
            }
            else if ((isInString(configLines[i], "ZoomOffsetY")) && (!isInString(configLines[i], "CamZoom")) && (!isInString(configLines[i], "ZoomOffsetX"))) {
                CamZoomOffsetY_lines = i;
                if (splitted.size() < 2) {
                    CamZoomOffsetY_value = 0;
                }
                else {
                    if (isStringNumeric(splitted[1])) {
                        CamZoomOffsetY_value = std::stof(splitted[1]);
                    }
                    else {
                        CamZoomOffsetY_value = 0;
                    }
                }
                CamZoom_found = true;
            }
            else {
                migrated = migrated | replaceString(configLines[i], "LogImageLocation", "RawImagesLocation");
                migrated = migrated | replaceString(configLines[i], "LogfileRetentionInDays", "RawImagesRetention");

                migrated = migrated | replaceString(configLines[i], ";Demo = true", ";Demo = false"); // Set it to its default value
                migrated = migrated | replaceString(configLines[i], ";Demo", "Demo");                 // Enable it

                migrated = migrated | replaceString(configLines[i], "ImageQuality", "CamQuality");
                migrated = migrated | replaceString(configLines[i], "AutoExposureLevel", "CamAeLevel");
                migrated = migrated | replaceString(configLines[i], "FixedExposure", "CamAec");

                migrated = migrated | replaceString(configLines[i], "ImageSize", ";UNUSED_PARAMETER"); // This parameter is no longer used
                migrated = migrated | replaceString(configLines[i], "Grayscale", ";UNUSED_PARAMETER"); // This parameter is no longer used
                migrated = migrated | replaceString(configLines[i], "Negative", ";UNUSED_PARAMETER");  // This parameter is no longer used
            }
        }
        else if (section == "[Alignment]") {
            migrated = migrated | replaceString(configLines[i], "InitialMirror", ";UNUSED_PARAMETER");  // This parameter is no longer used
            migrated = migrated | replaceString(configLines[i], ";InitialMirror", ";UNUSED_PARAMETER"); // This parameter is no longer used
            migrated = migrated | replaceString(configLines[i], "FlipImageSize", ";UNUSED_PARAMETER");  // This parameter is no longer used
            migrated = migrated | replaceString(configLines[i], ";FlipImageSize", ";UNUSED_PARAMETER"); // This parameter is no longer used
        }
        else if (section == "[Digits]") {
            migrated = migrated | replaceString(configLines[i], "LogImageLocation", "ROIImagesLocation");
            migrated = migrated | replaceString(configLines[i], "LogfileRetentionInDays", "ROIImagesRetention");
        }
        else if (section == "[Analog]") {
            migrated = migrated | replaceString(configLines[i], "LogImageLocation", "ROIImagesLocation");
            migrated = migrated | replaceString(configLines[i], "LogfileRetentionInDays", "ROIImagesRetention");
            migrated = migrated | replaceString(configLines[i], "ExtendedResolution", ";UNUSED_PARAMETER"); // This parameter is no longer used
        }
        else if (section == "[PostProcessing]") {
            /* AllowNegativeRates has a <NUMBER> as prefix! */
            if (isInString(configLines[i], "AllowNegativeRates") && isInString(configLines[i], ";")) {                                                                         
                // It is the parameter "AllowNegativeRates" and it is commented out
                migrated = migrated | replaceString(configLines[i], "true", "false"); // Set it to its default value
                migrated = migrated | replaceString(configLines[i], ";", "");         // Enable it
            }
            /* IgnoreLeadingNaN has a <NUMBER> as prefix! */
            else if (isInString(configLines[i], "IgnoreLeadingNaN") && isInString(configLines[i], ";")) {                                                                         
                // It is the parameter "IgnoreLeadingNaN" and it is commented out
                migrated = migrated | replaceString(configLines[i], "true", "false"); // Set it to its default value
                migrated = migrated | replaceString(configLines[i], ";", "");         // Enable it
            }
            /* ExtendedResolution has a <NUMBER> as prefix! */
            else if (isInString(configLines[i], "ExtendedResolution") && isInString(configLines[i], ";")) {                                                                         
                // It is the parameter "ExtendedResolution" and it is commented out
                migrated = migrated | replaceString(configLines[i], "true", "false"); // Set it to its default value
                migrated = migrated | replaceString(configLines[i], ";", "");         // Enable it
            }
            else {
                migrated = migrated | replaceString(configLines[i], ";PreValueUse = true", ";PreValueUse = false"); // Set it to its default value
                migrated = migrated | replaceString(configLines[i], ";PreValueUse", "PreValueUse");                 // Enable it

                migrated = migrated | replaceString(configLines[i], ";ErrorMessage = true", ";ErrorMessage = false"); // Set it to its default value
                migrated = migrated | replaceString(configLines[i], ";ErrorMessage", "ErrorMessage");                 // Enable it

                migrated = migrated | replaceString(configLines[i], ";CheckDigitIncreaseConsistency = true", ";CheckDigitIncreaseConsistency = false"); // Set it to its default value
                migrated = migrated | replaceString(configLines[i], ";CheckDigitIncreaseConsistency", "CheckDigitIncreaseConsistency");                 // Enable it
            }
        }
        else if (section == "[MQTT]") {
            migrated = migrated | replaceString(configLines[i], "SetRetainFlag", "RetainMessages");                   // First rename it, enable it with its default value
            migrated = migrated | replaceString(configLines[i], ";RetainMessages = true", ";RetainMessages = false"); // Set it to its default value
            migrated = migrated | replaceString(configLines[i], ";RetainMessages", "RetainMessages");                 // Enable it

            migrated = migrated | replaceString(configLines[i], ";HomeassistantDiscovery = true", ";HomeassistantDiscovery = false"); // Set it to its default value
            migrated = migrated | replaceString(configLines[i], ";HomeassistantDiscovery", "HomeassistantDiscovery");                 // Enable it

            // only if string starts with "Topic" (Was the naming in very old version)
            if (configLines[i].rfind("Topic", 0) != std::string::npos) {
                migrated = migrated | replaceString(configLines[i], "Topic", "MainTopic");
            }
        }
        else if (section == "[InfluxDB]") {
            /* Fieldname has a <NUMBER> as prefix! */
            if (isInString(configLines[i], "Fieldname")) {
                // It is the parameter "Fieldname"
                migrated = migrated | replaceString(configLines[i], "Fieldname", "Field"); // Rename it to Field
            }
        }
        else if (section == "[InfluxDBv2]") {
            /* Fieldname has a <NUMBER> as prefix! */
            if (isInString(configLines[i], "Fieldname")) {
                // It is the parameter "Fieldname"
                migrated = migrated | replaceString(configLines[i], "Fieldname", "Field"); // Rename it to Field
            }
            /* Database got renamed to Bucket! */
            else if (isInString(configLines[i], "Database")) {
                // It is the parameter "Database"
                migrated = migrated | replaceString(configLines[i], "Database", "Bucket"); // Rename it to Bucket
            }
        }
        else if (section == "[GPIO]") {
        }
        else if (section == "[DataLogging]") {
            migrated = migrated | replaceString(configLines[i], "DataLogRetentionInDays", "DataFilesRetention");
            /* DataLogActive is true by default! */
            migrated = migrated | replaceString(configLines[i], ";DataLogActive = false", ";DataLogActive = true"); // Set it to its default value
            migrated = migrated | replaceString(configLines[i], ";DataLogActive", "DataLogActive");                 // Enable it
        }
        else if (section == "[AutoTimer]") {
            migrated = migrated | replaceString(configLines[i], "Intervall", "Interval");
            migrated = migrated | replaceString(configLines[i], "Autostart", ";UNUSED_PARAMETER");          // This parameter is no longer used
        }
        else if (section == "[Debug]") {
            migrated = migrated | replaceString(configLines[i], "Logfile ", "LogLevel "); // Whitespace needed so it does not match `LogfileRetentionInDays`
            /* LogLevel (resp. LogFile) was originally a boolean, but we switched it to an int
             * For both cases (true/false), we set it to level 2 (WARNING) */
            migrated = migrated | replaceString(configLines[i], "LogLevel = true", "LogLevel = 2");
            migrated = migrated | replaceString(configLines[i], "LogLevel = false", "LogLevel = 2");
            migrated = migrated | replaceString(configLines[i], "LogfileRetentionInDays", "LogfilesRetention");
        }
        else if (section == "[System]") {
            migrated = migrated | replaceString(configLines[i], "RSSIThreashold", "RSSIThreshold");
            migrated = migrated | replaceString(configLines[i], "AutoAdjustSummertime", ";UNUSED_PARAMETER"); // This parameter is no longer used
            
            migrated = migrated | replaceString(configLines[i], ";SetupMode = true", ";SetupMode = false"); // Set it to its default value
            migrated = migrated | replaceString(configLines[i], ";SetupMode", "SetupMode");                 // Enable it
        }
    }

    if (CamZoom_found == true) {
        if (CamZoomSize_value == 0) {
            // mode0
            // 1600 - 640 = 960 / 2 = max-Offset (+/-) 480
            // 1200 - 480 = 720 / 2 = max-Offset (+/-) 360

            if (CamZoomOffsetX_value > 960) {
                CamZoomOffsetX_value = 960;
            }
            else {
                CamZoomOffsetX_value = (floor((CamZoomOffsetX_value - 480) / 8) * 8);
            }

            if (CamZoomOffsetY_value > 720) {
                CamZoomOffsetY_value = 720;
            }
            else {
                CamZoomOffsetY_value = (floor((CamZoomOffsetY_value - 360) / 8) * 8);
            }

            CamZoomSize_value = 29;
        }
        else {
            // mode1
            // 800 - 640 = 160 / 2 = max-Offset (+/-) 80
            // 600 - 480 = 120 / 2 = max-Offset (+/-) 60

            if (CamZoomOffsetX_value > 160) {
                CamZoomOffsetX_value = 160;
            }
            else {
                CamZoomOffsetX_value = (floor(((CamZoomOffsetX_value - 80) * 2) / 8) * 8);
            }

            if (CamZoomOffsetY_value > 120) {
                CamZoomOffsetY_value = 120;
            }
            else {
                CamZoomOffsetY_value = (floor(((CamZoomOffsetY_value - 60) * 2) / 8) * 8);
            }

            CamZoomSize_value = 9;
        }

        if (CamZoom_lines > 0) {
            if (CamZoom_value) {
                configLines[CamZoom_lines] = ("CamZoom = true");
            }
            else {
                configLines[CamZoom_lines] = ("CamZoom = false");
            }
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Migrated Configfile line 'Zoom' to 'CamZoom'");
            migrated = true;
        }
        if (CamZoomSize_lines > 0) {
            configLines[CamZoomSize_lines] = ("CamZoomSize = " + std::to_string(CamZoomSize_value));
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Migrated Configfile line 'ZoomMode' to 'CamZoomSize'");
            migrated = true;
        }
        if (CamZoomOffsetX_lines > 0) {
            configLines[CamZoomOffsetX_lines] = ("CamZoomOffsetX = " + std::to_string(CamZoomOffsetX_value));
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Migrated Configfile line 'ZoomOffsetX' to 'CamZoomOffsetX'");
            migrated = true;
        }
        if (CamZoomOffsetY_lines > 0) {
            configLines[CamZoomOffsetY_lines] = ("CamZoomOffsetY = " + std::to_string(CamZoomOffsetY_value));
            LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Migrated Configfile line 'ZoomOffsetY' to 'CamZoomOffsetY'");
            migrated = true;
        }
    }

    if (migrated) {
        // At least one replacement happened
        if (!RenameFile(CONFIG_FILE, CONFIG_FILE_BACKUP)) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to create backup of Config file!");
            return;
        }

        FILE *pfile = fopen(CONFIG_FILE, "w");

        for (int i = 0; i < configLines.size(); i++) {
            if (!isInString(configLines[i], ";UNUSED_PARAMETER")) {
                fwrite(configLines[i].c_str(), configLines[i].length(), 1, pfile);
                fwrite("\n", 1, 1, pfile);
            }
        }

        fclose(pfile);
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Config file migrated. Saved backup to " + string(CONFIG_FILE_BACKUP));
    }
}

std::vector<std::string> splitString(const std::string& str) {
    std::vector<std::string> tokens;
 
    std::stringstream ss(str);
    std::string token;

    while (std::getline(ss, token, '\n')) {
        tokens.push_back(token);
    }
 
    return tokens;
}

/*bool replace_all(std::string& s, std::string const& toReplace, std::string const& replaceWith) {
    std::string buf;
    std::size_t pos = 0;
    std::size_t prevPos;
    bool found = false;

    // Reserves rough estimate of final size of string.
    buf.reserve(s.size());

    while (true) {
        prevPos = pos;
        pos = s.find(toReplace, pos);
        if (pos == std::string::npos) {
            break;
        }
        found = true;
        buf.append(s, prevPos, pos - prevPos);
        buf += replaceWith;
        pos += toReplace.size();
    }

    buf.append(s, prevPos, s.size() - prevPos);
    s.swap(buf);

    return found;
}*/

bool setCpuFrequency(void) {
    ConfigFile configFile = ConfigFile(CONFIG_FILE); 
    string cpuFrequency = "160";
    esp_pm_config_t  pm_config; 

    if (!configFile.ConfigFileExists()){
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "No ConfigFile defined - exit setCpuFrequency()!");
        return false;
    }

    std::vector<std::string> splitted;
    std::string line = "";
    bool disabledLine = false;
    bool eof = false;

    /* Load config from config file */
    while ((!configFile.GetNextParagraph(line, disabledLine, eof) || 
            (line.compare("[System]") != 0)) && !eof) {}

    if (eof || disabledLine) {
        return false;
    }

    while (configFile.getNextLine(&line, disabledLine, eof) && 
            !configFile.isNewParagraph(line)) {
        splitted = ZerlegeZeile(line);

        if (toUpper(splitted[0]) == "CPUFREQUENCY") {
            if (splitted.size() < 2) {
                cpuFrequency = "160";
            }
            else {
                cpuFrequency = splitted[1];
            }
            break;
        }
    }

    if (esp_pm_get_configuration(&pm_config) != ESP_OK) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to read CPU Frequency!");
        return false;
    }

    if (cpuFrequency == "160") { // 160 is the default
        // No change needed
    }
    else if (cpuFrequency == "240") {
        pm_config.max_freq_mhz = 240;
        pm_config.min_freq_mhz = pm_config.max_freq_mhz;
        if (esp_pm_configure(&pm_config) != ESP_OK) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Failed to set new CPU frequency!");
            return false;
        }
    }
    else {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Unknown CPU frequency: " + cpuFrequency + "! "
                "It must be 160 or 240!");
        return false;
    }

    if (esp_pm_get_configuration(&pm_config) == ESP_OK) {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, string("CPU frequency: ") + to_string(pm_config.max_freq_mhz) + " MHz");
    }

    return true;
}
