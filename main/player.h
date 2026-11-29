/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * The player core: one playlist, one state, many controllers.
 * The touchscreen uses it today; the Volumio-compatible web API will use
 * the same calls (play / toggle / next / prev / stop) and the same state.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef enum { PL_STOPPED = 0, PL_PLAYING, PL_PAUSED } pl_status_t;

typedef struct {
    pl_status_t status;
    int index, count;                    /* track being heard, and playlist length */
    char title[128], artist[128], album[128];
    char path[640];                      /* file being heard */
    uint32_t rate;                       /* Hz */
    uint8_t bits, channels;
    char codec[8];                       /* "FLAC", "MP3", "AAC", "ALAC", ... */
    bool lossless;
    uint32_t kbps;                       /* lossy formats: bitrate, 0 if unknown */
    uint32_t pos_s, dur_s;
    uint32_t buffered_ms;                /* decoded audio waiting to be played */
    uint32_t short_frames;               /* frames the DAC wanted that weren't ready */
    char error[96];                      /* last problem, "" if none */
    bool is_radio;                       /* playing a Radio Paradise channel */
    int radio_channel;
    char station[48];                    /* "Radio Paradise - Main Mix" */
    char cover_url[256];                 /* radio: the current song's cover, "" if unknown */
    bool can_seek;                       /* the bar can be dragged */
    char resume_title[128];              /* stopped, with something to resume: its name ("" if not) */
    float norm_db;                       /* level normalisation's gain for the track heard (step 54), dB */
    uint8_t norm_src;                    /* where it came from: norm_src_t (norm.h) */
    bool norm_limited;                   /* lowered so its peak can't clip */
} pl_state_t;

void player_start(void);

/* Play `names` (files in folder `dir`) starting at names[start]. Copies the list.
 * With dir "" each name is a whole path (a playlist mixing folders and sources). */
void player_play_list(const char *dir, const char *const *names, int count, int start);

/* Play a radio channel (see radio.h). With a list (a folder's stations),
 * next / previous step through it. */
void player_play_radio(int channel);
void player_play_radio_list(const int *channels, int n, int start);

void player_toggle(void);                /* play / pause (when stopped: resume where it stopped) */
void player_seek(uint32_t pos_ms);       /* jump within the track being heard */

/* Shuffle and repeat, for the list being played (radio ignores them).
 * PL_PLAY_ON ("Play on"): when the list ends, carry on with more from the same source (see
 * player_set_more_cb): the next album in shelf order, or with shuffle on, random albums (a list started
 * from an album) or random tracks (a list started from a track). */
typedef enum { PL_REPEAT_OFF = 0, PL_REPEAT_ALL, PL_REPEAT_ONE, PL_PLAY_ON } pl_repeat_t;
void player_set_shuffle(bool on);
void player_set_repeat(pl_repeat_t r);

/* How the next list (player_play_list / player_prepare_list) was started, for Play on. Call it just before;
 * a list started without it counts as PL_FROM_OTHER (a playlist, a queue: Play on doesn't follow those). */
typedef enum { PL_FROM_OTHER = 0, PL_FROM_ALBUM, PL_FROM_TRACK } pl_origin_t;
void player_set_origin(pl_origin_t o);

/* Play on: called on the player's task as the last track of a list starts (so the next can be found
 * while it plays), with how the list was started and that track's whole path. It must return at once
 * (hand the work to another task), which then answers with player_offer_next(): count 0 if there's nothing
 * more. append: add to the list (random tracks, so previous still goes back) instead of replacing it. */
typedef void (*player_more_fn)(pl_origin_t origin, const char *last_path, bool shuffle);
void player_set_more_cb(player_more_fn fn);
void player_offer_next(const char *dir, const char *const *names, int count, bool append);
bool player_get_shuffle(void);
pl_repeat_t player_get_repeat(void);

/* Queue a track (a whole path, SD / USB / "/net/..."): after the one playing
 * (next = true) or at the end of the list. With nothing playing, it just plays. */
void player_queue(const char *path, bool next);

/* Set up a list without playing it (resuming after power-on): play / pause
 * then starts names[start] at start_ms. title is shown meanwhile. */
void player_prepare_list(const char *dir, const char *const *names, int count, int start, uint32_t start_ms,
                         const char *title);
void player_prepare_radio(const int *channels, int n, int start, const char *title);

/* Thread-safe and cheap: what's playing (the path, or "radio://N") and where. */
void player_get_position(char *path, size_t cap, uint32_t *pos_ms, pl_status_t *status, int *index);
void player_next(void);
void player_prev(void);                  /* restarts the track if more than 3 s in */
void player_stop(void);

void player_get_state(pl_state_t *out);
