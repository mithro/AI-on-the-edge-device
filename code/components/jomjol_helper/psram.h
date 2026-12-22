#pragma once
#ifndef PSRAM_h
#define PSRAM_h

#include "esp_heap_caps.h"

#include <stdint.h>
#include <string>


bool reserve_psram_shared_region(void);


/* Size of the shared region (0: not reserved at boot) */
size_t psram_shared_region_size(void);

/* Bytes of the shared region a round's picture of width x height needs: its JPEG decode by stb under the "TakeImage"
 * claim (worst case for sampling factors 1 and 2, e.g. 4:4:4: three coefficient planes and the RGB output, about
 * w * h * 6, plus 256 bytes of slack) and, after that, the alignment's tmpImage (w * h * 3). 640 x 480 (VGA): 1843502
 * bytes, within the region (2182348 bytes); 800 x 600 (SVGA, 2899502) and up: above it. 0 for a size <= 0;
 * UINT64_MAX (fits no region) for a side above 65535 (a JPEG's largest; no overflow up to INT_MAX). */
uint64_t psram_take_image_region_bytes(int width, int height);

/* Memory used in Take Image Step.
 * Claims the shared region for "TakeImage" (this task). Fails (false) when the region is already in use, or was not
 * reserved at boot (never for lack of memory: the region is reserved at boot). With in_use_for == NULL that is logged
 * as an ERROR; otherwise *in_use_for gets the current holder ("" = not reserved) and the caller reports it (checked and
 * read under one lock): its user, with the holder's detail in brackets if its claim gave one, e.g.
 * "TakeImage (cutref)". holder_detail (may be NULL): that detail for this claim (an /editflow handler names its task;
 * an internal name, no path). Call the deinit only after a successful init: it gives back only a "TakeImage" claim. */
bool psram_init_shared_memory_for_take_image_step(std::string *in_use_for = NULL, const char *holder_detail = NULL);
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

/* A setup page's alignment test (/editflow?task=test_align): the region is held as "Aligning (test_align)" for the
 * whole step (a round that starts meanwhile finds it in use and skips its capture), and the step's own tmpImage
 * (same task, one at a time) is taken inside the hold; its free gives it back to the hold. false: not claimed,
 * *in_use_for (not NULL) gets the current holder ("" = not reserved at boot). The release gives back only this
 * task's hold (else ERROR, left as it is): call it only after a successful claim. */
bool psram_claim_shared_region_for_setup_alignment(std::string *in_use_for);
/* The holder as a failed claim reports this hold */
#define PSRAM_SETUP_ALIGNMENT_HOLDER "Aligning (test_align)"
void psram_release_shared_region_for_setup_alignment(void);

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
