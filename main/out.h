/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * The audio output (step 51): a USB DAC (usb_audio.h) or the I2S DAC on the header (i2s_out.h).
 *
 * The player and the rest talk to this instead of usb_audio directly. The choice is a setting (the web
 * page's Settings -> DAC), kept in NVS "media" key "out". Switching while music plays moves the stream
 * across. The USB driver keeps running either way, so a USB DAC is still noticed (and can be chosen).
 */
#pragma once
#include "usb_audio.h"

typedef enum { OUT_USB = 0, OUT_I2S = 1 } out_kind_t;

void out_init(void);                              /* reads the saved choice: call before out_start */
esp_err_t out_start(ua_log_fn log, ua_change_fn on_change);   /* after usb_core_start() */
out_kind_t out_kind(void);
void out_select(out_kind_t k);                    /* any task; saved a moment later */
void out_save_if_due(void);                       /* internal-RAM stack (the core task) */

bool out_rate_supported(uint32_t hz);
esp_err_t out_stream_start(uint32_t hz, ua_pull_fn pull, void *ctx);
void out_stream_stop(void);
void out_set_volume(int32_t db256, bool mute);    /* to both outputs, so a switch keeps the volume */
/* Not 0 (33) while the volume is the Tone2's own, in steps (step 52): then out_set_volume() and the
 * status count steps (-32 .. 0 = step 1 .. 33), not dB, and go to the Tone2 alone. */
int out_vol_steps(void);
void out_get_status(ua_status_t *st);             /* the chosen output's */
void out_get_usb_status(ua_status_t *st);         /* the USB DAC's, whichever is chosen */
void out_set_tap(ua_tap_fn fn, void *ctx);

/* While not 0, both outputs leave things out of the stream, and the bit-perfect check looks away: for
 * room measurement's sweeps (measure.h). OUT_RAW_XFEED: no crossfeed. OUT_RAW_EQ: no room correction.
 * The volume still applies. */
#define OUT_RAW_XFEED 1
#define OUT_RAW_EQ    2
extern volatile uint8_t g_out_raw;
