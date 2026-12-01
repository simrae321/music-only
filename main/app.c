/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Music Only: the core, with no screen.
 *
 * Until step 46 this firmware ran the 7B's whole touchscreen program (main.c) into a display nobody
 * saw. Now the 7B version is frozen in its own folder, and this file does only what the box needs
 * without a screen; the web page (webui.c) is the way in:
 *   - start-up: storage, the network, the clock, USB and the DAC, the player, the web remote,
 *     the album index, the bit-perfect check, the health line;
 *   - the settings kept in NVS: volume, mute, shuffle, repeat / Play on (same keys as before, so a
 *     box updated from main.c keeps them);
 *   - the web remote's hooks (webui.h): volume, play modes, the sleep timer, favourites, songs saved
 *     from the radio, playing a playlist;
 *   - resume after power-on: what was playing, and where (/sdcard/.resume, as before);
 *   - the cover for the web page: tells art.c what's playing;
 *   - room correction's settings (eq.c), loaded at start-up and saved after a change.
 *
 * Two small tasks:
 *   "jobs"  (PSRAM stack): the slow file work - resume, playlists, songs - one at a time, in order;
 *   "core"  (internal-RAM stack, as NVS writes need): every 250 ms it watches what's playing (the
 *           cover, saving the place for resume), the sleep timer, and saves settings after a change.
 */

#include "esp_attr.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include <time.h>
#include "board.h"

#include "usb_core.h"
#include "usb_audio.h"
#include "out.h"                   /* USB or I2S (step 51) */
#include "storage.h"
#include "meta.h"
#include "dec.h"
#include "player.h"
#include "art.h"
#include "net.h"
#include "radio.h"
#include "upnp.h"
#include "netfile.h"
#include "playlist.h"
#include "webui.h"
#include "verify.h"
#include "albums.h"
#include "health.h"
#include "usb_mic.h"
#include "measure.h"
#include "tree.h"
#include "songs.h"
#include "plays.h"
#include "esp_app_desc.h"
#include "eq.h"
#include "norm.h"
#include "xfeed.h"

static const char *TAG = "media";

#define MAX_ENTRIES   1000            /* tracks per folder */
#define PATH_MAX_LEN  512
#define ART_SIZE      500             /* the cover is shrunk to fit this square (as on the 7B) */

/* ------------------------------------------------------------ messages */
/* For storage.c and usb_audio.c, and the web remote's notices: there's no screen, so the monitor. */
static void app_log(const char *fmt, ...)
{
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    ESP_LOGI(TAG, "%s", line);
}

/* ------------------------------------------------------------ settings (NVS "media", the keys main.c used) */
static int32_t s_vol;                    /* volume, 1/256 dB (0 = full) */
static bool s_vol_saved, s_mute;         /* s_vol_saved: set from here (else the DAC keeps its own) */
static uint8_t s_shuffle_on, s_repeat_mode;
static volatile int64_t s_save_at_us;    /* save the settings at this time (0: nothing to save) */

static void settings_load(void)
{
    nvs_handle_t h;
    if (nvs_open("media", NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v;
    int32_t vol;
    if (nvs_get_i32(h, "vol", &vol) == ESP_OK && vol <= 0 && vol >= -200 * 256) { s_vol = vol; s_vol_saved = true; }
    if (nvs_get_u8(h, "mute", &v) == ESP_OK) s_mute = v != 0;
    if (nvs_get_u8(h, "shuffle", &v) == ESP_OK) s_shuffle_on = v ? 1 : 0;
    if (nvs_get_u8(h, "repeat", &v) == ESP_OK && v <= PL_PLAY_ON) s_repeat_mode = v;
    nvs_close(h);
}

static void settings_save(void)          /* the core task only: NVS wants an internal-RAM stack */
{
    nvs_handle_t h;
    if (nvs_open("media", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "shuffle", s_shuffle_on);
    nvs_set_u8(h, "repeat", s_repeat_mode);
    if (s_vol_saved) {
        nvs_set_i32(h, "vol", s_vol);
        nvs_set_u8(h, "mute", s_mute ? 1 : 0);
    }
    nvs_commit(h);
    nvs_close(h);
}

static void save_later(void)             /* a moment after the last change, so a slider doesn't wear the flash */
{
    s_save_at_us = esp_timer_get_time() + 2000000;
}

/* ------------------------------------------------------------ folders */
static bool playable(const char *name)
{
    return strrchr(name, '.') && fmt_from_name(name) != FMT_UNKNOWN;
}

typedef struct { char name[256]; } track_name_t;

static int name_cmp(const void *a, const void *b)
{
    return strcasecmp(((const track_name_t *)a)->name, ((const track_name_t *)b)->name);
}

/* The tracks in a folder, A-Z (as the 7B's list and the web page order them). */
static int list_tracks(const char *path, track_name_t *out, int cap)
{
    DIR *d = opendir(path);
    if (!d) return -1;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < cap) {
        const char *nm = de->d_name;
        if (nm[0] == '.' || de->d_type == DT_DIR || !playable(nm)) continue;
        strlcpy(out[n++].name, nm, sizeof(out[0].name));
    }
    closedir(d);
    qsort(out, n, sizeof(out[0]), name_cmp);
    return n;
}

/* ------------------------------------------------------------ jobs (the jobs task, one at a time) */
typedef enum {
    JOB_RESUME_SAVE,     /* note what's playing and where, for after power-off */
    JOB_RESUME_LOAD,     /* the card (or drive) appeared: set up the last track again */
    JOB_PL_RELOAD,       /* the SD card changed: re-read Favourites and the saved songs */
    JOB_FAV_TOGGLE,      /* the pending track in or out of Favourites */
    JOB_SONG_TOGGLE,     /* the pending radio song in or out of the saved list */
    JOB_PL_PLAY,         /* play playlist `name` from entry idx (the web remote) */
    JOB_PLAY_COUNT,      /* the pending track has earned a play (step 59) */
    JOB_MOST_PLAY,       /* play the most played tracks from entry idx (the web remote, step 59) */
} job_kind_t;
typedef struct {
    job_kind_t kind;
    int idx;
    char name[PL_NAME_LEN];
} job_t;
static QueueHandle_t s_job_q;

static void job_post(job_kind_t kind, const char *name, int idx)
{
    job_t j;
    memset(&j, 0, sizeof(j));
    j.kind = kind;
    j.idx = idx;
    if (name) strlcpy(j.name, name, sizeof(j.name));
    if (!s_job_q || xQueueSend(s_job_q, &j, 0) != pdTRUE) ESP_LOGW(TAG, "busy, request dropped");
}

/* ------------------------------------------------------------ resume after power-on: what's playing */
typedef enum { RES_NONE, RES_FOLDER, RES_PLAYLIST, RES_RADIO, RES_TREE } res_kind_t;
typedef struct {
    res_kind_t kind;
    char list[PATH_MAX_LEN + 16];        /* the folder, or the playlist's name */
} res_ctx_t;
static res_ctx_t *s_res;                 /* PSRAM */
static SemaphoreHandle_t s_res_lock;

static void res_set(res_kind_t kind, const char *list)
{
    if (!s_res) return;
    xSemaphoreTake(s_res_lock, portMAX_DELAY);
    s_res->kind = kind;
    strlcpy(s_res->list, list ? list : "", sizeof(s_res->list));
    xSemaphoreGive(s_res_lock);
}

/* ------------------------------------------------------------ playlists: the track being added */
static pl_entry_t *s_pend;               /* PSRAM; the track the heart adds or removes */
static song_t *s_song_pend;              /* PSRAM; the radio song likewise */
static SemaphoreHandle_t s_pend_lock;

static void pend_get(pl_entry_t *out)
{
    xSemaphoreTake(s_pend_lock, portMAX_DELAY);
    *out = *s_pend;
    xSemaphoreGive(s_pend_lock);
}

/* The song the radio is playing, when the station says what it is. */
static bool radio_song_now(const pl_state_t *st, song_t *out)
{
    if (!st->is_radio || !st->title[0] || !strcmp(st->title, st->station)) return false;
    memset(out, 0, sizeof(*out));
    strlcpy(out->station, st->station, sizeof(out->station));
    strlcpy(out->artist, st->artist, sizeof(out->artist));
    strlcpy(out->title, st->title, sizeof(out->title));
    strlcpy(out->album, st->album, sizeof(out->album));
    strlcpy(out->cover, st->cover_url, sizeof(out->cover));
    return true;
}

static const char *mime_of_ext(const char *path)
{
    const char *d = strrchr(path, '.');
    if (!d) return "";
    return !strcasecmp(d, ".flac") ? "audio/flac" : !strcasecmp(d, ".mp3") ? "audio/mpeg" :
           !strcasecmp(d, ".m4a") ? "audio/mp4" : !strcasecmp(d, ".aac") ? "audio/aac" :
           !strcasecmp(d, ".wav") ? "audio/wav" : !strcasecmp(d, ".ogg") ? "audio/ogg" : "";
}

/* A playlist entry for a track path (SD, USB or /net/...) and its tags. False for radio / nothing. */
static bool entry_for(const char *path, const char *title, const char *artist, const char *album, uint32_t dur,
                      pl_entry_t *e)
{
    memset(e, 0, sizeof(*e));
    if (!path || !path[0] || !strncmp(path, "radio://", 8)) return false;
    if (netfile_is(path)) {
        netfile_track_t *nt = heap_caps_malloc(sizeof(*nt), MALLOC_CAP_SPIRAM);
        if (!nt) return false;
        bool ok = netfile_lookup(path, nt);
        if (ok) {
            strlcpy(e->loc, nt->url, sizeof(e->loc));
            strlcpy(e->art, nt->art, sizeof(e->art));
            strlcpy(e->mime, mime_of_ext(path), sizeof(e->mime));
            strlcpy(e->title, title && title[0] ? title : nt->title, sizeof(e->title));
            strlcpy(e->artist, artist && artist[0] ? artist : nt->artist, sizeof(e->artist));
            strlcpy(e->album, album && album[0] ? album : nt->album, sizeof(e->album));
            e->dur_s = dur ? dur : nt->dur_s;
        }
        free(nt);
        return ok && e->loc[0] != 0;
    }
    strlcpy(e->loc, path, sizeof(e->loc));
    if (title && title[0]) strlcpy(e->title, title, sizeof(e->title));
    else {
        const char *b = strrchr(path, '/');
        strlcpy(e->title, b ? b + 1 : path, sizeof(e->title));
        char *dot = strrchr(e->title, '.');
        if (dot && dot != e->title) *dot = 0;
    }
    if (artist) strlcpy(e->artist, artist, sizeof(e->artist));
    if (album) strlcpy(e->album, album, sizeof(e->album));
    e->dur_s = dur;
    return true;
}

/* The player's names for playlist entries (network tracks get their /net paths here).
 * Returns how many; *start = the one for entry `want`. */
static int pl_names(const pl_entry_t *e, int ne, int want, char (*names)[256], const char **ptrs, int *start)
{
    upnp_item_t *it = heap_caps_malloc(sizeof(upnp_item_t), MALLOC_CAP_SPIRAM);
    if (!it) return 0;
    int n = 0;
    *start = 0;
    for (int i = 0; i < ne; i++) {
        if (!strncasecmp(e[i].loc, "http", 4)) {
            memset(it, 0, sizeof(*it));
            strlcpy(it->url, e[i].loc, sizeof(it->url));
            strlcpy(it->mime, e[i].mime, sizeof(it->mime));
            strlcpy(it->title, e[i].title, sizeof(it->title));
            strlcpy(it->artist, e[i].artist, sizeof(it->artist));
            strlcpy(it->album, e[i].album, sizeof(it->album));
            strlcpy(it->art, e[i].art, sizeof(it->art));
            it->dur_s = e[i].dur_s;
            if (!netfile_add(it, names[n], 256)) continue;
        } else {
            if (strlen(e[i].loc) >= 256) continue;              /* too long for the player's list */
            strlcpy(names[n], e[i].loc, 256);
        }
        if (i == want) *start = n;
        ptrs[n] = names[n];
        n++;
    }
    free(it);
    return n;
}

static bool pl_need_card(void)
{
    if (storage_mounted(SRC_SD)) return true;
    app_log("Playlists are kept on the SD card - insert one");
    return false;
}

/* Play playlist `name` from entry idx (the web remote). */
static void pl_play_named(const char *name, int idx)
{
    if (!pl_need_card()) return;
    pl_entry_t *e = heap_caps_malloc(sizeof(pl_entry_t) * PL_MAX_ENTRIES, MALLOC_CAP_SPIRAM);
    char (*nm)[256] = heap_caps_malloc((size_t)PL_MAX_ENTRIES * 256, MALLOC_CAP_SPIRAM);
    const char **ptrs = heap_caps_malloc(sizeof(char *) * PL_MAX_ENTRIES, MALLOC_CAP_SPIRAM);
    int ne = (e && nm && ptrs) ? playlist_load(name, e, PL_MAX_ENTRIES) : 0;
    int start = 0;
    int n = ne > 0 ? pl_names(e, ne, (idx >= 0 && idx < ne) ? idx : 0, nm, ptrs, &start) : 0;
    if (n > 0) { player_play_list("", ptrs, n, start); res_set(RES_PLAYLIST, name); }
    else app_log("Nothing in this playlist can be played");
    free(e);
    free(nm);
    free(ptrs);
}

/* ------------------------------------------------------------ most played (step 59) */
typedef struct { char path[640], title[128], artist[128], album[128]; uint32_t dur_s; } count_pend_t;
static count_pend_t *s_count_pend;       /* PSRAM; the track that has just earned a play */

static void play_count(void)
{
    EXT_RAM_BSS_ATTR static count_pend_t c;
    EXT_RAM_BSS_ATTR static pl_entry_t e;
    xSemaphoreTake(s_pend_lock, portMAX_DELAY);
    c = *s_count_pend;
    xSemaphoreGive(s_pend_lock);
    if (!storage_mounted(SRC_SD)) return;                    /* the counts live on the card */
    if (!entry_for(c.path, c.title, c.artist, c.album, c.dur_s, &e)) return;
    if (plays_add(&e)) ESP_LOGI(TAG, "played: %s", e.title);
    else ESP_LOGW(TAG, "couldn't save the play count to the SD card");
}

/* Play the most played tracks, in that order, from entry idx (the web remote). */
static void most_play(int idx)
{
    play_t *t = heap_caps_malloc(sizeof(play_t) * PLAYS_TOP, MALLOC_CAP_SPIRAM);
    pl_entry_t *e = heap_caps_malloc(sizeof(pl_entry_t) * PLAYS_TOP, MALLOC_CAP_SPIRAM);
    char (*nm)[256] = heap_caps_malloc((size_t)PLAYS_TOP * 256, MALLOC_CAP_SPIRAM);
    const char **ptrs = heap_caps_malloc(sizeof(char *) * PLAYS_TOP, MALLOC_CAP_SPIRAM);
    int ne = (t && e && nm && ptrs) ? plays_top(t, PLAYS_TOP) : 0;
    for (int i = 0; i < ne; i++) e[i] = t[i].e;
    int start = 0;
    int n = ne > 0 ? pl_names(e, ne, (idx >= 0 && idx < ne) ? idx : 0, nm, ptrs, &start) : 0;
    if (n > 0) { player_play_list("", ptrs, n, start); res_set(RES_NONE, NULL); }
    else app_log("Nothing in Most played can be played");
    free(t);
    free(e);
    free(nm);
    free(ptrs);
}

bool webui_host_play_most(int idx)
{
    job_post(JOB_MOST_PLAY, NULL, idx);
    return true;
}

static void fav_toggle(void)
{
    if (!pl_need_card()) return;
    EXT_RAM_BSS_ATTR static pl_entry_t e;
    pend_get(&e);
    if (!e.loc[0]) return;
    if (playlist_fav_has(e.loc)) {
        app_log(playlist_remove_loc(PL_FAVOURITES, e.loc) ? "Removed from Favourites" : "Couldn't save to the SD card");
        return;
    }
    switch (playlist_add(PL_FAVOURITES, &e)) {
    case PL_OK:      app_log("Added to Favourites"); break;
    case PL_ALREADY: app_log("It's already in Favourites"); break;
    case PL_FULL:    app_log("Favourites is full (%d tracks)", PL_MAX_ENTRIES); break;
    default:         app_log("Couldn't save to the SD card"); break;
    }
}

static void song_toggle(void)
{
    EXT_RAM_BSS_ATTR static song_t sg;
    xSemaphoreTake(s_pend_lock, portMAX_DELAY);
    sg = *s_song_pend;
    xSemaphoreGive(s_pend_lock);
    if (!pl_need_card()) return;
    bool saved = false;
    if (!songs_toggle(&sg, &saved)) { app_log("Couldn't save to the SD card"); return; }
    app_log(saved ? "%s saved to the songs from the radio" : "%s taken off the songs from the radio", sg.title);
}

/* ------------------------------------------------------------ resume: saving and setting up (jobs task) */
#define RESUME_FILE "/sdcard/.resume"
static bool s_res_loaded;                  /* set up once per power-on */

static void res_save(void)
{
    if (!s_res || !storage_mounted(SRC_SD)) return;
    char *path = heap_caps_malloc(700, MALLOC_CAP_SPIRAM);
    res_ctx_t *ctx = heap_caps_malloc(sizeof(res_ctx_t), MALLOC_CAP_SPIRAM);
    if (!path || !ctx) { free(path); free(ctx); return; }
    uint32_t pos = 0;
    pl_status_t st;
    int idx = -1;
    player_get_position(path, 700, &pos, &st, &idx);
    xSemaphoreTake(s_res_lock, portMAX_DELAY);
    *ctx = *s_res;
    xSemaphoreGive(s_res_lock);
    if (st != PL_STOPPED && path[0] && ctx->kind == RES_NONE) remove(RESUME_FILE);   /* network: can't resume */
    if (st != PL_STOPPED && path[0] && ctx->kind != RES_NONE) {
        if (ctx->kind == RES_RADIO) {                            /* stations are found again by name */
            radio_channel_t rc;
            if (!strncmp(path, "radio://", 8) && radio_channel_get(atoi(path + 8), &rc)) strlcpy(ctx->list, rc.name, sizeof(ctx->list));
            else ctx->kind = RES_NONE;
            pos = 0;
        }
        FILE *f = ctx->kind != RES_NONE ? fopen(RESUME_FILE ".new", "w") : NULL;
        if (f) {
            static const char *const kinds[] = { "none", "folder", "playlist", "radio", "tree" };
            bool ok = fprintf(f, "kind=%s\nlist=%s\nindex=%d\ntrack=%s\npos=%u\n", kinds[ctx->kind], ctx->list, idx,
                              path, (unsigned)pos) > 0;
            if (fclose(f) != 0) ok = false;
            if (ok) { remove(RESUME_FILE); rename(RESUME_FILE ".new", RESUME_FILE); }
            else remove(RESUME_FILE ".new");
        }
    }
    free(path);
    free(ctx);
}

static void res_load(void)
{
    if (s_res_loaded || !storage_mounted(SRC_SD)) return;
    pl_state_t *st = heap_caps_malloc(sizeof(pl_state_t), MALLOC_CAP_SPIRAM);
    if (!st) return;
    player_get_state(st);
    bool busy = st->status != PL_STOPPED || st->resume_title[0];
    free(st);
    if (busy) { s_res_loaded = true; return; }                  /* something's already going */

    FILE *f = fopen(RESUME_FILE, "r");
    if (!f) { s_res_loaded = true; return; }
    EXT_RAM_BSS_ATTR static char kind[16], list[PATH_MAX_LEN + 16], track[700], line[760];
    int idx = -1;
    uint32_t pos = 0;
    kind[0] = list[0] = track[0] = 0;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "kind=", 5)) strlcpy(kind, line + 5, sizeof(kind));
        else if (!strncmp(line, "list=", 5)) strlcpy(list, line + 5, sizeof(list));
        else if (!strncmp(line, "track=", 6)) strlcpy(track, line + 6, sizeof(track));
        else if (!strncmp(line, "index=", 6)) idx = atoi(line + 6);
        else if (!strncmp(line, "pos=", 4)) pos = (uint32_t)strtoul(line + 4, NULL, 10);
    }
    fclose(f);

    if (!strcmp(kind, "folder")) {
        if (!strncmp(list, "/usb", 4) && !storage_mounted(SRC_USB)) return;   /* try again when the drive appears */
        s_res_loaded = true;
        track_name_t *items = heap_caps_calloc(MAX_ENTRIES, sizeof(track_name_t), MALLOC_CAP_SPIRAM);
        const char **names = heap_caps_malloc(sizeof(char *) * MAX_ENTRIES, MALLOC_CAP_SPIRAM);
        int n = (items && names) ? list_tracks(list, items, MAX_ENTRIES) : -1, start = -1;
        const char *base = strrchr(track, '/');
        base = base ? base + 1 : track;
        for (int i = 0; i < n; i++) {
            if (!strcmp(items[i].name, base) && (start < 0 || i == idx)) start = i;
            names[i] = items[i].name;
        }
        if (start >= 0) {
            EXT_RAM_BSS_ATTR static flac_meta_t m;
            const char *why;
            const char *title = (meta_read(track, &m, &why) && m.title[0]) ? m.title : base;
            player_set_origin(PL_FROM_ALBUM);           /* Play on carries on after a resumed folder */
            player_prepare_list(list, names, n, start, pos, title);
            res_set(RES_FOLDER, list);
            ESP_LOGI(TAG, "ready to resume %s at %u s", track, (unsigned)(pos / 1000));
        }
        free(items);
        free(names);
    } else if (!strcmp(kind, "tree")) {                         /* every track under a folder (an artist) */
        if (!strncmp(list, "/usb", 4) && !storage_mounted(SRC_USB)) return;
        s_res_loaded = true;
        char (*paths)[TREE_PATH_LEN] = heap_caps_malloc((size_t)MAX_ENTRIES * TREE_PATH_LEN, MALLOC_CAP_SPIRAM);
        const char **ptrs = heap_caps_malloc(sizeof(char *) * MAX_ENTRIES, MALLOC_CAP_SPIRAM);
        int n = (paths && ptrs) ? tree_collect(list, paths, MAX_ENTRIES) : 0, start = -1;
        for (int i = 0; i < n; i++) {
            ptrs[i] = paths[i];
            if (!strcmp(paths[i], track) && (start < 0 || i == idx)) start = i;
        }
        if (start >= 0) {
            EXT_RAM_BSS_ATTR static flac_meta_t m;
            const char *why;
            const char *base = strrchr(track, '/');
            const char *title = (meta_read(track, &m, &why) && m.title[0]) ? m.title : (base ? base + 1 : track);
            player_set_origin(PL_FROM_ALBUM);
            player_prepare_list("", ptrs, n, start, pos, title);
            res_set(RES_TREE, list);
            ESP_LOGI(TAG, "ready to resume %s (all of %s) at %u s", track, list, (unsigned)(pos / 1000));
        }
        free(paths);
        free(ptrs);
    } else if (!strcmp(kind, "playlist")) {
        s_res_loaded = true;
        pl_entry_t *e = heap_caps_malloc(sizeof(pl_entry_t) * PL_MAX_ENTRIES, MALLOC_CAP_SPIRAM);
        char (*nm)[256] = heap_caps_malloc((size_t)PL_MAX_ENTRIES * 256, MALLOC_CAP_SPIRAM);
        const char **ptrs = heap_caps_malloc(sizeof(char *) * PL_MAX_ENTRIES, MALLOC_CAP_SPIRAM);
        int ne = (e && nm && ptrs) ? playlist_load(list, e, PL_MAX_ENTRIES) : 0;
        if (ne > 0) {
            int want = (idx >= 0 && idx < ne) ? idx : 0, start = 0;
            int n = pl_names(e, ne, want, nm, ptrs, &start);
            if (n > 0) {
                player_prepare_list("", ptrs, n, start, pos, e[want].title);
                res_set(RES_PLAYLIST, list);
                ESP_LOGI(TAG, "ready to resume playlist %s, track %d", list, start + 1);
            }
        }
        free(e);
        free(nm);
        free(ptrs);
    } else if (!strcmp(kind, "radio")) {
        s_res_loaded = true;
        radio_load_stations();
        EXT_RAM_BSS_ATTR static int chans[128];
        EXT_RAM_BSS_ATTR static radio_channel_t rc, want;
        int total = radio_channel_count(), n = 0, start = -1;
        bool found = false;
        for (int i = 0; i < total && !found; i++) if (radio_channel_get(i, &want) && !strcmp(want.name, list)) found = true;
        for (int i = 0; found && i < total && n < 128; i++) {         /* the stations in its folder */
            if (!radio_channel_get(i, &rc) || strcmp(rc.group, want.group) != 0) continue;
            if (!strcmp(rc.name, list)) start = n;
            chans[n++] = i;
        }
        if (start >= 0) {
            player_prepare_radio(chans, n, start, list);
            res_set(RES_RADIO, NULL);
        }
    } else {
        s_res_loaded = true;
    }
}

static void jobs_task(void *arg)
{
    (void)arg;
    EXT_RAM_BSS_ATTR static job_t j;
    for (;;) {
        xQueueReceive(s_job_q, &j, portMAX_DELAY);
        switch (j.kind) {
        case JOB_RESUME_SAVE: res_save(); break;
        case JOB_RESUME_LOAD: res_load(); break;
        case JOB_PL_RELOAD:   playlist_reload_fav(); songs_reload(); plays_reload(); break;
        case JOB_FAV_TOGGLE:  fav_toggle(); break;
        case JOB_SONG_TOGGLE: song_toggle(); break;
        case JOB_PL_PLAY:     pl_play_named(j.name, j.idx); break;
        case JOB_PLAY_COUNT:  play_count(); break;
        case JOB_MOST_PLAY:   most_play(j.idx); break;
        }
    }
}

/* ------------------------------------------------------------ events from other modules */
static void on_storage(source_t src, bool mounted)
{
    if (src == SRC_SD) job_post(JOB_PL_RELOAD, NULL, 0);          /* playlists live on the card */
    if (mounted) job_post(JOB_RESUME_LOAD, NULL, 0);              /* the last track, ready to resume */
}

static void on_dac(void)
{
    ua_status_t st;
    out_get_status(&st);
    static bool was;
    if (st.present != was) {
        was = st.present;
        app_log(st.present ? "DAC connected: %s" : "DAC disconnected", st.name);
    }
}

/* ------------------------------------------------------------ the sleep timer */
static const uint8_t k_sleep_min[] = { 0, 15, 30, 45, 60, 90 };
static int s_sleep_choice;               /* index into k_sleep_min */
static volatile int64_t s_sleep_at_us;   /* stop playing then (0 = off) */

/* ------------------------------------------------------------ the core task: every 250 ms */
static void core_task(void *arg)
{
    (void)arg;
    EXT_RAM_BSS_ATTR static pl_state_t st;
    EXT_RAM_BSS_ATTR static char shown[640 + 128 + 256 + 70], key[640 + 128 + 256 + 70], saved_path[640];
    EXT_RAM_BSS_ATTR static char shown_err[96];
    static int saved_status = -1;
    static uint32_t ticks, saved_tick;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(250));
        ticks++;
        player_get_state(&st);

        /* the cover for the web page: the file, or for radio the song's cover (as the 7B's screen did) */
        snprintf(key, sizeof(key), "%s|%s|%s|%.60s", st.path, st.is_radio ? st.title : "", st.cover_url, st.resume_title);
        if (strcmp(key, shown) != 0) {
            strlcpy(shown, key, sizeof(shown));
            if (!st.is_radio) art_show_for(st.path);
            else if (st.cover_url[0]) art_show_for(st.cover_url);
            else {
                char r[64];
                snprintf(r, sizeof(r), "radio:%s", st.station);
                art_show_for(r);
            }
        }

        /* note where we are, for after power-off: new track, pause, and every 15 s */
        if (st.path[0] && st.status != PL_STOPPED &&
            (strcmp(saved_path, st.path) != 0 || (int)st.status != saved_status ||
             (st.status == PL_PLAYING && ticks - saved_tick >= 60))) {
            strlcpy(saved_path, st.path, sizeof(saved_path));
            saved_status = (int)st.status;
            saved_tick = ticks;
            job_post(JOB_RESUME_SAVE, NULL, 0);
        }

        /* most played (step 59): a play counts once half the track (or 4 minutes) has been heard */
        EXT_RAM_BSS_ATTR static plays_watch_t pw;
        if (plays_watch(&pw, st.is_radio ? "" : st.path, st.status == PL_PLAYING, st.pos_s, st.dur_s,
                        esp_timer_get_time() / 1000) && s_count_pend) {
            xSemaphoreTake(s_pend_lock, portMAX_DELAY);
            strlcpy(s_count_pend->path, st.path, sizeof(s_count_pend->path));
            strlcpy(s_count_pend->title, st.title, sizeof(s_count_pend->title));
            strlcpy(s_count_pend->artist, st.artist, sizeof(s_count_pend->artist));
            strlcpy(s_count_pend->album, st.album, sizeof(s_count_pend->album));
            s_count_pend->dur_s = st.dur_s;
            xSemaphoreGive(s_pend_lock);
            job_post(JOB_PLAY_COUNT, NULL, 0);
        }

        /* the player's problems, once each, to the monitor */
        if (strcmp(st.error, shown_err) != 0) {
            strlcpy(shown_err, st.error, sizeof(shown_err));
            if (st.error[0]) app_log("%s", st.error);
        }

        /* the sleep timer */
        if (s_sleep_at_us && esp_timer_get_time() >= s_sleep_at_us) {
            s_sleep_at_us = 0;
            s_sleep_choice = 0;
            player_stop();
            app_log("Sleep timer: music stopped");
        }

        /* settings, a moment after the last change */
        if (s_save_at_us && esp_timer_get_time() >= s_save_at_us) {
            s_save_at_us = 0;
            settings_save();
        }
        eq_save_if_due();                                 /* room correction's settings, after a change */
        out_save_if_due();                                /* the output chosen (USB or I2S) */
        norm_save_if_due();                               /* level normalisation's settings */
        xfeed_save_if_due();                              /* crossfeed's setting */
    }
}

/* ------------------------------------------------------------ the web remote's hooks (webui.h; web server task) */
/* The range the volume can be set over, from the DAC (or 80 dB digitally). */
static void vol_range(const ua_status_t *ua, int32_t *lo_out, int32_t *hi_out, int32_t *step_out)
{
    int32_t lo = ua->present ? ua->vol_min : -80 * 256, hi = ua->present ? ua->vol_max : 0;
    if (hi > 0) hi = 0;                              /* never above full: no boost */
    if (lo >= hi) lo = hi - 80 * 256;
    *lo_out = lo;
    *hi_out = hi;
    *step_out = ua->vol_res > 256 ? ua->vol_res : 256;
}

void webui_host_started(webui_list_t kind, const char *list)
{
    res_set(kind == WEBUI_LIST_FOLDER ? RES_FOLDER : kind == WEBUI_LIST_PLAYLIST ? RES_PLAYLIST :
            kind == WEBUI_LIST_RADIO ? RES_RADIO : kind == WEBUI_LIST_TREE ? RES_TREE : RES_NONE, list);
}

bool webui_host_play_playlist(const char *name, int idx)
{
    if (!storage_mounted(SRC_SD)) return false;
    job_post(JOB_PL_PLAY, name, idx);
    return true;
}

typedef struct { pl_state_t st; pl_entry_t e; song_t song; } web_scratch_t;
static web_scratch_t *web_scratch(void)
{
    static web_scratch_t *w;                         /* only the web server's task uses it */
    if (!w) w = heap_caps_malloc(sizeof(*w), MALLOC_CAP_SPIRAM);
    return w;
}

int webui_host_fav_state(void)
{
    web_scratch_t *w = web_scratch();
    if (!w) return -1;
    player_get_state(&w->st);
    if (w->st.is_radio) return radio_song_now(&w->st, &w->song) ? (songs_has(w->song.artist, w->song.title) ? 1 : 0) : -1;
    if (!w->st.path[0] || !entry_for(w->st.path, NULL, NULL, NULL, 0, &w->e)) return -1;
    return playlist_fav_has(w->e.loc) ? 1 : 0;
}

bool webui_host_fav_toggle(void)
{
    web_scratch_t *w = web_scratch();
    if (!w || !storage_mounted(SRC_SD)) return false;
    player_get_state(&w->st);
    if (w->st.is_radio) {                            /* the radio: the song into (or out of) the saved list */
        if (!radio_song_now(&w->st, &w->song)) return false;
        xSemaphoreTake(s_pend_lock, portMAX_DELAY);
        *s_song_pend = w->song;
        xSemaphoreGive(s_pend_lock);
        job_post(JOB_SONG_TOGGLE, NULL, 0);
        return true;
    }
    if (!w->st.path[0] ||
        !entry_for(w->st.path, w->st.title, w->st.artist, w->st.album, w->st.dur_s, &w->e)) return false;
    xSemaphoreTake(s_pend_lock, portMAX_DELAY);
    *s_pend = w->e;
    xSemaphoreGive(s_pend_lock);
    job_post(JOB_FAV_TOGGLE, NULL, 0);
    return true;
}

void webui_host_get_volume(webui_volume_t *v)
{
    ua_status_t ua;
    out_get_status(&ua);
    vol_range(&ua, &v->lo, &v->hi, &v->step);
    v->steps = out_vol_steps();
    bool from_dac = (!s_vol_saved && ua.present) || v->steps;   /* never set here, or the Tone2's own: the DAC's */
    v->db256 = from_dac ? ua.vol : s_vol;
    v->mute = from_dac ? ua.mute : s_mute;
    if (v->db256 < v->lo) v->db256 = v->lo;
    if (v->db256 > v->hi) v->db256 = v->hi;
    v->hw = ua.present && ua.vol_hw;
    v->present = ua.present;
}

void webui_host_get_dac(webui_dac_t *d)
{
    ua_status_t ua, usb;
    out_get_status(&ua);
    memset(d, 0, sizeof(*d));
    d->output = out_kind() == OUT_I2S ? 1 : 0;
    out_get_usb_status(&usb);
    d->usb_present = usb.present;
    if (usb.present) strlcpy(d->usb_name, usb.name, sizeof(d->usb_name));
    d->present = ua.present;
    if (!ua.present) return;
    strlcpy(d->name, ua.name, sizeof(d->name));
    d->streaming = ua.rate && !ua.tone;
    d->rate = ua.rate;
    d->bits = ua.bits;
    d->clock_hz = ua.rate ? ua.dac_hz : 0;
    d->vol_hw = ua.vol_hw;
    d->drops = ua.drops;
    d->usb_glitches = ua.usb_glitches;
    int64_t now = esp_timer_get_time();
    d->last_glitch_s = ua.last_glitch_us ? (int32_t)((now - ua.last_glitch_us) / 1000000) : -1;
    d->since_s = (int32_t)((now - ua.since_us) / 1000000);
    d->nrates = ua.nrates;
    memcpy(d->rate_min, ua.rate_min, sizeof(d->rate_min));
    memcpy(d->rate_max, ua.rate_max, sizeof(d->rate_max));
}

/* The I2S DAC has no volume of its own: if none was ever set here, start it well down rather than at full. */
static void i2s_safe_volume(void)
{
    if (s_vol_saved || out_kind() != OUT_I2S) return;
    s_vol = -20 * 256;
    s_mute = false;
    s_vol_saved = true;
    out_set_volume(s_vol, s_mute);
    save_later();
}

void webui_host_set_output(int output)
{
    out_select(output == 1 ? OUT_I2S : OUT_USB);
    i2s_safe_volume();
    app_log(output == 1 ? "Music now goes to the I2S DAC on the header" : "Music now goes to the USB DAC");
}

void webui_host_set_volume(int32_t db256, bool mute)
{
    if (out_vol_steps()) { out_set_volume(db256, mute); return; }   /* the Tone2's own volume (steps): kept there */
    s_vol = db256;
    s_mute = mute;
    s_vol_saved = true;
    out_set_volume(s_vol, s_mute);
    save_later();
}

void webui_host_set_shuffle(bool on)
{
    s_shuffle_on = on;
    player_set_shuffle(on);
    save_later();
}

void webui_host_set_repeat(int mode)
{
    if (mode < PL_REPEAT_OFF || mode > PL_PLAY_ON) return;
    s_repeat_mode = (uint8_t)mode;
    player_set_repeat((pl_repeat_t)mode);
    save_later();
}

void webui_host_sleep(int minutes)
{
    if (minutes < 0) {                               /* the next choice: off, 15, 30, 45, 60, 90 min */
        s_sleep_choice = (s_sleep_choice + 1) % (int)sizeof(k_sleep_min);
        minutes = k_sleep_min[s_sleep_choice];
    } else {
        s_sleep_choice = 0;
        for (int i = 0; i < (int)sizeof(k_sleep_min); i++) if (k_sleep_min[i] == minutes) s_sleep_choice = i;
    }
    s_sleep_at_us = minutes ? esp_timer_get_time() + (int64_t)minutes * 60 * 1000000 : 0;
    if (minutes) app_log("Music stops in %d minutes", minutes);
    else app_log("Sleep timer off");
}

int webui_host_sleep_left(void)
{
    int64_t at = s_sleep_at_us;
    return at ? (int)((at - esp_timer_get_time() + 59999999) / 60000000) : 0;
}

void webui_host_notice(const char *text)
{
    app_log("%s", text);
}

void webui_host_restarting(void)
{
    player_stop();                                   /* a clean stop, not a click from the DAC */
    app_log("Restarting...");
}

/* ------------------------------------------------------------ start-up */
void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_LOGI(TAG, "Music Only %s - Copyright 2026 S. Rae - Apache License 2.0", esp_app_get_description()->version);

    s_job_q = xQueueCreateWithCaps(8, sizeof(job_t), MALLOC_CAP_SPIRAM);   /* only tasks use it: PSRAM is fine */
    s_pend = heap_caps_calloc(1, sizeof(pl_entry_t), MALLOC_CAP_SPIRAM);
    s_song_pend = heap_caps_calloc(1, sizeof(song_t), MALLOC_CAP_SPIRAM);
    s_count_pend = heap_caps_calloc(1, sizeof(count_pend_t), MALLOC_CAP_SPIRAM);
    s_pend_lock = xSemaphoreCreateMutex();
    s_res = heap_caps_calloc(1, sizeof(res_ctx_t), MALLOC_CAP_SPIRAM);
    s_res_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(s_job_q && s_pend && s_song_pend && s_res ? ESP_OK : ESP_ERR_NO_MEM);
    playlist_init("/sdcard/playlists", "/sdcard");      /* Favourites are read when the card appears */
    plays_init("/sdcard/play-counts.txt");              /* most played (step 59; read again when the card appears) */
    songs_init("/sdcard/radio-songs.txt");              /* songs saved from the radio (read again when the card appears) */
    settings_load();
    eq_init();                                            /* room correction (eq.h): its saved settings */
    out_init();                                           /* USB or I2S: the saved choice (out.h) */
    norm_init();                                          /* level normalisation (norm.h, step 54) */
    xfeed_init();                                         /* headphone crossfeed (xfeed.h, step 57) */

    art_start(ART_SIZE);                                  /* the cover for the web page */
    /* file work with deep calls (tag readers, playlists): the stack lives in PSRAM to spare internal RAM */
    xTaskCreateWithCaps(jobs_task, "jobs", 16384, NULL, 4, NULL, MALLOC_CAP_SPIRAM);
    /* NVS writes need an internal-RAM stack; this one is small */
    xTaskCreate(core_task, "core", 6144, NULL, 4, NULL);

    net_start();                                          /* the cable, or Wi-Fi */
    setenv("TZ", "GMT0BST,M3.5.0/1,M10.5.0", 1);          /* UK time, with summer time */
    tzset();
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);      /* the clock, from the internet */
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();
    radio_init();
    netfile_init();                                       /* /net: tracks on music servers */
    webui_start();                                        /* the web remote: http://<name>.local/ (name.h) */

    verify_start();                                       /* the bit-perfect check (verify.h) */
    albums_start();                                       /* the album index: waits for the card (albums.h) */
    health_start();                                       /* memory on the monitor (health.h) */
    if (usb_core_start() != ESP_OK) {
        app_log("USB host failed to start - see the monitor");
    } else {
        out_start(app_log, on_dac);
        if (s_vol_saved) out_set_volume(s_vol, s_mute);   /* the volume as last set (any DAC) */
        i2s_safe_volume();
        player_start();
        player_set_shuffle(s_shuffle_on);
        player_set_repeat((pl_repeat_t)s_repeat_mode);
        storage_start(on_storage, app_log);
        if (usb_mic_start() != ESP_OK) app_log("No memory for the measurement microphone");   /* usb_mic.h */
        measure_init();                                   /* room measurement (measure.h) */
    }
    ESP_LOGI(TAG, "internal RAM free %u bytes (largest block %u), DMA-capable free %u, PSRAM free %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}
