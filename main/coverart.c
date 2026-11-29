/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "coverart.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "cJSON.h"

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#define LOGI(...) ESP_LOGI("coverart", __VA_ARGS__)
#define LOGW(...) ESP_LOGW("coverart", __VA_ARGS__)
#define BIG_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM)
#else
#define LOGI(...) do { fprintf(stderr, "I coverart: " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define LOGW(...) do { fprintf(stderr, "W coverart: " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define BIG_ALLOC(n) malloc(n)
#endif

/* MusicBrainz asks every application to say who it is and how to reach its maintainer: an email or web
 * address, set in Settings > Player setup (kept in NVS "media" key "mbc"), else config.h's
 * #define MUSICBRAINZ_CONTACT, else none (lookups still go, but may be slowed or refused). */
#if __has_include("config.h")
#include "config.h"
#endif
#ifndef MUSICBRAINZ_CONTACT
#define MUSICBRAINZ_CONTACT ""
#endif
#define UA_APP      "MusicOnly/1.0"
#define NVS_NS      "media"
#define NVS_KEY_MBC "mbc"
#define JSON_CAP    (128 * 1024)
#define MB_GAP_MS   1100                 /* MusicBrainz: about one request a second */
#define MIN_SCORE   90

static coverart_env_t s_env;
static char *s_json;                     /* search answers (PSRAM) */
static int64_t s_last_mb = -100000;

static char s_contact[COVERART_CONTACT_MAX + 1];   /* "" = none */
static bool s_contact_saved;             /* from Settings (not config.h) */
static bool s_contact_loaded;

static void contact_load(void)
{
    if (s_contact_loaded) return;
    s_contact_loaded = true;
    strlcpy(s_contact, MUSICBRAINZ_CONTACT, sizeof(s_contact));
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        char v[sizeof(s_contact)];
        size_t l = sizeof(v);
        if (nvs_get_str(h, NVS_KEY_MBC, v, &l) == ESP_OK && v[0]) {
            strlcpy(s_contact, v, sizeof(s_contact));
            s_contact_saved = true;
        }
        nvs_close(h);
    }
#endif
}

const char *coverart_contact(bool *saved)
{
    contact_load();
    if (saved) *saved = s_contact_saved;
    return s_contact;
}

/* An email or web address: printable ASCII, no brackets (they'd end the User-Agent's comment) */
static bool contact_ok(const char *c)
{
    if (strlen(c) > COVERART_CONTACT_MAX) return false;
    for (const unsigned char *p = (const unsigned char *)c; *p; p++)
        if (*p < 0x20 || *p > 0x7e || *p == '(' || *p == ')') return false;
    return true;
}

int coverart_set_contact(const char *c)
{
    char v[COVERART_CONTACT_MAX + 1];
    while (*c == ' ') c++;
    if (!contact_ok(c)) return -1;
    strlcpy(v, c, sizeof(v));
    for (size_t n = strlen(v); n && v[n - 1] == ' '; ) v[--n] = 0;
    contact_load();
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    esp_err_t e = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (e == ESP_OK) {
        e = v[0] ? nvs_set_str(h, NVS_KEY_MBC, v) : nvs_erase_key(h, NVS_KEY_MBC);
        if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
        if (e == ESP_OK) e = nvs_commit(h);
        nvs_close(h);
    }
    if (e != ESP_OK) return -2;
#endif
    if (v[0]) { strlcpy(s_contact, v, sizeof(s_contact)); s_contact_saved = true; }
    else { strlcpy(s_contact, MUSICBRAINZ_CONTACT, sizeof(s_contact)); s_contact_saved = false; }   /* back to config.h's */
    LOGI("MusicBrainz contact %s", s_contact[0] ? "set" : "cleared");
    return 0;
}

/* "MusicOnly/1.0 ( you@example.com )", or just "MusicOnly/1.0" with no contact */
static void user_agent(char *out, size_t cap)
{
    char c[sizeof(s_contact)];
    contact_load();
    strlcpy(c, s_contact, sizeof(c));            /* (a copy: Settings may change it meanwhile) */
    if (c[0]) snprintf(out, cap, UA_APP " ( %s )", c);
    else strlcpy(out, UA_APP, cap);
}

void coverart_init(const coverart_env_t *env) { s_env = *env; contact_load(); }

/* ------------------------------------------------------------ matching */
/* Lower case, letters and digits only, "&" as "and", no leading "the", nothing
 * after " (" or " [" (so "OK Computer (Remastered)" matches "OK Computer"). */
void coverart_norm(const char *in, char *out, size_t cap)
{
    char t[256];
    strlcpy(t, in ? in : "", sizeof(t));
    for (char *p = t; *p; p++) {
        if ((p[0] == ' ' && (p[1] == '(' || p[1] == '[')) && p != t) { *p = 0; break; }
    }
    const char *s = t;
    if (!strncasecmp(s, "the ", 4)) s += 4;
    size_t o = 0;
    for (; *s && o + 4 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '&') { out[o++] = 'a'; out[o++] = 'n'; out[o++] = 'd'; }
        else if (c >= 0x80) out[o++] = (char)c;          /* accented letters: kept as they are */
        else if (isalnum(c)) out[o++] = (char)tolower(c);
    }
    out[o] = 0;
}

static void enc_append(char *out, size_t cap, const char *s)
{
    size_t o = strlen(out);
    for (; *s && o + 4 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out[o++] = (char)c;
        else { snprintf(out + o, cap - o, "%%%02X", c); o += 3; }
    }
    out[o] = 0;
}

/* a Lucene phrase: quotes and backslashes escaped */
static void phrase(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (; *in && o + 3 < cap; in++) {
        if (*in == '"' || *in == '\\') out[o++] = '\\';
        out[o++] = *in;
    }
    out[o] = 0;
}

void coverart_search_url(const char *artist, const char *album, char *out, size_t cap)
{
    char a[200], b[200], q[480], plain[200];
    strlcpy(plain, album, sizeof(plain));                    /* "Album (Deluxe Edition)" -> "Album" */
    for (char *p = plain + 1; *p; p++) if (p[0] == ' ' && (p[1] == '(' || p[1] == '[')) { *p = 0; break; }
    phrase(plain, a, sizeof(a));
    phrase(artist ? artist : "", b, sizeof(b));
    if (b[0]) snprintf(q, sizeof(q), "releasegroup:\"%s\" AND artist:\"%s\"", a, b);
    else snprintf(q, sizeof(q), "releasegroup:\"%s\"", a);
    strlcpy(out, "https://musicbrainz.org/ws/2/release-group/?fmt=json&limit=10&query=", cap);
    enc_append(out, cap, q);
}

static bool various(const char *a)
{
    char n[64];
    coverart_norm(a, n, sizeof(n));
    return !strcmp(n, "variousartists") || !strcmp(n, "various") || !strcmp(n, "va");
}

int coverart_pick(const char *json, const char *artist, const char *album, char (*ids)[40], int cap)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) return 0;
    char want_t[256], want_a[256];
    coverart_norm(album, want_t, sizeof(want_t));
    coverart_norm(artist, want_a, sizeof(want_a));
    bool any_artist = !artist || !artist[0] || various(artist);
    int n = 0;
    const cJSON *rgs = cJSON_GetObjectItem(root, "release-groups");
    const cJSON *rg;
    cJSON_ArrayForEach(rg, rgs) {
        if (n >= cap) break;
        const cJSON *id = cJSON_GetObjectItem(rg, "id"), *title = cJSON_GetObjectItem(rg, "title");
        const cJSON *score = cJSON_GetObjectItem(rg, "score");
        if (!cJSON_IsString(id) || !cJSON_IsString(title) || strlen(id->valuestring) >= 40) continue;
        int sc = cJSON_IsNumber(score) ? score->valueint : cJSON_IsString(score) ? atoi(score->valuestring) : 0;
        if (sc < MIN_SCORE) continue;
        char t[256];
        coverart_norm(title->valuestring, t, sizeof(t));
        if (strcmp(t, want_t) != 0) continue;
        if (!any_artist) {
            char credit[256] = "";
            const cJSON *ac, *acs = cJSON_GetObjectItem(rg, "artist-credit");
            cJSON_ArrayForEach(ac, acs) {
                const cJSON *nm = cJSON_GetObjectItem(ac, "name"), *jp = cJSON_GetObjectItem(ac, "joinphrase");
                if (cJSON_IsString(nm)) strlcat(credit, nm->valuestring, sizeof(credit));
                if (cJSON_IsString(jp)) strlcat(credit, jp->valuestring, sizeof(credit));
            }
            char c[256];
            coverart_norm(credit, c, sizeof(c));
            if (!c[0] || (!strstr(c, want_a) && !strstr(want_a, c))) continue;
        }
        strlcpy(ids[n++], id->valuestring, 40);
    }
    cJSON_Delete(root);
    return n;
}

/* ------------------------------------------------------------ the cache */
static void key_of(const cover_query_t *q, char *out, size_t cap)
{
    char k[600];
    if (q->mb_group && q->mb_group[0]) snprintf(k, sizeof(k), "rg:%s", q->mb_group);
    else if (q->mb_album && q->mb_album[0]) snprintf(k, sizeof(k), "rel:%s", q->mb_album);
    else {
        char a[256], b[256];
        coverart_norm(q->albumartist && q->albumartist[0] ? q->albumartist : q->artist, a, sizeof(a));
        coverart_norm(q->album, b, sizeof(b));
        snprintf(k, sizeof(k), "%.250s|%.250s", a, b);
    }
    uint64_t h = 1469598103934665603ull;                     /* FNV-1a */
    for (const unsigned char *p = (const unsigned char *)k; *p; p++) { h ^= *p; h *= 1099511628211ull; }
    snprintf(out, cap, "%s/%016llx", s_env.cache_dir, (unsigned long long)h);
}

static bool exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static size_t read_file(const char *path, uint8_t *buf, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(buf, 1, cap, f);
    bool more = fgetc(f) != EOF;
    fclose(f);
    return more ? 0 : n;                                     /* too big for the buffer: not usable */
}

static void write_file(const char *path, const uint8_t *buf, size_t n)
{
    if (!s_env.cache_ok || !s_env.cache_ok()) return;
    mkdir(s_env.cache_dir, 0775);
    FILE *f = fopen(path, "wb");
    if (!f) { LOGW("can't write %s", path); return; }
    bool ok = (n == 0 || fwrite(buf, 1, n, f) == n);
    if (fclose(f) != 0) ok = false;
    if (!ok) remove(path);
}

bool coverart_possible(const cover_query_t *q)
{
    return (q->mb_group && q->mb_group[0]) || (q->mb_album && q->mb_album[0]) || (q->album && q->album[0]);
}

int coverart_state(const cover_query_t *q)
{
    if (!coverart_possible(q) || !s_env.cache_ok || !s_env.cache_ok()) return 0;
    char base[200], p[220];
    key_of(q, base, sizeof(base));
    snprintf(p, sizeof(p), "%s.img", base);
    if (exists(p)) return 1;
    snprintf(p, sizeof(p), "%s.none", base);
    return exists(p) ? 2 : 0;
}

bool coverart_known(const cover_query_t *q)
{
    if (!coverart_possible(q) || !s_env.cache_ok || !s_env.cache_ok()) return false;
    char base[200], p[220];
    key_of(q, base, sizeof(base));
    snprintf(p, sizeof(p), "%s.img", base);
    if (exists(p)) return true;
    snprintf(p, sizeof(p), "%s.none", base);
    return exists(p);
}

/* ------------------------------------------------------------ looking it up */
static void mb_wait(void)
{
    int64_t gap = s_env.now_ms() - s_last_mb;
    if (gap < MB_GAP_MS) s_env.sleep_ms((int)(MB_GAP_MS - gap));
    s_last_mb = s_env.now_ms();
}

/* A cover from the archive. >0 bytes; 0 with *missing when it has none, 0 alone on a failure. */
static size_t caa(const char *kind, const char *id, uint8_t *buf, size_t cap, bool *missing)
{
    char url[160];
    snprintf(url, sizeof(url), "https://coverartarchive.org/%s/%s/front-500", kind, id);
    int status = -1;
    char ua[COVERART_CONTACT_MAX + 32];
    user_agent(ua, sizeof(ua));
    size_t n = s_env.fetch(url, ua, buf, cap, &status);
    *missing = (status == 404);
    if (status == 200 && n > 0) {
        bool jpeg = n > 3 && buf[0] == 0xFF && buf[1] == 0xD8;
        bool png = n > 8 && buf[0] == 0x89 && buf[1] == 'P';
        if (jpeg || png) return n;
    }
    if (status == 200) LOGW("%s %s: %u bytes, not a JPEG or PNG", kind, id, (unsigned)n);
    else if (status != 404) LOGW("%s %s: HTTP %d", kind, id, status);
    else LOGI("%s %s: no cover in the archive", kind, id);
    return 0;
}

size_t coverart_get(const cover_query_t *q, uint8_t *buf, size_t cap)
{
    if (!coverart_possible(q)) return 0;
    char base[200], img[220], none[220];
    key_of(q, base, sizeof(base));
    snprintf(img, sizeof(img), "%s.img", base);
    snprintf(none, sizeof(none), "%s.none", base);
    bool can_cache = s_env.cache_ok && s_env.cache_ok();
    if (can_cache) {
        size_t n = exists(img) ? read_file(img, buf, cap) : 0;
        if (n) return n;
        if (exists(none)) return 0;
    }
    if (!s_env.online || !s_env.online()) return 0;

    bool missing = false, failed = false;
    size_t n = 0;
    if (q->mb_group && q->mb_group[0]) {
        n = caa("release-group", q->mb_group, buf, cap, &missing);
        failed = !n && !missing;
    } else if (q->mb_album && q->mb_album[0]) {
        n = caa("release", q->mb_album, buf, cap, &missing);
        failed = !n && !missing;
    } else {
        if (!s_json) s_json = BIG_ALLOC(JSON_CAP + 1);
        if (!s_json) return 0;
        const char *who = (q->albumartist && q->albumartist[0]) ? q->albumartist : q->artist;
        char url[700];
        coverart_search_url(who, q->album, url, sizeof(url));
        mb_wait();
        int status = -1;
        char ua[COVERART_CONTACT_MAX + 32];
        user_agent(ua, sizeof(ua));
        size_t jn = s_env.fetch(url, ua, (uint8_t *)s_json, JSON_CAP, &status);
        if (status != 200 || !jn) {
            LOGW("MusicBrainz search: HTTP %d", status);
            return 0;                                        /* try again another time */
        }
        s_json[jn] = 0;
        char ids[3][40];
        int k = coverart_pick(s_json, who, q->album, ids, 3);
        LOGI("MusicBrainz: %d match(es) for \"%s\" by \"%s\"", k, q->album, who ? who : "");
        missing = true;
        for (int i = 0; i < k && !n; i++) {
            bool m = false;
            n = caa("release-group", ids[i], buf, cap, &m);
            if (!n && !m) { failed = true; break; }
        }
        if (n) missing = false;
    }
    if (n && can_cache) write_file(img, buf, n);
    else if (!n && missing && !failed && can_cache) write_file(none, NULL, 0);   /* don't ask again */
    return n;
}
