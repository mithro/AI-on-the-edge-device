// Host fake of ESP-IDF's esp_log.h (CImageBasis / psram host test): the console macros print nothing.
#pragma once
#include <cstdio>
typedef enum {
    ESP_LOG_NONE,
    ESP_LOG_ERROR,
    ESP_LOG_WARN,
    ESP_LOG_INFO,
    ESP_LOG_DEBUG,
    ESP_LOG_VERBOSE
} esp_log_level_t;
static inline void fake_console_log(const char *, const char *, ...) {}
#define ESP_LOGE(tag, fmt, ...) fake_console_log(tag, fmt, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) fake_console_log(tag, fmt, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) fake_console_log(tag, fmt, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) fake_console_log(tag, fmt, ##__VA_ARGS__)
#define ESP_LOGV(tag, fmt, ...) fake_console_log(tag, fmt, ##__VA_ARGS__)
