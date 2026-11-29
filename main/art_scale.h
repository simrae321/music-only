/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/* Resize an RGB565 picture by averaging (good quality shrinking, plain enlarging). */
#pragma once
#include <stdint.h>

/* src: sw x sh pixels, rows sstride pixels apart (the JPEG decoder pads rows).
 * dst: dw x dh pixels, tightly packed. */
void rgb565_resize(const uint16_t *src, int sw, int sh, int sstride,
                   uint16_t *dst, int dw, int dh);

/* Same, from 8-bit RGB (3 bytes per pixel, rows sw*3 bytes apart) to RGB565. */
void rgb888_resize_to_565(const uint8_t *src, int sw, int sh,
                          uint16_t *dst, int dw, int dh);

/* Largest dw x dh that fits in a box x box square, keeping the shape. */
void fit_in_square(int w, int h, int box, int *dw, int *dh);
