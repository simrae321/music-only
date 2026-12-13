/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "stations.h"
#include <stdlib.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

/* ------------------------------------------------------------ small helpers */
static bool starts_ci(const char *s, const char *p) { return strncasecmp(s, p, strlen(p)) == 0; }

static bool contains_ci(const char *s, size_t n, const char *word)
{
    size_t w = strlen(word);
    for (size_t i = 0; i + w <= n; i++) if (strncasecmp(s + i, word, w) == 0) return true;
    return false;
}

/* Copy [b, e) trimmed of spaces/tabs into out. */
static void copy_trim(const char *b, const char *e, char *out, size_t cap)
{
    while (b < e && (*b == ' ' || *b == '\t')) b++;
    while (e > b && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) e--;
    size_t n = (size_t)(e - b);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && (((unsigned char)b[n]) & 0xC0) == 0x80) n--;       /* don't cut a UTF-8 character */
    }
    memcpy(out, b, n);
    out[n] = 0;
}

static bool is_url(const char *s)
{
    return starts_ci(s, "http://") || starts_ci(s, "https://") || starts_ci(s, "icy://");
}

/* A readable name from an address: host, plus the last path part. */
static void name_from_url(const char *url, char *out, size_t cap)
{
    const char *h = strstr(url, "://");
    h = h ? h + 3 : url;
    const char *hend = h;
    while (*hend && *hend != '/' && *hend != ':' && *hend != '?') hend++;
    const char *last = strrchr(h, '/');
    char host[64], tail[64] = "";
    copy_trim(h, hend, host, sizeof(host));
    if (last && last[1] && last > hend) {
        const char *te = last + 1;
        while (*te && *te != '?') te++;
        copy_trim(last + 1, te, tail, sizeof(tail));
    }
    if (!strncasecmp(host, "www.", 4)) memmove(host, host + 4, strlen(host + 4) + 1);
    strlcpy(out, host, cap);                                 /* a long name is simply cut short */
    if (tail[0]) { strlcat(out, " - ", cap); strlcat(out, tail, cap); }
}

/* ------------------------------------------------------------ stations.txt */
/* "Name | URL" or "Name | URL | rp=9": the name, the address and the Radio Paradise number (-1 if none) */
static void split_station(const char *line, station_t *st)
{
    const char *bar = strchr(line, '|'), *end = line + strlen(line);
    st->rp = -1;
    copy_trim(line, bar, st->name, sizeof(st->name));
    const char *u = bar + 1, *bar2 = strchr(u, '|');
    copy_trim(u, bar2 ? bar2 : end, st->url, sizeof(st->url));
    if (!bar2) return;
    const char *p = bar2 + 1;
    while (*p == ' ' || *p == '\t') p++;
    if ((p[0] == 'r' || p[0] == 'R') && (p[1] == 'p' || p[1] == 'P')) {
        p += 2;
        while (*p == ' ' || *p == '=' || *p == ':') p++;
        if (*p >= '0' && *p <= '9') {
            long v = strtol(p, NULL, 10);
            if (v >= 0 && v <= STATION_RP_MAX) st->rp = (int)v;
        }
    }
}

int stations_parse(const char *text, size_t len, station_t *out, int cap)
{
    int n = 0;
    char pending_name[STATION_NAME_LEN] = "";
    char group[STATION_GROUP_LEN] = "";
    size_t i = 0;
    if (len >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) i = 3;
    while (i < len && n < cap) {
        size_t j = i;
        while (j < len && text[j] != '\n') j++;
        char line[STATION_NAME_LEN + STATION_URL_LEN + 16];
        copy_trim(text + i, text + j, line, sizeof(line));
        i = j + 1;
        if (!line[0]) continue;

        if (starts_ci(line, "#EXTINF")) {                    /* m3u: "#EXTINF:-1,Station name" */
            const char *comma = strchr(line, ',');
            if (comma) copy_trim(comma + 1, line + strlen(line), pending_name, sizeof(pending_name));
            continue;
        }
        if (line[0] == '#' || line[0] == ';') continue;      /* comment */
        if (line[0] == '[') {                                /* [Folder] or [Folder/Sub] */
            char *close = strrchr(line, ']');
            const char *b = line + 1, *e = close ? close : line + strlen(line);
            while (b < e && (*b == '/' || *b == ' ')) b++;
            while (e > b && (e[-1] == '/' || e[-1] == ' ')) e--;
            copy_trim(b, e, group, sizeof(group));
            pending_name[0] = 0;
            continue;
        }

        station_t *st = &out[n];
        const char *bar = strchr(line, '|');
        st->rp = -1;
        if (bar) {                                           /* "Name | URL" [| rp=N] */
            split_station(line, st);
        } else {
            copy_trim(line, line + strlen(line), st->url, sizeof(st->url));
            strlcpy(st->name, pending_name, sizeof(st->name));
        }
        pending_name[0] = 0;
        strlcpy(st->group, group, sizeof(st->group));
        if (!is_url(st->url)) continue;                      /* not something we can play */
        if (starts_ci(st->url, "icy://")) {                  /* some lists use icy:// for http:// */
            memmove(st->url + 4, st->url + 3, strlen(st->url + 3) + 1);
            memcpy(st->url, "http", 4);
        }
        if (!st->name[0]) name_from_url(st->url, st->name, sizeof(st->name));
        n++;
    }
    return n;
}

/* ------------------------------------------------------------ changing stations.txt */
/* Is the text ready to be a station's name / folder / address in the file? */
bool stations_clean(const char *in, char *out, size_t cap, int what)
{
    size_t o = 0;
    while (*in == ' ' || *in == '\t') in++;
    for (; *in && o + 1 < cap; in++) {
        unsigned char c = (unsigned char)*in;
        if (c < 0x20) continue;                              /* no line breaks or tabs */
        if (what == STATION_NAME && c == '|') continue;      /* the name / address separator */
        if (what == STATION_GROUP && (c == '[' || c == ']')) continue;
        if (what == STATION_URL && c == ' ') return false;
        if (c == ' ' && o && out[o - 1] == ' ') continue;   /* one space at a time */
        out[o++] = (char)c;
    }
    if (*in) return false;                                   /* too long */
    while (o && (out[o - 1] == ' ' || (what == STATION_GROUP && out[o - 1] == '/'))) o--;
    out[o] = 0;
    if (what == STATION_GROUP) {                             /* "UK / BBC/" -> "UK/BBC" */
        char *w = out;
        for (char *r = out; *r; r++) {
            if (*r == '/') {
                while (w > out && w[-1] == ' ') w--;
                if (w == out || w[-1] == '/') continue;
                *w++ = '/';
                while (r[1] == ' ') r++;
            } else *w++ = *r;
        }
        *w = 0;
        return true;                                         /* "" = the top level */
    }
    if (what == STATION_NAME) return out[0] && out[0] != '#' && out[0] != ';' && out[0] != '[';
    return is_url(out);
}

static size_t put(char *out, size_t cap, size_t o, const char *s, size_t n)
{
    if (o + n < cap) memcpy(out + o, s, n);
    return o + n;
}

/* The group in force at the end of the text ("" = top level). */
static void last_group(const char *text, size_t len, char *group, size_t cap)
{
    group[0] = 0;
    size_t i = 0;
    while (i < len) {
        size_t j = i;
        while (j < len && text[j] != '\n') j++;
        char line[STATION_GROUP_LEN + 8];
        copy_trim(text + i, text + j, line, sizeof(line));
        if (line[0] == '[') {
            char *close = strrchr(line, ']');
            const char *b = line + 1, *e = close ? close : line + strlen(line);
            while (b < e && (*b == '/' || *b == ' ')) b++;
            while (e > b && (e[-1] == '/' || e[-1] == ' ')) e--;
            copy_trim(b, e, group, cap);
        }
        i = j + 1;
    }
}

size_t stations_add(const char *text, size_t len, const char *group, const char *name, const char *url,
                    int rp, char *out, size_t cap)
{
    size_t o = put(out, cap, 0, text, len);
    if (len && text[len - 1] != '\n') o = put(out, cap, o, "\n", 1);
    char cur[STATION_GROUP_LEN];
    last_group(text, len, cur, sizeof(cur));
    if (strcmp(cur, group) != 0) {                           /* a heading, unless the file already ends in that folder */
        o = put(out, cap, o, "[", 1);
        o = put(out, cap, o, group, strlen(group));
        o = put(out, cap, o, "]\n", 2);
    }
    o = put(out, cap, o, name, strlen(name));
    o = put(out, cap, o, " | ", 3);
    o = put(out, cap, o, url, strlen(url));
    if (rp >= 0 && rp <= STATION_RP_MAX) {
        char t[16];
        int k = snprintf(t, sizeof t, " | rp=%d", rp);
        o = put(out, cap, o, t, (size_t)k);
    }
    o = put(out, cap, o, "\n", 1);
    if (o >= cap) return 0;
    out[o] = 0;
    return o;
}

size_t stations_remove(const char *text, size_t len, const station_t *want, char *out, size_t cap)
{
    char pending_name[STATION_NAME_LEN] = "";
    size_t pending_at = (size_t)-1;                          /* where the #EXTINF line naming the next address starts */
    char group[STATION_GROUP_LEN] = "";
    size_t i = 0;
    if (len >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) i = 3;
    while (i < len) {
        size_t j = i;
        while (j < len && text[j] != '\n') j++;
        size_t next = j < len ? j + 1 : len;
        char line[STATION_NAME_LEN + STATION_URL_LEN + 16];
        copy_trim(text + i, text + j, line, sizeof(line));
        size_t at = i;
        i = next;
        if (!line[0]) continue;
        if (starts_ci(line, "#EXTINF")) {
            const char *comma = strchr(line, ',');
            if (comma) { copy_trim(comma + 1, line + strlen(line), pending_name, sizeof(pending_name)); pending_at = at; }
            continue;
        }
        if (line[0] == '#' || line[0] == ';') continue;
        if (line[0] == '[') {
            char *close = strrchr(line, ']');
            const char *b = line + 1, *e = close ? close : line + strlen(line);
            while (b < e && (*b == '/' || *b == ' ')) b++;
            while (e > b && (e[-1] == '/' || e[-1] == ' ')) e--;
            copy_trim(b, e, group, sizeof(group));
            pending_name[0] = 0;
            pending_at = (size_t)-1;
            continue;
        }
        station_t st;
        st.rp = -1;
        bool named_above = false;
        const char *bar = strchr(line, '|');
        if (bar) {
            split_station(line, &st);
        } else {
            copy_trim(line, line + strlen(line), st.url, sizeof(st.url));
            strlcpy(st.name, pending_name, sizeof(st.name));
            named_above = pending_name[0] != 0;
        }
        size_t from = named_above ? pending_at : at;
        pending_name[0] = 0;
        pending_at = (size_t)-1;
        if (!is_url(st.url)) continue;
        if (starts_ci(st.url, "icy://")) {
            memmove(st.url + 4, st.url + 3, strlen(st.url + 3) + 1);
            memcpy(st.url, "http", 4);
        }
        if (!st.name[0]) name_from_url(st.url, st.name, sizeof(st.name));
        if (strcmp(st.url, want->url) || strcmp(st.name, want->name) || strcmp(group, want->group)) continue;
        /* found: everything except [from, next) */
        if (len - (next - from) + 1 > cap) return (size_t)-1;
        memcpy(out, text, from);
        memcpy(out + from, text + next, len - next);
        out[len - (next - from)] = 0;
        return len - (next - from);
    }
    return (size_t)-1;
}

/* ------------------------------------------------------------ playlists */
static bool url_ext(const char *url, const char *ext)
{
    if (!url) return false;
    const char *q = strchr(url, '?');
    size_t n = q ? (size_t)(q - url) : strlen(url), e = strlen(ext);
    return n >= e && strncasecmp(url + n - e, ext, e) == 0;
}

playlist_kind_t playlist_kind(const char *ct, const char *url)
{
    if (ct && *ct) {
        if (contains_ci(ct, strlen(ct), "dash+xml")) return PL_DASH;
        if (contains_ci(ct, strlen(ct), "vnd.apple.mpegurl")) return PL_HLS;
        if (contains_ci(ct, strlen(ct), "scpls")) return PL_PLS;
        if (contains_ci(ct, strlen(ct), "mpegurl")) return url_ext(url, ".m3u8") ? PL_HLS : PL_M3U;
    }
    if (url_ext(url, ".mpd")) return PL_DASH;
    if (url_ext(url, ".m3u8")) return PL_HLS;
    if (url_ext(url, ".pls")) return PL_PLS;
    if (url_ext(url, ".m3u")) return PL_M3U;
    return PL_NONE;
}

playlist_kind_t playlist_kind_of_body(const char *b, size_t n)
{
    size_t k = n < 512 ? n : 512;
    if (contains_ci(b, k, "<MPD")) return PL_DASH;
    if (contains_ci(b, k, "[playlist]")) return PL_PLS;
    if (contains_ci(b, k, "#EXTM3U")) return contains_ci(b, n < 4096 ? n : 4096, "#EXT-X-") ? PL_HLS : PL_M3U;
    return PL_NONE;
}

bool playlist_first_url(const char *body, size_t len, char *out, size_t cap)
{
    size_t i = 0;
    while (i < len) {
        size_t j = i;
        while (j < len && body[j] != '\n') j++;
        char line[STATION_URL_LEN + 32];
        copy_trim(body + i, body + j, line, sizeof(line));
        i = j + 1;
        const char *v = line;
        if (starts_ci(line, "File")) {                       /* pls: File1=http://... */
            const char *eq = strchr(line, '=');
            if (!eq) continue;
            v = eq + 1;
            while (*v == ' ') v++;
        }
        if (is_url(v)) {
            strlcpy(out, v, cap);
            if (starts_ci(out, "icy://")) { memmove(out + 4, out + 3, strlen(out + 3) + 1); memcpy(out, "http", 4); }
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------ ICY metadata */
void icy_init(icy_t *s, uint32_t metaint, icy_title_fn fn, void *ctx)
{
    memset(s, 0, sizeof(*s));
    s->metaint = metaint;
    s->until = metaint;
    s->on_title = fn;
    s->ctx = ctx;
}

static void icy_block(icy_t *s)
{
    s->meta[s->meta_got] = 0;
    const char *p = strstr(s->meta, "StreamTitle='");
    if (!p || !s->on_title) return;
    p += 13;
    const char *e = strstr(p, "';");                         /* the title may itself contain ' */
    if (!e) e = strrchr(p, '\'');
    if (!e) e = p + strlen(p);
    char t[256];
    size_t n = (size_t)(e - p) < sizeof(t) - 1 ? (size_t)(e - p) : sizeof(t) - 1;
    memcpy(t, p, n);
    t[n] = 0;
    s->on_title(t, s->ctx);
}

size_t icy_strip(icy_t *s, uint8_t *buf, size_t n)
{
    if (!s->metaint) return n;
    size_t in = 0, out = 0;
    while (in < n) {
        if (s->in_len) {                                     /* the length byte */
            s->meta_len = (uint16_t)buf[in++] * 16;
            s->meta_got = 0;
            s->in_len = false;
            if (s->meta_len) s->in_meta = true;
            else s->until = s->metaint;
        } else if (s->in_meta) {                             /* metadata text */
            size_t k = s->meta_len - s->meta_got;
            if (k > n - in) k = n - in;
            memcpy(s->meta + s->meta_got, buf + in, k);
            s->meta_got += (uint16_t)k;
            in += k;
            if (s->meta_got == s->meta_len) {
                icy_block(s);
                s->in_meta = false;
                s->until = s->metaint;
            }
        } else {                                             /* audio */
            size_t k = s->until;
            if (k > n - in) k = n - in;
            if (out != in) memmove(buf + out, buf + in, k);
            out += k;
            in += k;
            s->until -= (uint32_t)k;
            if (s->until == 0) s->in_len = true;
        }
    }
    return out;
}

void icy_split(const char *st, char *artist, size_t acap, char *title, size_t tcap)
{
    const char *sep = strstr(st, " - ");
    if (sep) {
        copy_trim(st, sep, artist, acap);
        copy_trim(sep + 3, st + strlen(st), title, tcap);
    } else {
        artist[0] = 0;
        copy_trim(st, st + strlen(st), title, tcap);
    }
}

/* ------------------------------------------------------------ format sniffing */
audio_fmt_t stream_sniff(const uint8_t *b, size_t n, bool *ogg_flac)
{
    *ogg_flac = false;
    if (n >= 4 && !memcmp(b, "fLaC", 4)) return FMT_FLAC;
    if (n >= 4 && !memcmp(b, "OggS", 4)) {
        for (size_t i = 0; i + 5 <= n && i < 4096; i++) {
            if (b[i] == 0x7F && !memcmp(b + i + 1, "FLAC", 4)) { *ogg_flac = true; return FMT_FLAC; }
        }
        return FMT_OGG;
    }
    if (n >= 12 && !memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WAVE", 4)) return FMT_WAV;
    if (n >= 3 && !memcmp(b, "ID3", 3)) return FMT_MP3;
    for (size_t i = 0; i + 4 <= n && i < 8192; i++) {        /* first frame sync */
        if (b[i] != 0xFF) continue;
        uint8_t h = b[i + 1];
        if ((h & 0xF6) == 0xF0) {                            /* ADTS AAC: 1111 0xxx, layer 00 */
            uint32_t len = ((b[i + 3] & 3u) << 11);
            if (i + 6 <= n) len |= ((uint32_t)b[i + 4] << 3) | (b[i + 5] >> 5);
            if (i + len + 2 <= n && len >= 7) {
                if (b[i + len] == 0xFF && (b[i + len + 1] & 0xF6) == 0xF0) return FMT_AAC;
            } else if (len >= 7) {
                return FMT_AAC;
            }
        } else if ((h & 0xE0) == 0xE0 && (h & 0x06) != 0 && (b[i + 2] & 0xF0) != 0xF0 && (b[i + 2] & 0x0C) != 0x0C) {
            return FMT_MP3;                                  /* MPEG audio, valid bitrate and rate */
        }
    }
    return FMT_UNKNOWN;
}
