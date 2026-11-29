/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * I2S output to a DAC on the 40-pin header (step 51): the Khadas Tone2 Maker Kit.
 *
 * The P4 is the clock master: MCLK (256 x the rate, 128 x above 96 kHz), BCLK (64 x) and LRCK, from
 * the audio PLL so 44.1 kHz and its multiples are exact. Standard (Philips) I2S, 32-bit slots, so 16- and
 * 24-bit music goes out untouched. A "detect" line tells the Tone2 to listen to I2S instead of USB.
 *
 * Wiring (P4 GPIO -> P4 header pin -> Tone2 header pin):
 *   BCLK 20 -> 14 -> 29,  LRCK 21 -> 12 -> 32,  DATA 22 -> 11 -> 31,  MCLK 23 -> 8 -> 30,
 *   I2S detect 33 -> 30 -> 35 (high = I2S),  GND -> 10 -> 34.
 *
 * Same pull model and status as usb_audio.h; out.h chooses between the two. While the Tone2 answers on
 * its serial port (tone2.h, step 52) the status says so: its name, vol_hw, and its 33 steps as -32..0.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "usb_audio.h"

#define I2S_PIN_BCLK 20
#define I2S_PIN_LRCK 21
#define I2S_PIN_DOUT 22
#define I2S_PIN_MCLK 23
#define I2S_PIN_DET  33

esp_err_t i2s_out_init(void);                     /* sets the pins up (detect low); no clocks yet */
void i2s_out_enable(bool on);                     /* on: clocks running (silence), detect high. off: all quiet */
bool i2s_out_enabled(void);
bool i2s_out_rate_supported(uint32_t hz);
esp_err_t i2s_out_stream_start(uint32_t hz, ua_pull_fn pull, void *ctx);
void i2s_out_stream_stop(void);
/* Digital, unless the Tone2 answers on its serial port (tone2.h): then db256 counts its steps (-32 .. 0). */
void i2s_out_set_volume(int32_t db256, bool mute);
void i2s_out_get_status(ua_status_t *out);
void i2s_out_set_tap(ua_tap_fn fn, void *ctx);
