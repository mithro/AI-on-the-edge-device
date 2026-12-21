// Host fakes for storage_port.h (-DSTORAGE_HOST_TEST): FreeRTOS mutex and task creation, the
// clock, RTC memory and the queue spin lock.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <mutex>
#include <string>
#include "esp_log.h"

typedef uint32_t TickType_t;
typedef unsigned UBaseType_t;
typedef int BaseType_t;
typedef void (*TaskFunction_t)(void *);
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdFAIL 0
#define tskIDLE_PRIORITY 0

struct FakeSemaphore {
    std::recursive_timed_mutex m;
};
typedef FakeSemaphore *SemaphoreHandle_t;

extern std::atomic<int> g_fake_task_creates;     // calls of xTaskCreate
extern std::atomic<bool> g_fake_task_fail;       // make xTaskCreate fail
extern std::atomic<long long> g_fake_now;        // what storage_now() returns

inline SemaphoreHandle_t xSemaphoreCreateRecursiveMutex()
{
    return new FakeSemaphore;
}
inline BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t s, TickType_t ms)
{
    return s->m.try_lock_for(std::chrono::milliseconds(ms)) ? pdTRUE : pdFALSE;
}
inline BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t s)
{
    s->m.unlock();
    return pdTRUE;
}
inline void vSemaphoreDelete(SemaphoreHandle_t s)
{
    delete s;
}
// The tests run the tick task's rounds themselves (storage_service_test_tick()).
inline BaseType_t xTaskCreate(TaskFunction_t, const char *, uint32_t, void *, UBaseType_t, void *)
{
    g_fake_task_creates++;
    return g_fake_task_fail ? pdFAIL : pdPASS;
}
inline void vTaskDelay(TickType_t) {}

#define STORAGE_RTC_NOINIT

inline time_t storage_now(void)
{
    return (time_t)g_fake_now.load();
}

class StorageSpinLock {
public:
    void lock() { m_.lock(); }
    void unlock() { m_.unlock(); }

private:
    std::mutex m_;
};

// Manifest reads (the device reads them with fopen from the card).
bool storage_read_file(const char *path, std::string &out, size_t max, std::string &state);
SemaphoreHandle_t storage_service_test_mutex(void);
