/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * "Bit-perfect, verified": proving that what reached the DAC was exactly what was recorded.
 *
 * Nearly every FLAC file carries an MD5 fingerprint of its own audio, written when it was made.
 * While a FLAC track plays from its first sample to its last, the samples are fingerprinted again
 * as they leave for the DAC - after the ring buffer, after any digital volume, and trimmed to the
 * DAC's bit depth - and the two fingerprints are compared when the last sample has gone.
 *
 *   verified   they match: the DAC got exactly the recorded audio
 *   failed     they don't, and the player changed nothing: the file itself is damaged
 *              (the decoder quietly skips a damaged block - this is how you find out)
 *   altered    they don't, but the player changed the audio on purpose: digital volume
 *              (a DAC without its own control) or a DAC with fewer bits than the file
 *
 * A track that isn't played whole (started part-way, a jump, a skip) isn't judged at all.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef enum { VFY_NONE = 0, VFY_CHECKING, VFY_VERIFIED, VFY_FAILED, VFY_ALTERED } vfy_result_t;

/* A track to check: the fingerprint and format from its STREAMINFO, and how to name it. */
typedef struct {
    uint8_t md5[16];
    uint8_t bits, channels;
    uint32_t rate;
    char title[96], artist[96];
    char where[400];                     /* its path, or its address on a music server */
} vfy_track_t;

typedef struct {
    vfy_result_t show;                   /* for the track being heard: NONE (not checkable), CHECKING
                                          * (nothing proven yet), VERIFIED (the last check passed and
                                          * this one is under way), FAILED, ALTERED */
    uint32_t verified, failed, altered;  /* checks since power-on */
    vfy_result_t last;                   /* the last check's result, VFY_NONE if none yet */
    char last_title[96], last_artist[96];
    char last_why[96];                   /* altered / failed: why, in a few words */
    int64_t last_us;                     /* esp_timer time of it */
} vfy_status_t;

typedef struct {
    char when[20];                       /* "2026-10-29 21:04" */
    char title[96], artist[96];
    char where[400];
} vfy_failed_t;

void verify_start(void);                 /* once, at start-up */

/* ---- the player (its task) */
/* A track starts at ring frame `start`. t = NULL: it can't be checked (not FLAC, no fingerprint,
 * started part-way, radio); it still marks where the previous track ended. */
void verify_track(uint64_t start, const vfy_track_t *t);
/* The track registered last has been decoded to the end: it stops at ring frame `end`. */
void verify_track_end(uint64_t end);
/* The ring was emptied (skip, jump, stop): checks not finished are dropped. */
void verify_flush(void);

/* ---- the DAC driver (its task: quick, never blocks) */
/* n frames that started at ring frame `first` have just been sent: stereo, 32-bit left-justified,
 * after room correction and the digital volume. changed: what altered them on purpose (usb_audio.h
 * UA_CHANGED_*, 0 = nothing). keep_bits: the DAC's bit depth. */
void verify_frames(uint64_t first, const int32_t *pcm, int n, unsigned changed, int keep_bits);
#define VFY_CHANGED_VOLUME 1u                    /* the same values as UA_CHANGED_* (player.c checks) */
#define VFY_CHANGED_EQ     2u
#define VFY_CHANGED_NORM   4u                    /* level normalisation (step 54): the player's own */
#define VFY_CHANGED_XFEED  8u                    /* headphone crossfeed (step 57) */

/* ---- anyone */
void verify_get_status(vfy_status_t *out);
/* Tracks that failed (kept on the SD card), newest first. Returns how many. */
int verify_failed_list(vfy_failed_t *out, int cap);
bool verify_failed_clear(void);
