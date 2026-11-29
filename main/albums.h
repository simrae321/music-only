/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * The album index: every album on the SD card and on the music servers, with a cover for each,
 * for browsing by cover (the "cover flicker").
 *
 * Built in the background and kept on the SD card (/sdcard/.albums): index.tsv, plus a 480 px
 * JPEG cover per album (<key>.jpg). An album is a folder whose tracks mostly share one album tag
 * (or a small folder of untagged tracks); the same album found twice (on the card and a server,
 * or in two of a server's views) is listed once. Refreshed at start-up, every day, and on request.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define ALBUMS_MAX   3000
#define ALBUM_COVER  480                     /* px: covers are made to fit this square */

typedef struct {
    char key[9];                             /* 8 hex digits, from artist + album: the cover's name */
    char artist[96], album[128];
    char uri[400];                           /* what plays it: a folder path, or "upnp/<server>/<folder id>" */
    uint32_t src;                            /* 0 = the SD card, else the server's key */
    bool cover;                              /* a cover is cached */
    uint32_t ver;                            /* changes when the cover does (for browsers' caches) */
} album_t;

typedef enum { ALB_IDLE = 0, ALB_SD, ALB_SERVERS, ALB_COVERS } alb_state_t;

typedef struct {
    alb_state_t state;
    int count;                               /* albums in the index */
    int covers;                              /* ... with a cover */
    int todo, done;                          /* covers being made in this pass */
    char doing[96];                          /* what it's at, for the page */
    int64_t last_us;                         /* esp_timer time the last pass finished, 0 = none yet */
    uint32_t ver;                            /* the newest cover's version: changes when any cover is made */
} albums_status_t;

void albums_start(void);                     /* once, at start-up */
void albums_refresh(void);                   /* look again now (any task; returns at once) */
void albums_remake_covers(void);             /* ... and make every cover again (step 44b; returns at once) */
void albums_get_status(albums_status_t *out);

/* The index in shelf order (artist, then album). Copies album i; false past the end. */
int albums_count(void);
bool albums_get(int i, album_t *out);

/* The key an album with these names has (as in album_t.key): the same artist written differently, or a
 * disc ending ("Gold - CD1"), gives the same key. For finding the album a track belongs to. */
void albums_key_for(const char *artist, const char *album, char out[9]);

/* The cached cover's file for a key ("/sdcard/.albums/1a2b3c4d.jpg"); false if there's none. */
bool albums_cover_path(const char *key, char *out, size_t cap);
