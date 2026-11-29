/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "art_jpeg.h"
#include <stdlib.h>
#include "art_scale.h"

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#define BIG_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM)
#define STBI_MALLOC(sz)       heap_caps_malloc((sz), MALLOC_CAP_SPIRAM)
#define STBI_REALLOC(p, sz)   heap_caps_realloc((p), (sz), MALLOC_CAP_SPIRAM)
#define STBI_FREE(p)          heap_caps_free(p)
#else
#define BIG_ALLOC(n) malloc(n)
#endif

/* stb_image is third-party code: build only its JPEG reader, and don't hold it
 * to this project's warning rules */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wtype-limits"
#pragma GCC diagnostic ignored "-Wshift-negative-value"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wmisleading-indentation"
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_THREAD_LOCALS
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#pragma GCC diagnostic pop

const char *jpeg_sw_decode_fit(const uint8_t *data, size_t n, int box,
                               uint16_t **out, int *ow, int *oh, int *src_w, int *src_h)
{
    *out = NULL;
    int w = 0, h = 0, comp = 0;
    if (!stbi_info_from_memory(data, (int)n, &w, &h, &comp)) return "Cover art can't be decoded";
    if (src_w) *src_w = w;
    if (src_h) *src_h = h;
    if (w <= 0 || h <= 0 || w > JPEG_SW_MAX_SIDE || h > JPEG_SW_MAX_SIDE) return "Cover art is too large";
    unsigned char *rgb = stbi_load_from_memory(data, (int)n, &w, &h, &comp, 3);
    if (!rgb) return "Cover art can't be decoded";
    int dw, dh;
    fit_in_square(w, h, box, &dw, &dh);
    uint16_t *small = BIG_ALLOC((size_t)dw * dh * 2);
    if (!small) { stbi_image_free(rgb); return "Not enough memory for the cover"; }
    rgb888_resize_to_565(rgb, w, h, small, dw, dh);
    stbi_image_free(rgb);
    *out = small;
    *ow = dw;
    *oh = dh;
    return NULL;
}
