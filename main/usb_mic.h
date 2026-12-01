/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
/*
 * A USB measurement microphone (USB Audio Class 1: the miniDSP UMIK-1, most USB mics).
 * Its own USB host client, beside the DAC's and the USB drive's. It records only while asked
 * (usb_mic_listen), so it costs nothing while music plays.
 *
 * Step 1 of room measurement: find the mic and show its level. The samples also go into a
 * ring buffer (usb_mic_read) for the measurement step to come.
 */
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "usb/usb_host.h"

typedef struct {
    bool present;             /* a mic is plugged in and understood */
    bool listening;           /* recording now */
    char name[48];
    uint32_t rate;            /* samples a second */
    uint8_t bits;             /* the mic's resolution */
    uint8_t channels;         /* in the stream (the first is used) */
    float peak_db, rms_db;    /* the last 100 ms, dBFS (-120 = silence) */
    float peak_hold_db;       /* the highest peak since listening began */
    uint32_t clipped;         /* samples at full scale since listening began */
    uint32_t packets, errors; /* USB packets received / with errors, since listening began */
    char problem[80];         /* why an audio input device can't be used, else "" */
} mic_status_t;

esp_err_t usb_mic_start(void);       /* after usb_core_start() */
void usb_mic_get_status(mic_status_t *out);

/* Keep recording for the next `seconds` (0 = stop now). Asking again extends it. */
void usb_mic_listen(int seconds);

/* Samples recorded since `*pos` (the first channel, as floats -1..1), up to `max`; *pos moves on.
 * Returns how many. A reader that falls more than the buffer (8 s) behind skips ahead. */
int usb_mic_read(uint64_t *pos, float *dst, int max);
uint64_t usb_mic_write_pos(void);    /* where the next sample will go: a reader's starting point */

/* For the DAC's driver: is this configuration a recording-only audio device (a mic)? */
bool usb_mic_is_input_only(const usb_config_desc_t *cfg);
