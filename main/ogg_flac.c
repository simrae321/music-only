/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "ogg_flac.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#define BIG_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM)
#else
#define BIG_ALLOC(n) malloc(n)
#endif

#define IN_CAP    (128 * 1024)      /* a whole Ogg page always fits (max ~65 KB) */
#define PKT_CAP   (512 * 1024)      /* largest packet we'll assemble */

struct ogg_flac {
    ogg_flac_cb_t cb;
    uint8_t *in;
    size_t in_len;
    uint8_t *pkt;
    size_t pkt_len;
    bool pkt_broken;                /* lost the start of this packet: drop it */
    uint32_t serial;                /* stream the packet belongs to */
    bool have_info;                 /* first STREAMINFO sent to the decoder */
    uint32_t rate;
    uint8_t bits, channels;
    size_t junk;                    /* bytes skipped looking for "OggS" */
};

static uint32_t le32(const uint8_t *b) { return b[0] | (b[1] << 8) | (b[2] << 16) | ((uint32_t)b[3] << 24); }

/* ---------------------------------------------------------------- tags */
static void take(const char *c, uint32_t len, const char *key, char *dst, size_t cap)
{
    size_t kl = strlen(key);
    if (dst[0] || len <= kl || c[kl] != '=' || strncasecmp(c, key, kl) != 0) return;
    size_t n = len - kl - 1;
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && (((unsigned char)c[kl + 1 + n]) & 0xC0) == 0x80) n--;
    }
    memcpy(dst, c + kl + 1, n);
    dst[n] = 0;
}

/* b points at a VORBIS_COMMENT block's body (after the 4-byte block header). */
static void parse_tags(ogg_flac_t *o, const uint8_t *b, size_t len)
{
    char title[128] = "", artist[128] = "", album[128] = "";
    if (len < 8) return;
    size_t p = 4 + (size_t)le32(b);
    if (p + 4 > len) return;
    uint32_t count = le32(b + p);
    p += 4;
    for (uint32_t i = 0; i < count && p + 4 <= len; i++) {
        uint32_t cl = le32(b + p);
        p += 4;
        if (cl > len - p) break;
        const char *c = (const char *)(b + p);
        take(c, cl, "TITLE", title, sizeof(title));
        take(c, cl, "ARTIST", artist, sizeof(artist));
        take(c, cl, "ALBUM", album, sizeof(album));
        p += cl;
    }
    if (o->cb.tags && (title[0] || artist[0] || album[0])) o->cb.tags(title, artist, album, o->cb.ctx);
}

/* ---------------------------------------------------------------- packets */
static void handle_packet(ogg_flac_t *o, const uint8_t *p, size_t n)
{
    if (n == 0) return;

    /* Stream header: 0x7F "FLAC" ver(2) nheaders(2) "fLaC" STREAMINFO-block */
    if (n >= 9 + 4 + 4 + 34 && p[0] == 0x7F && memcmp(p + 1, "FLAC", 4) == 0 && memcmp(p + 9, "fLaC", 4) == 0) {
        const uint8_t *si = p + 17;
        uint32_t rate = ((uint32_t)si[10] << 12) | (si[11] << 4) | (si[12] >> 4);
        uint8_t ch = ((si[12] >> 1) & 7) + 1;
        uint8_t bits = (((si[12] & 1) << 4) | (si[13] >> 4)) + 1;
        if (!o->have_info) {
            uint8_t hdr[4 + 4 + 34];
            memcpy(hdr, p + 9, sizeof(hdr));
            hdr[4] |= 0x80;                     /* STREAMINFO is the last metadata block we send */
            o->cb.out(hdr, sizeof(hdr), o->cb.ctx);
            o->have_info = true;
            o->rate = rate; o->bits = bits; o->channels = ch;
        } else if (rate != o->rate || bits != o->bits || ch != o->channels) {
            if (o->cb.format_change) o->cb.format_change(rate, bits, ch, o->cb.ctx);
        }
        return;
    }

    /* Audio frame: starts with the FLAC frame sync code */
    if (n >= 2 && p[0] == 0xFF && (p[1] & 0xFE) == 0xF8) {
        if (o->have_info) o->cb.out(p, n, o->cb.ctx);
        return;
    }

    /* Otherwise a metadata block; we only want the tags */
    if (n >= 4 && (p[0] & 0x7F) == 4) parse_tags(o, p + 4, n - 4);
}

static void pkt_add(ogg_flac_t *o, const uint8_t *d, size_t n)
{
    if (o->pkt_broken) return;
    if (o->pkt_len + n > PKT_CAP) { o->pkt_broken = true; return; }
    memcpy(o->pkt + o->pkt_len, d, n);
    o->pkt_len += n;
}

/* Parse one complete page at o->in. */
static void handle_page(ogg_flac_t *o, const uint8_t *pg, size_t hdr_len)
{
    uint8_t type = pg[5];
    uint32_t serial = le32(pg + 14);
    uint8_t nseg = pg[26];
    const uint8_t *lace = pg + 27;
    const uint8_t *data = pg + hdr_len;

    if (serial != o->serial || (type & 0x02)) {     /* new stream (or chained one): start clean */
        o->serial = serial;
        o->pkt_len = 0;
        o->pkt_broken = false;
    }
    if (!(type & 0x01) && o->pkt_len) {             /* page says "not continued": drop a dangling part */
        o->pkt_len = 0;
        o->pkt_broken = false;
    } else if ((type & 0x01) && o->pkt_len == 0) {  /* continued, but we never saw the start */
        o->pkt_broken = true;
    }

    for (int i = 0; i < nseg; i++) {
        pkt_add(o, data, lace[i]);
        data += lace[i];
        if (lace[i] < 255) {                         /* packet ends here */
            if (!o->pkt_broken) handle_packet(o, o->pkt, o->pkt_len);
            o->pkt_len = 0;
            o->pkt_broken = false;
        }
    }
}

bool ogg_flac_feed(ogg_flac_t *o, const uint8_t *d, size_t n)
{
    while (n > 0) {
        size_t take_n = IN_CAP - o->in_len;
        if (take_n > n) take_n = n;
        memcpy(o->in + o->in_len, d, take_n);
        o->in_len += take_n;
        d += take_n;
        n -= take_n;

        size_t pos = 0;
        for (;;) {
            if (o->in_len - pos < 27) break;
            if (memcmp(o->in + pos, "OggS", 4) != 0) {     /* resync */
                pos++;
                if (++o->junk > 256 * 1024 && !o->have_info) return false;
                continue;
            }
            const uint8_t *pg = o->in + pos;
            uint8_t nseg = pg[26];
            size_t hdr_len = 27 + (size_t)nseg;
            if (o->in_len - pos < hdr_len) break;
            size_t body = 0;
            for (int i = 0; i < nseg; i++) body += pg[27 + i];
            if (o->in_len - pos < hdr_len + body) break;
            handle_page(o, pg, hdr_len);
            pos += hdr_len + body;
        }
        if (pos) {
            memmove(o->in, o->in + pos, o->in_len - pos);
            o->in_len -= pos;
        }
    }
    return true;
}

ogg_flac_t *ogg_flac_new(const ogg_flac_cb_t *cb)
{
    ogg_flac_t *o = calloc(1, sizeof(*o));
    if (!o) return NULL;
    o->cb = *cb;
    o->in = BIG_ALLOC(IN_CAP);
    o->pkt = BIG_ALLOC(PKT_CAP);
    o->serial = 0xFFFFFFFFu;
    if (!o->in || !o->pkt) { ogg_flac_free(o); return NULL; }
    return o;
}

void ogg_flac_free(ogg_flac_t *o)
{
    if (!o) return;
    free(o->in);
    free(o->pkt);
    free(o);
}

uint32_t ogg_flac_rate(const ogg_flac_t *o) { return o->have_info ? o->rate : 0; }
