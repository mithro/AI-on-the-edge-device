// TEMPORARY STUBS (WP-B branch only). Delete this file when WP-A's settings_fs.cpp is merged.
// They let the WP-B branch build and boot without the settings LittleFS.
#include "settings_fs.h"
#include "storage_paths.h"

bool settings_fs_init(void) { return false; }
bool settings_fs_mounted(void) { return false; }
void settings_fs_seed_from_card(void) {}
std::string settings_fs_resolve_model(const std::string &configured_path)
{
    return std::string("/sdcard") + configured_path;
}
