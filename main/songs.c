/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "songs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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
#include "esp_attr.h"
#else
#define EXT_RAM_BSS_ATTR
#define LOCK()
#define UNLOCK()
#define BIG_ALLOC(n) malloc(n)
#endif

static char s_path[64];
static song_t *s_list;                   /* oldest first, as in the file */
static int s_n;
static volatile uint32_t s_ver;

/* ------------------------------------------------------------ one line */
static void field(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (; *in && o + 1 < cap; in++) out[o++] = (*in == '\t' || *in == '\r' || *in == '\n') ? ' ' : *in;
    out[o] = 0;
}

int songs_format_line(const song_t *s, char *out, int cap)
{
    char a[sizeof(s->station)], b[sizeof(s->artist)], c[sizeof(s->title)], d[sizeof(s->album)], e[sizeof(s->cover)];
    field(s->station, a, sizeof(a));
    field(s->artist, b, sizeof(b));
    field(s->title, c, sizeof(c));
    field(s->album, d, sizeof(d));
    field(s->cover, e, sizeof(e));
    return snprintf(out, cap, "%s\t%s\t%s\t%s\t%s\t%s\n", s->when, a, b, c, d, e);
}

bool songs_parse_line(const char *line, song_t *s)
{
    memset(s, 0, sizeof(*s));
    char *f[6] = { s->when, s->station, s->artist, s->title, s->album, s->cover };
    size_t cap[6] = { sizeof(s->when), sizeof(s->station), sizeof(s->artist), sizeof(s->title), sizeof(s->album),
                      sizeof(s->cover) };
    int k = 0;
    size_t o = 0;
    for (const char *p = line; *p && *p != '\n' && *p != '\r'; p++) {
        if (*p == '\t') { if (++k >= 6) break; o = 0; continue; }
        if (o + 1 < cap[k]) { f[k][o++] = *p; f[k][o] = 0; }
    }
    return s->title[0] != 0;
}

/* ------------------------------------------------------------ the file */
static void load_locked(void)
{
    s_n = 0;
    if (!s_list || !s_path[0]) return;
    FILE *f = fopen(s_path, "r");
    if (!f) return;
    char line[800];
    static song_t *tmp_p;                        /* PSRAM: a song is 700 bytes */
    if (!tmp_p) tmp_p = BIG_ALLOC(sizeof(song_t));
    if (!tmp_p) { fclose(f); return; }
    song_t *tp = tmp_p;
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || !songs_parse_line(line, tp)) continue;
        if (s_n == SONGS_MAX) { memmove(s_list, s_list + 1, sizeof(song_t) * (SONGS_MAX - 1)); s_n--; }  /* keep the newest */
        s_list[s_n++] = *tp;
    }
    fclose(f);
}

static bool save_locked(void)
{
    char tmp[72], bak[72];
    snprintf(tmp, sizeof(tmp), "%s.tmp", s_path);
    snprintf(bak, sizeof(bak), "%s.bak", s_path);
    FILE *f = fopen(tmp, "w");
    if (!f) return false;
    bool ok = fputs("# Songs saved from the radio: when, station, artist, title, album, cover (tab-separated)\n", f) >= 0;
    char line[800];
    for (int i = 0; ok && i < s_n; i++) {
        int n = songs_format_line(&s_list[i], line, sizeof(line));
        ok = n > 0 && fputs(line, f) >= 0;
    }
    ok = (fclose(f) == 0) && ok;
    if (!ok) { remove(tmp); return false; }
    struct stat st;
    bool had = stat(s_path, &st) == 0;
    if (had) { remove(bak); if (rename(s_path, bak) != 0) { remove(tmp); return false; } }
    if (rename(tmp, s_path) != 0) { if (had) rename(bak, s_path); remove(tmp); return false; }
    if (had) remove(bak);
    return true;
}

static int find_locked(const char *artist, const char *title)
{
    for (int i = s_n - 1; i >= 0; i--)
        if (!strcasecmp(s_list[i].title, title) && !strcasecmp(s_list[i].artist, artist ? artist : "")) return i;
    return -1;
}

/* ------------------------------------------------------------ public */
void songs_init(const char *path)
{
#ifdef ESP_PLATFORM
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
#endif
    LOCK();
    strncpy(s_path, path, sizeof(s_path) - 1);
    if (!s_list) s_list = BIG_ALLOC(sizeof(song_t) * SONGS_MAX);
    load_locked();
    s_ver++;
    UNLOCK();
}

void songs_reload(void)
{
    LOCK();
    load_locked();
    s_ver++;
    UNLOCK();
}

bool songs_has(const char *artist, const char *title)
{
    if (!title || !title[0]) return false;
    LOCK();
    bool has = find_locked(artist, title) >= 0;
    UNLOCK();
    return has;
}

static void clean(song_t *s)
{
    char *f[5] = { s->station, s->artist, s->title, s->album, s->cover };
    for (int i = 0; i < 5; i++) for (char *p = f[i]; *p; p++) if (*p == '\t' || *p == '\r' || *p == '\n') *p = ' ';
}

bool songs_toggle(const song_t *in, bool *saved)
{
    if (!s_list || !in->title[0]) return false;
    static song_t *cp;                           /* under the lock; PSRAM */
    LOCK();
    if (!cp) cp = BIG_ALLOC(sizeof(song_t));
    if (!cp) { UNLOCK(); return false; }
    *cp = *in;
    clean(cp);
    const song_t *s = cp;
    int at = find_locked(s->artist, s->title);
    if (at >= 0) {
        memmove(s_list + at, s_list + at + 1, sizeof(song_t) * (s_n - at - 1));
        s_n--;
    } else {
        if (s_n == SONGS_MAX) { memmove(s_list, s_list + 1, sizeof(song_t) * (SONGS_MAX - 1)); s_n--; }
        s_list[s_n] = *s;
        if (!s_list[s_n].when[0]) {
            time_t now = time(NULL);
            struct tm tm;
            localtime_r(&now, &tm);
            if (tm.tm_year + 1900 >= 2024) strftime(s_list[s_n].when, sizeof(s_list[s_n].when), "%Y-%m-%d %H:%M", &tm);
        }
        s_n++;
    }
    bool ok = save_locked();
    if (!ok) load_locked();                      /* put the list back as the card has it */
    s_ver++;
    if (saved) *saved = (at < 0);
    UNLOCK();
    return ok;
}

int songs_load(song_t *out, int cap)
{
    LOCK();
    int n = 0;
    for (int i = s_n - 1; i >= 0 && n < cap; i--) out[n++] = s_list[i];
    UNLOCK();
    return n;
}

bool songs_remove(int idx)
{
    LOCK();
    bool ok = false;
    int at = s_n - 1 - idx;
    if (idx >= 0 && at >= 0) {
        memmove(s_list + at, s_list + at + 1, sizeof(song_t) * (s_n - at - 1));
        s_n--;
        ok = save_locked();
        if (!ok) load_locked();
        s_ver++;
    }
    UNLOCK();
    return ok;
}

int songs_count(void) { return s_n; }
uint32_t songs_version(void) { return s_ver; }
