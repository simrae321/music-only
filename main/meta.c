/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "esp_attr.h"
#include "meta.h"
#include "dec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#define BIG_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM)
#else
#define BIG_ALLOC(n) malloc(n)
#endif

#define MAX_FRAME_READ (64 * 1024)          /* text frames bigger than this are skipped */

static uint32_t be32(const uint8_t *b) { return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | (b[2] << 8) | b[3]; }
static uint32_t be24(const uint8_t *b) { return ((uint32_t)b[0] << 16) | (b[1] << 8) | b[2]; }
static uint16_t be16(const uint8_t *b) { return (uint16_t)((b[0] << 8) | b[1]); }
static uint64_t be64(const uint8_t *b) { return ((uint64_t)be32(b) << 32) | be32(b + 4); }
static uint32_t synchsafe(const uint8_t *b) { return ((b[0] & 0x7F) << 21) | ((b[1] & 0x7F) << 14) | ((b[2] & 0x7F) << 7) | (b[3] & 0x7F); }

static long file_size(FILE *f)
{
    long here = ftell(f);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, here, SEEK_SET);
    return n;
}

/* ------------------------------------------------------------ text */
static size_t put_utf8(char *dst, size_t o, size_t cap, uint32_t cp)
{
    char t[4];
    size_t n;
    if (cp < 0x80) { t[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { t[0] = (char)(0xC0 | (cp >> 6)); t[1] = (char)(0x80 | (cp & 0x3F)); n = 2; }
    else if (cp < 0x10000) { t[0] = (char)(0xE0 | (cp >> 12)); t[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); t[2] = (char)(0x80 | (cp & 0x3F)); n = 3; }
    else { t[0] = (char)(0xF0 | (cp >> 18)); t[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); t[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); t[3] = (char)(0x80 | (cp & 0x3F)); n = 4; }
    if (o + n >= cap) return o;
    memcpy(dst + o, t, n);
    return o + n;
}

/* ID3 text in encoding enc (0 Latin-1, 1 UTF-16+BOM, 2 UTF-16BE, 3 UTF-8) to UTF-8.
 * Stops at the first terminator (ID3v2.4 lists keep only the first value). */
static void id3_text(int enc, const uint8_t *s, size_t len, char *dst, size_t cap)
{
    size_t o = 0;
    if (enc == 0) {
        for (size_t i = 0; i < len && s[i]; i++) o = put_utf8(dst, o, cap, s[i]);
    } else if (enc == 3) {
        for (size_t i = 0; i < len && s[i] && o + 1 < cap; i++) dst[o++] = (char)s[i];
        while (o > 0 && ((unsigned char)dst[o - 1] & 0xC0) == 0x80) {     /* don't end mid-character */
            size_t k = o - 1;
            while (k > 0 && ((unsigned char)dst[k] & 0xC0) == 0x80) k--;
            unsigned char lead = (unsigned char)dst[k];
            size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
            if (o - k == need) break;
            o = k;
        }
    } else {
        bool big = (enc == 2);
        size_t i = 0;
        if (enc == 1 && len >= 2) {
            if (s[0] == 0xFE && s[1] == 0xFF) { big = true; i = 2; }
            else if (s[0] == 0xFF && s[1] == 0xFE) { big = false; i = 2; }
        }
        for (; i + 1 < len; i += 2) {
            uint32_t u = big ? (uint32_t)((s[i] << 8) | s[i + 1]) : (uint32_t)(s[i] | (s[i + 1] << 8));
            if (u == 0) break;
            if (u >= 0xD800 && u < 0xDC00 && i + 3 < len) {                 /* surrogate pair */
                uint32_t lo = big ? (uint32_t)((s[i + 2] << 8) | s[i + 3]) : (uint32_t)(s[i + 2] | (s[i + 3] << 8));
                if (lo >= 0xDC00 && lo < 0xE000) { u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00); i += 2; }
            }
            o = put_utf8(dst, o, cap, u);
        }
    }
    dst[o] = 0;
    while (o > 0 && dst[o - 1] == ' ') dst[--o] = 0;                     /* ID3v1 pads with spaces */
}

/* ------------------------------------------------------------ pictures */
/* JPEG: progressive or baseline, and the size, from the frame header. PNG: size from IHDR. */
static void probe_picture(FILE *f, flac_meta_t *m)
{
    long start = (long)m->picture_offset, end = start + (long)m->picture_bytes;
    uint8_t b[24];
    fseek(f, start, SEEK_SET);
    if (fread(b, 1, 24, f) != 24) return;
    if (b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') {
        strlcpy(m->picture_mime, "image/png", sizeof(m->picture_mime));
        m->picture_w = be32(b + 16);
        m->picture_h = be32(b + 20);
        return;
    }
    if (b[0] != 0xFF || b[1] != 0xD8) return;
    strlcpy(m->picture_mime, "image/jpeg", sizeof(m->picture_mime));
    fseek(f, start + 2, SEEK_SET);
    for (int i = 0; i < 64 && ftell(f) + 9 <= end; i++) {
        if (fread(b, 1, 4, f) != 4 || b[0] != 0xFF) return;
        uint8_t mk = b[1];
        uint16_t seg = be16(b + 2);
        if (mk >= 0xC0 && mk <= 0xCF && mk != 0xC4 && mk != 0xC8 && mk != 0xCC) {
            m->picture_progressive = (mk == 0xC2 || mk == 0xC6 || mk == 0xCA || mk == 0xCE);
            if (fread(b, 1, 5, f) == 5) { m->picture_h = be16(b + 1); m->picture_w = be16(b + 3); }
            return;
        }
        if (seg < 2) return;
        fseek(f, seg - 2, SEEK_CUR);
    }
}

static void set_picture(flac_meta_t *m, uint32_t offset, uint32_t bytes, int type, bool replace_if_front)
{
    if (m->has_picture && !(replace_if_front && type == 3)) return;   /* keep the first, unless this is the front cover */
    m->has_picture = true;
    m->picture_offset = offset;
    m->picture_bytes = bytes;
    m->picture_w = m->picture_h = 0;
    m->picture_progressive = false;
    m->picture_mime[0] = 0;
}

/* ------------------------------------------------------------ MP3 */
static const uint16_t k_br_v1[3][16] = {          /* kbps: [layer-1][index], MPEG-1 */
    { 0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0 },
    { 0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0 },
    { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 },
};
static const uint16_t k_br_v2[3][16] = {          /* MPEG-2 / 2.5 */
    { 0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0 },
    { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 },
    { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 },
};
static const uint32_t k_sr[3] = { 44100, 48000, 32000 };

typedef struct { int ver; int layer; uint32_t kbps, rate; int channels; uint32_t spf; } mpeg_hdr_t;   /* ver: 1, 2, 25 */

static bool mpeg_header(const uint8_t *h, mpeg_hdr_t *o)
{
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) return false;
    int vb = (h[1] >> 3) & 3, lb = (h[1] >> 1) & 3, bi = h[2] >> 4, si = (h[2] >> 2) & 3;
    if (vb == 1 || lb == 0 || bi == 0 || bi == 15 || si == 3) return false;
    o->ver = vb == 3 ? 1 : vb == 2 ? 2 : 25;
    int li = 3 - lb;                                       /* layer - 1: 0..2 (lb is 1..3 here) */
    if (li < 0 || li > 2) return false;
    o->layer = li + 1;
    o->kbps = (o->ver == 1 ? k_br_v1 : k_br_v2)[li][bi];
    o->rate = k_sr[si] / (o->ver == 1 ? 1 : o->ver == 2 ? 2 : 4);
    o->channels = ((h[3] >> 6) == 3) ? 1 : 2;
    o->spf = o->layer == 1 ? 384 : (o->layer == 2 || o->ver == 1) ? 1152 : 576;
    return true;
}

/* TXXX: enc, description, value - the MusicBrainz ids Picard writes */
static void id3_txxx(const uint8_t *b, size_t n, flac_meta_t *m)
{
    if (n < 3) return;
    int enc = b[0];
    size_t i = 1, de;
    if (enc == 1 || enc == 2) {                               /* UTF-16: ends in 00 00 */
        while (i + 1 < n && (b[i] || b[i + 1])) i += 2;
        de = i;
        i += 2;
    } else {
        while (i < n && b[i]) i++;
        de = i;
        i += 1;
    }
    if (i >= n) return;
    char desc[48], val[48];
    id3_text(enc, b + 1, de - 1, desc, sizeof(desc));
    id3_text(enc, b + i, n - i, val, sizeof(val));
    if (!strcasecmp(desc, "MusicBrainz Album Id") && !m->mb_album[0]) strlcpy(m->mb_album, val, sizeof(m->mb_album));
    else if (!strcasecmp(desc, "MusicBrainz Release Group Id") && !m->mb_group[0])
        strlcpy(m->mb_group, val, sizeof(m->mb_group));
    else meta_take_rg(desc, val, m);                          /* ReplayGain (step 54) */
}

static void id3v2_frames(FILE *f, flac_meta_t *m, int ver, uint32_t tag_end)
{
    char *albumartist = m->albumartist;
    const bool v22 = (ver == 2);
    const int hdr = v22 ? 6 : 10;
    uint8_t *buf = NULL;
    while ((uint32_t)ftell(f) + hdr <= tag_end) {
        uint8_t h[10];
        long at = ftell(f);
        if (fread(h, 1, hdr, f) != (size_t)hdr || h[0] == 0) break;          /* padding */
        char id[5] = { (char)h[0], (char)h[1], (char)h[2], v22 ? 0 : (char)h[3], 0 };
        uint32_t sz = v22 ? be24(h + 3) : (ver == 4 ? synchsafe(h + 4) : be32(h + 4));
        uint8_t fl2 = v22 ? 0 : h[9];
        long data = at + hdr;
        if (sz == 0 || (uint32_t)data + sz > tag_end) break;
        if (ver == 4 && (fl2 & 0x01)) { data += 4; sz -= 4; }               /* data-length indicator */
        bool packed = (ver == 4 && (fl2 & 0x0A)) || (ver == 3 && (h[9] & 0xC0));   /* compressed / encrypted */

        const char *key = NULL;
        char *dst = NULL;
        size_t cap = 0;
        if (!strcmp(id, "TIT2") || !strcmp(id, "TT2")) { dst = m->title; cap = sizeof(m->title); }
        else if (!strcmp(id, "TPE1") || !strcmp(id, "TP1")) { dst = m->artist; cap = sizeof(m->artist); }
        else if (!strcmp(id, "TPE2") || !strcmp(id, "TP2")) { dst = albumartist; cap = sizeof(m->albumartist); }
        else if (!strcmp(id, "TXXX") || !strcmp(id, "TXX")) key = "txxx";
        else if (!strcmp(id, "TALB") || !strcmp(id, "TAL")) { dst = m->album; cap = sizeof(m->album); }
        else if (!strcmp(id, "TRCK") || !strcmp(id, "TRK")) { dst = m->track; cap = sizeof(m->track); }
        else if (!strcmp(id, "APIC") || !strcmp(id, "PIC")) key = "pic";

        if (!packed && dst && !dst[0] && sz >= 2 && sz <= MAX_FRAME_READ) {
            uint8_t *nb = realloc(buf, sz);
            if (nb) {
                buf = nb;
                fseek(f, data, SEEK_SET);
                if (fread(buf, 1, sz, f) == sz) id3_text(buf[0], buf + 1, sz - 1, dst, cap);
            }
        } else if (!packed && key && !strcmp(key, "txxx") && sz >= 4 && sz <= 512) {
            uint8_t t[512];
            fseek(f, data, SEEK_SET);
            if (fread(t, 1, sz, f) == sz) id3_txxx(t, sz, m);
        } else if (!packed && key && !strcmp(key, "pic") && sz > 16) {
            /* APIC: enc, mime\0, type, description\0, image   (v2.2 PIC: enc, 3-char format, type, desc\0, image) */
            uint8_t p[300];
            uint32_t n = sz < sizeof(p) ? sz : sizeof(p);
            fseek(f, data, SEEK_SET);
            if (fread(p, 1, n, f) == n) {
                uint32_t i = 1;
                if (v22) i += 3;
                else { while (i < n && p[i]) i++; i++; }                    /* mime */
                if (i < n) {
                    int type = p[i++];
                    int enc = p[0];
                    if (enc == 1 || enc == 2) {                             /* UTF-16 description: 00 00 */
                        while (i + 1 < n && (p[i] || p[i + 1])) i += 2;
                        i += 2;
                    } else {
                        while (i < n && p[i]) i++;
                        i++;
                    }
                    if (i < n && i < sz) set_picture(m, (uint32_t)data + i, sz - i, type, true);
                }
            }
        }
        fseek(f, (long)(at + hdr + (v22 ? be24(h + 3) : (ver == 4 ? synchsafe(h + 4) : be32(h + 4)))), SEEK_SET);
    }
    free(buf);
    if (!m->artist[0] && albumartist[0]) strlcpy(m->artist, albumartist, sizeof(m->artist));
}

static void read_mp3(FILE *f, flac_meta_t *m)
{
    strlcpy(m->codec, "MP3", sizeof(m->codec));
    long fsize = file_size(f);
    uint8_t h[10];
    uint32_t audio = 0;
    fseek(f, 0, SEEK_SET);
    if (fread(h, 1, 10, f) == 10 && memcmp(h, "ID3", 3) == 0 && h[3] >= 2 && h[3] <= 4) {
        uint32_t size = synchsafe(h + 6);
        audio = 10 + size + ((h[5] & 0x10) ? 10 : 0);
        uint32_t frames_at = 10;
        if (h[5] & 0x40) {                                                  /* extended header */
            uint8_t e[4];
            if (fread(e, 1, 4, f) == 4) frames_at += (h[3] == 4) ? synchsafe(e) : be32(e) + 4;
        }
        if (!(h[5] & 0x80)) {                                               /* not unsynchronised */
            fseek(f, frames_at, SEEK_SET);
            id3v2_frames(f, m, h[3], 10 + size);
        }
    }
    m->audio_offset = audio;

    /* first frame: find the sync within 64 KB (some files have junk first). The window is this
     * call's own: several tasks read tags (the player, the covers, the album index). */
    enum { WIN = 4096 };
    uint8_t *win = BIG_ALLOC(WIN);
    if (!win) win = malloc(WIN);
    mpeg_hdr_t mh = {0};
    long frame_at = -1;
    for (long base = audio; win && base < (long)audio + 65536 && frame_at < 0; base += WIN - 4) {
        fseek(f, base, SEEK_SET);
        size_t n = fread(win, 1, WIN, f);
        if (n < 4) break;
        for (size_t i = 0; i + 4 <= n; i++) {
            if (mpeg_header(win + i, &mh)) { frame_at = base + (long)i; break; }
        }
    }
    free(win);
    if (frame_at >= 0) {
        m->rate = mh.rate;
        m->channels = (uint8_t)mh.channels;
        m->bits = 16;
        m->audio_offset = (uint32_t)frame_at;
        /* Xing/Info (VBR) or VBRI header in the first frame gives the frame count */
        uint8_t fr[200];
        fseek(f, frame_at, SEEK_SET);
        size_t n = fread(fr, 1, sizeof(fr), f);
        uint32_t frames = 0;
        int side = mh.ver == 1 ? (mh.channels == 1 ? 17 : 32) : (mh.channels == 1 ? 9 : 17);
        if (n >= (size_t)(4 + side + 12) && (!memcmp(fr + 4 + side, "Xing", 4) || !memcmp(fr + 4 + side, "Info", 4))) {
            const uint8_t *x = fr + 4 + side;
            if (be32(x + 4) & 1) frames = be32(x + 8);
        } else if (n >= 4 + 32 + 18 && !memcmp(fr + 36, "VBRI", 4)) {
            frames = be32(fr + 36 + 14);
        }
        long audio_bytes = fsize - frame_at;
        if (fsize >= 128) {                                                 /* ID3v1 at the end */
            uint8_t t[128];
            fseek(f, fsize - 128, SEEK_SET);
            if (fread(t, 1, 128, f) == 128 && !memcmp(t, "TAG", 3)) {
                audio_bytes -= 128;
                if (!m->title[0]) id3_text(0, t + 3, 30, m->title, sizeof(m->title));
                if (!m->artist[0]) id3_text(0, t + 33, 30, m->artist, sizeof(m->artist));
                if (!m->album[0]) id3_text(0, t + 63, 30, m->album, sizeof(m->album));
                if (!m->track[0] && t[125] == 0 && t[126]) snprintf(m->track, sizeof(m->track), "%u", t[126]);
            }
        }
        if (frames && mh.rate) {
            uint64_t samples = (uint64_t)frames * mh.spf;
            m->total_samples = samples;
            m->duration_s = (uint32_t)(samples / mh.rate);
            if (m->duration_s) m->kbps = (uint32_t)((uint64_t)audio_bytes * 8 / 1000 / m->duration_s);
        } else if (mh.kbps) {                                               /* constant bitrate */
            m->kbps = mh.kbps;
            m->duration_s = (uint32_t)((uint64_t)audio_bytes * 8 / ((uint64_t)mh.kbps * 1000));
        }
    }
    m->lossless = false;
}

/* ------------------------------------------------------------ M4A (MP4) */
typedef struct {
    uint32_t timescale;
    uint64_t duration;
    char albumartist[128];
    bool have_audio;
} mp4_ctx_t;

/* Read one box header at the current position. */
static bool box_head(FILE *f, long end, long *start, long *body, long *next, char type[5])
{
    uint8_t h[16];
    *start = ftell(f);
    if (*start + 8 > end || fread(h, 1, 8, f) != 8) return false;
    uint64_t size = be32(h);
    memcpy(type, h + 4, 4);
    type[4] = 0;
    *body = *start + 8;
    if (size == 1) {
        if (fread(h + 8, 1, 8, f) != 8) return false;
        size = be64(h + 8);
        *body += 8;
    } else if (size == 0) {
        size = (uint64_t)(end - *start);
    }
    if (size < 8 || *start + (long)size > end) return false;
    *next = *start + (long)size;
    return true;
}

static void mp4_item(FILE *f, flac_meta_t *m, mp4_ctx_t *c, const char *key, long body, long end)
{
    /* each item holds a 'data' box: type(4) locale(4) payload */
    long s, b, n;
    char t[5];
    fseek(f, body, SEEK_SET);
    while (box_head(f, end, &s, &b, &n, t)) {
        if (!strcmp(t, "data") && n - b >= 8) {
            uint8_t d[8];
            fseek(f, b, SEEK_SET);
            if (fread(d, 1, 8, f) != 8) return;
            uint32_t dtype = be32(d) & 0xFFFFFF;
            long p = b + 8, len = n - p;
            char *dst = NULL;
            size_t cap = 0;
            if (!strcmp(key, "\xA9nam")) { dst = m->title; cap = sizeof(m->title); }
            else if (!strcmp(key, "\xA9" "ART")) { dst = m->artist; cap = sizeof(m->artist); }
            else if (!strcmp(key, "aART")) { dst = c->albumartist; cap = sizeof(c->albumartist); }
            else if (!strcmp(key, "\xA9" "alb")) { dst = m->album; cap = sizeof(m->album); }
            if (dst && dtype == 1 && len > 0) {
                uint8_t txt[256];
                size_t k = len < (long)sizeof(txt) ? (size_t)len : sizeof(txt);
                if (fread(txt, 1, k, f) == k) id3_text(3, txt, k, dst, cap);
            } else if (!strcmp(key, "trkn") && len >= 6) {
                uint8_t tr[6];
                if (fread(tr, 1, 6, f) == 6 && be16(tr + 2)) snprintf(m->track, sizeof(m->track), "%u", be16(tr + 2));
            } else if (!strcmp(key, "covr") && len > 16) {
                set_picture(m, (uint32_t)p, (uint32_t)len, 3, false);
            }
            return;
        }
        fseek(f, n, SEEK_SET);
    }
}

/* "----" freeform item: mean / name / data children (MusicBrainz ids from Picard) */
static void mp4_freeform(FILE *f, flac_meta_t *m, long body, long end)
{
    long s, b, n;
    char t[5], name[48] = "", val[48] = "";
    fseek(f, body, SEEK_SET);
    while (box_head(f, end, &s, &b, &n, t)) {
        long len = n - b;
        if (!strcmp(t, "name") && len > 4) {
            uint8_t x[52];
            size_t k = len - 4 < (long)sizeof(x) ? (size_t)(len - 4) : sizeof(x);
            fseek(f, b + 4, SEEK_SET);
            if (fread(x, 1, k, f) == k) id3_text(3, x, k, name, sizeof(name));
        } else if (!strcmp(t, "data") && len > 8) {
            uint8_t x[52];
            size_t k = len - 8 < (long)sizeof(x) ? (size_t)(len - 8) : sizeof(x);
            fseek(f, b + 8, SEEK_SET);
            if (fread(x, 1, k, f) == k) id3_text(3, x, k, val, sizeof(val));
        }
        fseek(f, n, SEEK_SET);
    }
    if (!strcasecmp(name, "MusicBrainz Album Id") && !m->mb_album[0]) strlcpy(m->mb_album, val, sizeof(m->mb_album));
    else if (!strcasecmp(name, "MusicBrainz Release Group Id") && !m->mb_group[0])
        strlcpy(m->mb_group, val, sizeof(m->mb_group));
    else meta_take_rg(name, val, m);                          /* ReplayGain (step 54) */
}

static void mp4_walk(FILE *f, flac_meta_t *m, mp4_ctx_t *c, long from, long end, int depth)
{
    long s, b, n;
    char t[5];
    fseek(f, from, SEEK_SET);
    while (depth < 12 && box_head(f, end, &s, &b, &n, t)) {
        if (!strcmp(t, "moov") || !strcmp(t, "trak") || !strcmp(t, "mdia") || !strcmp(t, "minf") ||
            !strcmp(t, "stbl") || !strcmp(t, "udta") || !strcmp(t, "ilst")) {
            mp4_walk(f, m, c, b, n, depth + 1);
        } else if (!strcmp(t, "meta")) {
            /* a full box (4 bytes version/flags) in iTunes files; QuickTime's has none */
            uint8_t v[8];
            fseek(f, b, SEEK_SET);
            long kids = b + 4;
            if (fread(v, 1, 8, f) == 8 && memcmp(v + 4, "hdlr", 4) == 0) kids = b;
            mp4_walk(f, m, c, kids, n, depth + 1);
        } else if (!strcmp(t, "mvhd") && n - b >= 32) {
            uint8_t v[32];
            fseek(f, b, SEEK_SET);
            if (fread(v, 1, 32, f) == 32) {
                if (v[0] == 1) { c->timescale = be32(v + 20); c->duration = be64(v + 24); }
                else { c->timescale = be32(v + 12); c->duration = be32(v + 16); }
            }
        } else if (!strcmp(t, "stsd") && !c->have_audio && n - b >= 8 + 36) {
            uint8_t v[8 + 36 + 48];
            fseek(f, b, SEEK_SET);
            size_t got = fread(v, 1, sizeof(v), f);
            const uint8_t *e = v + 8;                                       /* first sample entry */
            if (got >= 8 + 36 && (!memcmp(e + 4, "mp4a", 4) || !memcmp(e + 4, "alac", 4))) {
                c->have_audio = true;
                bool alac = !memcmp(e + 4, "alac", 4);
                strlcpy(m->codec, alac ? "ALAC" : "AAC", sizeof(m->codec));
                m->lossless = alac;
                m->channels = (uint8_t)be16(e + 24);
                m->bits = (uint8_t)be16(e + 26);
                m->rate = be32(e + 32) >> 16;
                const uint8_t *inner = e + 36;                              /* 'alac' config box inside */
                if (alac && got >= 8 + 36 + 36 && !memcmp(inner + 4, "alac", 4)) {
                    const uint8_t *a = inner + 12;                          /* ALACSpecificConfig */
                    m->bits = a[5];
                    m->channels = a[9];
                    m->rate = be32(a + 20);
                }
            }
            /* mp4a: look for the average bitrate in esds */
            if (c->have_audio && !m->lossless) {
                long es_from = b + 8 + 36;
                long es_end = n;
                long s2, b2, n2;
                char t2[5];
                fseek(f, es_from, SEEK_SET);
                while (box_head(f, es_end, &s2, &b2, &n2, t2)) {
                    if (!strcmp(t2, "esds")) {
                        uint8_t d[64];
                        fseek(f, b2 + 4, SEEK_SET);                 /* past version/flags */
                        size_t k = fread(d, 1, sizeof(d), f), j = 0;
                        if (k > 8 && d[0] == 0x03) {                /* ES_Descriptor */
                            j = 1;
                            while (j < k && (d[j] & 0x80)) j++;
                            j++;
                            if (j + 3 <= k) {
                                uint8_t flags = d[j + 2];
                                j += 3;
                                if (flags & 0x80) j += 2;
                                if ((flags & 0x40) && j < k) j += 1 + d[j];
                                if (flags & 0x20) j += 2;
                            }
                        }
                        if (j < k && d[j] == 0x04) {                /* DecoderConfigDescriptor */
                            j++;
                            while (j < k && (d[j] & 0x80)) j++;
                            j++;
                            if (j + 13 <= k) m->kbps = be32(d + j + 9) / 1000;   /* avgBitrate */
                        }
                        break;
                    }
                    fseek(f, n2, SEEK_SET);
                }
            }
        } else if (depth >= 2 && (!strcmp(t, "\xA9nam") || !strcmp(t, "\xA9" "ART") || !strcmp(t, "aART") ||
                                  !strcmp(t, "\xA9" "alb") || !strcmp(t, "trkn") || !strcmp(t, "covr"))) {
            mp4_item(f, m, c, t, b, n);
        } else if (depth >= 2 && !strcmp(t, "----")) {
            mp4_freeform(f, m, b, n);
        }
        fseek(f, n, SEEK_SET);
    }
}

static void read_m4a(FILE *f, flac_meta_t *m)
{
    mp4_ctx_t c = {0};
    strlcpy(m->codec, "AAC", sizeof(m->codec));
    long end = file_size(f);
    mp4_walk(f, m, &c, 0, end, 0);
    if (c.timescale) {
        m->duration_s = (uint32_t)(c.duration / c.timescale);
        if (m->rate) m->total_samples = c.duration * m->rate / c.timescale;
    }
    if (!m->kbps && m->duration_s && !m->lossless) m->kbps = (uint32_t)((uint64_t)end * 8 / 1000 / m->duration_s);
    strlcpy(m->albumartist, c.albumartist, sizeof(m->albumartist));
    if (!m->artist[0] && c.albumartist[0]) strlcpy(m->artist, c.albumartist, sizeof(m->artist));
}

/* ------------------------------------------------------------ WAV */
static void read_wav(FILE *f, flac_meta_t *m)
{
    strlcpy(m->codec, "WAV", sizeof(m->codec));
    m->lossless = true;
    uint8_t h[12];
    fseek(f, 0, SEEK_SET);
    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) return;
    uint32_t byte_rate = 0;
    for (int i = 0; i < 32; i++) {
        uint8_t c[8];
        if (fread(c, 1, 8, f) != 8) break;
        uint32_t len = c[4] | (c[5] << 8) | (c[6] << 16) | ((uint32_t)c[7] << 24);
        long next = ftell(f) + (long)len + (len & 1);
        if (!memcmp(c, "fmt ", 4) && len >= 16) {
            uint8_t w[16];
            if (fread(w, 1, 16, f) != 16) break;
            m->channels = w[2];
            m->rate = w[4] | (w[5] << 8) | (w[6] << 16) | ((uint32_t)w[7] << 24);
            byte_rate = w[8] | (w[9] << 8) | (w[10] << 16) | ((uint32_t)w[11] << 24);
            m->bits = w[14];
        } else if (!memcmp(c, "data", 4)) {
            m->audio_offset = (uint32_t)ftell(f);
            if (byte_rate) m->duration_s = len / byte_rate;
            if (m->channels && m->bits) m->total_samples = len / (m->channels * (m->bits / 8u));
            break;
        }
        fseek(f, next, SEEK_SET);
    }
}

/* ------------------------------------------------------------ public */
bool meta_read(const char *path, flac_meta_t *m, const char **why)
{
    static const char *dummy;
    if (!why) why = &dummy;
    audio_fmt_t fmt = fmt_from_name(path);
    if (fmt == FMT_FLAC) return flac_read_meta(path, m, why);

    memset(m, 0, sizeof(*m));
    FILE *f = fopen(path, "rb");
    if (!f) { *why = "could not open the file"; return false; }
    switch (fmt) {
    case FMT_MP3: read_mp3(f, m); break;
    case FMT_M4A: read_m4a(f, m); break;
    case FMT_WAV: read_wav(f, m); break;
    case FMT_OGG: strlcpy(m->codec, "Ogg", sizeof(m->codec)); break;
    case FMT_AAC: strlcpy(m->codec, "AAC", sizeof(m->codec)); break;
    default:      strlcpy(m->codec, "?", sizeof(m->codec)); break;
    }
    if (m->has_picture) probe_picture(f, m);
    fclose(f);
    return true;
}
