/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "art_png.h"
#include <stdlib.h>
#include <stdbool.h>
#include "lodepng_config.h"
#include "lodepng.h"
#include "art_scale.h"
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#define BIG_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM)
#else
#define BIG_ALLOC(n) malloc(n)
#endif

/* Decoding holds the unpacked PNG rows and the 8-bit RGB copy at the same time.
 * Check there's room for both (plus a margin) before starting. */
static bool enough_memory(unsigned w, unsigned h, const LodePNGColorMode *c)
{
#ifdef ESP_PLATFORM
    uint64_t px = (uint64_t)w * h;
    uint64_t raw = px * lodepng_get_bpp(c) / 8 + h;        /* unpacked rows */
    uint64_t rgb = px * 3;
    /* Only the total: finding the largest free block walks the whole PSRAM heap with interrupts off,
     * which starves the USB audio (clicks). If a block that big isn't free, the decode just fails. */
    uint64_t total = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    return total > raw + rgb + 2 * 1024 * 1024;
#else
    (void)w; (void)h; (void)c;
    return true;
#endif
}

const char *png_decode_fit(const uint8_t *data, size_t n, int box,
                           uint16_t **out, int *ow, int *oh, unsigned *src_w, unsigned *src_h)
{
    *out = NULL;
    unsigned w = 0, h = 0;
    LodePNGState st;
    lodepng_state_init(&st);
    unsigned err = lodepng_inspect(&w, &h, &st, data, n);
    bool fits = !err && enough_memory(w, h, &st.info_png.color);
    lodepng_state_cleanup(&st);
    if (src_w) *src_w = w;
    if (src_h) *src_h = h;
    if (err) return "Cover art PNG can't be read";
    if (w == 0 || h == 0 || w > PNG_MAX_SIDE || h > PNG_MAX_SIDE || !fits) return "Cover art PNG is too large";

    unsigned char *rgb = NULL;
    err = lodepng_decode24(&rgb, &w, &h, data, n);     /* any PNG -> 8-bit RGB, alpha dropped */
    if (err || !rgb) {
        free(rgb);
        return "Cover art PNG can't be decoded";
    }
    int dw, dh;
    fit_in_square((int)w, (int)h, box, &dw, &dh);
    uint16_t *small = BIG_ALLOC((size_t)dw * dh * 2);
    if (!small) {
        free(rgb);
        return "Not enough memory for the cover";
    }
    rgb888_resize_to_565(rgb, (int)w, (int)h, small, dw, dh);
    free(rgb);
    *out = small;
    *ow = dw;
    *oh = dh;
    return NULL;
}
