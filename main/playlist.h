/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Playlists: Favourites plus any you make, kept as standard .m3u files in a
 * "playlists" folder on the SD card, so they survive reflashing and can be
 * edited or backed up on a PC.
 *
 * A playlist can mix tracks from the SD card, the USB drive and network music
 * servers. SD tracks are written relative to the playlist ("../Music/x.flac"),
 * which other players understand too; USB tracks as "/usb/...", network
 * tracks as their server address, with the title, artist and album kept
 * alongside (#EXTINF / #EXTART / #EXTALB / #EXTIMG / #EXTMIME lines).
 *
 * Changes are made by one task (the browser task); playlist_fav_has() may be
 * called from any task.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PL_NAME_LEN    48
#define PL_LOC_LEN     400
#define PL_MAX_ENTRIES 1000
#define PL_MAX_LISTS   40
#define PL_FAVOURITES  "Favourites"

typedef struct {
    char loc[PL_LOC_LEN];        /* "/sdcard/...", "/usb/...", or "http://..." */
    char title[128], artist[96], album[96];
    char art[256];               /* network tracks: the server's cover */
    char mime[40];               /* network tracks: the format */
    uint32_t dur_s;
} pl_entry_t;

typedef enum { PL_OK, PL_ALREADY, PL_FULL, PL_FAILED } pl_result_t;

/* dir: where the .m3u files live, e.g. "/sdcard/playlists"; root: the card it's
 * on ("/sdcard"), which relative entries are resolved against. */
void playlist_init(const char *dir, const char *root);

/* Re-read Favourites (after the SD card appears or changes). */
void playlist_reload_fav(void);

/* Playlist names (no ".m3u"): Favourites first (always listed), then A-Z. */
int playlist_names(char (*out)[PL_NAME_LEN], int cap);

/* Entries in order; 0 for an empty or missing list. */
int playlist_load(const char *name, pl_entry_t *out, int cap);

pl_result_t playlist_add(const char *name, const pl_entry_t *e);
bool playlist_remove_at(const char *name, int idx);
bool playlist_remove_loc(const char *name, const char *loc);
bool playlist_create(const char *name);                  /* false if it exists or can't be made */
bool playlist_delete(const char *name);                  /* Favourites can't be deleted */

/* Is this track in Favourites? Any task; answers from memory. */
bool playlist_fav_has(const char *loc);
/* Goes up whenever Favourites changes, so a screen knows to look again. */
uint32_t playlist_fav_version(void);

/* A name typed on the keyboard made safe for a file name. False if nothing is left. */
bool playlist_clean_name(const char *in, char *out, size_t cap);
