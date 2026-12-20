// Shared constants for the storage split. See STORAGE_DESIGN.md at the repo root.
#pragma once

#define STORAGE_SETTINGS_MOUNT "/sdcard/config"   // LittleFS in ESP32 flash
#define STORAGE_SETTINGS_LABEL "settings"         // partition label in partitions.csv
#define STORAGE_RO_MOUNT       "/sdcard/ro"       // card partition 1 (read only)
#define STORAGE_LOG_MOUNT      "/sdcard"          // card partition 2 (text)
#define STORAGE_IMG_MOUNT      "/sdcard/img"      // card partition 3 (images)

#define STORAGE_HTML_DIR   STORAGE_RO_MOUNT "/html"
#define STORAGE_MODELS_DIR STORAGE_RO_MOUNT "/models"
#define STORAGE_SEED_DIR   STORAGE_RO_MOUNT "/config_seed"
// Work files of the human setup pages (upstream /sdcard/img_tmp): normal FatFS files on card
// partition 3. The HTTP URL stays /img_tmp/<name>. See img_tmp.h.
#define STORAGE_IMG_TMP_DIR STORAGE_IMG_MOUNT "/tmp"

#define STORAGE_LOG_MANIFEST STORAGE_LOG_MOUNT "/log/manifest.txt"
#define STORAGE_IMG_MANIFEST STORAGE_IMG_MOUNT "/manifest.txt"

#define STORAGE_SECTOR_SIZE         512
#define STORAGE_BLOCK_SIZE          4096   // RAM cache unit for text writes
#define STORAGE_TEXT_FLUSH_SECONDS  60
