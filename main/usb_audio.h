/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * USB Audio Class 2 DAC driver (async isochronous output with feedback).
 *
 * Audio is pulled, not pushed: while streaming, the driver asks a "pull"
 * function for exactly as many frames as the DAC wants in each 125 us
 * packet. Frames are stereo, interleaved, 32-bit signed and left-justified
 * (a 24-bit sample sits in the top 24 bits). The driver trims them to the
 * DAC's bit depth, which is lossless for 16- and 24-bit music.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef void (*ua_log_fn)(const char *fmt, ...);
typedef void (*ua_change_fn)(void);          /* DAC arrived, left, started or stopped */

/* Fill dst with up to `frames` stereo frames; return how many were written.
 * Runs in the USB callback task: must be quick and must never block. */
typedef int (*ua_pull_fn)(int32_t *dst, int frames, void *ctx);

typedef struct {
    bool present;                            /* a usable DAC is connected */
    char name[48];
    uint8_t bits;                            /* bit depth of the chosen streaming setting */
    uint32_t rate;                           /* 0 = not streaming */
    bool tone;                               /* streaming the test tone */
    double dac_hz;                           /* rate the DAC is asking for (feedback) */
    uint32_t pkts, pkt_errs, fb_ok, fb_bad, submit_errs;
    uint32_t short_frames;                   /* frames the pull function couldn't supply */
    /* volume, in 1/256 dB (0 = full volume) */
    bool vol_hw;                             /* the DAC's own volume control (else digital, here) */
    int32_t vol_min, vol_max, vol_res;       /* what the control can do */
    int32_t vol;                             /* where it is now */
    bool mute;
    /* how it's been going, since the DAC was plugged in (or the board started) */
    uint32_t drops;                          /* times the music ran dry: the player was late with audio */
    uint32_t usb_glitches;                   /* times a USB packet failed or the DAC was kept waiting */
    int64_t last_glitch_us;                  /* esp_timer time of the last of either, 0 = none */
    int64_t since_us;                        /* esp_timer time it was plugged in */
    int64_t stream_us;                       /* esp_timer time this stream started, 0 = not streaming */
    uint8_t nrates;                          /* the rates it plays (fixed rates have min == max) */
    uint32_t rate_min[16], rate_max[16];
} ua_status_t;

/* A "tap": sees each packet's frames as they are sent (after room correction and the digital volume),
 * for the bit-perfect check (verify.h). frames: what the pull function returned; changed: what altered
 * them on purpose (UA_CHANGED_*, 0 = nothing); keep_bits: the DAC's bit depth (the rest of each sample
 * is dropped). Runs in the USB callback task: quick, never blocks. Not called for the test tone. */
#define UA_CHANGED_VOLUME 1u                     /* the digital volume */
#define UA_CHANGED_EQ     2u                     /* room correction (eq.h) */
#define UA_CHANGED_XFEED  8u                     /* headphone crossfeed (xfeed.h); 4 is the player's own (normalisation) */
typedef void (*ua_tap_fn)(const int32_t *pcm, int frames, unsigned changed, int keep_bits, void *ctx);
void usb_audio_set_tap(ua_tap_fn fn, void *ctx);

/* Call after usb_core_start(). Both callbacks are optional and are called
 * from the driver's own task, never with the display lock held. */
esp_err_t usb_audio_start(ua_log_fn log, ua_change_fn on_change);

bool usb_audio_rate_supported(uint32_t hz);

/* Start streaming at `hz` from `pull` (replacing anything already playing).
 * Blocks until the DAC is running, up to about a second. */
esp_err_t usb_audio_stream_start(uint32_t hz, ua_pull_fn pull, void *ctx);

/* Stop streaming. Blocks until the DAC has stopped. */
void usb_audio_stream_stop(void);

void usb_audio_play_tone(uint32_t hz);       /* 1 kHz at -20 dBFS; returns at once */

/* Volume in 1/256 dB (0 = full volume, -2560 = -10 dB). Uses the DAC's own
 * volume control (USB Audio feature unit) when it has one; otherwise the
 * samples are scaled here (at 0 dB they pass untouched). Any task; returns at
 * once. Also applied to a DAC plugged in later. */
void usb_audio_set_volume(int32_t db256, bool mute);
void usb_audio_get_status(ua_status_t *out);
