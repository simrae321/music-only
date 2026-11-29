/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Segmented streaming (HLS and MPEG-DASH), as used by BBC radio.
 *
 * The audio comes as a sequence of short files ("segments"), listed in a
 * playlist (HLS .m3u8) or described by a manifest (DASH .mpd). Segments are
 * MPEG-TS, packed ADTS audio, or fragmented MP4. Everything here turns them
 * into one continuous ADTS AAC (or MP3) byte stream that the ordinary stream
 * decoder plays.
 *
 * Pure C with no ESP-IDF calls, so it can be tested on a PC.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SEG_URL_LEN 512

/* ---------------------------------------------------------------- output */
typedef void (*es_out_fn)(const uint8_t *data, size_t n, void *ctx);

/* ---------------------------------------------------------------- AAC config */
typedef struct {
    int aot;               /* audio object type of the core (2 = AAC-LC) */
    int freq_index;        /* core sampling frequency index */
    int channels;          /* channel configuration */
    uint32_t rate;         /* core rate in Hz */
    bool sbr;              /* HE-AAC (explicitly signalled) */
} aac_cfg_t;

bool aac_parse_asc(const uint8_t *asc, size_t n, aac_cfg_t *c);
void adts_header(const aac_cfg_t *c, size_t payload_len, uint8_t out[7]);

/* ---------------------------------------------------------------- MPEG-TS */
typedef struct {
    es_out_fn out;
    void *ctx;
    int pmt_pid, audio_pid;
    int stream_type;       /* from the PMT: 0x0F ADTS AAC, 0x03/0x04 MP3, 0x11 LATM */
    bool in_pes;           /* inside an audio PES whose header we've skipped */
    uint8_t carry[188];    /* a packet split between two feeds */
    size_t carry_len;
} ts_t;

void ts_init(ts_t *t, es_out_fn out, void *ctx);
void ts_feed(ts_t *t, const uint8_t *d, size_t n);
bool ts_is_mp3(const ts_t *t);

/* ---------------------------------------------------------------- fragmented MP4 */
typedef struct {
    aac_cfg_t cfg;
    bool have_cfg;
    uint32_t timescale;
} fmp4_t;

/* The initialisation segment (ftyp + moov): finds the AAC config. */
bool fmp4_init(fmp4_t *f, const uint8_t *d, size_t n);
/* A media segment (moof + mdat): each AAC frame goes out with an ADTS header.
 * Returns the number of frames, -1 if it couldn't be read. */
int fmp4_segment(fmp4_t *f, const uint8_t *d, size_t n, es_out_fn out, void *ctx);

/* ---------------------------------------------------------------- what's in a segment */
typedef enum { SEG_UNKNOWN = 0, SEG_TS, SEG_ADTS, SEG_MP3, SEG_FMP4 } seg_kind_t;
seg_kind_t seg_sniff(const uint8_t *d, size_t n);
/* Length of an ID3v2 tag at the start (packed audio segments carry one), else 0. */
size_t id3_skip(const uint8_t *d, size_t n);

/* ---------------------------------------------------------------- HLS */
typedef struct { char uri[SEG_URL_LEN]; uint32_t bandwidth; char codecs[48]; } hls_variant_t;
/* Master playlist: the variants (#EXT-X-STREAM-INF). 0 if it's a media playlist. */
int hls_variants(const char *pl, size_t n, hls_variant_t *out, int cap);

typedef struct { char uri[SEG_URL_LEN]; } hls_seg_t;
typedef struct {
    uint64_t media_seq;    /* sequence number of the first segment listed */
    uint32_t target_s;     /* #EXT-X-TARGETDURATION */
    bool endlist;          /* not live: the list is complete */
    char map_uri[SEG_URL_LEN];   /* #EXT-X-MAP (fMP4 init), "" if none */
    int nseg;
} hls_media_t;
bool hls_media(const char *pl, size_t n, hls_media_t *m, hls_seg_t *segs, int cap);

/* ---------------------------------------------------------------- DASH */
#define MPD_MAX_REPS 8
#define MPD_MAX_TL   64

typedef struct { char id[64]; uint32_t bandwidth; } mpd_rep_t;
typedef struct { uint64_t t, d; uint32_t r; } mpd_s_t;   /* SegmentTimeline <S t d r> */

typedef struct {
    bool dynamic;                /* live */
    int64_t ast;                 /* availabilityStartTime, Unix seconds */
    double period_start;         /* seconds */
    double min_update;           /* minimumUpdatePeriod, seconds (0 = not given) */
    char base[SEG_URL_LEN];      /* BaseURL(s) joined: MPD, Period, AdaptationSet */
    char media[256], init[256];
    uint32_t timescale;
    uint64_t duration;           /* segment duration in timescale units (template) */
    uint64_t start_number;
    uint64_t pto;                /* presentationTimeOffset */
    mpd_s_t tl[MPD_MAX_TL];
    int ntl;
    mpd_rep_t reps[MPD_MAX_REPS];
    int nreps;
} mpd_t;

/* First audio AdaptationSet. False if no usable SegmentTemplate. */
bool mpd_parse(const char *xml, size_t n, mpd_t *m);

/* $RepresentationID$, $Number$ / $Number%05d$, $Time$, $Bandwidth$, $$ */
void mpd_fill(const char *tmpl, const mpd_rep_t *rep, uint64_t number, uint64_t time, char *out, size_t cap);

/* Live edge: the newest segment number that is complete at `now` (Unix seconds). */
uint64_t mpd_live_number(const mpd_t *m, double now);

/* ---------------------------------------------------------------- helpers */
/* Resolve `rel` against the document address `base`. */
void url_resolve(const char *base, const char *rel, char *out, size_t cap);
/* "2026-10-04T13:15:00Z" -> Unix seconds (-1 if not understood) */
int64_t iso8601_utc(const char *s);
/* "Sun, 04 Oct 2026 13:15:00 GMT" -> Unix seconds (-1 if not understood) */
int64_t http_date(const char *s);
/* "PT6.4S", "PT1H2M3S", "P1D" -> seconds (-1 if not understood) */
double iso_duration(const char *s);
