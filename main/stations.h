/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Text handling for internet radio, kept free of ESP-IDF so it can be tested
 * on a PC:
 *   - stations.txt (your own stations list)
 *   - .pls / .m3u playlists that point at the real stream
 *   - ICY (Shoutcast/Icecast) song titles interleaved with the audio
 *   - recognising the audio format from the first bytes
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "dec.h"

#define STATION_NAME_LEN 48
#define STATION_URL_LEN  300
#define STATION_GROUP_LEN 64

typedef struct {
    char name[STATION_NAME_LEN];
    char url[STATION_URL_LEN];
    char group[STATION_GROUP_LEN];       /* folder: "" = top level, "UK/BBC" = BBC inside UK */
    int rp;                              /* a Radio Paradise channel's now-playing number ("| rp=9"); -1 if not */
} station_t;

/* stations.txt, one station per line:
 *     BBC World Service | http://stream.live.vc.bbcmedia.co.uk/bbc_world_service
 *     http://somafm.com/groovesalad.pls          (no name: the address is shown)
 *     Velvet | http://stream.radioparadise.com/velvet-flac | rp=9
 *         (a Radio Paradise channel: rp= is its number in the channel picker on
 *         radioparadise.com/listen/stream-links, for its song details and covers)
 * Lines starting with # are comments; an .m3u "#EXTINF:-1,Name" line names the
 * address on the line after it, so a pasted .m3u file works too.
 * A line like [Jazz] puts the stations after it in a folder; [UK/BBC] makes a
 * folder inside a folder; [] goes back to the top level.
 * Returns how many were stored. */
int stations_parse(const char *text, size_t len, station_t *out, int cap);

/* ---- changing stations.txt (the web remote) */
enum { STATION_NAME, STATION_URL, STATION_GROUP };
/* Make typed text safe to write as a name, address or folder ("UK/BBC", "" = top).
 * False if it can't be one (an address must be http:// or https://). */
bool stations_clean(const char *in, char *out, size_t cap, int what);
/* The file's text with "Name | URL" added at the end, in `group` (a [heading] is
 * added unless the file already ends in that folder). Returns the new length, 0 if
 * it doesn't fit in cap. */
size_t stations_add(const char *text, size_t len, const char *group, const char *name, const char *url,
                    int rp, char *out, size_t cap);          /* rp < 0: not Radio Paradise */
#define STATION_RP_MAX 99999
/* The text without the station (matched as stations_parse reads it: name, address
 * and folder). (size_t)-1 if it isn't there. */
size_t stations_remove(const char *text, size_t len, const station_t *want, char *out, size_t cap);

typedef enum { PL_NONE = 0, PL_PLS, PL_M3U, PL_HLS, PL_DASH } playlist_kind_t;

/* From the Content-Type and/or address: is this a playlist rather than audio? */
playlist_kind_t playlist_kind(const char *content_type, const char *url);

/* Same, from the body: "[playlist]", "#EXTM3U" + "#EXT-X-" (HLS), "<MPD". */
playlist_kind_t playlist_kind_of_body(const char *body, size_t len);

/* The first stream address in a .pls or .m3u body. */
bool playlist_first_url(const char *body, size_t len, char *out, size_t cap);

/* ---- ICY metadata: every `metaint` audio bytes the server inserts a length
 * byte (x16) and that many bytes of "StreamTitle='...';" text. */
typedef void (*icy_title_fn)(const char *stream_title, void *ctx);

typedef struct {
    uint32_t metaint;            /* 0 = no metadata in this stream */
    uint32_t until;              /* audio bytes left before the next block */
    uint16_t meta_len, meta_got; /* current metadata block */
    bool in_len, in_meta;
    char meta[16 * 255 + 1];
    icy_title_fn on_title;
    void *ctx;
} icy_t;

void icy_init(icy_t *s, uint32_t metaint, icy_title_fn fn, void *ctx);

/* Removes the metadata from buf in place; returns the audio bytes left. */
size_t icy_strip(icy_t *s, uint8_t *buf, size_t n);

/* "Artist - Title" -> artist, title (no " - ": all of it is the title). */
void icy_split(const char *stream_title, char *artist, size_t acap, char *title, size_t tcap);

/* What's in the first bytes of a stream. *ogg_flac is set for FLAC in Ogg.
 * FMT_UNKNOWN if it can't tell. */
audio_fmt_t stream_sniff(const uint8_t *b, size_t n, bool *ogg_flac);
