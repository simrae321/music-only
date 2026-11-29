/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "art_scale.h"

void fit_in_square(int w, int h, int box, int *dw, int *dh)
{
    if (w <= 0 || h <= 0) { *dw = *dh = 0; return; }
    if (w >= h) {
        *dw = box;
        *dh = (int)((int64_t)h * box / w);
    } else {
        *dh = box;
        *dw = (int)((int64_t)w * box / h);
    }
    if (*dw < 1) *dw = 1;
    if (*dh < 1) *dh = 1;
}

void rgb565_resize(const uint16_t *src, int sw, int sh, int sstride,
                   uint16_t *dst, int dw, int dh)
{
    for (int y = 0; y < dh; y++) {
        int y0 = (int)((int64_t)y * sh / dh);
        int y1 = (int)((int64_t)(y + 1) * sh / dh);
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < dw; x++) {
            int x0 = (int)((int64_t)x * sw / dw);
            int x1 = (int)((int64_t)(x + 1) * sw / dw);
            if (x1 <= x0) x1 = x0 + 1;
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int yy = y0; yy < y1; yy++) {
                const uint16_t *row = src + (int64_t)yy * sstride;
                for (int xx = x0; xx < x1; xx++) {
                    uint16_t p = row[xx];
                    r += p >> 11;
                    g += (p >> 5) & 0x3F;
                    b += p & 0x1F;
                    n++;
                }
            }
            dst[y * dw + x] = (uint16_t)((((r + n / 2) / n) << 11) | (((g + n / 2) / n) << 5) | ((b + n / 2) / n));
        }
    }
}

void rgb888_resize_to_565(const uint8_t *src, int sw, int sh,
                          uint16_t *dst, int dw, int dh)
{
    for (int y = 0; y < dh; y++) {
        int y0 = (int)((int64_t)y * sh / dh);
        int y1 = (int)((int64_t)(y + 1) * sh / dh);
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < dw; x++) {
            int x0 = (int)((int64_t)x * sw / dw);
            int x1 = (int)((int64_t)(x + 1) * sw / dw);
            if (x1 <= x0) x1 = x0 + 1;
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int yy = y0; yy < y1; yy++) {
                const uint8_t *p = src + ((int64_t)yy * sw + x0) * 3;
                for (int xx = x0; xx < x1; xx++, p += 3) {
                    r += p[0];
                    g += p[1];
                    b += p[2];
                    n++;
                }
            }
            r = (r + n / 2) / n;
            g = (g + n / 2) / n;
            b = (b + n / 2) / n;
            dst[y * dw + x] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    }
}
