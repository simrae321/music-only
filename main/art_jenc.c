/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "art_jenc.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#ifndef NDEBUG
#define NDEBUG                     /* no logging inside the encoder */
#endif
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-function"
#define TJE_IMPLEMENTATION
#include "tiny_jpeg.h"
#pragma GCC diagnostic pop

typedef struct {
    uint8_t *buf;
    size_t len, cap;
    bool failed;
    void *(*alloc)(size_t);
} out_t;

static void put(void *ctx, void *data, int size)
{
    out_t *o = ctx;
    if (o->failed || size <= 0) return;
    if (o->len + (size_t)size > o->cap) {
        size_t cap = o->cap * 2;
        while (cap < o->len + (size_t)size) cap *= 2;
        uint8_t *nb = o->alloc(cap);
        if (!nb) { o->failed = true; return; }
        memcpy(nb, o->buf, o->len);
        free(o->buf);
        o->buf = nb;
        o->cap = cap;
    }
    memcpy(o->buf + o->len, data, (size_t)size);
    o->len += (size_t)size;
}

/* libjpeg's quality scaling of the standard tables */
static void scale_table(const uint8_t *in, uint8_t *out, int quality)
{
    int s = quality < 50 ? 5000 / quality : 200 - 2 * quality;
    for (int i = 0; i < 64; i++) {
        int v = (in[i] * s + 50) / 100;
        out[i] = (uint8_t)(v < 1 ? 1 : v > 255 ? 255 : v);
    }
}

uint8_t *jpeg_encode_rgb565(const uint16_t *pix, int w, int h, int quality, size_t *len,
                            void *(*alloc)(size_t))
{
    *len = 0;
    if (!pix || w <= 0 || h <= 0) return NULL;
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;

    uint8_t *rgb = alloc((size_t)w * h * 3);
    TJEState *st = alloc(sizeof(TJEState));
    out_t o = { .cap = 64 * 1024, .alloc = alloc };
    o.buf = alloc(o.cap);
    if (!rgb || !st || !o.buf) { free(rgb); free(st); free(o.buf); return NULL; }

    for (size_t i = 0, n = (size_t)w * h; i < n; i++) {
        uint16_t p = pix[i];
        uint8_t r = (uint8_t)((p >> 11) & 0x1F), g = (uint8_t)((p >> 5) & 0x3F), b = (uint8_t)(p & 0x1F);
        rgb[i * 3 + 0] = (uint8_t)((r << 3) | (r >> 2));
        rgb[i * 3 + 1] = (uint8_t)((g << 2) | (g >> 4));
        rgb[i * 3 + 2] = (uint8_t)((b << 3) | (b >> 2));
    }

    memset(st, 0, sizeof(*st));
    scale_table(tjei_default_qt_luma_from_spec, st->qt_luma, quality);
    scale_table(tjei_default_qt_chroma_from_paper, st->qt_chroma, quality);
    st->write_context.context = &o;
    st->write_context.func = put;
    tjei_huff_expand(st);
    int ok = tjei_encode_main(st, rgb, w, h, 3);
    free(rgb);
    free(st);
    if (!ok || o.failed) { free(o.buf); return NULL; }
    *len = o.len;
    return o.buf;
}
