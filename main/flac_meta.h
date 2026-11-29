/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Reads a FLAC file's header: format, length, tags and cover-art details.
 * The same information will feed the now-playing screen and the
 * Volumio-compatible getState reply.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t rate;               /* Hz */
    uint8_t channels;
    uint8_t bits;
    uint64_t total_samples;      /* per channel; 0 = unknown */
    uint8_t md5[16];             /* FLAC: the fingerprint of the audio (STREAMINFO) */
    bool has_md5;                /* ... if the encoder wrote one (all zeros = it didn't) */
    uint32_t duration_s;
    char title[128], artist[128], album[128], track[8];
    char albumartist[128];       /* "" if not tagged */
    char mb_album[40];           /* MusicBrainz release id (Picard's MUSICBRAINZ_ALBUMID), "" if none */
    char mb_group[40];           /* MusicBrainz release-group id, "" if none */
    bool has_picture;
    char picture_mime[24];       /* e.g. image/jpeg */
    uint32_t picture_bytes;
    uint32_t picture_w, picture_h;
    bool picture_progressive;    /* progressive JPEG: the P4's hardware decoder can't show it */
    uint32_t picture_offset;     /* where the image bytes start in the file */
    uint32_t audio_offset;       /* where the audio frames start */
    char codec[8];               /* "FLAC", "MP3", "AAC", "ALAC", "WAV", ... */
    bool lossless;
    uint32_t kbps;               /* average bitrate, 0 if unknown (not set for FLAC) */
    /* ReplayGain (step 54), from REPLAYGAIN_* tags: FLAC comments, ID3 TXXX, MP4 "----" atoms */
    bool has_rg_track, has_rg_album;
    float rg_track_db, rg_album_db;      /* the gain the tag asks for, dB */
    float rg_track_peak, rg_album_peak;  /* the loudest sample (1.0 = full scale), 0 if not tagged */
} flac_meta_t;

/* A ReplayGain tag, from any format: key REPLAYGAIN_TRACK_GAIN / _TRACK_PEAK / _ALBUM_GAIN / _ALBUM_PEAK
 * (any case), value as written ("-6.54 dB", "0.988"). Other keys are ignored. */
void meta_take_rg(const char *key, const char *val, flac_meta_t *m);

/* Returns false (with *why set) if the file isn't a readable FLAC. */
bool flac_read_meta(const char *path, flac_meta_t *m, const char **why);
