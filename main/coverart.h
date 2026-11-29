/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Album covers from the Cover Art Archive (coverartarchive.org), for tracks
 * that have no picture of their own.
 *
 * The album is found by its MusicBrainz id when the file has one (tagged with
 * MusicBrainz Picard), otherwise by a MusicBrainz search on album artist and
 * album name that only accepts a close match. Covers are kept on the SD card
 * (/sdcard/.covers), as are albums known to have none, so each album is only
 * looked up once. MusicBrainz is asked at most once a second, as it requires.
 *
 * Only the art task calls this.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *artist, *albumartist, *album;
    const char *mb_album, *mb_group;     /* MusicBrainz ids from the tags, or "" */
} cover_query_t;

/* GET url into buf. Returns the byte count; *status = HTTP status (or -1). */
typedef size_t (*coverart_fetch_fn)(const char *url, const char *user_agent, uint8_t *buf, size_t cap, int *status);

typedef struct {
    coverart_fetch_fn fetch;
    const char *cache_dir;               /* "/sdcard/.covers" */
    bool (*cache_ok)(void);              /* the card is there to keep covers on */
    bool (*online)(void);                /* Wi-Fi is up */
    int64_t (*now_ms)(void);
    void (*sleep_ms)(int ms);
} coverart_env_t;

void coverart_init(const coverart_env_t *env);

/* Enough to look anything up? (an album name, or an id) */
bool coverart_possible(const cover_query_t *q);

/* Already decided? true if a cover is cached, or the album is known to have none. */
bool coverart_known(const cover_query_t *q);
/* ... and which: 0 not looked up yet, 1 a cover is kept, 2 the archive has none (step 44c) */
int coverart_state(const cover_query_t *q);

/* The cover (JPEG or PNG bytes) into buf. 0 if there isn't one. Blocks while it looks. */
size_t coverart_get(const cover_query_t *q, uint8_t *buf, size_t cap);

/* MusicBrainz contact (an email or web address), sent with every lookup as MusicBrainz asks:
 * the one saved in Settings, else config.h's MUSICBRAINZ_CONTACT, else "" (none). *saved: from Settings. */
#define COVERART_CONTACT_MAX 95
const char *coverart_contact(bool *saved);
/* Saves one ("" = forget it, back to config.h's). 0 = done, -1 = not an address (too long, brackets or
 * odd characters), -2 = couldn't save. The screen's/web server's task: NVS needs an internal stack. */
int coverart_set_contact(const char *c);

/* ---- the parts tested on a PC */
void coverart_norm(const char *in, char *out, size_t cap);
void coverart_search_url(const char *artist, const char *album, char *out, size_t cap);
/* Release-group ids from a MusicBrainz search answer that really match. Returns how many. */
int coverart_pick(const char *json, const char *artist, const char *album, char (*ids)[40], int cap);
