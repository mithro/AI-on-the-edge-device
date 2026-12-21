// LittleFS settings partition in ESP32 flash, mounted at STORAGE_SETTINGS_MOUNT.
#pragma once
#include <string>

#include "storage_paths.h"

// Upstream (stock) card layout, seen through card partition 1 (read only): the settings in
// config/ and the WiFi settings at the top of the card.
#define STORAGE_LEGACY_CONFIG_DIR STORAGE_RO_MOUNT "/config"
#define STORAGE_LEGACY_WLAN_FILE  STORAGE_RO_MOUNT "/wlan.ini"
// A wlan.ini that an older tools/sdcard/prepare_sdcard.py put into the seed (never seeded,
// see settings_fs_seed_from_card(); main.cpp imports it once into flash instead).
#define STORAGE_SEED_WLAN_FILE    STORAGE_SEED_DIR "/wlan.ini"

// Mount (format only a partition with no LittleFS at all). Call before sd_partitions_init().
bool settings_fs_init(void);
bool settings_fs_mounted(void);
// True if the partition table has the "settings" partition. False on the stock partition
// table, i.e. this firmware was installed by OTA over stock firmware (needs a USB flash).
bool settings_fs_partition_exists(void);
// If no config.ini exists yet, copy STORAGE_SEED_DIR into the settings partition,
// rewriting "Model = /config/<x>" to "Model = /ro/models/<x>". On a stock (unprepared) card
// (see settings_fs_legacy_card()) its config/ folder (STORAGE_LEGACY_CONFIG_DIR) is the seed.
// Call after the card is mounted. Never reads, copies or deletes a wlan.ini.
void settings_fs_seed_from_card(void);

// Stock (unprepared) card: one FAT partition (mounted read only at STORAGE_RO_MOUNT as card
// partition 1), no partitions 2 and 3, and an upstream config/ folder on it.
bool settings_fs_legacy_card(void);
// Without the settings partition (stock partition table), mount such a stock card a second
// time, read only, at STORAGE_LOG_MOUNT (/sdcard) as upstream did, so that /sdcard/wlan.ini and
// /sdcard/config/config.ini are readable for WiFi, MQTT and syslog. Nothing is ever written to
// it (the driver refuses writes). Does nothing (returns false) in every other case.
bool settings_fs_mount_legacy_card(void);
bool settings_fs_legacy_mounted(void);
// Resolve a model path from config.ini (relative to /sdcard), applying the
// /ro/models fallback described in STORAGE_DESIGN.md. Returns the full VFS path.
std::string settings_fs_resolve_model(const std::string &configured_path);
