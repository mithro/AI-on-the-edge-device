// Host fake of ESP-IDF's esp_http_server.h: what CImageBasis.h / .cpp name (SendJPGtoHTTP is not run)
#pragma once
#include <cstddef>
#include <sys/types.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h" // as the real one: CImageBasis.cpp uses vTaskDelay through it
#include "freertos/task.h"
typedef struct httpd_req { int unused; } httpd_req_t;
esp_err_t httpd_resp_send_chunk(httpd_req_t *r, const char *buf, ssize_t buf_len);
