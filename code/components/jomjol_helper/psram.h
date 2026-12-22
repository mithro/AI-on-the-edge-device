#pragma once
#ifndef PSRAM_h
#define PSRAM_h

#include "esp_heap_caps.h"

#include <string>


bool reserve_psram_shared_region(void);


/* Size of the shared region (0: not reserved at boot) */
size_t psram_shared_region_size(void);

/* Memory used in Take Image Step.
 * Claims the shared region for "TakeImage" (this task). Fails (false) when the region is already in use, or was not
 * reserved at boot (never for lack of memory: the region is reserved at boot). With in_use_for == NULL that is logged
 * as an ERROR; otherwise *in_use_for gets the current user ("" = not reserved) and the caller reports it (checked and
 * read under one lock). Call the deinit only after a successful init: it gives back only a "TakeImage" claim. */
bool psram_init_shared_memory_for_take_image_step(std::string *in_use_for = NULL);
void psram_deinit_shared_memory_for_take_image_step(void);
/* STBI_MALLOC / STBI_REALLOC / STBI_FREE (make_stb.cpp). A buffer of 100000 bytes or more goes into the shared region
 * only while this task holds the "TakeImage" claim (NULL if it does not fit there); otherwise, and for smaller
 * buffers, into the PSRAM heap. The free never frees anything inside the shared region. */
void *psram_reserve_shared_stbi_memory(size_t size);
void *psram_reallocate_shared_stbi_memory(void *ptr, size_t newsize);
void psram_free_shared_stbi_memory(void *p);


/* Memory used in Aligning Step: the tmpImage (size bytes) at the start of the shared region, claimed for "Aligning".
 * NULL (nothing claimed) if the region was not reserved, size does not fit it (one ERROR until one fits again) or it
 * is in use. The free gives back only an "Aligning" claim: call it only after a non-NULL reserve. */
void *psram_reserve_shared_tmp_image_memory(size_t size);
void psram_free_shared_temp_image_memory(void);

/* Memory used in Digitization Steps (one claim for both parts, made by one task; NULL: not claimed). The free gives
 * back only a "Digitization_*" claim: call it only after a non-NULL get. */
void *psram_get_shared_tensor_arena_memory(void);
void *psram_get_shared_model_memory(void);
void psram_free_shared_tensor_arena_and_model_memory(void);

/* General */
void *malloc_psram_heap(std::string name, size_t size, uint32_t caps);
void *realloc_psram_heap(std::string name, void *ptr, size_t size, uint32_t caps);
void *calloc_psram_heap(std::string name, size_t n, size_t size, uint32_t caps);

void free_psram_heap(std::string name, void *ptr);

#endif // PSRAM_h
