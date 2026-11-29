/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "plays.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>
#include <sys/stat.h>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
static SemaphoreHandle_t s_lock;
#define LOCK()   do { if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); } while (0)
#define UNLOCK() do { if (s_lock) xSemaphoreGive(s_lock); } while (0)
#define BIG_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM)
#else
#define LOCK()
#define UNLOCK()
#define BIG_ALLOC(n) malloc(n)
#endif

static char s_path[64];
static play_t *s_list;                   /* PSRAM: PLAYS_MAX x 1.1 KB, in file order */
static int s_n;
static volatile uint32_t s_ver;

/* ------------------------------------------------------------ deciding when a play counts */
bool plays_watch(plays_watch_t *w, const char *path, bool playing, uint32_t pos_s, uint32_t dur_s, int64_t now_ms)
{
    if (!path || !path[0]) { w->path[0] = 0; return false; }
    if (strcmp(path, w->path) != 0) {                        /* a different track: start again */
        strncpy(w->path, path, sizeof(w->path) - 1);
        w->path[sizeof(w->path) - 1] = 0;
        w->heard_ms = 0;
        w->counted = false;
        w->last_pos = pos_s;
        w->last_ms = now_ms;
        return false;
    }
    if (pos_s <= 2 && w->last_pos >= pos_s + 3) {            /* back to its start: heard again (Repeat one) */
        w->heard_ms = 0;
        w->counted = false;
    }
    int64_t dt = now_ms - w->last_ms;
    w->last_ms = now_ms;
    w->last_pos = pos_s;
    if (playing && dt > 0 && dt <= 2000) w->heard_ms += dt;  /* a stall longer than that isn't hearing */
    if (w->counted) return false;
    if (dur_s && dur_s < PLAYS_MIN_S) return false;
    uint32_t need = dur_s ? dur_s / 2 : PLAYS_ENOUGH_S;
    if (need > PLAYS_ENOUGH_S) need = PLAYS_ENOUGH_S;
    if (w->heard_ms < (int64_t)need * 1000) return false;
    w->counted = true;
    return true;
}

/* ------------------------------------------------------------ one line */
static void field(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (; *in && o + 1 < cap; in++) out[o++] = (*in == '\t' || *in == '\r' || *in == '\n') ? ' ' : *in;
    out[o] = 0;
}

int plays_format_line(const play_t *p, char *out, int cap)
{
    static char f[6][PL_LOC_LEN];                            /* only under the lock, or in the tests */
    field(p->e.loc, f[0], sizeof(f[0]));
    field(p->e.title, f[1], sizeof(p->e.title));
    field(p->e.artist, f[2], sizeof(p->e.artist));
    field(p->e.album, f[3], sizeof(p->e.album));
    field(p->e.mime, f[4], sizeof(p->e.mime));
    field(p->e.art, f[5], sizeof(p->e.art));
    return snprintf(out, cap, "%lu\t%s\t%s\t%s\t%s\t%s\t%lu\t%s\t%s\n", (unsigned long)p->count, p->last, f[0], f[1],
                    f[2], f[3], (unsigned long)p->e.dur_s, f[4], f[5]);
}

bool plays_parse_line(const char *line, play_t *p)
{
    memset(p, 0, sizeof(*p));
    char num[2][16] = { "", "" };
    char *f[9] = { num[0], p->last, p->e.loc, p->e.title, p->e.artist, p->e.album, num[1], p->e.mime, p->e.art };
    size_t cap[9] = { sizeof(num[0]), sizeof(p->last), sizeof(p->e.loc), sizeof(p->e.title), sizeof(p->e.artist),
                      sizeof(p->e.album), sizeof(num[1]), sizeof(p->e.mime), sizeof(p->e.art) };
    int k = 0;
    size_t o = 0;
    for (const char *c = line; *c && *c != '\n' && *c != '\r'; c++) {
        if (*c == '\t') { if (++k >= 9) break; o = 0; continue; }
        if (o + 1 < cap[k]) { f[k][o++] = *c; f[k][o] = 0; }
    }
    p->count = (uint32_t)strtoul(num[0], NULL, 10);
    p->e.dur_s = (uint32_t)strtoul(num[1], NULL, 10);
    return p->count > 0 && p->e.loc[0] != 0;
}

/* Which album a track belongs to: its folder on the card or drive; on a music server, the album's name
 * (a server's addresses don't show its folders). "" if it can't be told. */
void plays_album_key(const pl_entry_t *e, char *out, int cap)
{
    out[0] = 0;
    if (cap < 8) return;
    if (e->loc[0] == '/') {
        const char *sl = strrchr(e->loc, '/');
        int n = (int)(sl - e->loc);
        if (n <= 0 || n >= cap) return;
        memcpy(out, e->loc, n);
        out[n] = 0;
        return;
    }
    if (!e->album[0]) return;
    int o = snprintf(out, cap, "net:");
    for (const char *c = e->album; *c && o + 1 < cap; c++) out[o++] = (char)tolower((unsigned char)*c);
    out[o] = 0;
}

/* ------------------------------------------------------------ the file */
static void load_locked(void)
{
    s_n = 0;
    if (!s_list || !s_path[0]) return;
    FILE *f = fopen(s_path, "r");
    if (!f) return;
    char *line = BIG_ALLOC(2048);
    play_t *tp = BIG_ALLOC(sizeof(play_t));
    while (line && tp && fgets(line, 2048, f)) {
        if (line[0] == '#' || !plays_parse_line(line, tp)) continue;
        if (s_n < PLAYS_MAX) s_list[s_n++] = *tp;
    }
    free(line);
    free(tp);
    fclose(f);
}

static bool save_locked(void)
{
    char tmp[72], bak[72];
    snprintf(tmp, sizeof(tmp), "%s.tmp", s_path);
    snprintf(bak, sizeof(bak), "%s.bak", s_path);
    char *line = BIG_ALLOC(2048);
    FILE *f = line ? fopen(tmp, "w") : NULL;
    if (!f) { free(line); return false; }
    bool ok = fputs("# Most played: plays, last heard, location, title, artist, album, seconds, format, cover "
                    "(tab-separated)\n", f) >= 0;
    for (int i = 0; ok && i < s_n; i++) {
        int n = plays_format_line(&s_list[i], line, 2048);
        ok = n > 0 && n < 2048 && fputs(line, f) >= 0;
    }
    free(line);
    ok = (fclose(f) == 0) && ok;
    if (!ok) { remove(tmp); return false; }
    struct stat st;
    bool had = stat(s_path, &st) == 0;
    if (had) { remove(bak); if (rename(s_path, bak) != 0) { remove(tmp); return false; } }
    if (rename(tmp, s_path) != 0) { if (had) rename(bak, s_path); remove(tmp); return false; }
    if (had) remove(bak);
    return true;
}

/* more played first; then heard more recently; then counted later */
static int more_first(const play_t *a, int ia, const play_t *b, int ib)
{
    if (a->count != b->count) return a->count > b->count ? -1 : 1;
    int c = strcmp(b->last, a->last);
    if (c) return c;
    return ib - ia;
}

static const play_t *s_sort_base;
static int cmp_idx(const void *x, const void *y)
{
    int ia = *(const int *)x, ib = *(const int *)y;
    return more_first(&s_sort_base[ia], ia, &s_sort_base[ib], ib);
}

/* indices of s_list, most played first (under the lock); caller frees */
static int *ranked_locked(void)
{
    int *ix = BIG_ALLOC(sizeof(int) * (s_n ? s_n : 1));
    if (!ix) return NULL;
    for (int i = 0; i < s_n; i++) ix[i] = i;
    s_sort_base = s_list;
    qsort(ix, s_n, sizeof(int), cmp_idx);
    return ix;
}

/* ------------------------------------------------------------ public */
void plays_init(const char *path)
{
#ifdef ESP_PLATFORM
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
#endif
    LOCK();
    strncpy(s_path, path, sizeof(s_path) - 1);
    if (!s_list) s_list = BIG_ALLOC(sizeof(play_t) * PLAYS_MAX);
    load_locked();
    s_ver++;
    UNLOCK();
}

void plays_reload(void)
{
    LOCK();
    load_locked();
    s_ver++;
    UNLOCK();
}

bool plays_add(const pl_entry_t *e)
{
    if (!e || !e->loc[0] || !s_list) return false;
    LOCK();
    int at = -1;
    for (int i = 0; i < s_n; i++)
        if (!strcmp(s_list[i].e.loc, e->loc)) { at = i; break; }
    if (at < 0) {
        if (s_n == PLAYS_MAX) {                              /* full: the least played, longest unheard, goes */
            int worst = 0;
            for (int i = 1; i < s_n; i++)
                if (more_first(&s_list[i], i, &s_list[worst], worst) > 0) worst = i;
            memmove(&s_list[worst], &s_list[worst + 1], sizeof(play_t) * (s_n - worst - 1));
            s_n--;
        }
        at = s_n++;
        memset(&s_list[at], 0, sizeof(play_t));
    }
    play_t *p = &s_list[at];
    uint32_t count = p->count + 1;
    p->e = *e;                                               /* the latest names and cover */
    p->count = count;
    p->last[0] = 0;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (tm.tm_year + 1900 >= 2024) strftime(p->last, sizeof(p->last), "%Y-%m-%d %H:%M", &tm);
    bool ok = save_locked();
    s_ver++;
    UNLOCK();
    return ok;
}

int plays_top(play_t *out, int cap)
{
    LOCK();
    int *ix = ranked_locked();
    int n = 0;
    for (; ix && n < cap && n < s_n; n++) out[n] = s_list[ix[n]];
    free(ix);
    UNLOCK();
    return n;
}

bool plays_get_top(int idx, play_t *out)
{
    if (idx < 0) return false;
    LOCK();
    int *ix = ranked_locked();
    bool ok = ix && idx < s_n;
    if (ok) *out = s_list[ix[idx]];
    free(ix);
    UNLOCK();
    return ok;
}

int plays_top_albums(play_album_t *out, int cap)
{
    if (cap <= 0) return 0;
    LOCK();
    int n = 0;
    char (*keys)[PL_LOC_LEN] = BIG_ALLOC((size_t)PL_LOC_LEN * (s_n ? s_n : 1));
    int *grp = BIG_ALLOC(sizeof(int) * (s_n ? s_n : 1));       /* track -> album, -1 none */
    play_album_t *al = BIG_ALLOC(sizeof(play_album_t) * (s_n ? s_n : 1));
    int *first = BIG_ALLOC(sizeof(int) * (s_n ? s_n : 1));     /* album -> its first track */
    if (keys && grp && al && first) {
        int na = 0;
        for (int i = 0; i < s_n; i++) {
            plays_album_key(&s_list[i].e, keys[i], PL_LOC_LEN);
            grp[i] = -1;
            if (!keys[i][0]) continue;
            int g = -1;
            for (int a = 0; a < na; a++)
                if (!strcmp(keys[first[a]], keys[i])) { g = a; break; }
            if (g < 0) {
                g = na++;
                first[g] = i;
                memset(&al[g], 0, sizeof(al[g]));
                strncpy(al[g].artist, s_list[i].e.artist, sizeof(al[g].artist) - 1);
                strncpy(al[g].album, s_list[i].e.album, sizeof(al[g].album) - 1);
                strncpy(al[g].loc, s_list[i].e.loc, sizeof(al[g].loc) - 1);
                if (!al[g].album[0] && s_list[i].e.loc[0] == '/') {   /* untagged: the folder's name */
                    const char *b = strrchr(keys[i], '/');
                    strncpy(al[g].album, b ? b + 1 : keys[i], sizeof(al[g].album) - 1);
                }
            } else if (strcasecmp(al[g].artist, s_list[i].e.artist) != 0 && s_list[i].e.artist[0]) {
                if (al[g].artist[0]) strcpy(al[g].artist, "Various Artists");
                else strncpy(al[g].artist, s_list[i].e.artist, sizeof(al[g].artist) - 1);
            }
            grp[i] = g;
            al[g].count += s_list[i].count;
            if (strcmp(s_list[i].last, al[g].last) > 0) strcpy(al[g].last, s_list[i].last);
        }
        /* pick the top `cap`, most played first (then most recent, then first counted) */
        bool *used = BIG_ALLOC(na ? na : 1);
        if (used) {
            memset(used, 0, na ? na : 1);
            for (; n < cap && n < na; n++) {
                int best = -1;
                for (int a = 0; a < na; a++) {
                    if (used[a]) continue;
                    if (best < 0 || al[a].count > al[best].count ||
                        (al[a].count == al[best].count && strcmp(al[a].last, al[best].last) > 0)) best = a;
                }
                used[best] = true;
                out[n] = al[best];
            }
            free(used);
        }
    }
    free(keys);
    free(grp);
    free(al);
    free(first);
    UNLOCK();
    return n;
}

bool plays_clear(void)
{
    LOCK();
    s_n = 0;
    bool ok = save_locked();
    s_ver++;
    UNLOCK();
    return ok;
}

int plays_count(void)
{
    LOCK();
    int n = s_n;
    UNLOCK();
    return n;
}

uint32_t plays_version(void) { return s_ver; }
