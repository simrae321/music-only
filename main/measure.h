/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
/*
 * Room measurement (step 2): a log sweep through each speaker, recorded by the USB microphone
 * (usb_mic.h), turned into the room's frequency response.
 *
 * The music is stopped first. The sweep goes out at 48 kHz with room correction and crossfeed
 * bypassed (out.h g_out_raw), at the player's volume. The recording is deconvolved (FFT), the
 * impulse response windowed (1 ms before its peak to 500 ms after) and the response kept as
 * MEAS_POINTS levels on a 1/48-octave grid from 20 Hz (point k is at 20 * 2^(k/48) Hz).
 * The levels are relative (dB re the sweep, not SPL); the page lines curves up and smooths them.
 *
 * Results are kept in PSRAM until a restart (MEAS_MAX of them, the oldest dropped). A microphone
 * calibration (the same grid, dB to subtract) is kept in NVS.
 */
#include <stdbool.h>
#include <stdint.h>

#define MEAS_POINTS   480                    /* 20 Hz .. 20.5 kHz, 48 per octave */
#define MEAS_MAX      12
#define MEAS_CAL_NAME 40

typedef enum { MS_IDLE = 0, MS_BUSY, MS_DONE, MS_FAILED } meas_state_t;

typedef struct {
    uint16_t id;                             /* counts up from 1 */
    uint8_t ch;                              /* 0 left, 1 right */
    int8_t level_db;                         /* the sweep's level, dBFS */
    uint32_t when;                           /* seconds since start-up */
    float peak_db, noise_db;                 /* the mic: loudest during the sweep, the room before it */
    uint32_t clipped;                        /* mic samples at full scale */
    bool with_eq;                            /* measured with room correction on (to check it) */
    float delay_ms;                          /* from the sweep leaving to the sound arriving (incl. buffers) */
    int16_t db100[MEAS_POINTS];              /* the response, dB x 100 */
} meas_t;

typedef struct {
    meas_state_t state;
    char msg[96];                            /* what's happening, or what went wrong */
    int progress;                            /* 0..100 while busy */
} meas_status_t;

void measure_init(void);                     /* after nvs and usb_mic_start() */

/* Starts a measurement in the background. ch: 0 left, 1 right, 2 both (left then right).
 * level_db: the sweep's level, -40..-6 dBFS. with_eq: through room correction (to check it). Returns false (with a reason) if it can't start. */
bool measure_start(int ch, int level_db, bool with_eq, char *why, int why_cap);
void measure_status(meas_status_t *out);

int measure_count(void);                     /* results kept */
bool measure_get(int i, meas_t *out);        /* i: 0 = oldest */
bool measure_delete(uint16_t id);
void measure_clear(void);

/* The microphone calibration: dB to subtract at each grid point (name "" = none). */
bool measure_cal(char *name, int name_cap, int16_t *db100);
bool measure_set_cal(const char *name, const int16_t *db100);   /* NULL / "" removes it */
