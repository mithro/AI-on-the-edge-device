#include "img_tmp.h"

#include <cerrno>
#include <cstring>
#include <sys/stat.h>

#include "esp_log.h"
#include "sd_partitions.h"
#include "storage_paths.h"

static const char *TAG = "IMG_TMP";

bool storage_img_tmp_ensure_dir(void)
{
    if (!sd_partitions_is_mounted(STORAGE_PART_IMG)) {
        return false;
    }
    struct stat st;
    if (stat(STORAGE_IMG_TMP_DIR, &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    if (mkdir(STORAGE_IMG_TMP_DIR, 0775) == 0 || errno == EEXIST) {
        ESP_LOGI(TAG, "Created %s", STORAGE_IMG_TMP_DIR);
        return true;
    }
    ESP_LOGW(TAG, "Cannot create %s: %s", STORAGE_IMG_TMP_DIR, strerror(errno));
    return false;
}

std::string storage_img_tmp_path(const std::string &name)
{
    storage_img_tmp_ensure_dir();
    return std::string(STORAGE_IMG_TMP_DIR "/") + name;
}

bool storage_img_tmp_prepare_for(const std::string &vfs_path)
{
    static const char prefix[] = STORAGE_IMG_TMP_DIR "/";
    if (vfs_path.compare(0, sizeof(prefix) - 1, prefix) != 0) {
        return true;
    }
    return storage_img_tmp_ensure_dir();
}
