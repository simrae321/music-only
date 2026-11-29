/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Unwraps an Ogg FLAC stream (as Radio Paradise sends it) back into a plain
 * FLAC byte stream that dr_flac can read: "fLaC", the metadata blocks, then
 * audio frames. Fed in arbitrary-sized pieces straight from the network.
 *
 * Radio streams are often "chained": each song starts a new Ogg stream with
 * its own headers. Those repeated headers are not passed on (the decoder keeps
 * going), but their tags are reported, and a change of audio format is flagged
 * so the player can restart the decoder.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    /* called with plain-FLAC bytes to pass to the decoder */
    void (*out)(const uint8_t *data, size_t n, void *ctx);
    /* called when a stream's tags arrive (any may be "") */
    void (*tags)(const char *title, const char *artist, const char *album, void *ctx);
    /* called when a chained stream has a different sample rate / bits / channels */
    void (*format_change)(uint32_t rate, uint8_t bits, uint8_t channels, void *ctx);
    void *ctx;
} ogg_flac_cb_t;

typedef struct ogg_flac ogg_flac_t;

ogg_flac_t *ogg_flac_new(const ogg_flac_cb_t *cb);
void ogg_flac_free(ogg_flac_t *o);

/* Feed bytes from the network. Returns false if the data isn't Ogg FLAC. */
bool ogg_flac_feed(ogg_flac_t *o, const uint8_t *data, size_t n);

/* The first stream's format, once its header has been seen (0 before). */
uint32_t ogg_flac_rate(const ogg_flac_t *o);
