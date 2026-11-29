/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "mp4.h"
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
static void *big_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    return p ? p : malloc(n);
}
#else
static void *big_alloc(size_t n) { return malloc(n); }
#endif

#define MAX_ENTRIES (8u * 1024 * 1024)       /* sanity limit on table sizes */

static uint32_t be32(const uint8_t *b) { return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | (b[2] << 8) | b[3]; }
static uint16_t be16(const uint8_t *b) { return (uint16_t)((b[0] << 8) | b[1]); }
static uint64_t be64(const uint8_t *b) { return ((uint64_t)be32(b) << 32) | be32(b + 4); }

typedef struct {                             /* one track while it's being read */
    bool sound;
    mp4_codec_t codec;
    uint32_t rate, channels, bits, timescale;
    uint64_t duration;
    int64_t priming;
    uint32_t delta;                          /* stts: units per frame */
    uint8_t cookie[48];
    uint32_t cookie_len;
    uint32_t nsamples, const_size, *sizes;
    uint32_t nchunks;
    uint64_t *chunk_off;
    uint32_t nstsc, *stsc;
} trak_t;

static void trak_free(trak_t *t)
{
    free(t->sizes);
    free(t->chunk_off);
    free(t->stsc);
    memset(t, 0, sizeof(*t));
}

static bool head(FILE *f, long end, long *body, long *next, char type[5])
{
    uint8_t h[16];
    long start = ftell(f);
    if (start + 8 > end || fread(h, 1, 8, f) != 8) return false;
    uint64_t size = be32(h);
    memcpy(type, h + 4, 4);
    type[4] = 0;
    *body = start + 8;
    if (size == 1) {
        if (fread(h + 8, 1, 8, f) != 8) return false;
        size = be64(h + 8);
        *body += 8;
    } else if (size == 0) {
        size = (uint64_t)(end - start);
    }
    if (size < 8 || (uint64_t)start + size > (uint64_t)end) return false;
    *next = start + (long)size;
    return true;
}

/* Read `count` big-endian words of `width` bytes (4 or 8) into a new table. */
static void *read_table(FILE *f, uint32_t count, int width, int per_entry)
{
    if (count == 0 || count > MAX_ENTRIES) return NULL;
    size_t n = (size_t)count * per_entry;
    void *out = big_alloc(n * (width == 8 ? 8 : 4));
    if (!out) return NULL;
    uint8_t buf[512];
    size_t done = 0;
    while (done < n) {
        size_t want = (n - done) * width;
        if (want > sizeof(buf)) want = sizeof(buf) - (sizeof(buf) % width);
        if (fread(buf, 1, want, f) != want) { free(out); return NULL; }
        for (size_t i = 0; i < want / width; i++, done++) {
            if (width == 8) ((uint64_t *)out)[done] = be64(buf + i * 8);
            else ((uint32_t *)out)[done] = be32(buf + i * 4);
        }
    }
    return out;
}

/* AudioSpecificConfig: object type, sample rate, channels */
static void parse_asc(trak_t *t)
{
    static const uint32_t rates[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };
    if (t->cookie_len < 2) return;
    const uint8_t *c = t->cookie;
    uint32_t bits = ((uint32_t)c[0] << 24) | ((uint32_t)c[1] << 16) | (t->cookie_len > 2 ? c[2] << 8 : 0) | (t->cookie_len > 3 ? c[3] : 0);
    int pos = 0;
#define TAKE(n) ((bits >> (32 - pos - (n))) & ((1u << (n)) - 1)); pos += (n)
    uint32_t aot = TAKE(5);
    if (aot == 31) { pos += 6; }
    uint32_t fi = TAKE(4);
    if (fi == 15) {
        if (t->cookie_len >= 5) {                          /* explicit 24-bit rate */
            uint64_t w = ((uint64_t)bits << 8) | c[4];
            t->rate = (uint32_t)((w >> (40 - pos - 24)) & 0xFFFFFF);
            pos += 24;
        }
    } else if (fi < 13) {
        t->rate = rates[fi];
    }
    if (pos <= 28) {
        uint32_t ch = TAKE(4);
        if (ch >= 1 && ch <= 7) t->channels = ch == 7 ? 8 : ch;
    }
#undef TAKE
}

static void parse_esds(FILE *f, long body, long end, trak_t *t)
{
    uint8_t d[96];
    fseek(f, body + 4, SEEK_SET);                          /* past version/flags */
    size_t k = fread(d, 1, sizeof(d), f), j = 0;
    if (k < 4 || (long)k > end - body) k = (size_t)(end - body - 4 > 0 ? end - body - 4 : 0);
    if (k > sizeof(d)) k = sizeof(d);
#define SKIPLEN() do { while (j < k && (d[j] & 0x80)) j++; j++; } while (0)
    if (j < k && d[j] == 0x03) {                           /* ES_Descriptor */
        j++;
        SKIPLEN();
        if (j + 3 > k) return;
        uint8_t flags = d[j + 2];
        j += 3;
        if (flags & 0x80) j += 2;
        if ((flags & 0x40) && j < k) j += 1 + d[j];
        if (flags & 0x20) j += 2;
    }
    if (j >= k || d[j] != 0x04) return;                    /* DecoderConfigDescriptor */
    j++;
    SKIPLEN();
    j += 13;
    if (j >= k || d[j] != 0x05) return;                    /* DecoderSpecificInfo = AudioSpecificConfig */
    j++;
    uint32_t len = 0;
    while (j < k) { len = (len << 7) | (d[j] & 0x7F); if (!(d[j++] & 0x80)) break; }
    if (len > sizeof(t->cookie) || j + len > k) return;
    memcpy(t->cookie, d + j, len);
    t->cookie_len = len;
    parse_asc(t);
#undef SKIPLEN
}

static void parse_stsd(FILE *f, long body, long end, trak_t *t)
{
    uint8_t e[36];
    fseek(f, body + 8, SEEK_SET);                          /* version/flags, entry count */
    long entry = body + 8;
    if (fread(e, 1, 36, f) != 36) return;
    uint32_t esize = be32(e);
    bool alac = !memcmp(e + 4, "alac", 4), aac = !memcmp(e + 4, "mp4a", 4);
    if (!alac && !aac) return;
    t->codec = alac ? MP4_ALAC : MP4_AAC;
    uint16_t sver = be16(e + 16);
    t->channels = be16(e + 24);
    t->bits = be16(e + 26);
    t->rate = be32(e + 32) >> 16;
    long kids = entry + 36 + (sver == 1 ? 16 : sver == 2 ? 36 : 0);
    long eend = entry + (long)esize;
    if (eend > end) eend = end;
    long b, n;
    char ty[5];
    fseek(f, kids, SEEK_SET);
    while (head(f, eend, &b, &n, ty)) {
        if (alac && !strcmp(ty, "alac") && n - b >= 4 + 24) {
            fseek(f, b + 4, SEEK_SET);                     /* past version/flags */
            if (fread(t->cookie, 1, 24, f) == 24) {
                t->cookie_len = 24;
                t->bits = t->cookie[5];
                t->channels = t->cookie[9];
                t->rate = be32(t->cookie + 20);
            }
        } else if (aac && !strcmp(ty, "esds")) {
            parse_esds(f, b, n, t);
        }
        fseek(f, n, SEEK_SET);
    }
}

static void walk(FILE *f, long from, long end, int depth, trak_t *t, mp4_t *m)
{
    long b, n;
    char ty[5];
    fseek(f, from, SEEK_SET);
    while (depth < 10 && head(f, end, &b, &n, ty)) {
        if (!strcmp(ty, "moov") || !strcmp(ty, "mdia") || !strcmp(ty, "minf") || !strcmp(ty, "stbl") ||
            !strcmp(ty, "edts")) {
            walk(f, b, n, depth + 1, t, m);
        } else if (!strcmp(ty, "trak")) {
            trak_t tr;
            memset(&tr, 0, sizeof(tr));
            walk(f, b, n, depth + 1, &tr, m);
            if (!m->codec && tr.sound && tr.codec && tr.nsamples && tr.nchunks && tr.nstsc &&
                (tr.sizes || tr.const_size)) {
                m->codec = tr.codec;
                m->rate = tr.rate; m->channels = tr.channels; m->bits = tr.bits;
                memcpy(m->cookie, tr.cookie, sizeof(m->cookie));
                m->cookie_len = tr.cookie_len;
                m->timescale = tr.timescale; m->duration = tr.duration; m->priming = tr.priming; m->delta = tr.delta;
                m->nsamples = tr.nsamples; m->const_size = tr.const_size; m->sizes = tr.sizes;
                m->nchunks = tr.nchunks; m->chunk_off = tr.chunk_off;
                m->nstsc = tr.nstsc; m->stsc = tr.stsc;
            } else {
                trak_free(&tr);
            }
        } else if (t && !strcmp(ty, "hdlr") && n - b >= 12) {
            uint8_t h[12];
            fseek(f, b, SEEK_SET);
            if (fread(h, 1, 12, f) == 12 && !memcmp(h + 8, "soun", 4)) t->sound = true;
        } else if (t && !strcmp(ty, "mdhd") && n - b >= 24) {
            uint8_t h[32];
            fseek(f, b, SEEK_SET);
            size_t k = fread(h, 1, sizeof(h), f);
            if (h[0] == 1 && k >= 32) { t->timescale = be32(h + 20); t->duration = be64(h + 24); }
            else if (k >= 20) { t->timescale = be32(h + 12); t->duration = be32(h + 16); }
        } else if (t && !strcmp(ty, "elst") && n - b >= 8) {
            uint8_t h[28];
            fseek(f, b, SEEK_SET);
            size_t k = fread(h, 1, sizeof(h), f);
            uint32_t count = k >= 8 ? be32(h + 4) : 0;
            if (count >= 1) {                              /* first (usually only) entry: media start */
                if (h[0] == 1 && k >= 24) t->priming = (int64_t)be64(h + 16);
                else if (k >= 16) t->priming = (int32_t)be32(h + 12);
                if (t->priming < 0) t->priming = 0;
            }
        } else if (t && !strcmp(ty, "stsd")) {
            parse_stsd(f, b, n, t);
        } else if (t && !strcmp(ty, "stsz") && n - b >= 12 && !t->nsamples) {
            uint8_t h[12];
            fseek(f, b, SEEK_SET);
            if (fread(h, 1, 12, f) == 12) {
                t->const_size = be32(h + 4);
                t->nsamples = be32(h + 8);
                if (!t->const_size) {
                    t->sizes = read_table(f, t->nsamples, 4, 1);
                    if (!t->sizes) t->nsamples = 0;
                }
            }
        } else if (t && !strcmp(ty, "stts") && n - b >= 16 && !t->delta) {
            uint8_t h[16];                                  /* version/flags, count, first (count, delta) */
            fseek(f, b, SEEK_SET);
            if (fread(h, 1, 16, f) == 16 && be32(h + 4) > 0) t->delta = be32(h + 12);
        } else if (t && !strcmp(ty, "stsc") && n - b >= 8 && !t->stsc) {
            uint8_t h[8];
            fseek(f, b, SEEK_SET);
            if (fread(h, 1, 8, f) == 8) {
                t->nstsc = be32(h + 4);
                t->stsc = read_table(f, t->nstsc, 4, 3);
                if (!t->stsc) t->nstsc = 0;
            }
        } else if (t && (!strcmp(ty, "stco") || !strcmp(ty, "co64")) && n - b >= 8 && !t->chunk_off) {
            uint8_t h[8];
            fseek(f, b, SEEK_SET);
            if (fread(h, 1, 8, f) == 8) {
                t->nchunks = be32(h + 4);
                bool wide = !strcmp(ty, "co64");
                if (wide) {
                    t->chunk_off = read_table(f, t->nchunks, 8, 1);
                } else {
                    uint32_t *o = read_table(f, t->nchunks, 4, 1);
                    if (o) {
                        t->chunk_off = big_alloc(sizeof(uint64_t) * t->nchunks);
                        if (t->chunk_off) for (uint32_t i = 0; i < t->nchunks; i++) t->chunk_off[i] = o[i];
                        free(o);
                    }
                }
                if (!t->chunk_off) t->nchunks = 0;
            }
        }
        fseek(f, n, SEEK_SET);
    }
}

bool mp4_open(mp4_t *m, FILE *f, const char **why)
{
    static const char *dummy;
    if (!why) why = &dummy;
    memset(m, 0, sizeof(*m));
    m->f = f;
    fseek(f, 0, SEEK_END);
    long end = ftell(f);
    walk(f, 0, end, 0, NULL, m);
    if (!m->codec) { *why = "no AAC or ALAC track found"; mp4_close(m); return false; }
    if (m->codec == MP4_ALAC && m->cookie_len != 24) { *why = "ALAC settings missing"; mp4_close(m); return false; }
    if (!m->rate || !m->channels) { *why = "audio format not recognised"; mp4_close(m); return false; }
    m->chunk = 0;
    m->in_chunk = 0;
    m->stsc_i = 0;
    m->sample = 0;
    return true;
}

bool mp4_seek(mp4_t *m, uint32_t packet)
{
    if (packet >= m->nsamples) return false;
    m->sample = m->chunk = m->in_chunk = m->stsc_i = 0;
    m->off = 0;
    uint64_t off;
    uint32_t size;
    for (uint32_t i = 0; i < packet; i++) if (!mp4_next(m, &off, &size)) return false;
    return true;
}

bool mp4_next(mp4_t *m, uint64_t *offset, uint32_t *size)
{
    if (m->sample >= m->nsamples || m->chunk >= m->nchunks) return false;
    if (m->in_chunk == 0) m->off = m->chunk_off[m->chunk];
    uint32_t sz = m->const_size ? m->const_size : m->sizes[m->sample];
    *offset = m->off;
    *size = sz;
    m->off += sz;
    m->sample++;
    m->in_chunk++;
    uint32_t spc = m->stsc[m->stsc_i * 3 + 1];
    if (spc == 0 || m->in_chunk >= spc) {
        m->in_chunk = 0;
        m->chunk++;
        if (m->stsc_i + 1 < m->nstsc && m->chunk + 1 >= m->stsc[(m->stsc_i + 1) * 3]) m->stsc_i++;
    }
    return true;
}

void mp4_close(mp4_t *m)
{
    free(m->sizes);
    free(m->chunk_off);
    free(m->stsc);
    m->sizes = NULL;
    m->chunk_off = NULL;
    m->stsc = NULL;
    m->codec = MP4_NONE;
}
