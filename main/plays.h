/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Most played (step 59): how often each track has been heard, for a top 20 of tracks and of albums.
 *
 * A play counts once a track has been heard for half its length, or for 4 minutes, whichever comes
 * first (the Last.fm rule). Tracks under 30 s never count. Only time actually heard counts: pausing,
 * or jumping ahead, doesn't add any. Hearing a track again from the start (Repeat one) is a new play.
 * Radio isn't counted.
 *
 * Kept on the SD card as play-counts.txt, one track per line, tab-separated:
 *   plays <tab> last heard <tab> location <tab> title <tab> artist <tab> album <tab> seconds <tab> format <tab> cover
 * The location is a file ("/sdcard/...", "/usb/...") or a music server's address ("http://..."), as in
 * playlists, so a counted track can be played again. Up to PLAYS_MAX tracks: when full, the least
 * played (and longest unheard) makes room.
 * Any task may call these (there's a lock inside).
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "playlist.h"

#define PLAYS_MAX       1000
#define PLAYS_TOP       20
#define PLAYS_MIN_S     30                   /* shorter tracks never count */
#define PLAYS_ENOUGH_S  240                  /* heard this long: a play, however long the track */

typedef struct {
    uint32_t count;
    char last[20];                           /* "2026-11-16 21:30", "" if the clock wasn't set */
    pl_entry_t e;                            /* where it is, and its names */
} play_t;

typedef struct {
    char artist[96];                         /* "Various Artists" when its tracks' artists differ */
    char album[96];
    char loc[PL_LOC_LEN];                    /* one of its tracks: where the album is */
    uint32_t count;                          /* its tracks' plays, added up */
    char last[20];
} play_album_t;

void plays_init(const char *path);          /* "/sdcard/play-counts.txt"; reads it */
void plays_reload(void);                    /* the card changed */

/* ---- deciding when a play counts (the main loop, a few times a second) */
typedef struct {
    char path[640];                          /* the track being watched */
    int64_t heard_ms, last_ms;
    uint32_t last_pos;
    bool counted;
} plays_watch_t;

/* True once, when the track being heard has earned a play. now_ms: a steady clock. */
bool plays_watch(plays_watch_t *w, const char *path, bool playing, uint32_t pos_s, uint32_t dur_s, int64_t now_ms);

/* ---- the record */
bool plays_add(const pl_entry_t *e);        /* one more play of it; false if the card can't be written */
int plays_top(play_t *out, int cap);        /* most played first (then most recently heard) */
int plays_top_albums(play_album_t *out, int cap);
bool plays_get_top(int idx, play_t *out);   /* entry idx of plays_top */
bool plays_clear(void);                     /* forget every count */
int plays_count(void);                      /* tracks with a count */
uint32_t plays_version(void);               /* goes up with every change */

/* ---- for the PC tests */
bool plays_parse_line(const char *line, play_t *p);
int plays_format_line(const play_t *p, char *out, int cap);
void plays_album_key(const pl_entry_t *e, char *out, int cap);
