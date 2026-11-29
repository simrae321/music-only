/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Tracks on a network music server, opened like files.
 *
 * Each track to be played is given a short path, "/net/12.flac", that maps to
 * its web address. A small file system mounted at /net turns reads and seeks
 * into HTTP range requests (nf_core.c), so the tag reader, the decoders and
 * the cover finder work on network tracks exactly as on the SD card.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "upnp_xml.h"

#define NETFILE_ROOT "/net"

typedef struct {
    char url[UPNP_URL_LEN];
    char art[256];                       /* the server's cover address, "" if none */
    char title[128], artist[96], album[96];
    uint32_t size, dur_s;
} netfile_track_t;

void netfile_init(void);                 /* once, at start-up: mounts /net */

/* Give a track a path (writes "/net/12.flac" to path). False if we can't play its format. */
bool netfile_add(const upnp_item_t *it, char *path, size_t cap);

/* The details stored for a /net path. False if it isn't one. */
bool netfile_lookup(const char *path, netfile_track_t *out);

static inline bool netfile_is(const char *path)
{
    return path && path[0] == '/' && path[1] == 'n' && path[2] == 'e' && path[3] == 't' && path[4] == '/';
}
