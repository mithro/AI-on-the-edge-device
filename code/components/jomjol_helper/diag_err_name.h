// Names of esp_err_t codes for diagnostics JSON.
//
// sdkconfig.defaults sets CONFIG_ESP_ERR_TO_NAME_LOOKUP=n (saves flash): esp_err_to_name() then
// returns "UNKNOWN ERROR" for every code, ESP_OK included. diag_err_name() names the codes the
// diagnostics endpoints see and gives any other code as "0x<hex>". Header only.
#pragma once

#include <cstddef>
#include <cstdio>
#include "esp_err.h"

// Buffer size for diag_err_name(): the longest name below plus NUL.
constexpr size_t DIAG_ERR_NAME_LEN = 32;

// Name of err; buf (at least DIAG_ERR_NAME_LEN bytes) is used only for codes without a name.
inline const char *diag_err_name(esp_err_t err, char *buf)
{
    switch (err) {
        case ESP_OK:                    return "ESP_OK";
        case ESP_FAIL:                  return "ESP_FAIL";
        case ESP_ERR_NO_MEM:            return "ESP_ERR_NO_MEM";
        case ESP_ERR_INVALID_ARG:       return "ESP_ERR_INVALID_ARG";
        case ESP_ERR_INVALID_STATE:     return "ESP_ERR_INVALID_STATE";
        case ESP_ERR_INVALID_SIZE:      return "ESP_ERR_INVALID_SIZE";
        case ESP_ERR_NOT_FOUND:         return "ESP_ERR_NOT_FOUND";
        case ESP_ERR_NOT_SUPPORTED:     return "ESP_ERR_NOT_SUPPORTED";
        case ESP_ERR_TIMEOUT:           return "ESP_ERR_TIMEOUT";
        case ESP_ERR_INVALID_RESPONSE:  return "ESP_ERR_INVALID_RESPONSE";
        case ESP_ERR_INVALID_CRC:       return "ESP_ERR_INVALID_CRC";
        case ESP_ERR_NOT_FINISHED:      return "ESP_ERR_NOT_FINISHED";
        case ESP_ERR_NOT_ALLOWED:       return "ESP_ERR_NOT_ALLOWED";
        case ESP_ERR_WIFI_BASE + 1:     return "ESP_ERR_WIFI_NOT_INIT";
        case ESP_ERR_WIFI_BASE + 2:     return "ESP_ERR_WIFI_NOT_STARTED";
        case ESP_ERR_WIFI_BASE + 4:     return "ESP_ERR_WIFI_IF";
        case ESP_ERR_WIFI_BASE + 5:     return "ESP_ERR_WIFI_MODE";
        case ESP_ERR_WIFI_BASE + 6:     return "ESP_ERR_WIFI_STATE";
        case ESP_ERR_WIFI_BASE + 7:     return "ESP_ERR_WIFI_CONN";
        case ESP_ERR_WIFI_BASE + 15:    return "ESP_ERR_WIFI_NOT_CONNECT";
        default:
            snprintf(buf, DIAG_ERR_NAME_LEN, "0x%x", (unsigned)err);
            return buf;
    }
}
