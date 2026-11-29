/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Songs saved from the radio: tap the heart while a station plays and the song
 * (artist, title, album, station, when) is kept in a list, so you can look it up
 * later. Kept on the SD card as radio-songs.txt, one song per line, tab-separated:
 *   2026-10-06 20:15 <tab> station <tab> artist <tab> title <tab> album <tab> cover address
 * Any task may call these (there's a lock inside).
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SONGS_MAX 500

typedef struct {
    char when[20];               /* "2026-10-06 20:15", "" if the clock wasn't set */
    char station[48];
    char artist[128], title[128], album[128];
    char cover[256];
} song_t;

void songs_init(const char *path);       /* "/sdcard/radio-songs.txt"; reads it */
void songs_reload(void);                 /* the card changed */

/* Saved already? (artist and title, ignoring case) */
bool songs_has(const char *artist, const char *title);

/* Save it, or take it out if it's there. *saved = what it is now. False if the card can't be written. */
bool songs_toggle(const song_t *s, bool *saved);

/* Newest first. Returns how many. */
int songs_load(song_t *out, int cap);
int songs_count(void);
bool songs_remove(int idx);              /* idx as songs_load numbers them */

uint32_t songs_version(void);            /* goes up with every change */

/* ---- for the PC tests */
bool songs_parse_line(const char *line, song_t *s);
int songs_format_line(const song_t *s, char *out, int cap);
