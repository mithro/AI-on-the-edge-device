// Buffers of the storage writers (RAM blocks, read chunks, queues): PSRAM first, internal RAM as
// a fallback. None of them is handed to the SD driver as a DMA buffer: card_io() in
// sd_partitions.cpp copies through its internal bounce buffer (or the SD driver bounces sector
// by sector), so PSRAM is fine. On the host this is plain malloc/free.
#pragma once
#include <cstddef>
#include <cstdlib>

#if defined(ESP_PLATFORM)
#include "esp_heap_caps.h"
inline void *storage_big_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_malloc(n, MALLOC_CAP_8BIT);
}
inline void storage_big_free(void *p)
{
    heap_caps_free(p);
}
#else
inline void *storage_big_alloc(size_t n)
{
    return malloc(n);
}
inline void storage_big_free(void *p)
{
    free(p);
}
#endif
