/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/* Software JPEG decoding for covers the P4's hardware decoder can't take
 * (progressive JPEGs, and a few unusual baseline ones). Uses stb_image
 * (public domain, github.com/nothings/stb), JPEG part only, memory in PSRAM. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define JPEG_SW_MAX_SIDE 3000

/* Decode and shrink to fit a box x box square. On success returns NULL and
 * *out (RGB565, ow x oh) belongs to the caller; else a short reason. */
const char *jpeg_sw_decode_fit(const uint8_t *data, size_t n, int box,
                               uint16_t **out, int *ow, int *oh, int *src_w, int *src_h);
