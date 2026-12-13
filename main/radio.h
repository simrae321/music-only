/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Internet radio: the Radio Paradise channels (lossless, but for Sanctuary), plus your own stations
 * from stations.txt on the SD card (or USB drive).
 *
 * A reader task fetches the stream over HTTP(S), follows .pls/.m3u playlists,
 * strips ICY song titles out of the audio, works out the format, and queues
 * the bytes in a PSRAM buffer. FLAC-in-Ogg (Radio Paradise) is unwrapped to
 * plain FLAC on the way. The player's decoder reads from that buffer.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "dec.h"

typedef struct {
    char name[48];               /* "Main Mix", or your name for the station */
    char group[64];              /* folder: "Radio Paradise", "" = top level, "UK/BBC" = nested */
    char url[300];
    const char *url_alt;         /* Radio Paradise: tried if url won't connect */
    int api_chan;                /* Radio Paradise now-playing channel; -1 for your own stations */
    bool rp_plain;               /* a Radio Paradise channel read like any station (Sanctuary's AAC, or one
                                  * of yours marked "| rp=N"), not by the FLAC-in-Ogg reader */
} radio_channel_t;

void radio_init(void);                   /* once, at start-up */

/* Radio Paradise channels first, then stations.txt. */
int radio_channel_count(void);
bool radio_channel_get(int i, radio_channel_t *out);
int radio_rp_count(void);

/* Re-read stations.txt (SD card first, then USB drive). Returns how many. */
int radio_load_stations(void);

/* ---- stream session (one at a time, used by the player task) */
bool radio_open(int ch);
/* Waits until the stream's format is known: FMT_FLAC means the buffer holds
 * plain FLAC; FMT_MP3 / FMT_AAC / FMT_OGG / FMT_WAV the compressed stream.
 * FMT_UNKNOWN if it failed (see radio_problem) or *stop became true. */
audio_fmt_t radio_wait_format(volatile bool *stop);
/* Read stream bytes; waits for data. Returns 0 when *stop becomes true
 * (checked every 200 ms) or the stream has ended for good. */
size_t radio_read(void *dst, size_t n, volatile bool *stop);
bool radio_format_changed(void);         /* a song arrived with a different sample rate (FLAC) */
uint32_t radio_stream_kbps(void);        /* from the server's icy-br header, 0 if unknown */
const char *radio_problem(void);         /* why the last stream failed, "" if it didn't */
void radio_close(void);

/* ---- now playing (safe from any task) */
typedef struct {
    char station[48];
    char title[128], artist[128], album[128];
    char cover_url[256];
    bool connected;              /* receiving data */
    uint32_t reconnects;
} radio_now_t;

void radio_get_now(radio_now_t *out);
