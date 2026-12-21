// Platform glue for storage_service.cpp: FreeRTOS, logging, the clock, RTC memory and a short
// spin lock. The host tests (test/host, -DSTORAGE_HOST_TEST) provide the same names with fakes.
#pragma once

#ifdef STORAGE_HOST_TEST
#include "storage_port_host.h"
#else
#include <ctime>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_log.h"

// Survives esp_restart(), panics and watchdog resets (not a power cycle). RTC slow memory.
#define STORAGE_RTC_NOINIT RTC_NOINIT_ATTR

inline time_t storage_now(void)
{
    return time(nullptr);
}

// Critical section for the RAM line queue: held only for a few hundred bytes of memcpy, never
// around card I/O, so any task (even the lwIP task) can queue a line without waiting.
class StorageSpinLock {
public:
    StorageSpinLock() { portMUX_INITIALIZE(&mux_); }
    void lock() { taskENTER_CRITICAL(&mux_); }
    void unlock() { taskEXIT_CRITICAL(&mux_); }

private:
    portMUX_TYPE mux_;
};
#endif
