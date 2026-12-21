// Host fake of ESP-IDF's esp_log.h.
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
extern bool g_fake_console;
#define FAKE_LOG(letter, tag, fmt, ...)                                              \
    do {                                                                             \
        if (g_fake_console) {                                                        \
            fprintf(stderr, letter " (%s) " fmt "\n", tag, ##__VA_ARGS__);           \
        }                                                                            \
    } while (0)
#define ESP_LOGE(tag, fmt, ...) FAKE_LOG("E", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) FAKE_LOG("W", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) FAKE_LOG("I", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) FAKE_LOG("D", tag, fmt, ##__VA_ARGS__)
