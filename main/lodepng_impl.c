/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/* Compiles LodePNG (zlib licence, github.com/lvandeve/lodepng) as a
 * decode-only PNG reader that keeps its memory in PSRAM. */
#include <stdlib.h>
#include "lodepng_config.h"
#include "lodepng_code.inc"

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
void *lodepng_malloc(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    return p ? p : malloc(size);
}
void *lodepng_realloc(void *ptr, size_t new_size)
{
    void *p = heap_caps_realloc(ptr, new_size, MALLOC_CAP_SPIRAM);
    return p ? p : realloc(ptr, new_size);
}
#else
void *lodepng_malloc(size_t size) { return malloc(size); }
void *lodepng_realloc(void *ptr, size_t new_size) { return realloc(ptr, new_size); }
#endif
void lodepng_free(void *ptr) { free(ptr); }
