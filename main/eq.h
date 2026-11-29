/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Room correction (step 48): parametric EQ applied just before the audio leaves for the DAC.
 *
 * Up to EQ_MAX_FILTERS filters per channel (left and right, or the same for both), plus a preamp to
 * leave room for boosts. The preamp is automatic unless set by hand (step 50): far enough down that no
 * signal, however loud, can clip: the worst case either speaker's filters can reach (the sum of the sizes
 * of their impulse response), plus EQ_AUTO_MARGIN_DB.
 *
 * The filters are the usual "cookbook" kinds, as made by Room EQ Wizard's Generic equaliser and Equalizer APO; the web page reads their filter files and sends the result here.
 *
 * Off (the default) costs nothing and leaves the audio bit-perfect. On, the "Bit-perfect" display says
 * the player is changing the audio (room correction). Switching on or off, or changing the filters,
 * fades over 20 ms, so there's no click.
 *
 * Threads: eq_process() runs in the USB audio callback; eq_set()/eq_get() from the web server;
 * eq_save_if_due() from a task with an internal-RAM stack (NVS needs one).
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define EQ_MAX_FILTERS 16
#define EQ_AUTO_MARGIN_DB 0.2f        /* the automatic preamp's spare room (other sample rates than 48 kHz, rounding) */

typedef enum {
    EQ_PK = 0,       /* peaking (bell): fc, gain, q */
    EQ_LP,           /* low-pass, 12 dB/oct: fc, q */
    EQ_HP,           /* high-pass, 12 dB/oct: fc, q */
    EQ_BP,           /* band-pass (0 dB at fc): fc, q */
    EQ_NO,           /* notch: fc, q */
    EQ_AP,           /* all-pass: fc, q */
    EQ_LS,           /* low shelf, fc = midpoint: fc, gain, q */
    EQ_HS,           /* high shelf, fc = midpoint: fc, gain, q */
    EQ_LS6,          /* low shelf, 6 dB/oct, fc = corner: fc, gain */
    EQ_HS6,          /* high shelf, 6 dB/oct, fc = corner: fc, gain */
    EQ_LS12,         /* low shelf, 12 dB/oct, fc = corner: fc, gain */
    EQ_HS12,         /* high shelf, 12 dB/oct, fc = corner: fc, gain */
    EQ_NTYPES
} eq_type_t;

typedef struct {
    uint8_t type;    /* eq_type_t */
    uint8_t on;
    float fc;        /* Hz */
    float gain;      /* dB (types with gain) */
    float q;
} eq_filter_t;

typedef struct {
    bool on;                          /* the switch */
    bool same;                        /* the left filters for both channels */
    float preamp;                     /* dB, -30..+12. With auto_pre, worked out by eq_set() */
    bool auto_pre;                    /* the preamp follows the filters, so nothing can clip */
    uint8_t nl, nr;
    eq_filter_t l[EQ_MAX_FILTERS], r[EQ_MAX_FILTERS];
} eq_cfg_t;

typedef struct {
    bool active;                      /* changing the audio now */
    uint32_t rate;                    /* the rate it's working at (0 = not playing) */
    float load_pct;                   /* share of one processor core, recently */
    uint32_t clips;                   /* samples clipped since the settings last changed */
} eq_status_t;

const char *eq_type_name(int type);   /* "PK", "LP", ... ("" if unknown) */
int eq_type_of(const char *name);     /* -1 if unknown */
bool eq_type_has_gain(int type);
bool eq_type_has_q(int type);

void eq_init(void);                   /* reads the saved settings (call before audio starts) */
void eq_get(eq_cfg_t *out);
/* Checks and takes new settings (bad values are pulled into range). Saved a moment later. */
void eq_set(const eq_cfg_t *in);
void eq_save_if_due(void);            /* internal-RAM stack: the core task calls it every 250 ms */

/* Memories (step 54): EQ_MEMORIES named copies of the settings, kept in NVS ("eqm0".."eqm7"). */
#define EQ_MEMORIES 8
#define EQ_MEM_NAME 24
typedef struct { bool used, current; char name[EQ_MEM_NAME]; } eq_mem_info_t;   /* current: what's in use now */
void eq_mem_list(eq_mem_info_t out[EQ_MEMORIES]);
bool eq_mem_save(int slot, const char *name);    /* the settings now in use */
bool eq_mem_load(int slot);                      /* in use from now (the on/off switch is kept) */
bool eq_mem_delete(int slot);
void eq_get_status(eq_status_t *out);

/* In place, on interleaved stereo frames scaled to the full 32 bits. Returns true if it changed them. */
bool eq_process(int32_t *pcm, int frames, uint32_t rate);
