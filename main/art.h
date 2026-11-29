/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Album art: finds the cover for the track playing and keeps it ready for the web page (the POE box
 * has no screen: step 47).
 *
 * Where the cover comes from, in order:
 *   1. the picture embedded in the FLAC (front cover preferred)
 *   2. folder / cover / front / albumart / album .jpg .jpeg .png beside it
 *      (any capitalisation)
 *   3. any other .jpg / .jpeg / .png beside it (the largest, if several)
 * JPEGs go through the P4's hardware decoder (baseline only); PNGs are decoded
 * in software. Either way the picture is shrunk to fit the square once (500 px), and turned into a
 * baseline JPEG when the web page first asks for it.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Start the cover task; covers are shrunk to fit a square this size. */
void art_start(int size);

/* Show the cover for this track ("" = nothing playing). Returns at once;
 * safe from any task. Repeats for the same cover cost nothing. */
void art_show_for(const char *track_path);

/* The picture the cover search would use in this folder (full path). */
bool art_find_folder_image(const char *dir, char *out, size_t cap);

/* An album's cover from the Cover Art Archive, as Now playing finds one (kept in /sdcard/.covers, looked
 * up online only once): for the album index (step 44c). Any task; blocks while it looks.
 * art_archive_state: 0 not looked up yet, 1 kept on the card, 2 the archive has none. */
size_t art_archive_cover(const char *artist, const char *album, uint8_t *buf, size_t cap);
int art_archive_state(const char *artist, const char *album);

/* For the web remote (any task): the current cover as a baseline JPEG, in a
 * PSRAM copy the caller frees. 0 (and *out NULL) when no cover is showing.
 * *ver / art_version() change whenever the cover does. */
size_t art_jpeg_copy(uint8_t **out, uint32_t *ver);
uint32_t art_version(void);
