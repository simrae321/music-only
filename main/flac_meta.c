/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "flac_meta.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_heap_caps.h"

#define MAX_COMMENT_BLOCK (256 * 1024)       /* bigger tag blocks are skipped */

static uint32_t be32(const uint8_t *b) { return ((uint32_t)b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3]; }
static uint32_t le32(const uint8_t *b) { return b[0] | (b[1] << 8) | (b[2] << 16) | ((uint32_t)b[3] << 24); }

/* copy "value" from "KEY=value" if KEY matches (case-insensitive), cutting cleanly */
static void take_tag(const char *c, uint32_t len, const char *key, char *dst, size_t cap)
{
    size_t kl = strlen(key);
    if (dst[0] || len <= kl || c[kl] != '=' || strncasecmp(c, key, kl) != 0) return;
    uint32_t n = len - kl - 1;
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && (((unsigned char)c[kl + 1 + n]) & 0xC0) == 0x80) n--;   /* don't split UTF-8 */
    }
    memcpy(dst, c + kl + 1, n);
    dst[n] = 0;
}

void meta_take_rg(const char *key, const char *val, flac_meta_t *m)
{
    if (strncasecmp(key, "REPLAYGAIN_", 11) != 0) return;
    const char *k = key + 11;
    char *end;
    float v = strtof(val, &end);
    if (end == val || v != v) return;
    if (!strcasecmp(k, "TRACK_GAIN") && v > -60.0f && v < 30.0f) { m->rg_track_db = v; m->has_rg_track = true; }
    else if (!strcasecmp(k, "ALBUM_GAIN") && v > -60.0f && v < 30.0f) { m->rg_album_db = v; m->has_rg_album = true; }
    else if (!strcasecmp(k, "TRACK_PEAK") && v > 0.0f && v < 10.0f) m->rg_track_peak = v;
    else if (!strcasecmp(k, "ALBUM_PEAK") && v > 0.0f && v < 10.0f) m->rg_album_peak = v;
}

/* KEY=value, if KEY is a ReplayGain tag */
static void take_rg(const char *c, uint32_t len, flac_meta_t *m)
{
    if (len < 12 || len > 80 || strncasecmp(c, "REPLAYGAIN_", 11) != 0) return;
    char kv[81];
    memcpy(kv, c, len);
    kv[len] = 0;
    char *eq = strchr(kv, '=');
    if (!eq) return;
    *eq = 0;
    meta_take_rg(kv, eq + 1, m);
}

static void parse_comments(const uint8_t *b, uint32_t len, flac_meta_t *m)
{
    char *albumartist = m->albumartist;
    if (len < 8) return;
    uint32_t p = 0;
    uint32_t vendor = le32(b);
    p = 4 + vendor;
    if (p + 4 > len) return;
    uint32_t count = le32(b + p);
    p += 4;
    for (uint32_t i = 0; i < count && p + 4 <= len; i++) {
        uint32_t cl = le32(b + p);
        p += 4;
        if (cl > len - p) break;
        const char *c = (const char *)(b + p);
        take_tag(c, cl, "TITLE", m->title, sizeof(m->title));
        take_tag(c, cl, "ARTIST", m->artist, sizeof(m->artist));
        take_tag(c, cl, "ALBUMARTIST", albumartist, sizeof(m->albumartist));
        take_tag(c, cl, "ALBUM ARTIST", albumartist, sizeof(m->albumartist));
        take_tag(c, cl, "MUSICBRAINZ_ALBUMID", m->mb_album, sizeof(m->mb_album));
        take_tag(c, cl, "MUSICBRAINZ_RELEASEGROUPID", m->mb_group, sizeof(m->mb_group));
        take_tag(c, cl, "ALBUM", m->album, sizeof(m->album));
        take_tag(c, cl, "TRACKNUMBER", m->track, sizeof(m->track));
        take_rg(c, cl, m);
        p += cl;
    }
    if (!m->artist[0] && albumartist[0]) strlcpy(m->artist, albumartist, sizeof(m->artist));
}

/* Walk a JPEG's segment headers (from the current position) until the frame
 * header, which says baseline (SOF0/SOF1) or progressive (SOF2). */
static bool jpeg_is_progressive(FILE *f, long end)
{
    uint8_t b[4];
    if (fread(b, 1, 2, f) != 2 || b[0] != 0xFF || b[1] != 0xD8) return false;
    for (int i = 0; i < 64 && ftell(f) + 4 <= end; i++) {
        if (fread(b, 1, 4, f) != 4 || b[0] != 0xFF) return false;
        uint8_t mk = b[1];
        if (mk == 0xC2 || mk == 0xC6 || mk == 0xCA || mk == 0xCE) return true;    /* progressive */
        if (mk >= 0xC0 && mk <= 0xCF && mk != 0xC4 && mk != 0xC8 && mk != 0xCC) return false;
        uint16_t seg = (b[2] << 8) | b[3];
        if (seg < 2) return false;
        fseek(f, seg - 2, SEEK_CUR);
    }
    return false;
}

/* PICTURE block: read only the fixed fields and the JPEG frame type, never the whole image. */
static void parse_picture(FILE *f, uint32_t len, flac_meta_t *m)
{
    uint8_t b[8];
    if (len < 32 || fread(b, 1, 8, f) != 8) return;
    uint32_t type = be32(b), mime_len = be32(b + 4);
    if (mime_len > len - 32) return;
    if (m->has_picture && type != 3) return;         /* keep the first, unless this is the front cover */

    char mime[64] = "";
    uint32_t n = mime_len < sizeof(mime) - 1 ? mime_len : sizeof(mime) - 1;
    if (fread(mime, 1, n, f) != n) return;
    mime[n] = 0;
    if (mime_len > n) fseek(f, mime_len - n, SEEK_CUR);

    if (fread(b, 1, 4, f) != 4) return;
    uint32_t desc_len = be32(b);
    if (desc_len > len) return;
    fseek(f, desc_len, SEEK_CUR);

    uint8_t d[20];
    if (fread(d, 1, 20, f) != 20) return;
    m->has_picture = true;
    strlcpy(m->picture_mime, mime, sizeof(m->picture_mime));
    m->picture_w = be32(d);
    m->picture_h = be32(d + 4);
    m->picture_bytes = be32(d + 16);
    m->picture_progressive = false;
    m->picture_offset = (uint32_t)ftell(f);
    if (strstr(mime, "jpeg") || strstr(mime, "jpg")) {
        long data_start = ftell(f);
        m->picture_progressive = jpeg_is_progressive(f, data_start + (long)m->picture_bytes);
    }
}

bool flac_read_meta(const char *path, flac_meta_t *m, const char **why)
{
    static const char *dummy;
    if (!why) why = &dummy;
    memset(m, 0, sizeof(*m));

    FILE *f = fopen(path, "rb");
    if (!f) { *why = "could not open the file"; return false; }

    uint8_t h[10];
    long start = 0;
    if (fread(h, 1, 4, f) != 4) { *why = "file too short"; fclose(f); return false; }
    if (memcmp(h, "ID3", 3) == 0) {                  /* some rippers put an ID3 tag first */
        if (fread(h + 4, 1, 6, f) != 6) { *why = "file too short"; fclose(f); return false; }
        uint32_t sz = ((h[6] & 0x7F) << 21) | ((h[7] & 0x7F) << 14) | ((h[8] & 0x7F) << 7) | (h[9] & 0x7F);
        start = 10 + sz;
        fseek(f, start, SEEK_SET);
        if (fread(h, 1, 4, f) != 4) { *why = "file too short"; fclose(f); return false; }
    }
    if (memcmp(h, "fLaC", 4) != 0) { *why = "not a FLAC file"; fclose(f); return false; }

    bool have_info = false, last = false;
    while (!last) {
        uint8_t bh[4];
        if (fread(bh, 1, 4, f) != 4) { *why = "header cut short"; fclose(f); return false; }
        last = (bh[0] & 0x80) != 0;
        uint8_t type = bh[0] & 0x7F;
        uint32_t len = (bh[1] << 16) | (bh[2] << 8) | bh[3];
        long next = ftell(f) + (long)len;

        if (type == 0 && len >= 34) {                /* STREAMINFO */
            uint8_t s[34];
            if (fread(s, 1, 34, f) != 34) { *why = "header cut short"; fclose(f); return false; }
            m->rate = ((uint32_t)s[10] << 12) | (s[11] << 4) | (s[12] >> 4);
            m->channels = ((s[12] >> 1) & 7) + 1;
            m->bits = (((s[12] & 1) << 4) | (s[13] >> 4)) + 1;
            m->total_samples = ((uint64_t)(s[13] & 0x0F) << 32) | be32(s + 14);
            if (m->rate) m->duration_s = (uint32_t)(m->total_samples / m->rate);
            memcpy(m->md5, s + 18, 16);
            for (int i = 0; i < 16; i++) if (m->md5[i]) m->has_md5 = true;
            have_info = true;
        } else if (type == 4 && len <= MAX_COMMENT_BLOCK) {   /* VORBIS_COMMENT */
            uint8_t *b = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
            if (!b) b = malloc(len);
            if (b && fread(b, 1, len, f) == len) parse_comments(b, len, m);
            free(b);
        } else if (type == 6) {                      /* PICTURE */
            parse_picture(f, len, m);
        } else if (type == 127) {
            *why = "damaged header";
            fclose(f);
            return false;
        }
        fseek(f, next, SEEK_SET);
    }
    m->audio_offset = (uint32_t)ftell(f);
    fclose(f);
    strlcpy(m->codec, "FLAC", sizeof(m->codec));
    m->lossless = true;

    if (!have_info || m->rate == 0) { *why = "no stream information"; return false; }
    return true;
}
