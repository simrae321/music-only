/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Headphone crossfeed (step 57): a little of each channel, low-passed, into the other, as speakers do
 * naturally, so hard-panned recordings are less tiring on headphones.
 *
 * The well-known bs2b design (Boris Mikhaylov's Bauer stereophonic-to-binaural): per channel, a first-order
 * low-pass of the other channel at fc, attenuated by the "feed" level, plus a high-shelf on its own channel
 * that keeps the overall balance. Three strengths, as bs2b names them:
 *   light  = Jan Meier  650 Hz, 9.5 dB
 *   medium = Chu Moy    700 Hz, 6.0 dB
 *   strong = bs2b       700 Hz, 4.5 dB
 * A fixed gain below that keeps it from ever clipping (worked out from the filters, as eq.c's preamp).
 *
 * One setting for every DAC. Off costs nothing and leaves the audio bit-perfect; on, the Bit-perfect
 * display says "crossfeed". Changes fade over 20 ms. Runs in the output (USB callback / I2S task).
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum { XF_OFF = 0, XF_LIGHT, XF_MEDIUM, XF_STRONG } xf_level_t;

void xfeed_init(void);                 /* the saved setting */
void xfeed_set(int level);             /* any task; saved a moment later */
int xfeed_get(void);
void xfeed_save_if_due(void);          /* internal-RAM stack (the core task) */
const char *xfeed_name(int level);     /* "off", "light", "medium", "strong" */
float xfeed_trim_db(int level);        /* the level it lowers the music by, to stay clear of clipping */
bool xfeed_active(void);               /* changing the audio now */

/* In place, on interleaved stereo frames scaled to the full 32 bits. True if it changed them. */
bool xfeed_process(int32_t *pcm, int frames, uint32_t rate);
