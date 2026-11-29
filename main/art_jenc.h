/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * The cover on screen as a baseline JPEG, for the web remote: whatever the
 * cover started as (PNG, progressive JPEG, a download), the remote gets a
 * plain baseline JPEG that any decoder - including the P4's hardware one -
 * can show. Software encoder (Tiny JPEG Encoder, public domain).
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* Encode an RGB565 picture (LVGL layout) at quality 1-100. Returns the JPEG
 * (malloc'd with `alloc`, free with free()) and its size in *len; NULL if
 * out of memory. */
uint8_t *jpeg_encode_rgb565(const uint16_t *pix, int w, int h, int quality, size_t *len,
                            void *(*alloc)(size_t));
