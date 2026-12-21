#include "sdcard_check.h"
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <unistd.h>
#include <inttypes.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "ClassLogFile.h"
#include "sd_partitions.h"
#include "settings_fs.h"
#include "storage_paths.h"
#include "../../include/defines.h"

static const char *TAG = "SDCARD";

static const char *const s_part_names[STORAGE_PART_COUNT] = {"1 (read only)", "2 (logs)", "3 (images)"};

/* Read-only card check. Nothing is written to the card (the old check rewrote
 * /sdcard/sdcheck.txt on every boot). Call it whenever a card answered, even if a
 * partition failed to mount: it logs which partition is missing and checks the others.
 * Return codes (the first problem found wins), kept in the old ranges so the
 * status LED mapping in main.cpp stays the same:
 *   0  card answers, every partition mounted and its boot sector readable
 *  -1  no card / card init failed
 *  -2  one or more partitions missing or not mounted
 *  -3  card does not answer a status request
 *  -4  reading a partition's boot sector failed
 *  -5  a partition's boot sector has no 0x55AA signature */
int SDCardCheckRW(void)
{
    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Basic card check (read only) started...");

    if (!sd_partitions_card_present()) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Card check: (E1) no card or card init failed");
        return -1;
    }

    if (sd_partitions_card_failed() || sd_partitions_card_status() != ESP_OK) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Card check: (E3) card does not answer status request");
        return -3;
    }

    uint8_t *sector = (uint8_t *)heap_caps_malloc(STORAGE_SECTOR_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (sector == NULL) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Card check: (E4) out of memory");
        return -4;
    }

    int result = 0;
    for (int i = 0; i < STORAGE_PART_COUNT; i++) {
        storage_part_t part = (storage_part_t)i;
        if (!sd_partitions_is_mounted(part)) {
            const storage_part_info_t *info = sd_partitions_info(part);
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string("Card check: (E2) partition ") + s_part_names[i] +
                                (info && info->present ? " present but not mounted" : " missing") +
                                " (" + sd_partitions_mount_point(part) + ")");
            if (result == 0) {
                result = -2;
            }
            continue;
        }
        if (sd_partitions_raw_read(part, 0, sector, 1) != ESP_OK) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string("Card check: (E4) reading partition ") + s_part_names[i] +
                                " failed");
            if (result == 0) {
                result = -4;
            }
            continue;
        }
        if (sector[510] != 0x55 || sector[511] != 0xAA) {
            LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string("Card check: (E5) partition ") + s_part_names[i] +
                                " boot sector has no 0x55AA signature");
            if (result == 0) {
                result = -5;
            }
        }
    }
    free(sector);

    if (result == 0) {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Basic card check successful");
    }
    return result;
}

static bool check_path(const std::string &path, const char *what)
{
    struct stat sb;
    if (stat(path.c_str(), &sb) != 0) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, std::string("Folder/file check: ") + what + " " + path + " not found");
        return false;
    }
    return true;
}

static bool check_web_file(const char *name)
{
    struct stat sb;
    std::string path = std::string(STORAGE_HTML_DIR "/") + name;
    if ((stat(path.c_str(), &sb) != 0) && (stat((path + ".gz").c_str(), &sb) != 0)) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Folder/file check: File " + path + " not found");
        return false;
    }
    return true;
}

bool SDCardCheckFolderFilePresence()
{
    bool bRetval = true;

    LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Folder/file presence check started...");

    /* Settings partition (LittleFS in ESP32 flash) */
    if (!settings_fs_mounted()) {
        LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "Folder/file check: settings partition " STORAGE_SETTINGS_MOUNT " not mounted");
        bRetval = false;
    }
    bRetval &= check_path(STORAGE_SETTINGS_MOUNT "/config.ini", "File");

    /* Card partition 1 (read only): web pages and models */
    bRetval &= check_path(STORAGE_HTML_DIR, "Folder");
    bRetval &= check_path(STORAGE_MODELS_DIR, "Folder");
    bRetval &= check_web_file("index.html");
    bRetval &= check_web_file("ota_page.html");
    bRetval &= check_web_file("log.html");
    bRetval &= check_web_file("common.js");
    bRetval &= check_path(STORAGE_HTML_DIR "/version.txt", "File");

    /* Card partition 2 (logs and other text) */
    bRetval &= check_path(STORAGE_LOG_MANIFEST, "File");
    bRetval &= check_path(STORAGE_LOG_MOUNT "/log", "Folder");
    bRetval &= check_path(STORAGE_LOG_MOUNT "/firmware", "Folder");
    /* wlan.ini (flash copy or card copy to be imported). Warning only: WiFi can also use the
       settings stored by the WiFi driver (see docs-fork/wifi-in-flash.md) */
    struct stat sb;
    if ((!settings_fs_mounted() || (stat(WLAN_CONFIG_FILE, &sb) != 0)) && (stat(WLAN_CONFIG_FILE_CARD, &sb) != 0)) {
        LogFile.WriteToFile(ESP_LOG_WARN, TAG, "Folder/file check: File wlan.ini not found (" WLAN_CONFIG_FILE " or " WLAN_CONFIG_FILE_CARD ")");
    }

    /* Card partition 3 (images) */
    bRetval &= check_path(STORAGE_IMG_MANIFEST, "File");
    bRetval &= check_path(STORAGE_IMG_TMP_DIR, "Folder");   /* setup work files (upstream img_tmp) */

    if (bRetval) {
        LogFile.WriteToFile(ESP_LOG_INFO, TAG, "Folder/file presence check successful");
    }

    return bRetval;
}
