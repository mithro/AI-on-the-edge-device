// LittleFS settings partition in ESP32 flash, mounted at STORAGE_SETTINGS_MOUNT.
#pragma once
#include <string>

// Mount (format on failure). Call before sd_partitions_init().
bool settings_fs_init(void);
bool settings_fs_mounted(void);
// If no config.ini exists yet, copy STORAGE_SEED_DIR into the settings partition,
// rewriting "Model = /config/<x>" to "Model = /ro/models/<x>". Call after the card is mounted.
void settings_fs_seed_from_card(void);
// Resolve a model path from config.ini (relative to /sdcard), applying the
// /ro/models fallback described in STORAGE_DESIGN.md. Returns the full VFS path.
std::string settings_fs_resolve_model(const std::string &configured_path);
