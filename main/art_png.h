/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/* PNG covers: decoded in software (the P4 has no PNG hardware) and shrunk to fit. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define PNG_MAX_SIDE 4096u              /* sanity limit; memory is checked before decoding too */

/* Decode a PNG held in memory and fit it in a box x box square as RGB565.
 * On success returns NULL and *out (free with free()) holds *ow x *oh pixels;
 * otherwise returns a short reason. src_w/src_h report the original size. */
const char *png_decode_fit(const uint8_t *data, size_t n, int box,
                           uint16_t **out, int *ow, int *oh, unsigned *src_w, unsigned *src_h);
