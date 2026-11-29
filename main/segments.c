/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "segments.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static uint32_t be32(const uint8_t *b) { return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | (b[2] << 8) | b[3]; }
static uint64_t be64(const uint8_t *b) { return ((uint64_t)be32(b) << 32) | be32(b + 4); }

/* ================================================================ AAC config */
static const uint32_t k_rates[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };

typedef struct { const uint8_t *p; size_t n, pos; } bits_t;
static uint32_t get_bits(bits_t *b, int k)
{
    uint32_t v = 0;
    while (k--) {
        size_t byte = b->pos >> 3;
        int bit = 7 - (int)(b->pos & 7);
        v = (v << 1) | (byte < b->n ? ((b->p[byte] >> bit) & 1u) : 0u);
        b->pos++;
    }
    return v;
}

static int freq_index_of(uint32_t rate)
{
    for (int i = 0; i < 13; i++) if (k_rates[i] == rate) return i;
    return 3;                                               /* 48 kHz if unusual */
}

bool aac_parse_asc(const uint8_t *asc, size_t n, aac_cfg_t *c)
{
    if (n < 2) return false;
    memset(c, 0, sizeof(*c));
    bits_t b = { asc, n, 0 };
    int aot = (int)get_bits(&b, 5);
    if (aot == 31) aot = 32 + (int)get_bits(&b, 6);
    uint32_t fi = get_bits(&b, 4);
    uint32_t rate = fi == 15 ? get_bits(&b, 24) : (fi < 13 ? k_rates[fi] : 0);
    int ch = (int)get_bits(&b, 4);
    if (aot == 5 || aot == 29) {                            /* explicit HE-AAC: the core follows */
        c->sbr = true;
        uint32_t efi = get_bits(&b, 4);
        if (efi == 15) get_bits(&b, 24);
        aot = (int)get_bits(&b, 5);
        if (aot == 31) aot = 32 + (int)get_bits(&b, 6);
    }
    if (!rate) return false;
    c->aot = aot;
    c->rate = rate;
    c->freq_index = fi < 13 ? (int)fi : freq_index_of(rate);
    c->channels = ch ? ch : 2;
    return true;
}

void adts_header(const aac_cfg_t *c, size_t payload_len, uint8_t o[7])
{
    size_t len = payload_len + 7;
    int profile = (c->aot >= 1 && c->aot <= 4) ? c->aot - 1 : 1;   /* ADTS profile = object type - 1 (LC = 1) */
    o[0] = 0xFF;
    o[1] = 0xF1;                                            /* MPEG-4, layer 0, no CRC */
    o[2] = (uint8_t)((profile << 6) | (c->freq_index << 2) | ((c->channels >> 2) & 1));
    o[3] = (uint8_t)(((c->channels & 3) << 6) | ((len >> 11) & 3));
    o[4] = (uint8_t)((len >> 3) & 0xFF);
    o[5] = (uint8_t)(((len & 7) << 5) | 0x1F);
    o[6] = 0xFC;
}

/* ================================================================ MPEG-TS */
void ts_init(ts_t *t, es_out_fn out, void *ctx)
{
    memset(t, 0, sizeof(*t));
    t->out = out;
    t->ctx = ctx;
    t->pmt_pid = -1;
    t->audio_pid = -1;
}

bool ts_is_mp3(const ts_t *t) { return t->stream_type == 0x03 || t->stream_type == 0x04; }

static void ts_psi(ts_t *t, const uint8_t *p, size_t n, bool pat)
{
    if (n < 1) return;
    size_t ptr = p[0];
    if (1 + ptr + 12 > n) return;
    const uint8_t *s = p + 1 + ptr;
    size_t avail = n - 1 - ptr;
    size_t sl = ((size_t)(s[1] & 0x0F) << 8) | s[2];
    size_t end = 3 + sl;
    if (end > avail) end = avail;
    if (end < 4) return;
    end -= 4;                                               /* CRC */
    if (pat) {
        for (size_t i = 8; i + 4 <= end; i += 4) {
            int prog = (s[i] << 8) | s[i + 1];
            if (prog != 0) { t->pmt_pid = ((s[i + 2] & 0x1F) << 8) | s[i + 3]; return; }
        }
    } else {
        if (end < 12) return;
        size_t pil = ((size_t)(s[10] & 0x0F) << 8) | s[11];
        for (size_t i = 12 + pil; i + 5 <= end;) {
            int type = s[i], pid = ((s[i + 1] & 0x1F) << 8) | s[i + 2];
            size_t il = ((size_t)(s[i + 3] & 0x0F) << 8) | s[i + 4];
            if (t->audio_pid < 0 && (type == 0x0F || type == 0x03 || type == 0x04 || type == 0x11)) {
                t->audio_pid = pid;
                t->stream_type = type;
            }
            i += 5 + il;
        }
    }
}

static void ts_packet(ts_t *t, const uint8_t *p)
{
    int pid = ((p[1] & 0x1F) << 8) | p[2];
    bool pusi = (p[1] & 0x40) != 0;
    int afc = (p[3] >> 4) & 3;
    size_t off = 4;
    if (afc & 2) off += 1 + (size_t)p[4];
    if (!(afc & 1) || off >= 188) return;
    const uint8_t *pl = p + off;
    size_t n = 188 - off;

    if (pid == 0) { if (pusi) ts_psi(t, pl, n, true); return; }
    if (pid == t->pmt_pid) { if (pusi) ts_psi(t, pl, n, false); return; }

    if (t->audio_pid < 0 && pusi && n >= 4 && pl[0] == 0 && pl[1] == 0 && pl[2] == 1 && pl[3] >= 0xC0 && pl[3] <= 0xDF) {
        t->audio_pid = pid;                                 /* no PMT seen: take the first audio PES */
        t->stream_type = 0x0F;
    }
    if (pid != t->audio_pid) return;
    if (pusi) {
        t->in_pes = false;
        if (n < 9 || pl[0] != 0 || pl[1] != 0 || pl[2] != 1) return;
        size_t h = 9 + (size_t)pl[8];
        if (h > n) return;
        t->in_pes = true;
        if (n > h) t->out(pl + h, n - h, t->ctx);
    } else if (t->in_pes) {
        t->out(pl, n, t->ctx);
    }
}

void ts_feed(ts_t *t, const uint8_t *d, size_t n)
{
    if (t->carry_len) {                                     /* finish a packet split last time */
        size_t k = 188 - t->carry_len;
        if (k > n) k = n;
        memcpy(t->carry + t->carry_len, d, k);
        t->carry_len += k;
        d += k;
        n -= k;
        if (t->carry_len < 188) return;
        if (t->carry[0] == 0x47) ts_packet(t, t->carry);
        t->carry_len = 0;
    }
    size_t i = 0;
    while (i + 188 <= n) {
        if (d[i] != 0x47) { i++; continue; }                /* resync */
        ts_packet(t, d + i);
        i += 188;
    }
    if (i < n && d[i] == 0x47) {
        t->carry_len = n - i;
        memcpy(t->carry, d + i, t->carry_len);
    }
}

/* ================================================================ fragmented MP4 */
typedef struct { const uint8_t *b; size_t start, body, end; char type[5]; } box_t;

static bool box_at(const uint8_t *d, size_t pos, size_t end, box_t *bx)
{
    if (pos + 8 > end) return false;
    uint64_t size = be32(d + pos);
    size_t body = pos + 8;
    if (size == 1) {
        if (pos + 16 > end) return false;
        size = be64(d + pos + 8);
        body += 8;
    } else if (size == 0) {
        size = end - pos;
    }
    if (size < 8 || pos + size > end) return false;
    bx->b = d;
    bx->start = pos;
    bx->body = body;
    bx->end = pos + (size_t)size;
    memcpy(bx->type, d + pos + 4, 4);
    bx->type[4] = 0;
    return true;
}

/* Find the first box of `type` inside [from, end), recursing into containers. */
static bool find_box(const uint8_t *d, size_t from, size_t end, const char *type, box_t *out, int depth)
{
    static const char *const containers[] = { "moov", "trak", "mdia", "minf", "stbl", "moof", "traf", "mvex", "edts" };
    box_t bx;
    size_t pos = from;
    while (depth < 8 && box_at(d, pos, end, &bx)) {
        if (!strcmp(bx.type, type)) { *out = bx; return true; }
        for (size_t i = 0; i < sizeof(containers) / sizeof(containers[0]); i++) {
            if (!strcmp(bx.type, containers[i]) && find_box(d, bx.body, bx.end, type, out, depth + 1)) return true;
        }
        if (!strcmp(bx.type, "stsd") && find_box(d, bx.body + 8, bx.end, type, out, depth + 1)) return true;
        if (!strcmp(bx.type, "mp4a") && find_box(d, bx.body + 28, bx.end, type, out, depth + 1)) return true;
        pos = bx.end;
    }
    return false;
}

bool fmp4_init(fmp4_t *f, const uint8_t *d, size_t n)
{
    memset(f, 0, sizeof(*f));
    box_t b;
    if (find_box(d, 0, n, "mdhd", &b, 0) && b.end - b.body >= 24) {
        const uint8_t *h = d + b.body;
        f->timescale = h[0] == 1 ? be32(h + 20) : be32(h + 12);
    }
    if (!find_box(d, 0, n, "esds", &b, 0)) return false;
    /* esds: version/flags, then ES_Descriptor > DecoderConfigDescriptor > DecoderSpecificInfo */
    const uint8_t *p = d + b.body + 4;
    size_t k = b.end - b.body - 4, j = 0;
#define SKIPLEN() do { while (j < k && (p[j] & 0x80)) j++; j++; } while (0)
    if (j < k && p[j] == 0x03) {
        j++;
        SKIPLEN();
        if (j + 3 > k) return false;
        uint8_t fl = p[j + 2];
        j += 3;
        if (fl & 0x80) j += 2;
        if ((fl & 0x40) && j < k) j += 1 + p[j];
        if (fl & 0x20) j += 2;
    }
    if (j >= k || p[j] != 0x04) return false;
    j++;
    SKIPLEN();
    j += 13;
    if (j >= k || p[j] != 0x05) return false;
    j++;
    size_t len = 0;
    while (j < k) { len = (len << 7) | (p[j] & 0x7F); if (!(p[j++] & 0x80)) break; }
#undef SKIPLEN
    if (j + len > k) return false;
    f->have_cfg = aac_parse_asc(p + j, len, &f->cfg);
    return f->have_cfg;
}

int fmp4_segment(fmp4_t *f, const uint8_t *d, size_t n, es_out_fn out, void *ctx)
{
    if (!f->have_cfg) return -1;
    int frames = 0;
    box_t moof;
    size_t pos = 0;
    while (box_at(d, pos, n, &moof)) {
        pos = moof.end;
        if (strcmp(moof.type, "moof")) continue;
        /* each traf: tfhd (defaults, base offset) + trun (sizes, data offset) */
        box_t traf;
        size_t tp = moof.body;
        while (box_at(d, tp, moof.end, &traf)) {
            tp = traf.end;
            if (strcmp(traf.type, "traf")) continue;
            uint64_t base = moof.start;
            uint32_t def_size = 0;
            box_t bx;
            size_t q = traf.body;
            while (box_at(d, q, traf.end, &bx)) {
                q = bx.end;
                const uint8_t *h = d + bx.body;
                size_t hn = bx.end - bx.body;
                if (!strcmp(bx.type, "tfhd") && hn >= 8) {
                    uint32_t fl = be32(h) & 0xFFFFFF;
                    size_t o = 8;                           /* version/flags, track id */
                    if (fl & 0x01) { if (o + 8 <= hn) base = be64(h + o); o += 8; }
                    if (fl & 0x02) o += 4;
                    if (fl & 0x08) o += 4;
                    if (fl & 0x10) { if (o + 4 <= hn) def_size = be32(h + o); o += 4; }
                } else if (!strcmp(bx.type, "trun") && hn >= 8) {
                    uint32_t fl = be32(h) & 0xFFFFFF, count = be32(h + 4);
                    size_t o = 8;
                    int32_t data_off = 0;
                    if (fl & 0x01) { if (o + 4 <= hn) data_off = (int32_t)be32(h + o); o += 4; }
                    if (fl & 0x04) o += 4;
                    size_t per = ((fl & 0x100) ? 4 : 0) + ((fl & 0x200) ? 4 : 0) + ((fl & 0x400) ? 4 : 0) + ((fl & 0x800) ? 4 : 0);
                    uint64_t at = base + (uint64_t)(int64_t)data_off;
                    for (uint32_t i = 0; i < count; i++) {
                        size_t e = o + (size_t)i * per;
                        if (e + per > hn) break;
                        uint32_t sz = def_size;
                        if (fl & 0x200) sz = be32(h + e + ((fl & 0x100) ? 4 : 0));
                        if (!sz || at + sz > n) break;
                        uint8_t hdr[7];
                        adts_header(&f->cfg, sz, hdr);
                        out(hdr, 7, ctx);
                        out(d + at, sz, ctx);
                        at += sz;
                        frames++;
                    }
                }
            }
        }
    }
    return frames;
}

/* ================================================================ segment sniffing */
size_t id3_skip(const uint8_t *d, size_t n)
{
    if (n < 10 || memcmp(d, "ID3", 3)) return 0;
    size_t sz = ((size_t)(d[6] & 0x7F) << 21) | ((d[7] & 0x7F) << 14) | ((d[8] & 0x7F) << 7) | (d[9] & 0x7F);
    sz += 10 + ((d[5] & 0x10) ? 10 : 0);
    return sz <= n ? sz : n;
}

seg_kind_t seg_sniff(const uint8_t *d, size_t n)
{
    if (n >= 376 && d[0] == 0x47 && d[188] == 0x47) return SEG_TS;
    if (n >= 188 && d[0] == 0x47) return SEG_TS;
    if (n >= 8 && (!memcmp(d + 4, "styp", 4) || !memcmp(d + 4, "moof", 4) || !memcmp(d + 4, "sidx", 4) ||
                   !memcmp(d + 4, "ftyp", 4) || !memcmp(d + 4, "prft", 4) || !memcmp(d + 4, "emsg", 4)))
        return SEG_FMP4;
    size_t s = id3_skip(d, n);
    if (s + 2 <= n && d[s] == 0xFF) {
        if ((d[s + 1] & 0xF6) == 0xF0) return SEG_ADTS;
        if ((d[s + 1] & 0xE0) == 0xE0) return SEG_MP3;
    }
    return SEG_UNKNOWN;
}

/* ================================================================ text helpers */
static bool starts(const char *s, const char *p) { return strncmp(s, p, strlen(p)) == 0; }

/* Next line of [*pos, n) into out (trimmed); false at the end. */
static bool next_line(const char *t, size_t n, size_t *pos, char *out, size_t cap)
{
    if (*pos >= n) return false;
    size_t i = *pos, j = i;
    while (j < n && t[j] != '\n') j++;
    *pos = j + 1;
    while (i < j && (t[i] == ' ' || t[i] == '\t' || t[i] == '\r')) i++;
    size_t e = j;
    while (e > i && (t[e - 1] == ' ' || t[e - 1] == '\t' || t[e - 1] == '\r')) e--;
    size_t k = e - i < cap - 1 ? e - i : cap - 1;
    memcpy(out, t + i, k);
    out[k] = 0;
    return true;
}

/* Value of NAME=value or NAME="value" in an attribute list. */
static bool m3u_attr(const char *line, const char *name, char *out, size_t cap)
{
    size_t nl = strlen(name);
    for (const char *p = line; (p = strstr(p, name)) != NULL; p += nl) {
        if (p != line && p[-1] != ',' && p[-1] != ':' && p[-1] != ' ') continue;
        if (p[nl] != '=') continue;
        const char *v = p + nl + 1;
        size_t k = 0;
        if (*v == '"') {
            v++;
            while (v[k] && v[k] != '"') k++;
        } else {
            while (v[k] && v[k] != ',') k++;
        }
        if (k > cap - 1) k = cap - 1;
        memcpy(out, v, k);
        out[k] = 0;
        return true;
    }
    return false;
}

/* ================================================================ HLS */
int hls_variants(const char *pl, size_t n, hls_variant_t *out, int cap)
{
    int count = 0;
    size_t pos = 0;
    char line[SEG_URL_LEN + 64];
    bool want_uri = false;
    hls_variant_t cur;
    while (count < cap && next_line(pl, n, &pos, line, sizeof(line))) {
        if (starts(line, "#EXT-X-STREAM-INF:")) {
            memset(&cur, 0, sizeof(cur));
            char v[32];
            if (m3u_attr(line + 18, "BANDWIDTH", v, sizeof(v))) cur.bandwidth = (uint32_t)strtoul(v, NULL, 10);
            m3u_attr(line + 18, "CODECS", cur.codecs, sizeof(cur.codecs));
            want_uri = true;
        } else if (want_uri && line[0] && line[0] != '#') {
            strlcpy(cur.uri, line, sizeof(cur.uri));
            out[count++] = cur;
            want_uri = false;
        }
    }
    return count;
}

bool hls_media(const char *pl, size_t n, hls_media_t *m, hls_seg_t *segs, int cap)
{
    memset(m, 0, sizeof(*m));
    size_t pos = 0;
    char line[SEG_URL_LEN + 64];
    bool any = false, want_uri = false;
    while (next_line(pl, n, &pos, line, sizeof(line))) {
        if (starts(line, "#EXTM3U")) any = true;
        else if (starts(line, "#EXT-X-MEDIA-SEQUENCE:")) m->media_seq = strtoull(line + 22, NULL, 10);
        else if (starts(line, "#EXT-X-TARGETDURATION:")) m->target_s = (uint32_t)strtoul(line + 22, NULL, 10);
        else if (starts(line, "#EXT-X-ENDLIST")) m->endlist = true;
        else if (starts(line, "#EXT-X-MAP:")) m3u_attr(line + 11, "URI", m->map_uri, sizeof(m->map_uri));
        else if (starts(line, "#EXTINF")) want_uri = true;
        else if (line[0] && line[0] != '#') {
            if (!want_uri && !any) continue;
            if (m->nseg < cap) strlcpy(segs[m->nseg].uri, line, sizeof(segs[m->nseg].uri));
            m->nseg++;
            want_uri = false;
        }
    }
    if (m->nseg > cap) {                                    /* keep the newest `cap` */
        m->media_seq += (uint64_t)(m->nseg - cap);
        m->nseg = cap;
    }
    if (!m->target_s) m->target_s = 6;
    return any || m->nseg > 0;
}

/* ================================================================ DASH (a small XML reader) */
/* Find "<name" as a whole tag name, at or after p (before end). */
static const char *tag_find(const char *p, const char *end, const char *name)
{
    size_t nl = strlen(name);
    while (p && p < end) {
        p = memchr(p, '<', (size_t)(end - p));
        if (!p) return NULL;
        const char *q = p + 1;
        const char *colon = q;                              /* allow a namespace prefix: <mpd:Period */
        while (colon < end && colon < q + 16 && *colon != ':' && *colon != ' ' && *colon != '>') colon++;
        if (colon < end && *colon == ':') q = colon + 1;
        if ((size_t)(end - q) > nl && !strncmp(q, name, nl) &&
            (q[nl] == ' ' || q[nl] == '>' || q[nl] == '/' || q[nl] == '\t' || q[nl] == '\r' || q[nl] == '\n'))
            return p;
        p++;
    }
    return NULL;
}

static const char *tag_end(const char *p, const char *end)
{
    const char *e = p ? memchr(p, '>', (size_t)(end - p)) : NULL;
    return e ? e : end;
}

/* name="value" inside the start tag at p. */
static bool xml_attr(const char *p, const char *end, const char *name, char *out, size_t cap)
{
    const char *te = tag_end(p, end);
    size_t nl = strlen(name);
    for (const char *a = p; a && a < te; a++) {
        a = strstr(a, name);
        if (!a || a >= te) return false;
        if ((a[-1] == ' ' || a[-1] == '\t' || a[-1] == '\n' || a[-1] == '\r') && a[nl] == '=' &&
            (a[nl + 1] == '"' || a[nl + 1] == '\'')) {
            char q = a[nl + 1];
            const char *v = a + nl + 2, *ve = memchr(v, q, (size_t)(te - v));
            if (!ve) return false;
            size_t k = (size_t)(ve - v) < cap - 1 ? (size_t)(ve - v) : cap - 1;
            memcpy(out, v, k);
            out[k] = 0;
            return true;
        }
    }
    return false;
}

static uint64_t attr_u64(const char *p, const char *end, const char *name, uint64_t dflt)
{
    char v[32];
    return xml_attr(p, end, name, v, sizeof(v)) ? strtoull(v, NULL, 10) : dflt;
}

/* Text of a <BaseURL> element at p. */
static void base_text(const char *p, const char *end, char *out, size_t cap)
{
    const char *s = tag_end(p, end);
    if (s >= end) { out[0] = 0; return; }
    s++;
    const char *e = memchr(s, '<', (size_t)(end - s));
    if (!e) e = end;
    while (s < e && isspace((unsigned char)*s)) s++;
    while (e > s && isspace((unsigned char)e[-1])) e--;
    size_t k = (size_t)(e - s) < cap - 1 ? (size_t)(e - s) : cap - 1;
    memcpy(out, s, k);
    out[k] = 0;
}

/* Join a BaseURL onto the base so far (absolute replaces it). */
static void base_join(char *base, size_t cap, const char *add)
{
    if (!add[0]) return;
    if (strstr(add, "://")) { strlcpy(base, add, cap); return; }
    if (add[0] == '/') { strlcpy(base, add, cap); return; }  /* resolved against the MPD's host later */
    strlcat(base, add, cap);
}

/* First direct child <name> of the element spanning [p, end) - not nested deeper. Good enough here:
 * we search before the first nested container we care about. */
static const char *first_before(const char *p, const char *end, const char *name, const char *stop)
{
    const char *t = tag_find(p, end, name);
    return (t && (!stop || t < stop)) ? t : NULL;
}

static void read_template(const char *st, const char *end, mpd_t *m)
{
    char v[256];
    if (xml_attr(st, end, "media", v, sizeof(v))) strlcpy(m->media, v, sizeof(m->media));
    if (xml_attr(st, end, "initialization", v, sizeof(v))) strlcpy(m->init, v, sizeof(m->init));
    m->timescale = (uint32_t)attr_u64(st, end, "timescale", m->timescale ? m->timescale : 1);
    m->duration = attr_u64(st, end, "duration", m->duration);
    m->start_number = attr_u64(st, end, "startNumber", m->start_number);
    m->pto = attr_u64(st, end, "presentationTimeOffset", m->pto);
    /* SegmentTimeline */
    const char *te = tag_end(st, end);
    if (te < end && te[-1] == '/') return;                  /* <SegmentTemplate ... /> */
    const char *close = strstr(te, "SegmentTemplate>");
    if (!close || close > end) close = end;
    const char *tl = tag_find(te, close, "SegmentTimeline");
    if (!tl) return;
    m->ntl = 0;
    uint64_t t = 0;
    for (const char *s = tag_find(tl, close, "S"); s && m->ntl < MPD_MAX_TL; s = tag_find(s + 1, close, "S")) {
        char tv[32];
        if (xml_attr(s, close, "t", tv, sizeof(tv))) t = strtoull(tv, NULL, 10);
        uint64_t d = attr_u64(s, close, "d", 0);
        uint32_t r = (uint32_t)attr_u64(s, close, "r", 0);
        m->tl[m->ntl].t = t;
        m->tl[m->ntl].d = d;
        m->tl[m->ntl].r = r;
        m->ntl++;
        t += d * (uint64_t)(r + 1);
    }
}

bool mpd_parse(const char *xml, size_t n, mpd_t *m)
{
    memset(m, 0, sizeof(*m));
    m->start_number = 1;
    const char *end = xml + n;
    const char *root = tag_find(xml, end, "MPD");
    if (!root) return false;
    char v[64];
    if (xml_attr(root, end, "type", v, sizeof(v))) m->dynamic = !strcmp(v, "dynamic");
    if (xml_attr(root, end, "availabilityStartTime", v, sizeof(v))) m->ast = iso8601_utc(v);
    if (xml_attr(root, end, "minimumUpdatePeriod", v, sizeof(v))) m->min_update = iso_duration(v);

    const char *period = tag_find(root + 1, end, "Period");
    if (!period) return false;
    char b[SEG_URL_LEN];
    const char *rb = first_before(root + 1, end, "BaseURL", period);
    if (rb) { base_text(rb, end, b, sizeof(b)); base_join(m->base, sizeof(m->base), b); }
    if (xml_attr(period, end, "start", v, sizeof(v))) { double s = iso_duration(v); if (s > 0) m->period_start = s; }

    /* the first audio AdaptationSet */
    const char *as = NULL, *as_end = end;
    for (const char *a = tag_find(period, end, "AdaptationSet"); a; a = tag_find(a + 1, end, "AdaptationSet")) {
        const char *ae = strstr(a, "AdaptationSet>");
        const char *next = tag_find(a + 1, end, "AdaptationSet");
        if (!ae || ae > end) ae = next ? next : end;
        char mt[48] = "", ct[16] = "", rmt[48] = "";
        xml_attr(a, end, "mimeType", mt, sizeof(mt));
        xml_attr(a, end, "contentType", ct, sizeof(ct));
        const char *r = tag_find(a, ae, "Representation");
        if (r) xml_attr(r, ae, "mimeType", rmt, sizeof(rmt));
        if (strstr(mt, "audio") || strstr(ct, "audio") || strstr(rmt, "audio") || (!mt[0] && !ct[0] && !rmt[0])) {
            as = a;
            as_end = ae;
            break;
        }
    }
    if (!as) return false;

    const char *pb = first_before(period + 1, end, "BaseURL", as);
    if (pb) { base_text(pb, end, b, sizeof(b)); base_join(m->base, sizeof(m->base), b); }
    const char *pt = first_before(period + 1, end, "SegmentTemplate", as);
    if (pt) read_template(pt, end, m);

    const char *first_rep = tag_find(as, as_end, "Representation");
    const char *ab = first_before(as + 1, as_end, "BaseURL", first_rep);
    if (ab) { base_text(ab, as_end, b, sizeof(b)); base_join(m->base, sizeof(m->base), b); }
    const char *at = first_before(as + 1, as_end, "SegmentTemplate", first_rep);
    if (at) read_template(at, as_end, m);

    for (const char *r = first_rep; r && m->nreps < MPD_MAX_REPS; r = tag_find(r + 1, as_end, "Representation")) {
        mpd_rep_t *rep = &m->reps[m->nreps];
        if (!xml_attr(r, as_end, "id", rep->id, sizeof(rep->id))) continue;
        rep->bandwidth = (uint32_t)attr_u64(r, as_end, "bandwidth", 0);
        m->nreps++;
        if (!m->media[0]) {                                 /* template inside the Representation */
            const char *next = tag_find(r + 1, as_end, "Representation");
            const char *rt = first_before(r + 1, as_end, "SegmentTemplate", next);
            if (rt) read_template(rt, next ? next : as_end, m);
        }
    }
    if (!m->timescale) m->timescale = 1;
    return m->media[0] && m->nreps > 0 && (m->duration || m->ntl);
}

void mpd_fill(const char *t, const mpd_rep_t *rep, uint64_t number, uint64_t time, char *out, size_t cap)
{
    size_t o = 0;
    while (*t && o + 1 < cap) {
        if (*t != '$') { out[o++] = *t++; continue; }
        const char *e = strchr(t + 1, '$');
        if (!e) { out[o++] = *t++; continue; }
        char name[48];
        size_t k = (size_t)(e - t - 1) < sizeof(name) - 1 ? (size_t)(e - t - 1) : sizeof(name) - 1;
        memcpy(name, t + 1, k);
        name[k] = 0;
        char fmt[16] = "%llu", val[96] = "";
        char *pct = strchr(name, '%');
        if (pct) {                                          /* $Number%05d$ */
            int width = atoi(pct + 2 - (pct[1] == '0' ? 0 : 1));
            snprintf(fmt, sizeof(fmt), "%%0%dllu", width > 0 && width < 20 ? width : 1);
            *pct = 0;
        }
        if (!name[0]) strlcpy(val, "$", sizeof(val));
        else if (!strcmp(name, "RepresentationID")) strlcpy(val, rep->id, sizeof(val));
        else if (!strcmp(name, "Number")) snprintf(val, sizeof(val), fmt, (unsigned long long)number);
        else if (!strcmp(name, "Time")) snprintf(val, sizeof(val), fmt, (unsigned long long)time);
        else if (!strcmp(name, "Bandwidth")) snprintf(val, sizeof(val), fmt, (unsigned long long)rep->bandwidth);
        for (const char *v = val; *v && o + 1 < cap; v++) out[o++] = *v;
        t = e + 1;
    }
    out[o] = 0;
}

uint64_t mpd_live_number(const mpd_t *m, double now)
{
    if (!m->duration || !m->timescale) return m->start_number;
    double seg = (double)m->duration / m->timescale;
    double elapsed = now - (double)m->ast - m->period_start;
    if (elapsed < seg) return m->start_number;
    return m->start_number + (uint64_t)(elapsed / seg) - 1;
}

/* ================================================================ URLs and times */
void url_resolve(const char *base, const char *rel, char *out, size_t cap)
{
    if (strstr(rel, "://")) { strlcpy(out, rel, cap); return; }
    const char *scheme_end = strstr(base, "://");
    if (!scheme_end) { strlcpy(out, rel, cap); return; }
    const char *host = scheme_end + 3;
    const char *path = strchr(host, '/');
    if (rel[0] == '/' && rel[1] == '/') {                   /* //host/path */
        size_t k = (size_t)(scheme_end - base) + 1;
        if (k > cap - 1) k = cap - 1;
        memcpy(out, base, k);
        out[k] = 0;
        strlcat(out, rel, cap);
        return;
    }
    if (rel[0] == '/') {
        size_t k = path ? (size_t)(path - base) : strlen(base);
        if (k > cap - 1) k = cap - 1;
        memcpy(out, base, k);
        out[k] = 0;
        strlcat(out, rel, cap);
        return;
    }
    /* relative: the base's directory (ignoring any ?query) + rel, with ./ and ../ handled */
    char dir[SEG_URL_LEN * 2];
    strlcpy(dir, base, sizeof(dir));
    char *q = strchr(dir, '?');
    if (q) *q = 0;
    char *hostp = strstr(dir, "://") + 3;
    char *slash = strrchr(hostp, '/');
    if (slash) slash[1] = 0;
    else strlcat(dir, "/", sizeof(dir));
    size_t root = (size_t)(strchr(hostp, '/') - dir);        /* keep scheme://host/ */
    while (rel[0] == '.') {
        if (rel[1] == '/') { rel += 2; continue; }
        if (rel[1] == '.' && rel[2] == '/') {
            size_t l = strlen(dir);
            if (l > root + 1) {
                dir[l - 1] = 0;
                char *s = strrchr(dir, '/');
                if (s && (size_t)(s - dir) >= root) s[1] = 0;
                else { dir[l - 1] = '/'; }
            }
            rel += 3;
            continue;
        }
        break;
    }
    strlcpy(out, dir, cap);
    strlcat(out, rel, cap);
}

static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

int64_t iso8601_utc(const char *s)
{
    int Y, M, D, h = 0, mi = 0;
    double sec = 0;
    if (sscanf(s, "%d-%d-%d", &Y, &M, &D) != 3) return -1;
    const char *t = strchr(s, 'T');
    if (t) sscanf(t + 1, "%d:%d:%lf", &h, &mi, &sec);
    int64_t v = days_from_civil(Y, (unsigned)M, (unsigned)D) * 86400 + h * 3600 + mi * 60 + (int64_t)sec;
    const char *z = t ? t + 1 : s + 10;                     /* timezone offset, if any */
    while (*z && (isdigit((unsigned char)*z) || *z == ':' || *z == '.')) z++;
    if (*z == '+' || *z == '-') {
        int oh = 0, om = 0;
        sscanf(z + 1, "%d:%d", &oh, &om);
        int64_t off = oh * 3600 + om * 60;
        v += (*z == '+') ? -off : off;
    }
    return v;
}

int64_t http_date(const char *s)
{
    static const char *const mon[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    const char *p = strchr(s, ',');
    p = p ? p + 1 : s;
    int D, Y, h, mi, se;
    char m[4] = "";
    if (sscanf(p, " %d %3s %d %d:%d:%d", &D, m, &Y, &h, &mi, &se) != 6) return -1;
    for (int i = 0; i < 12; i++) {
        if (!strcasecmp(m, mon[i])) return days_from_civil(Y, (unsigned)i + 1, (unsigned)D) * 86400 + h * 3600 + mi * 60 + se;
    }
    return -1;
}

double iso_duration(const char *s)
{
    if (*s != 'P') return -1;
    double total = 0;
    bool in_time = false;
    for (const char *p = s + 1; *p;) {
        if (*p == 'T') { in_time = true; p++; continue; }
        char *e;
        double v = strtod(p, &e);
        if (e == p) return -1;
        switch (*e) {
        case 'Y': total += v * 365 * 86400; break;
        case 'M': total += in_time ? v * 60 : v * 30 * 86400; break;
        case 'W': total += v * 7 * 86400; break;
        case 'D': total += v * 86400; break;
        case 'H': total += v * 3600; break;
        case 'S': total += v; break;
        default: return -1;
        }
        p = e + 1;
    }
    return total;
}
