/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * A small MP4 / M4A demuxer: finds the first audio track (AAC or ALAC) and
 * hands out its frames one at a time, using the sample tables, so it works
 * wherever the 'moov' box is in the file (start or end).
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef enum { MP4_NONE = 0, MP4_AAC, MP4_ALAC } mp4_codec_t;

typedef struct {
    FILE *f;
    mp4_codec_t codec;
    uint32_t rate, channels, bits;       /* from the sample description */
    uint8_t cookie[48];                  /* ALAC: ALACSpecificConfig; AAC: AudioSpecificConfig */
    uint32_t cookie_len;
    uint32_t timescale;                  /* media (mdhd) timescale */
    uint64_t duration;                   /* in timescale units */
    int64_t priming;                     /* edit list start (encoder delay), timescale units */
    uint32_t delta;                      /* stts: media units per frame (first entry), 0 if unknown */

    uint32_t nsamples, const_size;       /* const_size != 0: every sample this size */
    uint32_t *sizes;
    uint32_t nchunks;
    uint64_t *chunk_off;
    uint32_t nstsc;
    uint32_t *stsc;                      /* triples: first_chunk (1-based), samples_per_chunk, desc */

    /* reading position */
    uint32_t sample, chunk, in_chunk, stsc_i;
    uint64_t off;
} mp4_t;

/* Parse the file's boxes. False (with *why) if there's no usable audio track. */
bool mp4_open(mp4_t *m, FILE *f, const char **why);

/* The next frame: its file offset and size. False at the end. */
bool mp4_next(mp4_t *m, uint64_t *offset, uint32_t *size);

/* Go back to the start, then on so the next frame is number `packet`. False if past the end. */
bool mp4_seek(mp4_t *m, uint32_t packet);

void mp4_close(mp4_t *m);                /* frees the tables (not the FILE) */
