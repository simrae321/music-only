/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "upnp_xml.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "segments.h"            /* url_resolve */

/* ------------------------------------------------------------ text helpers */

/* How good a cover picture is for us (higher is better): a ready-sized JPEG beats a huge one,
 * JPEG beats PNG (the P4 decodes JPEG in hardware, and it's smaller), thumbnails come last.
 * profile: a DLNA profile name such as "JPEG_SM", "PNG_LRG" or "JPEG_RES_480_480". */
static int art_rank(const char *profile, size_t n, bool png)
{
    char p[40];
    size_t l = n < sizeof(p) - 1 ? n : sizeof(p) - 1;
    memcpy(p, profile, l);
    p[l] = 0;
    if (!strncasecmp(p, "JPEG_RES_", 9)) {                  /* "JPEG_RES_480_480": its size is in the name */
        int w = atoi(p + 9);
        const char *u = strchr(p + 9, '_');
        int h = u ? atoi(u + 1) : w;
        int m = w < h ? w : h;
        return (m >= 300 && m <= 1200) ? 6 : 1;
    }
    if (strstr(p, "_TN") || strstr(p, "_ICO")) return 1;    /* thumbnails, icons */
    if (png) return 2;
    if (strstr(p, "_MED")) return 5;                         /* up to 1024 */
    if (strstr(p, "_SM")) return 4;                          /* up to 640 */
    if (strstr(p, "_LRG")) return 3;                         /* up to 4096: big to fetch */
    return 2;
}

static void put_utf8(char *s, size_t *o, uint32_t c)
{
    if (c < 0x80) s[(*o)++] = (char)c;
    else if (c < 0x800) { s[(*o)++] = (char)(0xC0 | (c >> 6)); s[(*o)++] = (char)(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) {
        s[(*o)++] = (char)(0xE0 | (c >> 12));
        s[(*o)++] = (char)(0x80 | ((c >> 6) & 0x3F));
        s[(*o)++] = (char)(0x80 | (c & 0x3F));
    } else {
        s[(*o)++] = (char)(0xF0 | (c >> 18));
        s[(*o)++] = (char)(0x80 | ((c >> 12) & 0x3F));
        s[(*o)++] = (char)(0x80 | ((c >> 6) & 0x3F));
        s[(*o)++] = (char)(0x80 | (c & 0x3F));
    }
}

size_t xml_unescape(char *s, size_t n)
{
    size_t i = 0, o = 0;
    while (i < n) {
        if (s[i] != '&') { s[o++] = s[i++]; continue; }
        const char *p = s + i + 1;
        size_t left = n - i - 1;
        struct { const char *name; char c; } k[] = { {"lt;", '<'}, {"gt;", '>'}, {"amp;", '&'}, {"quot;", '"'}, {"apos;", '\''} };
        bool done = false;
        for (size_t j = 0; j < sizeof(k) / sizeof(k[0]) && !done; j++) {
            size_t l = strlen(k[j].name);
            if (left >= l && memcmp(p, k[j].name, l) == 0) { s[o++] = k[j].c; i += 1 + l; done = true; }
        }
        if (done) continue;
        if (left >= 3 && p[0] == '#') {                      /* &#233; or &#xE9; */
            size_t q = 1;
            int base = 10;
            if (p[1] == 'x' || p[1] == 'X') { base = 16; q = 2; }
            uint32_t c = 0;
            size_t digits = 0;
            while (q < left && q < 10 && isxdigit((unsigned char)p[q]) && (base == 16 || isdigit((unsigned char)p[q]))) {
                c = c * (uint32_t)base + (uint32_t)(isdigit((unsigned char)p[q]) ? p[q] - '0' : (tolower((unsigned char)p[q]) - 'a' + 10));
                q++;
                digits++;
            }
            if (digits && q < left && p[q] == ';' && c > 0 && c < 0x110000) {
                size_t need = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
                if (need <= 2 + q) {                         /* always true: the entity is longer than its UTF-8 */
                    put_utf8(s, &o, c);
                    i += 1 + q + 1;
                    continue;
                }
            }
        }
        s[o++] = s[i++];                                     /* a bare '&': keep it */
    }
    if (o < n) s[o] = 0;
    return o;
}

/* Does the tag at p (just after '<' or '</') have this local name (any prefix)? */
static bool name_is(const char *p, const char *end, const char *local)
{
    const char *q = p;
    while (q < end && *q != ' ' && *q != '>' && *q != '/' && *q != '\t' && *q != '\r' && *q != '\n' && *q != ':') q++;
    if (q < end && *q == ':') p = q + 1;                     /* skip the namespace prefix */
    size_t l = strlen(local);
    if ((size_t)(end - p) < l + 1 || strncmp(p, local, l) != 0) return false;
    char c = p[l];
    return c == ' ' || c == '>' || c == '/' || c == '\t' || c == '\r' || c == '\n';
}

/* Next start tag <[prefix:]local ...> in [p, end), or NULL. */
static const char *x_find(const char *p, const char *end, const char *local)
{
    while (p < end) {
        const char *lt = memchr(p, '<', (size_t)(end - p));
        if (!lt || lt + 1 >= end) return NULL;
        if (lt[1] != '/' && lt[1] != '?' && lt[1] != '!' && name_is(lt + 1, end, local)) return lt;
        p = lt + 1;
    }
    return NULL;
}

/* The matching end tag </[prefix:]local> after p, or NULL. Elements of the same
 * name aren't nested in anything we read (except <device>, handled apart). */
static const char *x_close(const char *p, const char *end, const char *local)
{
    while (p < end) {
        const char *lt = memchr(p, '<', (size_t)(end - p));
        if (!lt || lt + 2 >= end) return NULL;
        if (lt[1] == '/' && name_is(lt + 2, end, local)) return lt;
        p = lt + 1;
    }
    return NULL;
}

/* End of the start tag that begins at el ('>' position), or NULL. */
static const char *tag_end(const char *el, const char *end)
{
    char quote = 0;
    for (const char *p = el; p < end; p++) {
        if (quote) { if (*p == quote) quote = 0; continue; }
        if (*p == '"' || *p == '\'') quote = *p;
        else if (*p == '>') return p;
    }
    return NULL;
}

/* Text of the element starting at el: [*b, *e). CDATA is unwrapped. */
static bool x_text(const char *el, const char *end, const char *local, const char **b, const char **e)
{
    const char *gt = tag_end(el, end);
    if (!gt) return false;
    if (gt[-1] == '/') { *b = *e = gt; return true; }       /* <empty/> */
    const char *close = x_close(gt + 1, end, local);
    if (!close) return false;
    *b = gt + 1;
    *e = close;
    if (*e - *b >= 12 && memcmp(*b, "<![CDATA[", 9) == 0) {
        const char *ce = strstr(*b, "]]>");
        if (ce && ce < close) { *b += 9; *e = ce; }
    }
    return true;
}

/* Attribute value in the start tag at el: [*b, *e). */
static bool x_attr(const char *el, const char *end, const char *name, const char **b, const char **e)
{
    const char *gt = tag_end(el, end);
    if (!gt) return false;
    size_t l = strlen(name);
    for (const char *p = el + 1; p + l + 2 < gt; p++) {
        if ((p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n' || p[-1] == '\r') && strncmp(p, name, l) == 0) {
            const char *q = p + l;
            while (q < gt && *q == ' ') q++;
            if (*q != '=') continue;
            q++;
            while (q < gt && *q == ' ') q++;
            char quote = *q;
            if (quote != '"' && quote != '\'') continue;
            const char *ve = memchr(q + 1, quote, (size_t)(gt - q - 1));
            if (!ve) return false;
            *b = q + 1;
            *e = ve;
            return true;
        }
    }
    return false;
}

/* Copy [b, e) unescaped and trimmed. Never cuts a UTF-8 character in half. */
static void x_copy(const char *b, const char *e, char *out, size_t cap)
{
    while (b < e && isspace((unsigned char)*b)) b++;
    while (e > b && isspace((unsigned char)e[-1])) e--;
    size_t n = (size_t)(e - b);
    char tmp[512];
    if (n > sizeof(tmp)) n = sizeof(tmp);
    memcpy(tmp, b, n);
    n = xml_unescape(tmp, n);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)tmp[n] & 0xC0) == 0x80) n--;
    }
    memcpy(out, tmp, n);
    out[n] = 0;
}

/* Text of the first <local> inside [p, end) into out. */
static bool x_get(const char *p, const char *end, const char *local, char *out, size_t cap)
{
    const char *el = x_find(p, end, local), *b, *e;
    if (!el || !x_text(el, end, local, &b, &e)) return false;
    x_copy(b, e, out, cap);
    return true;
}

static uint32_t x_attr_u32(const char *el, const char *end, const char *name)
{
    const char *b, *e;
    if (!x_attr(el, end, name, &b, &e)) return 0;
    char t[24];
    size_t n = (size_t)(e - b) < sizeof(t) - 1 ? (size_t)(e - b) : sizeof(t) - 1;
    memcpy(t, b, n);
    t[n] = 0;
    unsigned long long v = strtoull(t, NULL, 10);
    return v > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)v;
}

/* ------------------------------------------------------------ SSDP */
static bool header(const char *msg, size_t n, const char *name, char *out, size_t cap)
{
    size_t l = strlen(name);
    for (size_t i = 0; i + l + 1 < n; i++) {
        if ((i == 0 || msg[i - 1] == '\n') && strncasecmp(msg + i, name, l) == 0 && msg[i + l] == ':') {
            const char *v = msg + i + l + 1, *e = v;
            while (e < msg + n && *e != '\r' && *e != '\n') e++;
            while (v < e && (*v == ' ' || *v == '\t')) v++;
            while (e > v && (e[-1] == ' ' || e[-1] == '\t')) e--;
            size_t k = (size_t)(e - v) < cap - 1 ? (size_t)(e - v) : cap - 1;
            memcpy(out, v, k);
            out[k] = 0;
            return true;
        }
    }
    return false;
}

bool ssdp_parse(const char *msg, size_t n, char *location, size_t lcap, char *usn, size_t ucap)
{
    char st[160] = "";
    if (!header(msg, n, "ST", st, sizeof(st))) header(msg, n, "NT", st, sizeof(st));
    if (!strstr(st, "MediaServer") && !strstr(st, "ContentDirectory")) return false;
    if (n >= 8 && strncasecmp(msg, "NOTIFY", 6) == 0) {      /* an announcement: only "alive" ones */
        char nts[40] = "";
        header(msg, n, "NTS", nts, sizeof(nts));
        if (!strstr(nts, "alive")) return false;
    }
    if (!header(msg, n, "LOCATION", location, lcap) || strncasecmp(location, "http://", 7) != 0) return false;
    usn[0] = 0;
    header(msg, n, "USN", usn, ucap);
    return true;
}

int ssdp_msearch(char *out, size_t cap, const char *st, int mx)
{
    return snprintf(out, cap,
                    "M-SEARCH * HTTP/1.1\r\n"
                    "HOST: 239.255.255.250:1900\r\n"
                    "MAN: \"ssdp:discover\"\r\n"
                    "MX: %d\r\n"
                    "ST: %s\r\n"
                    "USER-AGENT: ESP32-P4/1.0 UPnP/1.1 MusicOnly/1.0\r\n"
                    "\r\n", mx, st);
}

/* ------------------------------------------------------------ device description */
bool upnp_parse_device(const char *xml, size_t n, const char *location, upnp_server_t *s)
{
    const char *end = xml + n;
    memset(s, 0, sizeof(*s));
    strlcpy(s->location, location, sizeof(s->location));
    char base[UPNP_URL_LEN];
    strlcpy(base, location, sizeof(base));
    char ub[UPNP_URL_LEN];
    if (x_get(xml, end, "URLBase", ub, sizeof(ub)) && ub[0]) strlcpy(base, ub, sizeof(base));

    for (const char *sv = x_find(xml, end, "service"); sv; sv = x_find(sv + 1, end, "service")) {
        const char *se = x_close(sv, end, "service");
        if (!se) break;
        char type[80] = "", ctl[UPNP_URL_LEN] = "";
        x_get(sv, se, "serviceType", type, sizeof(type));
        if (!strstr(type, "ContentDirectory")) continue;
        if (!x_get(sv, se, "controlURL", ctl, sizeof(ctl)) || !ctl[0]) continue;
        url_resolve(base, ctl, s->control, sizeof(s->control));
        strlcpy(s->service_type, type, sizeof(s->service_type));

        /* the name and UDN of the device this service belongs to: the last ones
         * before it (an embedded device lists its own after the root's) */
        const char *nm = NULL, *ud = NULL;
        for (const char *f = x_find(xml, sv, "friendlyName"); f; f = x_find(f + 1, sv, "friendlyName")) nm = f;
        for (const char *f = x_find(xml, sv, "UDN"); f; f = x_find(f + 1, sv, "UDN")) ud = f;
        const char *b, *e;
        if (nm && x_text(nm, end, "friendlyName", &b, &e)) x_copy(b, e, s->name, sizeof(s->name));
        if (ud && x_text(ud, end, "UDN", &b, &e)) x_copy(b, e, s->udn, sizeof(s->udn));
        if (!s->name[0]) strlcpy(s->name, "Media server", sizeof(s->name));
        return true;
    }
    return false;
}

/* ------------------------------------------------------------ Browse */
static void x_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (; *in && o + 7 < cap; in++) {
        const char *r = NULL;
        switch (*in) {
        case '&': r = "&amp;"; break;
        case '<': r = "&lt;"; break;
        case '>': r = "&gt;"; break;
        case '"': r = "&quot;"; break;
        case '\'': r = "&apos;"; break;
        }
        if (r) { size_t l = strlen(r); memcpy(out + o, r, l); o += l; }
        else out[o++] = *in;
    }
    out[o] = 0;
}

int upnp_browse_body(char *out, size_t cap, const char *service_type, const char *object_id,
                     uint32_t start, uint32_t count)
{
    char id[UPNP_ID_LEN * 6];
    x_escape(object_id, id, sizeof(id));
    return snprintf(out, cap,
                    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
                    "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                    "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
                    "<s:Body><u:Browse xmlns:u=\"%s\">"
                    "<ObjectID>%s</ObjectID>"
                    "<BrowseFlag>BrowseDirectChildren</BrowseFlag>"
                    "<Filter>*</Filter>"
                    "<StartingIndex>%u</StartingIndex>"
                    "<RequestedCount>%u</RequestedCount>"
                    "<SortCriteria></SortCriteria>"
                    "</u:Browse></s:Body></s:Envelope>",
                    service_type, id, (unsigned)start, (unsigned)count);
}

const char *upnp_ext(const char *mime, const char *url)
{
    static const struct { const char *mime, *ext; } k[] = {
        { "audio/x-flac", ".flac" }, { "audio/flac", ".flac" },
        { "audio/mpeg", ".mp3" }, { "audio/mp3", ".mp3" }, { "audio/x-mpeg", ".mp3" },
        { "audio/mp4", ".m4a" }, { "audio/x-m4a", ".m4a" }, { "audio/m4a", ".m4a" },
        { "audio/x-alac", ".m4a" }, { "audio/alac", ".m4a" },
        { "audio/aac", ".aac" }, { "audio/x-aac", ".aac" }, { "audio/aacp", ".aac" },
        { "audio/wav", ".wav" }, { "audio/x-wav", ".wav" }, { "audio/wave", ".wav" }, { "audio/vnd.wave", ".wav" },
        { "audio/ogg", ".ogg" }, { "application/ogg", ".ogg" }, { "audio/x-ogg", ".ogg" }, { "audio/vorbis", ".ogg" },
        { "audio/opus", ".ogg" },
    };
    if (mime && *mime) {
        for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
            size_t l = strlen(k[i].mime);
            if (strncasecmp(mime, k[i].mime, l) == 0 && (mime[l] == 0 || mime[l] == ';')) return k[i].ext;
        }
    }
    /* not a type we know (or "application/octet-stream"): try the address */
    if (url && *url) {
        const char *q = strchr(url, '?');
        size_t n = q ? (size_t)(q - url) : strlen(url);
        static const char *const exts[] = { ".flac", ".mp3", ".m4a", ".aac", ".wav", ".ogg", ".oga", ".opus" };
        for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
            size_t l = strlen(exts[i]);
            if (n > l && strncasecmp(url + n - l, exts[i], l) == 0)
                return (i >= 6) ? ".ogg" : exts[i];
        }
    }
    return "";
}

static uint32_t hms(const char *b, const char *e)
{
    char t[32];
    size_t n = (size_t)(e - b) < sizeof(t) - 1 ? (size_t)(e - b) : sizeof(t) - 1;
    memcpy(t, b, n);
    t[n] = 0;
    unsigned h = 0, m = 0;
    double sec = 0;
    if (sscanf(t, "%u:%u:%lf", &h, &m, &sec) == 3) return h * 3600 + m * 60 + (uint32_t)(sec + 0.5);
    if (sscanf(t, "%u:%lf", &m, &sec) == 2) return m * 60 + (uint32_t)(sec + 0.5);
    return 0;
}

/* The best albumArtURI of an object into it->art. Returns its art_rank, -1 if none. */
static int album_art(const char *body, const char *ee, upnp_item_t *it)
{
    int best = -1;
    for (const char *a = x_find(body, ee, "albumArtURI"); a; a = x_find(a + 1, ee, "albumArtURI")) {
        const char *ab, *ae, *pb, *pe;
        if (!x_text(a, ee, "albumArtURI", &ab, &ae) || ae == ab) continue;
        int sc = 2;
        if (x_attr(a, ee, "dlna:profileID", &pb, &pe))
            sc = art_rank(pb, (size_t)(pe - pb), (size_t)(pe - pb) >= 3 && !strncasecmp(pb, "PNG", 3));
        if (sc > best) { best = sc; x_copy(ab, ae, it->art, sizeof(it->art)); }
    }
    return best;
}

/* One <item> or <container> element [el, ee) into it. False to leave it out. */
static bool parse_object(const char *el, const char *ee, bool container, upnp_item_t *it)
{
    memset(it, 0, sizeof(*it));
    it->container = container;
    const char *b, *e;
    if (x_attr(el, ee, "id", &b, &e)) x_copy(b, e, it->id, sizeof(it->id));
    if (!it->id[0]) return false;
    const char *body = tag_end(el, ee);
    if (!body) return false;
    body++;

    char cls[96] = "";
    x_get(body, ee, "class", cls, sizeof(cls));
    x_get(body, ee, "title", it->title, sizeof(it->title));
    if (container) {
        it->children = x_attr_u32(el, ee, "childCount");
        if (!it->title[0]) strlcpy(it->title, "(untitled)", sizeof(it->title));
        album_art(body, ee, it);                            /* a folder's picture: a fallback cover */
        return true;
    }
    if (cls[0] && !strstr(cls, "audioItem")) return false;  /* photos, videos */

    if (!x_get(body, ee, "artist", it->artist, sizeof(it->artist)))
        x_get(body, ee, "creator", it->artist, sizeof(it->artist));
    x_get(body, ee, "album", it->album, sizeof(it->album));
    char tn[12];
    if (x_get(body, ee, "originalTrackNumber", tn, sizeof(tn))) it->track = (uint16_t)atoi(tn);
    /* cover: the best of the pictures offered (art_rank) - in albumArtURI, and as image resources
     * (Universal Media Server offers a ready-made 480x480 JPEG that way) */
    int art_score = album_art(body, ee, it);

    /* the resource: the first original (not transcoded) one we can play, else
     * the first one we can play, else the first http one */
    const char *best = NULL;
    int best_score = -1;
    for (const char *r = x_find(body, ee, "res"); r; r = x_find(r + 1, ee, "res")) {
        const char *pb, *pe;
        if (!x_attr(r, ee, "protocolInfo", &pb, &pe)) continue;
        char pi[200];
        x_copy(pb, pe, pi, sizeof(pi));
        if (strncasecmp(pi, "http-get:", 9) != 0) continue;
        char mime[40] = "";
        const char *m = strchr(pi + 9, ':');                  /* http-get:NETWORK:MIME:EXTRA */
        if (m) {
            const char *me = strchr(m + 1, ':');
            size_t l = me ? (size_t)(me - m - 1) : strlen(m + 1);
            if (l > sizeof(mime) - 1) l = sizeof(mime) - 1;
            memcpy(mime, m + 1, l);
            mime[l] = 0;
        }
        const char *ub, *ue;
        if (!x_text(r, ee, "res", &ub, &ue) || ue == ub) continue;
        char url[UPNP_URL_LEN];
        x_copy(ub, ue, url, sizeof(url));
        if (!strncasecmp(mime, "image/", 6)) {               /* a picture of it: the cover, perhaps */
            const char *pn = strstr(pi, "DLNA.ORG_PN=");
            size_t pl = 0;
            if (pn) { pn += 12; pl = strcspn(pn, ";"); }
            int sc = pn ? art_rank(pn, pl, !strcasecmp(mime, "image/png")) : 2;
            if (sc > art_score && strlen(url) < sizeof(it->art)) { art_score = sc; strlcpy(it->art, url, sizeof(it->art)); }
            continue;
        }
        bool playable = upnp_ext(mime, url)[0] != 0;
        bool converted = strstr(pi, "DLNA.ORG_CI=1") != NULL;
        int score = playable ? (converted ? 2 : 3) : 1;
        if (score > best_score) {
            best_score = score;
            best = r;
            strlcpy(it->url, url, sizeof(it->url));
            strlcpy(it->mime, mime, sizeof(it->mime));
            it->playable = playable;
        }
    }
    if (best) {
        it->size = x_attr_u32(best, ee, "size");
        it->rate = x_attr_u32(best, ee, "sampleFrequency");
        it->bits = (uint8_t)x_attr_u32(best, ee, "bitsPerSample");
        it->channels = (uint8_t)x_attr_u32(best, ee, "nrAudioChannels");
        if (x_attr(best, ee, "duration", &b, &e)) it->dur_s = hms(b, e);
    }
    if (!it->title[0]) strlcpy(it->title, "(untitled)", sizeof(it->title));
    return true;
}

bool upnp_parse_browse(char *resp, size_t n, upnp_item_t *items, int cap, int *got,
                       uint32_t *returned, uint32_t *total)
{
    const char *end = resp + n;
    *returned = 0;
    *total = 0;
    if (!x_find(resp, end, "BrowseResponse")) return false;
    char num[16];
    if (x_get(resp, end, "NumberReturned", num, sizeof(num))) *returned = (uint32_t)strtoul(num, NULL, 10);
    if (x_get(resp, end, "TotalMatches", num, sizeof(num))) *total = (uint32_t)strtoul(num, NULL, 10);

    const char *res = x_find(resp, end, "Result"), *b, *e;
    if (!res || !x_text(res, end, "Result", &b, &e)) return false;
    /* the DIDL-Lite document is escaped inside <Result>: unescape it where it lies */
    char *db = (char *)b;
    size_t dn = xml_unescape(db, (size_t)(e - b));
    const char *de = db + dn;

    /* containers and items, in the order the server gave them */
    const char *p = db;
    while (p < de && *got < cap) {
        const char *c = x_find(p, de, "container"), *i = x_find(p, de, "item");
        const char *el = (c && (!i || c < i)) ? c : i;
        if (!el) break;
        bool is_c = (el == c);
        const char *close = x_close(el, de, is_c ? "container" : "item");
        const char *gt = tag_end(el, de);
        if (!gt) break;
        const char *ee = close ? close : (gt[-1] == '/' ? gt + 1 : de);
        if (parse_object(el, ee, is_c, &items[*got])) (*got)++;
        p = close ? close + 1 : ee;
    }
    return true;
}
