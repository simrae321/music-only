/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Level normalisation (step 54): plays tracks at an even loudness, from their ReplayGain tags.
 *
 * Modes: off; track (each track's own figure); album (the album's figure, so quiet songs stay quiet
 * within an album); auto (album while an album plays in order, track while shuffling). A preamp adds to
 * the tags' figures; untagged files get their own (fixed) figure. The gain is never allowed to push a
 * track's tagged peak over full scale ("prevent clipping"). Radio is left alone.
 *
 * The player applies the gain as music leaves its buffer (player.c), so a change of setting is heard at
 * once, and a track's gain starts exactly at its first sample (gapless albums stay gapless). 0 dB is
 * untouched (bit-perfect); any other gain marks the Bit-perfect check "changed (normalisation)".
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum { NORM_OFF = 0, NORM_TRACK, NORM_ALBUM, NORM_AUTO } norm_mode_t;
typedef enum { NSRC_OFF = 0, NSRC_TRACK, NSRC_ALBUM, NSRC_UNTAGGED, NSRC_RADIO } norm_src_t;

typedef struct {
    uint8_t mode;          /* norm_mode_t */
    float preamp_db;       /* added to the tags' figures, -15 .. +15 */
    float untagged_db;     /* for files without tags, -20 .. 0 */
} norm_cfg_t;

typedef struct {           /* one track's tags */
    bool radio;
    bool has_t, has_a;
    float t_db, a_db, t_peak, a_peak;
    bool album_ok;         /* "auto" may use the album figure: the album is playing in order */
} norm_tags_t;

void norm_init(void);                 /* the saved settings (before the player starts) */
void norm_get(norm_cfg_t *out);
void norm_set(const norm_cfg_t *in);  /* any task; saved a moment later */
void norm_save_if_due(void);          /* internal-RAM stack (the core task) */
uint32_t norm_version(void);          /* +1 on each change of settings */

/* The gain for a track, in dB, after the preamp and clipping prevention; *src says which figure was
 * used, *limited whether clipping prevention lowered it. */
float norm_gain_db(const norm_tags_t *t, norm_src_t *src, bool *limited);
const char *norm_src_name(norm_src_t s);   /* "off", "track", "album", "untagged", "radio" */
