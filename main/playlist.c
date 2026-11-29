/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "playlist.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
static SemaphoreHandle_t s_lock;
#define LOCK()   do { if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); } while (0)
#define UNLOCK() do { if (s_lock) xSemaphoreGive(s_lock); } while (0)
#define BIG_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM)
#define LOGW(...) ESP_LOGW("playlist", __VA_ARGS__)
#else
#define LOCK()   do { } while (0)
#define UNLOCK() do { } while (0)
#define BIG_ALLOC(n) malloc(n)
#define LOGW(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#endif

#define MAX_FILE (2 * 1024 * 1024)

static char s_dir[160], s_root[128];
static char (*s_fav)[PL_LOC_LEN];        /* Favourites' locations, for the heart button */
static int s_nfav;
static volatile uint32_t s_fav_ver;

/* ------------------------------------------------------------ names and paths */
bool playlist_clean_name(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    while (*in == ' ') in++;
    for (; *in && o + 1 < cap; in++) {
        unsigned char c = (unsigned char)*in;
        if (c < 0x20 || strchr("/\\:*?\"<>|", c)) continue;   /* not allowed in file names */
        if (c == ' ' && o > 0 && out[o - 1] == ' ') continue;
        out[o++] = (char)c;
    }
    while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '.')) o--;
    out[o] = 0;
    return o > 0;
}

static void file_of(const char *name, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s.m3u", s_dir, name);
}

/* "/a/b/../c/./d" -> "/a/c/d" (in place) */
static void normalise(char *p)
{
    char *seg[64];
    int n = 0;
    char *save = NULL;
    char tmp[PL_LOC_LEN];
    strlcpy(tmp, p, sizeof(tmp));
    for (char *t = strtok_r(tmp, "/", &save); t; t = strtok_r(NULL, "/", &save)) {
        if (!strcmp(t, ".")) continue;
        if (!strcmp(t, "..")) { if (n) n--; continue; }
        if (n < 64) seg[n++] = t;
    }
    char out[PL_LOC_LEN] = "";
    for (int i = 0; i < n; i++) { strlcat(out, "/", sizeof(out)); strlcat(out, seg[i], sizeof(out)); }
    strlcpy(p, out[0] ? out : "/", PL_LOC_LEN);
}

static bool is_url(const char *s) { return !strncasecmp(s, "http://", 7) || !strncasecmp(s, "https://", 8); }

/* A line of the file -> where the track is on this player */
static void loc_from_file(const char *line, char *loc)
{
    if (is_url(line)) { strlcpy(loc, line, PL_LOC_LEN); return; }
    char t[PL_LOC_LEN];
    strlcpy(t, line, sizeof(t));
    for (char *p = t; *p; p++) if (*p == '\\') *p = '/';     /* made on Windows */
    const char *s = t;
    if (isalpha((unsigned char)s[0]) && s[1] == ':' && s[2] == '/') s += 2;   /* "E:/Music/..." */
    size_t rl = strlen(s_root);
    if (!strncmp(s, "/usb/", 5) || (!strncmp(s, s_root, rl) && s[rl] == '/')) strlcpy(loc, s, PL_LOC_LEN);
    else if (s[0] == '/') {                                                        /* from the card's top */
        strlcpy(loc, s_root, PL_LOC_LEN);
        strlcat(loc, s, PL_LOC_LEN);
    } else {                                                                       /* beside the playlist */
        strlcpy(loc, s_dir, PL_LOC_LEN);
        strlcat(loc, "/", PL_LOC_LEN);
        strlcat(loc, s, PL_LOC_LEN);
    }
    if (!is_url(loc)) normalise(loc);
}

/* ... and back: SD tracks relative to the playlists folder */
static void loc_to_file(const char *loc, char *out, size_t cap)
{
    size_t rl = strlen(s_root);
    if (!strncmp(loc, s_root, rl) && loc[rl] == '/') { strlcpy(out, "..", cap); strlcat(out, loc + rl, cap); }
    else strlcpy(out, loc, cap);
}

/* ------------------------------------------------------------ reading */
static void base_title(const char *loc, char *out, size_t cap)
{
    const char *b = strrchr(loc, '/');
    b = b ? b + 1 : loc;
    strlcpy(out, b, cap);
    char *q = strchr(out, '?');
    if (q) *q = 0;
    char *dot = strrchr(out, '.');
    if (dot && dot != out) *dot = 0;
}

static char *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0 || sz > MAX_FILE) { fclose(f); return NULL; }
    char *b = BIG_ALLOC((size_t)sz + 1);
    if (!b) { fclose(f); return NULL; }
    *n = fread(b, 1, (size_t)sz, f);
    b[*n] = 0;
    fclose(f);
    return b;
}

int playlist_load(const char *name, pl_entry_t *out, int cap)
{
    char path[224];
    file_of(name, path, sizeof(path));
    size_t n = 0;
    char *b = slurp(path, &n);
    if (!b) return 0;
    int count = 0;
    char info[256] = "", art_[96] = "", alb[96] = "", img[256] = "", mime[40] = "";
    uint32_t dur = 0;
    size_t i = (n >= 3 && (unsigned char)b[0] == 0xEF && (unsigned char)b[1] == 0xBB && (unsigned char)b[2] == 0xBF) ? 3 : 0;
    while (i < n && count < cap) {
        size_t j = i;
        while (j < n && b[j] != '\n') j++;
        size_t e = j;
        while (e > i && (b[e - 1] == '\r' || b[e - 1] == ' ' || b[e - 1] == '\t')) e--;
        size_t s = i;
        while (s < e && (b[s] == ' ' || b[s] == '\t')) s++;
        char line[PL_LOC_LEN + 64];
        size_t len = e - s < sizeof(line) - 1 ? e - s : sizeof(line) - 1;
        memcpy(line, b + s, len);
        line[len] = 0;
        i = j + 1;
        if (!line[0]) continue;
        if (!strncasecmp(line, "#EXTINF:", 8)) {
            long d = strtol(line + 8, NULL, 10);
            dur = d > 0 ? (uint32_t)d : 0;
            const char *c = strchr(line, ',');
            strlcpy(info, c ? c + 1 : "", sizeof(info));
            continue;
        }
        if (!strncasecmp(line, "#EXTART:", 8)) { strlcpy(art_, line + 8, sizeof(art_)); continue; }
        if (!strncasecmp(line, "#EXTALB:", 8)) { strlcpy(alb, line + 8, sizeof(alb)); continue; }
        if (!strncasecmp(line, "#EXTIMG:", 8)) { strlcpy(img, line + 8, sizeof(img)); continue; }
        if (!strncasecmp(line, "#EXTMIME:", 9)) { strlcpy(mime, line + 9, sizeof(mime)); continue; }
        if (line[0] == '#') continue;

        pl_entry_t *en = &out[count];
        memset(en, 0, sizeof(*en));
        loc_from_file(line, en->loc);
        en->dur_s = dur;
        strlcpy(en->album, alb, sizeof(en->album));
        strlcpy(en->art, img, sizeof(en->art));
        strlcpy(en->mime, mime, sizeof(en->mime));
        if (art_[0]) {                                   /* "Artist - Title" with the artist known */
            strlcpy(en->artist, art_, sizeof(en->artist));
            size_t al = strlen(art_);
            const char *t = (!strncmp(info, art_, al) && !strncmp(info + al, " - ", 3)) ? info + al + 3 : info;
            strlcpy(en->title, t, sizeof(en->title));
        } else if (info[0]) {
            const char *sep = strstr(info, " - ");
            if (sep) {
                size_t al = (size_t)(sep - info) < sizeof(en->artist) - 1 ? (size_t)(sep - info) : sizeof(en->artist) - 1;
                memcpy(en->artist, info, al);
                en->artist[al] = 0;
                strlcpy(en->title, sep + 3, sizeof(en->title));
            } else {
                strlcpy(en->title, info, sizeof(en->title));
            }
        }
        if (!en->title[0]) base_title(en->loc, en->title, sizeof(en->title));
        count++;
        info[0] = art_[0] = alb[0] = img[0] = mime[0] = 0;
        dur = 0;
    }
    free(b);
    return count;
}

/* ------------------------------------------------------------ writing */
static void ensure_dir(void)
{
    struct stat st;
    if (stat(s_dir, &st) != 0) mkdir(s_dir, 0775);
}

static bool save(const char *name, const pl_entry_t *e, int n)
{
    ensure_dir();
    char path[224], tmp[232];
    file_of(name, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE *f = fopen(tmp, "w");
    if (!f) { LOGW("can't write %s (%d)", tmp, errno); return false; }
    bool ok = fputs("#EXTM3U\n", f) >= 0;
    char line[PL_LOC_LEN + 8];
    for (int i = 0; i < n && ok; i++) {
        if (e[i].artist[0]) ok = fprintf(f, "#EXTINF:%u,%s - %s\n#EXTART:%s\n", (unsigned)e[i].dur_s, e[i].artist,
                                         e[i].title, e[i].artist) > 0;
        else ok = fprintf(f, "#EXTINF:%u,%s\n", (unsigned)e[i].dur_s, e[i].title) > 0;
        if (ok && e[i].album[0]) ok = fprintf(f, "#EXTALB:%s\n", e[i].album) > 0;
        if (ok && e[i].art[0]) ok = fprintf(f, "#EXTIMG:%s\n", e[i].art) > 0;
        if (ok && e[i].mime[0]) ok = fprintf(f, "#EXTMIME:%s\n", e[i].mime) > 0;
        loc_to_file(e[i].loc, line, sizeof(line));
        if (ok) ok = fprintf(f, "%s\n", line) > 0;
    }
    if (fclose(f) != 0) ok = false;
    if (!ok) { remove(tmp); return false; }
    remove(path);                                        /* FAT can't rename over an existing file */
    if (rename(tmp, path) != 0) { LOGW("can't rename %s", tmp); return false; }
    return true;
}

static void fav_cache_set(const pl_entry_t *e, int n)
{
    LOCK();
    s_nfav = 0;
    if (s_fav) for (int i = 0; i < n && i < PL_MAX_ENTRIES; i++) strlcpy(s_fav[s_nfav++], e[i].loc, PL_LOC_LEN);
    s_fav_ver++;
    UNLOCK();
}

/* Load, let fn change the list, save. fn returns false to leave it unchanged. */
typedef bool (*edit_fn)(pl_entry_t *e, int *n, const void *arg);

static pl_result_t edit(const char *name, edit_fn fn, const void *arg)
{
    pl_entry_t *e = BIG_ALLOC(sizeof(pl_entry_t) * (PL_MAX_ENTRIES + 1));
    if (!e) return PL_FAILED;
    int n = playlist_load(name, e, PL_MAX_ENTRIES);
    int before = n;
    pl_result_t r = PL_OK;
    if (!fn(e, &n, arg)) r = (n >= PL_MAX_ENTRIES && before == n) ? PL_FULL : PL_ALREADY;
    else if (!save(name, e, n)) r = PL_FAILED;
    if (r == PL_OK && !strcmp(name, PL_FAVOURITES)) fav_cache_set(e, n);
    free(e);
    return r;
}

static bool do_add(pl_entry_t *e, int *n, const void *arg)
{
    const pl_entry_t *x = arg;
    for (int i = 0; i < *n; i++) if (!strcmp(e[i].loc, x->loc)) return false;     /* already there */
    if (*n >= PL_MAX_ENTRIES) return false;
    e[(*n)++] = *x;
    return true;
}

static bool do_remove_at(pl_entry_t *e, int *n, const void *arg)
{
    int idx = *(const int *)arg;
    if (idx < 0 || idx >= *n) return false;
    memmove(&e[idx], &e[idx + 1], sizeof(pl_entry_t) * (size_t)(*n - idx - 1));
    (*n)--;
    return true;
}

static bool do_remove_loc(pl_entry_t *e, int *n, const void *arg)
{
    for (int i = 0; i < *n; i++) if (!strcmp(e[i].loc, (const char *)arg)) return do_remove_at(e, n, &i);
    return false;
}

pl_result_t playlist_add(const char *name, const pl_entry_t *x) { return edit(name, do_add, x); }
bool playlist_remove_at(const char *name, int idx) { return edit(name, do_remove_at, &idx) == PL_OK; }
bool playlist_remove_loc(const char *name, const char *loc) { return edit(name, do_remove_loc, loc) == PL_OK; }

bool playlist_create(const char *name)
{
    char path[224];
    file_of(name, path, sizeof(path));
    struct stat st;
    if (stat(path, &st) == 0) return false;
    return save(name, NULL, 0);
}

bool playlist_delete(const char *name)
{
    if (!strcmp(name, PL_FAVOURITES)) return false;
    char path[224];
    file_of(name, path, sizeof(path));
    return remove(path) == 0;
}

/* ------------------------------------------------------------ listing */
static int name_cmp(const void *a, const void *b) { return strcasecmp((const char *)a, (const char *)b); }

int playlist_names(char (*out)[PL_NAME_LEN], int cap)
{
    if (cap < 1) return 0;
    strlcpy(out[0], PL_FAVOURITES, PL_NAME_LEN);
    int n = 1;
    DIR *d = opendir(s_dir);
    if (!d) return n;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < cap) {
        const char *nm = de->d_name;
        size_t l = strlen(nm);
        if (nm[0] == '.' || l < 5 || strcasecmp(nm + l - 4, ".m3u") != 0) continue;
        if (l - 4 >= PL_NAME_LEN) continue;
        char base[PL_NAME_LEN];
        memcpy(base, nm, l - 4);
        base[l - 4] = 0;
        if (!strcasecmp(base, PL_FAVOURITES)) continue;
        strlcpy(out[n++], base, PL_NAME_LEN);
    }
    closedir(d);
    qsort(out + 1, (size_t)(n - 1), PL_NAME_LEN, name_cmp);
    return n;
}

/* ------------------------------------------------------------ Favourites in memory */
bool playlist_fav_has(const char *loc)
{
    if (!loc || !loc[0]) return false;
    bool found = false;
    LOCK();
    for (int i = 0; i < s_nfav && !found; i++) found = !strcmp(s_fav[i], loc);
    UNLOCK();
    return found;
}

uint32_t playlist_fav_version(void) { return s_fav_ver; }

void playlist_reload_fav(void)
{
    pl_entry_t *e = BIG_ALLOC(sizeof(pl_entry_t) * PL_MAX_ENTRIES);
    if (!e) return;
    int n = playlist_load(PL_FAVOURITES, e, PL_MAX_ENTRIES);
    fav_cache_set(e, n);
    free(e);
}

void playlist_init(const char *dir, const char *root)
{
    strlcpy(s_dir, dir, sizeof(s_dir));
    strlcpy(s_root, root, sizeof(s_root));
#ifdef ESP_PLATFORM
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
#endif
    if (!s_fav) s_fav = BIG_ALLOC((size_t)PL_MAX_ENTRIES * PL_LOC_LEN);
}
