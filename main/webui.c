/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * The web remote and the Volumio-compatible API (see webui.h).
 *
 * Everything here runs in the web server's one task, so the buffers below are
 * shared between requests without locks. They live in PSRAM; so does the task's
 * stack. Big answers (a folder of 1000 tracks) go out in chunks as they're made,
 * so nothing large is held.
 */
#include "webui.h"
#include "coverart.h"
#include "board.h"
#include "name.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <errno.h>
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_app_format.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "sdkconfig.h"
#include "cJSON.h"
#include "net.h"
#include "player.h"
#include "playlist.h"
#include "radio.h"
#include "stations.h"
#include "tree.h"
#include "songs.h"
#include "plays.h"
#include "tone2.h"
#include "storage.h"
#include "art.h"
#include "dec.h"
#include "upnp.h"                   /* music servers on the network (UPnP / DLNA) */
#include "netfile.h"
#include "verify.h"                 /* the bit-perfect check */
#include "eq.h"                     /* room correction */
#include "norm.h"                   /* level normalisation (step 54) */
#include "xfeed.h"                  /* headphone crossfeed (step 57) */
#include "albums.h"                 /* every album, with a cover: for browsing by cover */
#include "usb_mic.h"                /* the measurement microphone (room measurement, step 1) */
#include "measure.h"                /* room measurement (step 2) */
#include "webui_page.h"
#include "webui_fonts.h"

#if __has_include("mdns.h")
#include "mdns.h"
#define HAVE_MDNS 1
#else
#define HAVE_MDNS 0
#endif

static const char *TAG = "web";

#if HAVE_MDNS
static bool s_mdns_on;                   /* mDNS started: http://<name>.local/ (name.h) */
#endif
#define URI_MAX     1024                 /* a uri (path) after decoding */
#define BODY_MAX    (256 * 1024)         /* largest POST we read (replaceAndPlay with a long list) */
#define MAX_FILES   1000                 /* tracks in one folder */
#define NAME_LEN    256
#define OUT_CAP     4096                 /* answers are sent in pieces this size */
#define MAX_CHANS   128                  /* stations in one radio folder */
#define MAX_SCAN    30                   /* networks listed by a Wi-Fi scan */
#define DIR_LEN_PO  640                  /* Play on: a whole path */

/* ------------------------------------------------------------ shared buffers (server task only, PSRAM) */
typedef struct {
    char query[URI_MAX * 3 + 64];        /* the raw query string */
    char uri[URI_MAX];                   /* a decoded uri */
    char tmp[URI_MAX + NAME_LEN + 8];
    char out[OUT_CAP];                   /* the answer being built */
    size_t out_len;
    bool chunked, failed;
    httpd_req_t *req;
    pl_state_t st;
    char names[MAX_FILES][NAME_LEN];     /* a folder's entries */
    uint8_t is_dir[MAX_FILES];
    const char *ptrs[MAX_FILES];
    int order[MAX_FILES];
    int chans[MAX_CHANS];
    radio_channel_t rc;
    net_ap_t aps[MAX_SCAN];
    esp_app_desc_t desc;                 /* a firmware file's, or the other slot's */
    album_t po_album;                    /* Play on (step 44) */
    netfile_track_t po_nt;
    char po_dir[DIR_LEN_PO];
} web_t;
static web_t *W;
static uint32_t s_boot;                  /* differs every power-on, so cover addresses never repeat */

/* ------------------------------------------------------------ writing JSON in pieces */
static void out_begin(httpd_req_t *r, const char *type)
{
    W->req = r;
    W->out_len = 0;
    W->chunked = false;
    W->failed = false;
    httpd_resp_set_type(r, type);
    httpd_resp_set_hdr(r, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
}

static void out_flush(void)
{
    if (!W->out_len || W->failed) return;
    if (httpd_resp_send_chunk(W->req, W->out, (ssize_t)W->out_len) != ESP_OK) W->failed = true;
    W->chunked = true;
    W->out_len = 0;
}

static void out_raw(const char *s, size_t n)
{
    while (n && !W->failed) {
        size_t room = OUT_CAP - W->out_len;
        if (!room) { out_flush(); continue; }
        size_t k = n < room ? n : room;
        memcpy(W->out + W->out_len, s, k);
        W->out_len += k;
        s += k;
        n -= k;
    }
}

static void out_s(const char *s) { out_raw(s, strlen(s)); }

static void out_f(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out_f(const char *fmt, ...)
{
    char b[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n > 0) out_raw(b, (size_t)n < sizeof(b) ? (size_t)n : sizeof(b) - 1);
}

/* a JSON string, quotes included */
static void out_js(const char *s)
{
    char b[8];
    out_raw("\"", 1);
    const char *run = s;
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c >= 0x20 && c != '"' && c != '\\') continue;
        out_raw(run, (size_t)(s - run));
        if (c == '"') out_raw("\\\"", 2);
        else if (c == '\\') out_raw("\\\\", 2);
        else if (c == '\n') out_raw("\\n", 2);
        else { snprintf(b, sizeof(b), "\\u%04x", c); out_raw(b, 6); }
        run = s + 1;
    }
    if (run && s) out_raw(run, (size_t)(s - run));
    out_raw("\"", 1);
}

static esp_err_t out_end(void)
{
    if (W->failed) return ESP_FAIL;
    if (!W->chunked) return httpd_resp_send(W->req, W->out, (ssize_t)W->out_len);
    out_flush();
    if (W->failed) return ESP_FAIL;
    return httpd_resp_send_chunk(W->req, NULL, 0);
}

static esp_err_t send_json_error(httpd_req_t *r, const char *status, const char *msg)
{
    out_begin(r, "application/json");
    httpd_resp_set_status(r, status);
    out_s("{\"error\":");
    out_js(msg);
    out_s("}");
    return out_end();
}

static esp_err_t send_ok(httpd_req_t *r, const char *what)
{
    out_begin(r, "application/json");
    out_f("{\"time\":%lld,\"response\":", (long long)(esp_timer_get_time() / 1000));
    snprintf(W->tmp, sizeof(W->tmp), "%s Success", what);
    out_js(W->tmp);
    out_s("}");
    return out_end();
}

/* ------------------------------------------------------------ query strings */
static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') *o++ = ' ';
        else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char h[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(h, NULL, 16);
            s += 2;
        } else *o++ = *s;
    }
    *o = 0;
}

static bool read_query(httpd_req_t *r)
{
    W->query[0] = 0;
    size_t n = httpd_req_get_url_query_len(r);
    if (n == 0 || n >= sizeof(W->query)) return false;
    return httpd_req_get_url_query_str(r, W->query, sizeof(W->query)) == ESP_OK;
}

/* a query value, decoded; false if it's not there */
static bool qval(const char *key, char *out, size_t cap)
{
    if (!W->query[0] || httpd_query_key_value(W->query, key, out, cap) != ESP_OK) return false;
    url_decode(out);
    return true;
}

/* the request body, NUL-terminated, in PSRAM (caller frees) */
static char *read_body(httpd_req_t *r)
{
    size_t n = r->content_len;
    if (n == 0 || n > BODY_MAX) return NULL;
    char *b = heap_caps_malloc(n + 1, MALLOC_CAP_SPIRAM);
    if (!b) return NULL;
    size_t got = 0;
    int waits = 0;
    while (got < n) {
        int k = httpd_req_recv(r, b + got, n - got);
        if (k == HTTPD_SOCK_ERR_TIMEOUT && ++waits < 3) continue;
        if (k <= 0) { free(b); return NULL; }
        got += (size_t)k;
    }
    b[n] = 0;
    return b;
}

/* ------------------------------------------------------------ where uris point */
typedef enum { U_BAD, U_ROOT, U_LOCAL, U_RADIO_DIR, U_STATION, U_PLAYLISTS, U_PLAYLIST, U_PL_ENTRY, U_SONGS,
               U_SERVERS, U_NET_DIR, U_NET_TRACK, U_MOST, U_MOST_ALB } ukind_t;

static bool local_ok(const char *u)
{
    bool sd = !strncmp(u, "/sdcard", 7) && (u[7] == 0 || u[7] == '/');
    bool usb = !strncmp(u, "/usb", 4) && (u[4] == 0 || u[4] == '/');
    if (!sd && !usb) return false;
    if (strstr(u, "/../") || (strlen(u) >= 3 && !strcmp(u + strlen(u) - 3, "/.."))) return false;
    return storage_mounted(sd ? SRC_SD : SRC_USB);
}

/* What a uri is. *num = the station, or the playlist entry (-1: none);
 * *rest = the radio folder ("" = top) or the playlist's name. */
static ukind_t uri_kind(const char *u, int *num, const char **rest)
{
    *num = -1;
    *rest = "";
    if (!u[0] || !strcmp(u, "/")) return U_ROOT;
    if (!strncmp(u, "music-library", 13) && (u[13] == 0 || u[13] == '/')) return U_ROOT;
    if (!strncmp(u, "radio://", 8)) {
        char *end;
        long n = strtol(u + 8, &end, 10);
        if (end == u + 8 || *end || n < 0) return U_BAD;
        if (n >= radio_channel_count()) radio_load_stations();   /* one of yours, not read since power-on */
        if (n >= radio_channel_count()) return U_BAD;
        *num = (int)n;
        return U_STATION;
    }
    if (!strcmp(u, "radio")) return U_RADIO_DIR;
    if (!strncmp(u, "radio/", 6)) { *rest = u + 6; return U_RADIO_DIR; }
    if (!strcmp(u, "playlists")) return U_PLAYLISTS;
    if (!strcmp(u, "radiosongs")) return U_SONGS;
    if (!strcmp(u, "mostplayed")) return U_MOST;            /* most played (step 59): the tracks */
    if (!strcmp(u, "mostplayed/albums")) return U_MOST_ALB;  /* ... and the albums */
    if (!strncmp(u, "mostplayed/", 11)) {                    /* "mostplayed/<n>": the nth track */
        char *end;
        long n = strtol(u + 11, &end, 10);
        if (end == u + 11 || *end || n < 0 || n >= PLAYS_TOP) return U_BAD;
        *num = (int)n;
        return U_MOST;
    }
    if (!strcmp(u, "upnp")) return U_SERVERS;               /* music servers: see "music servers" below */
    if (!strncmp(u, "upnp/", 5)) return U_NET_DIR;
    if (!strncmp(u, "upnpt/", 6)) return U_NET_TRACK;
    if (!strncmp(u, "playlists/", 10) && u[10]) {
        *rest = u + 10;
        const char *slash = strrchr(u + 10, '/');
        if (slash) {
            char *end;
            long n = strtol(slash + 1, &end, 10);
            if (end == slash + 1 || *end || n < 0) return U_BAD;
            *num = (int)n;
            return U_PL_ENTRY;
        }
        return U_PLAYLIST;
    }
    if (u[0] == '/') return local_ok(u) ? U_LOCAL : U_BAD;
    return U_BAD;
}

/* a playlist name out of "playlists/<name>/<n>" */
static void pl_name_of(const char *rest, char *out, size_t cap)
{
    strlcpy(out, rest, cap);
    char *slash = strrchr(out, '/');
    if (slash) *slash = 0;
}

static bool playable(const char *name)
{
    return fmt_from_name(name) != FMT_UNKNOWN;
}

/* ------------------------------------------------------------ reading a folder (sorted like the screen's) */
static int cmp_entry(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    if (W->is_dir[x] != W->is_dir[y]) return W->is_dir[x] ? -1 : 1;
    return strcasecmp(W->names[x], W->names[y]);
}

/* Fills W->names / is_dir and W->order (folders first, A-Z). -1 if it can't be read. */
static int read_folder(const char *path, bool want_dirs)
{
    DIR *d = opendir(path);
    if (!d) return -1;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < MAX_FILES) {
        const char *nm = de->d_name;
        if (nm[0] == '.' || !strcasecmp(nm, "System Volume Information")) continue;
        bool dir = de->d_type == DT_DIR;
        if (dir ? !want_dirs : !playable(nm)) continue;
        if (strlen(nm) >= NAME_LEN) continue;
        strlcpy(W->names[n], nm, NAME_LEN);
        W->is_dir[n] = dir;
        W->order[n] = n;
        n++;
    }
    closedir(d);
    qsort(W->order, (size_t)n, sizeof(int), cmp_entry);
    return n;
}

/* ------------------------------------------------------------ getState */
static int vol_pct(const webui_volume_t *v)
{
    if (v->db256 <= v->lo) return 0;
    int p = (int)((v->db256 + 60 * 256) * 100 / (60 * 256));   /* 0-100 over -60..0 dB */
    return p < 0 ? 0 : p > 100 ? 100 : p;
}

static int32_t pct_to_db(const webui_volume_t *v, int pct)
{
    int32_t db = pct <= 0 ? v->lo : (int32_t)(-60 * 256 + pct * 60 * 256 / 100);
    if (db < v->lo) db = v->lo;
    if (db > v->hi) db = v->hi;
    return db;
}

static esp_err_t get_state(httpd_req_t *r)
{
    pl_state_t *st = &W->st;
    player_get_state(st);
    uint32_t pos_ms = 0;
    pl_status_t status = PL_STOPPED;
    int index = 0;
    player_get_position(W->tmp, sizeof(W->tmp), &pos_ms, &status, &index);
    webui_volume_t v;
    webui_host_get_volume(&v);
    pl_repeat_t rep = player_get_repeat();
    int fav = webui_host_fav_state();

    out_begin(r, "application/json");
    out_f("{\"status\":\"%s\"", st->status == PL_PLAYING ? "play" : st->status == PL_PAUSED ? "pause" : "stop");
    out_f(",\"position\":%d,\"count\":%d", st->index, st->count);
    bool have = st->path[0] != 0;
    out_s(",\"title\":");
    out_js(have ? st->title : st->resume_title);
    out_s(",\"artist\":");
    out_js(have ? st->artist : "");
    out_s(",\"album\":");
    out_js(have ? (st->is_radio && !st->album[0] ? st->station : st->album) : "");
    out_f(",\"albumart\":\"/albumart?v=%08lx-%u\"", (unsigned long)s_boot, (unsigned)art_version());
    out_s(",\"uri\":");
    if (st->is_radio) out_f("\"radio://%d\"", st->radio_channel);
    else out_js(st->path);
    if (!st->is_radio && netfile_is(st->path)) {             /* a music server's track: its address too */
        netfile_track_t *nt = heap_caps_malloc(sizeof(netfile_track_t), MALLOC_CAP_SPIRAM);
        if (nt && netfile_lookup(st->path, nt)) { out_s(",\"location\":"); out_js(nt->url); }
        free(nt);
    }
    if (!have) {                                             /* stopped: nothing about a format */
        st->codec[0] = 0;
        st->rate = st->kbps = st->dur_s = 0;
        st->bits = st->channels = 0;
        st->lossless = false;
        fav = -1;
    }
    char codec[8];
    strlcpy(codec, st->codec, sizeof(codec));
    for (char *c = codec; *c; c++) *c = (char)tolower((unsigned char)*c);
    out_s(",\"trackType\":");
    out_js(codec);
    out_f(",\"seek\":%u,\"duration\":%u", (unsigned)(have ? pos_ms : 0), (unsigned)(st->is_radio ? 0 : st->dur_s));
    if (st->rate) out_f(",\"samplerate\":\"%g kHz\"", st->rate / 1000.0);
    else out_s(",\"samplerate\":\"\"");
    if (st->bits && st->lossless) out_f(",\"bitdepth\":\"%u bit\"", (unsigned)st->bits);
    else out_s(",\"bitdepth\":\"\"");
    if (st->kbps) out_f(",\"bitrate\":\"%u kbps\"", (unsigned)st->kbps);
    out_f(",\"channels\":%u", (unsigned)st->channels);
    out_f(",\"random\":%s,\"repeat\":%s,\"repeatSingle\":%s,\"consume\":false",
          player_get_shuffle() ? "true" : "false", rep == PL_REPEAT_ALL || rep == PL_REPEAT_ONE ? "true" : "false",
          rep == PL_REPEAT_ONE ? "true" : "false");
    out_f(",\"playOn\":%s", rep == PL_PLAY_ON ? "true" : "false");     /* ours: Repeat's 4th setting */
    out_f(",\"volume\":%d,\"mute\":%s,\"disableVolumeControl\":false", vol_pct(&v), v.mute ? "true" : "false");
    out_f(",\"stream\":%s,\"service\":\"%s\"", st->is_radio ? "true" : "false", st->is_radio ? "webradio" : "mpd");
    /* ours */
    if (!st->is_radio && st->album[0] && st->status != PL_STOPPED) {   /* the shelf's keys for the album playing (step 44e) */
        char k1[9], k2[9];
        albums_key_for(st->artist, st->album, k1);
        albums_key_for("Various Artists", st->album, k2);                /* a compilation is shelved under that */
        out_f(",\"albumKeys\":[\"%s\",\"%s\"]", k1, k2);
        /* the shelf album's own address (a folder, or a server's "upnp/..."), so the page's list can follow the
         * music to it (step 44g); looked up only when the track changes */
        static char au_path[640], au_uri[400];
        if (strcmp(au_path, st->path)) {
            strlcpy(au_path, st->path, sizeof(au_path));
            au_uri[0] = 0;
            album_t *a = &W->po_album;
            for (int i = 0, n = albums_count(); i < n && !au_uri[0]; i++)
                if (albums_get(i, a) && (!strcmp(a->key, k1) || !strcmp(a->key, k2))) strlcpy(au_uri, a->uri, sizeof(au_uri));
        }
        if (au_uri[0]) { out_s(",\"albumUri\":"); out_js(au_uri); }
    }
    out_f(",\"fav\":%s", fav < 0 ? "null" : fav ? "true" : "false");
    out_f(",\"canSeek\":%s,\"lossless\":%s", st->can_seek && have ? "true" : "false", st->lossless ? "true" : "false");
    out_f(",\"volDb\":%.1f,\"volMin\":%.1f,\"volMax\":%.1f,\"volStep\":%.2f,\"volHw\":%s,\"dac\":%s,\"volSteps\":%d",
          v.db256 / 256.0, v.lo / 256.0, v.hi / 256.0, v.step / 256.0, v.hw ? "true" : "false",
          v.present ? "true" : "false", v.steps);   /* volSteps (step 52): not 0 = the Tone2's steps, not dB */
    out_f(",\"xfeed\":\"%s\"", xfeed_name(xfeed_get()));   /* headphone crossfeed (step 57b): lit on the display */
    {                                                     /* the DAC: its name, and any dropouts */
        webui_dac_t d;
        webui_host_get_dac(&d);
        out_s(",\"dacName\":");
        out_js(d.present ? d.name : "");
        out_f(",\"dacDrops\":%lu,\"dacLastDrop\":%ld,\"buffer\":%lu", (unsigned long)(d.drops + d.usb_glitches),
              (long)d.last_glitch_s, (unsigned long)(have ? st->buffered_ms : 0));
    }
    out_f(",\"sleep\":%d", webui_host_sleep_left());
    {                                                     /* the bit-perfect check (verify.h) */
        static const char *const k[] = { "", "checking", "verified", "failed", "altered" };
        vfy_status_t vs;
        verify_get_status(&vs);
        out_f(",\"bitPerfect\":\"%s\",\"bpVerified\":%lu,\"bpFailed\":%lu",
              have && st->status != PL_STOPPED && vs.show <= VFY_ALTERED ? k[vs.show] : "",
              (unsigned long)vs.verified, (unsigned long)vs.failed);
    }
    out_s(",\"station\":");
    out_js(st->is_radio ? st->station : "");
    out_s(",\"error\":");
    out_js(st->error);
    out_s("}");
    return out_end();
}

/* ------------------------------------------------------------ commands */
static bool truthy(const char *v, bool current)
{
    if (!v[0]) return !current;                              /* no value: switch it over */
    return !strcasecmp(v, "true") || !strcmp(v, "1") || !strcasecmp(v, "on");
}

static esp_err_t commands(httpd_req_t *r)
{
    char cmd[24] = "", val[40] = "";
    read_query(r);
    if (!qval("cmd", cmd, sizeof(cmd))) return send_json_error(r, "400 Bad Request", "no cmd");
    pl_state_t *st = &W->st;

    if (!strcmp(cmd, "toggle")) player_toggle();
    else if (!strcmp(cmd, "play") || !strcmp(cmd, "pause")) {
        player_get_state(st);
        bool playing = st->status == PL_PLAYING;
        if (playing != !strcmp(cmd, "play")) player_toggle();
    }
    else if (!strcmp(cmd, "stop")) player_stop();
    else if (!strcmp(cmd, "next")) player_next();
    else if (!strcmp(cmd, "prev")) player_prev();
    else if (!strcmp(cmd, "seek")) {
        uint32_t ms;
        if (qval("ms", val, sizeof(val))) ms = (uint32_t)strtoul(val, NULL, 10);
        else if (qval("position", val, sizeof(val)) || qval("value", val, sizeof(val))) ms = (uint32_t)(atof(val) * 1000);
        else return send_json_error(r, "400 Bad Request", "seek needs position (seconds)");
        player_seek(ms);
    }
    else if (!strcmp(cmd, "volume")) {
        webui_volume_t v;
        webui_host_get_volume(&v);
        int32_t db = v.db256;
        bool mute = v.mute;
        if (qval("db", val, sizeof(val))) {
            db = (int32_t)(atof(val) * 256);
            mute = false;
        } else if (qval("volume", val, sizeof(val)) || qval("value", val, sizeof(val))) {
            int32_t step = v.step > 256 ? v.step : 256;
            if (!strcmp(val, "mute")) mute = true;
            else if (!strcmp(val, "unmute")) mute = false;
            else if (!strcmp(val, "toggle")) mute = !mute;
            else if (!strcmp(val, "plus")) { db += step; mute = false; }
            else if (!strcmp(val, "minus")) db -= step;
            else if (isdigit((unsigned char)val[0])) { db = pct_to_db(&v, atoi(val)); mute = false; }
            else return send_json_error(r, "400 Bad Request", "volume: 0-100, plus, minus, mute or unmute");
        } else {
            return send_json_error(r, "400 Bad Request", "volume needs volume=");
        }
        if (db < v.lo) db = v.lo;
        if (db > v.hi) db = v.hi;
        webui_host_set_volume(db, mute);
    }
    else if (!strcmp(cmd, "random")) {
        qval("value", val, sizeof(val));
        webui_host_set_shuffle(truthy(val, player_get_shuffle()));
    }
    else if (!strcmp(cmd, "repeat")) {
        val[0] = 0;
        qval("value", val, sizeof(val));
        pl_repeat_t cur = player_get_repeat();
        if (!val[0]) webui_host_set_repeat((cur + 1) % 4);           /* off -> all -> one -> play on -> off */
        else webui_host_set_repeat(truthy(val, cur == PL_REPEAT_ALL || cur == PL_REPEAT_ONE) ? PL_REPEAT_ALL
                                                                                              : PL_REPEAT_OFF);
    }
    else if (!strcmp(cmd, "playOn")) {                               /* ours: carry on after the list */
        qval("value", val, sizeof(val));
        bool on = truthy(val, player_get_repeat() == PL_PLAY_ON);
        webui_host_set_repeat(on ? PL_PLAY_ON : PL_REPEAT_OFF);
    }
    else if (!strcmp(cmd, "repeatSingle")) {
        qval("value", val, sizeof(val));
        bool on = truthy(val, player_get_repeat() == PL_REPEAT_ONE);
        webui_host_set_repeat(on ? PL_REPEAT_ONE : PL_REPEAT_OFF);
    }
    else if (!strcmp(cmd, "sleep")) {
        webui_host_sleep(qval("value", val, sizeof(val)) ? atoi(val) : -1);
    }
    else if (!strcmp(cmd, "fav")) {
        if (!webui_host_fav_toggle()) return send_json_error(r, "409 Conflict", "only tracks can go in Favourites");
    }
    else return send_json_error(r, "400 Bad Request", "unknown cmd");
    return send_ok(r, cmd);
}

/* ------------------------------------------------------------ browse */
static void item_folder(bool *first, const char *title, const char *uri, const char *icon)
{
    out_s(*first ? "{" : ",{");
    *first = false;
    out_s("\"service\":\"mpd\",\"type\":\"folder\",\"title\":");
    out_js(title);
    out_s(",\"uri\":");
    out_js(uri);
    out_f(",\"icon\":\"%s\",\"albumart\":\"\"}", icon);
}

static void list_begin(const char *prev)
{
    out_s("{\"navigation\":{\"prev\":{\"uri\":");
    out_js(prev);
    out_s("},\"lists\":[{\"availableListViews\":[\"list\"],\"items\":[");
}

static void list_end(void) { out_s("]}]}}"); }

static esp_err_t browse_root(httpd_req_t *r)
{
    out_begin(r, "application/json");
    out_s("{\"navigation\":{\"lists\":[");
    bool first = true;
    for (int s = 0; s < SRC_COUNT; s++) {
        if (!storage_mounted((source_t)s)) continue;
        out_s(first ? "{" : ",{");
        first = false;
        out_s("\"name\":");
        out_js(storage_name((source_t)s));
        out_s(",\"title\":");
        out_js(storage_name((source_t)s));
        out_s(",\"uri\":");
        out_js(storage_root((source_t)s));
        out_s(",\"type\":\"folder\",\"plugin_type\":\"music_service\",\"plugin_name\":\"mpd\",\"albumart\":\"\"}");
    }
    out_s(first ? "" : ",");
    out_s("{\"name\":\"Music servers\",\"title\":\"Music servers\",\"uri\":\"upnp\",\"type\":\"folder\","
          "\"plugin_type\":\"music_service\",\"plugin_name\":\"upnp_browser\",\"albumart\":\"\"},");
    out_s("{\"name\":\"Web radio\",\"title\":\"Web radio\",\"uri\":\"radio\",\"type\":\"folder\","
          "\"plugin_type\":\"music_service\",\"plugin_name\":\"webradio\",\"albumart\":\"\"}");
    out_s(",{\"name\":\"Playlists\",\"title\":\"Playlists\",\"uri\":\"playlists\",\"type\":\"folder\","
          "\"plugin_type\":\"music_service\",\"plugin_name\":\"playlists\",\"albumart\":\"\"}");
    out_s("]}}");
    return out_end();
}

static esp_err_t browse_local(httpd_req_t *r, const char *path)
{
    int n = read_folder(path, true);
    if (n < 0) return send_json_error(r, "404 Not Found", "folder not found");
    /* back: the folder above, or the sources at the top of a drive */
    strlcpy(W->tmp, path, sizeof(W->tmp));
    char *slash = strrchr(W->tmp, '/');
    bool top = slash == W->tmp;                              /* "/sdcard" */
    if (top) strlcpy(W->tmp, "/", sizeof(W->tmp));
    else *slash = 0;
    out_begin(r, "application/json");
    list_begin(W->tmp);
    bool first = true;
    size_t pl = strlen(path);
    for (int k = 0; k < n && !W->failed; k++) {
        int i = W->order[k];
        snprintf(W->tmp, sizeof(W->tmp), "%s%s%s", path, path[pl - 1] == '/' ? "" : "/", W->names[i]);
        if (W->is_dir[i]) { item_folder(&first, W->names[i], W->tmp, "fa fa-folder-open-o"); continue; }
        out_s(first ? "{" : ",{");
        first = false;
        char title[NAME_LEN];
        strlcpy(title, W->names[i], sizeof(title));
        char *dot = strrchr(title, '.');
        const char *ext = "";
        if (dot && dot != title) { ext = W->names[i] + (dot - title) + 1; *dot = 0; }
        out_s("\"service\":\"mpd\",\"type\":\"song\",\"title\":");
        out_js(title);
        out_s(",\"artist\":\"\",\"album\":\"\",\"uri\":");
        out_js(W->tmp);
        out_s(",\"trackType\":");
        out_js(ext);
        out_s(",\"icon\":\"fa fa-music\",\"albumart\":\"\"}");
    }
    list_end();
    return out_end();
}

static esp_err_t browse_radio(httpd_req_t *r, const char *cur)
{
    radio_load_stations();                                   /* stations.txt: the screen only reads it when its Radio tab opens */
    size_t cl = strlen(cur);
    int total = radio_channel_count();
    char (*dirs)[64] = (char (*)[64])W->names;              /* sub-folder names (borrowing the name space) */
    int nd = 0;
    radio_channel_t *rc = &W->rc;
    /* the folders below this one first, in the order they appear */
    for (int i = 0; i < total && nd < MAX_FILES; i++) {
        if (!radio_channel_get(i, rc)) continue;
        const char *rest = NULL;
        if (!cl && rc->group[0]) rest = rc->group;
        else if (cl && !strncmp(rc->group, cur, cl) && rc->group[cl] == '/') rest = rc->group + cl + 1;
        if (!rest || !rest[0]) continue;
        char sub[64];
        strlcpy(sub, rest, sizeof(sub));
        char *slash = strchr(sub, '/');
        if (slash) *slash = 0;
        bool seen = false;
        for (int k = 0; k < nd && !seen; k++) seen = !strcmp(dirs[k], sub);
        if (!seen) strlcpy(dirs[nd++], sub, 64);
    }
    out_begin(r, "application/json");
    if (!cl) list_begin("/");
    else {
        strlcpy(W->tmp, "radio/", sizeof(W->tmp));
        strlcat(W->tmp, cur, sizeof(W->tmp));
        char *slash = strrchr(W->tmp, '/');
        if (slash - W->tmp == 5) W->tmp[5] = 0;             /* "radio" */
        else *slash = 0;
        list_begin(W->tmp);
    }
    bool first = true;
    for (int k = 0; k < nd; k++) {
        snprintf(W->tmp, sizeof(W->tmp), "radio/%s%s%s", cur, cl ? "/" : "", dirs[k]);
        item_folder(&first, dirs[k], W->tmp, "fa fa-folder-open-o");
    }
    for (int i = 0; i < total && !W->failed; i++) {
        if (!radio_channel_get(i, rc) || strcmp(rc->group, cur)) continue;
        out_s(first ? "{" : ",{");
        first = false;
        out_s("\"service\":\"webradio\",\"type\":\"webradio\",\"title\":");
        out_js(rc->name);
        out_f(",\"uri\":\"radio://%d\",\"icon\":\"fa fa-microphone\",\"albumart\":\"\",\"custom\":%s}", i,
              i >= radio_rp_count() ? "true" : "false");
    }
    list_end();
    return out_end();
}

static esp_err_t browse_playlists(httpd_req_t *r)
{
    char (*names)[PL_NAME_LEN] = heap_caps_malloc((size_t)PL_MAX_LISTS * PL_NAME_LEN, MALLOC_CAP_SPIRAM);
    if (!names) return send_json_error(r, "500 Internal Server Error", "out of memory");
    int n = storage_mounted(SRC_SD) ? playlist_names(names, PL_MAX_LISTS) : 0;
    out_begin(r, "application/json");
    list_begin("/");
    bool first = true;
    for (int i = 0; i < n; i++) {
        snprintf(W->tmp, sizeof(W->tmp), "playlists/%s", names[i]);
        item_folder(&first, names[i], W->tmp, "fa fa-list-ol");
        if (i == 0) {                                        /* after Favourites */
            item_folder(&first, "Saved from the radio", "radiosongs", "fa fa-heart");
            item_folder(&first, "Most played", "mostplayed", "fa fa-bar-chart");
        }
    }
    free(names);
    list_end();
    return out_end();
}

static esp_err_t browse_playlist(httpd_req_t *r, const char *name)
{
    pl_entry_t *e = heap_caps_malloc(sizeof(pl_entry_t) * PL_MAX_ENTRIES, MALLOC_CAP_SPIRAM);
    if (!e) return send_json_error(r, "500 Internal Server Error", "out of memory");
    int n = playlist_load(name, e, PL_MAX_ENTRIES);
    out_begin(r, "application/json");
    list_begin("playlists");
    for (int i = 0; i < n && !W->failed; i++) {
        out_s(i ? ",{" : "{");
        out_s("\"service\":\"mpd\",\"type\":\"song\",\"title\":");
        out_js(e[i].title);
        out_s(",\"artist\":");
        out_js(e[i].artist);
        out_s(",\"album\":");
        out_js(e[i].album);
        snprintf(W->tmp, sizeof(W->tmp), "playlists/%s/%d", name, i);
        out_s(",\"uri\":");
        out_js(W->tmp);
        out_s(",\"location\":");                              /* where the track is (marks the one playing) */
        out_js(e[i].loc);
        out_f(",\"duration\":%u,\"icon\":\"fa fa-music\",\"albumart\":\"\"}", (unsigned)e[i].dur_s);
    }
    free(e);
    list_end();
    return out_end();
}

/* songs saved from the radio, newest first: to look up, not to play */
static esp_err_t browse_songs(httpd_req_t *r)
{
    song_t *sl = heap_caps_malloc(sizeof(song_t) * SONGS_MAX, MALLOC_CAP_SPIRAM);
    if (!sl) return send_json_error(r, "500 Internal Server Error", "out of memory");
    int n = songs_load(sl, SONGS_MAX);
    out_begin(r, "application/json");
    list_begin("playlists");
    for (int i = 0; i < n && !W->failed; i++) {
        out_s(i ? ",{" : "{");
        out_s("\"service\":\"webradio\",\"type\":\"radiosong\",\"title\":");
        out_js(sl[i].title);
        out_s(",\"artist\":");
        out_js(sl[i].artist);
        out_s(",\"album\":");
        out_js(sl[i].album);
        out_s(",\"station\":");
        out_js(sl[i].station);
        out_s(",\"saved\":");
        out_js(sl[i].when);
        out_s(",\"albumart\":");
        out_js(sl[i].cover);
        out_f(",\"uri\":\"radiosongs/%d\",\"index\":%d}", i, i);
    }
    free(sl);
    list_end();
    return out_end();
}


/* ------------------------------------------------------------ music servers (UPnP / DLNA)
 * uris:  "upnp"                          the servers found on the network
 *        "upnp/<key>/0/<id>/<id>"        a folder: its server, then the folder ids from the top ("0")
 *        "upnpt/<key>/0/<id>/<id>"       a track: its folder's ids, then its own
 * <key> is 8 hex digits made from the server's UDN, so addresses still work after the servers are
 * looked for again, or after a restart. In ids, '%' and '/' are escaped (%25, %2F).
 * Tracks are played through netfile.c (/net/12.flac), as on the touchscreen's Network tab. */
#define SRV_STALE_US  (10LL * 60 * 1000000)       /* the list of servers is looked for again after this */
#define UP_NAMES      128                          /* folder names remembered, for "Servers > X > Y" */
#define UP_SUB_CAP    300                          /* entries read from each folder below one being played */
#define UP_MAX_DIRS   40                           /* folders read when playing everything below one */
#define UP_MAX_SEGS   16                           /* folder depths kept for the "where" line */

typedef struct { uint32_t key; char id[UPNP_ID_LEN]; char title[64]; } up_name_t;
static upnp_server_t *s_srv;                       /* the servers found (PSRAM) */
static int s_nsrv = -1;                            /* -1: not looked for yet */
static int64_t s_srv_at;                           /* when they were looked for */
static up_name_t *s_upn;                           /* folder names seen, oldest replaced first */
static int s_upn_next;
static bool s_rescan;                              /* this browse asked to look for servers again */

static uint32_t srv_key(const upnp_server_t *sv)
{
    const char *k = sv->udn[0] ? sv->udn : sv->location;
    uint32_t h = 2166136261u;                      /* FNV-1a */
    for (; *k; k++) { h ^= (uint8_t)*k; h *= 16777619u; }
    return h;
}

static bool srv_ready(void)
{
    if (!s_srv) s_srv = heap_caps_calloc(UPNP_MAX_SERVERS, sizeof(upnp_server_t), MALLOC_CAP_SPIRAM);
    if (!s_upn) s_upn = heap_caps_calloc(UP_NAMES, sizeof(up_name_t), MALLOC_CAP_SPIRAM);
    return s_srv && s_upn;
}

/* Look for servers (about 3 s) if it hasn't been done, if asked to, or if the list is old.
 * True if it looked. */
static bool srv_look(bool force)
{
    if (!srv_ready()) return false;
    int64_t now = esp_timer_get_time();
    if (!force && s_nsrv >= 0 && now - s_srv_at < SRV_STALE_US) return false;
    int n = upnp_discover(s_srv, UPNP_MAX_SERVERS);
    s_nsrv = n < 0 ? 0 : n;
    s_srv_at = now;
    ESP_LOGI(TAG, "%d music server(s) found", s_nsrv);
    return true;
}

/* The server with this key. Looks for the servers again (once) if it isn't in the list. */
static const upnp_server_t *srv_by_key(uint32_t key)
{
    bool looked = srv_look(false);
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < s_nsrv; i++) if (srv_key(&s_srv[i]) == key) return &s_srv[i];
        if (looked || !srv_look(true)) break;
        looked = true;
    }
    return NULL;
}

static void folder_name_put(uint32_t key, const char *id, const char *title)
{
    if (!s_upn) return;
    int slot = -1;
    for (int i = 0; i < UP_NAMES && slot < 0; i++) if (s_upn[i].key == key && !strcmp(s_upn[i].id, id)) slot = i;
    if (slot < 0) { slot = s_upn_next; s_upn_next = (s_upn_next + 1) % UP_NAMES; }
    s_upn[slot].key = key;
    strlcpy(s_upn[slot].id, id, sizeof(s_upn[slot].id));
    strlcpy(s_upn[slot].title, title, sizeof(s_upn[slot].title));
}

static const char *folder_name(uint32_t key, const char *id)
{
    for (int i = 0; s_upn && i < UP_NAMES; i++) if (s_upn[i].key == key && !strcmp(s_upn[i].id, id)) return s_upn[i].title;
    return NULL;
}

/* An id onto the end of out, escaped. False if it didn't fit. */
static bool id_add(char *out, size_t cap, const char *id)
{
    size_t o = strlen(out);
    for (; *id; id++) {
        if (o + 4 >= cap) return false;
        if (*id == '%' || *id == '/') o += (size_t)snprintf(out + o, cap - o, "%%%02X", (unsigned)(uint8_t)*id);
        else out[o++] = *id;
    }
    out[o] = 0;
    return true;
}

static int hexv(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static void id_get(const char *s, size_t n, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap; i++) {
        int h, l;
        if (s[i] == '%' && i + 2 < n && (h = hexv(s[i + 1])) >= 0 && (l = hexv(s[i + 2])) >= 0) {
            out[o++] = (char)(h * 16 + l);
            i += 2;
        } else {
            out[o++] = s[i];
        }
    }
    out[o] = 0;
}

/* A music-server uri taken apart. */
typedef struct {
    uint32_t key;
    char folder[UPNP_ID_LEN];          /* the folder's id */
    char track[UPNP_ID_LEN];           /* a track's own id ("" for a folder) */
    int depth;                         /* folder levels: 1 = the server's top */
    size_t parent_len;                 /* the uri up to the folder above (0: the server list) */
    size_t folder_len;                 /* the uri up to the end of the folder's own id */
    uint16_t off[UP_MAX_SEGS], len[UP_MAX_SEGS];   /* where each folder id is in the uri */
} up_ref_t;

static bool up_parse(const char *u, bool track, up_ref_t *r)
{
    memset(r, 0, sizeof(*r));
    const char *p = u + (track ? 6 : 5);           /* after "upnpt/" or "upnp/" */
    char *end;
    unsigned long k = strtoul(p, &end, 16);
    if (end != p + 8 || *end != '/') return false;
    r->key = (uint32_t)k;
    const char *seg[64];
    size_t len[64];
    int ns = 0;
    for (const char *q = end + 1;;) {
        const char *sl = strchr(q, '/');
        size_t l = sl ? (size_t)(sl - q) : strlen(q);
        if (!l || ns >= 64) return false;
        seg[ns] = q;
        len[ns] = l;
        ns++;
        if (!sl) break;
        q = sl + 1;
    }
    int nf = track ? ns - 1 : ns;                  /* folder levels */
    if (nf < 1) return false;
    id_get(seg[nf - 1], len[nf - 1], r->folder, sizeof(r->folder));
    if (track) id_get(seg[ns - 1], len[ns - 1], r->track, sizeof(r->track));
    r->depth = nf;
    r->parent_len = nf > 1 ? (size_t)(seg[nf - 1] - 1 - u) : 0;
    r->folder_len = (size_t)(seg[nf - 1] + len[nf - 1] - u);
    for (int i = 0; i < nf && i < UP_MAX_SEGS; i++) {
        r->off[i] = (uint16_t)(seg[i] - u);
        r->len[i] = (uint16_t)len[i];
    }
    return true;
}

/* "Servers > MiniDLNA > Music > Albums", from the names seen while browsing */
static void up_where(const char *u, const up_ref_t *r, const upnp_server_t *sv, char *out, size_t cap)
{
    snprintf(out, cap, "Servers \u203a %s", sv->name);
    for (int i = 1; i < r->depth; i++) {
        if (i >= UP_MAX_SEGS) { strlcat(out, " \u203a \u2026", cap); break; }
        char id[UPNP_ID_LEN];
        id_get(u + r->off[i], r->len[i], id, sizeof(id));
        const char *nm = folder_name(r->key, id);
        strlcat(out, " \u203a ", cap);
        strlcat(out, nm ? nm : "\u2026", cap);
    }
}

/* a list's start, with the line saying where it is */
static void up_begin(const char *prev, const char *where)
{
    out_s("{\"navigation\":{\"prev\":{\"uri\":");
    out_js(prev);
    out_s("},\"where\":");
    out_js(where);
    out_s(",\"lists\":[{\"availableListViews\":[\"list\"],\"items\":[");
}

static esp_err_t browse_servers(httpd_req_t *r)
{
    srv_look(s_rescan);
    out_begin(r, "application/json");
    up_begin("/", "Music servers");
    for (int i = 0; i < s_nsrv && !W->failed; i++) {
        out_s(i ? ",{" : "{");
        out_s("\"service\":\"upnp\",\"type\":\"folder\",\"server\":true,\"title\":");
        out_js(s_srv[i].name);
        out_f(",\"uri\":\"upnp/%08lx/0\",\"icon\":\"fa fa-server\",\"albumart\":\"\"}", (unsigned long)srv_key(&s_srv[i]));
    }
    list_end();
    return out_end();
}

static esp_err_t browse_net(httpd_req_t *r, const char *u)
{
    up_ref_t ref;
    if (!up_parse(u, false, &ref)) return send_json_error(r, "404 Not Found", "nothing to browse there");
    const upnp_server_t *sv = srv_by_key(ref.key);
    if (!sv) return send_json_error(r, "404 Not Found", "That music server isn't on the network now");
    upnp_item_t *it = heap_caps_malloc(sizeof(upnp_item_t) * MAX_FILES, MALLOC_CAP_SPIRAM);
    if (!it) return send_json_error(r, "500 Internal Server Error", "out of memory");
    int got = 0;
    uint32_t total = 0;
    const char *why = NULL;
    if (!upnp_browse(sv, ref.folder, it, MAX_FILES, &got, &total, &why)) {
        free(it);
        return send_json_error(r, "502 Bad Gateway", why ? why : "The server didn't answer");
    }
    char where[300];
    up_where(u, &ref, sv, where, sizeof(where));
    if (ref.parent_len) { memcpy(W->tmp, u, ref.parent_len); W->tmp[ref.parent_len] = 0; }
    else strlcpy(W->tmp, "upnp", sizeof(W->tmp));
    out_begin(r, "application/json");
    up_begin(W->tmp, where);
    bool first = true;
    for (int i = 0; i < got && !W->failed; i++) {
        const upnp_item_t *e = &it[i];
        if (!e->container && !e->playable) continue;          /* photos, videos, formats we can't play */
        if (e->container) {
            folder_name_put(ref.key, e->id, e->title);
            strlcpy(W->tmp, u, sizeof(W->tmp));
            strlcat(W->tmp, "/", sizeof(W->tmp));
            if (!id_add(W->tmp, URI_MAX, e->id)) continue;    /* too deep to address */
            item_folder(&first, e->title, W->tmp, "fa fa-folder-open-o");
            continue;
        }
        snprintf(W->tmp, sizeof(W->tmp), "upnpt/%s/", u + 5);
        if (!id_add(W->tmp, URI_MAX, e->id)) continue;
        out_s(first ? "{" : ",{");
        first = false;
        out_s("\"service\":\"upnp\",\"type\":\"song\",\"title\":");
        out_js(e->title);
        out_s(",\"artist\":");
        out_js(e->artist);
        out_s(",\"album\":");
        out_js(e->album);
        out_s(",\"uri\":");
        out_js(W->tmp);
        out_s(",\"location\":");                              /* the track's address (marks the one playing) */
        out_js(e->url);
        const char *ext = upnp_ext(e->mime, e->url);
        out_s(",\"trackType\":");
        out_js(ext[0] ? ext + 1 : "");
        out_f(",\"duration\":%u,\"tracknumber\":%u,\"icon\":\"fa fa-music\",\"albumart\":",
              (unsigned)e->dur_s, (unsigned)e->track);
        out_js(e->art);
        out_s("}");
    }
    free(it);
    list_end();
    return out_end();
}

/* What's gathered to play: /net paths in W->names (pointers in W->ptrs). */
typedef struct { int n, start, dirs; bool found; } gather_t;

/* The playable tracks in folder `id`, in the server's order. If it has none of its own (an artist),
 * the tracks in the folders inside it, `depth` levels down. `want`: a track whose place to note. */
static void up_gather(const upnp_server_t *sv, const char *id, const char *want, int depth, int cap, gather_t *g)
{
    if (g->n >= MAX_FILES || g->dirs >= UP_MAX_DIRS) return;
    g->dirs++;
    upnp_item_t *it = heap_caps_malloc(sizeof(upnp_item_t) * (size_t)cap, MALLOC_CAP_SPIRAM);
    if (!it) return;
    int got = 0;
    uint32_t total = 0;
    const char *why = NULL;
    if (!upnp_browse(sv, id, it, cap, &got, &total, &why)) got = 0;
    int before = g->n;
    for (int i = 0; i < got && g->n < MAX_FILES; i++) {
        if (it[i].container || !it[i].playable) continue;
        if (!netfile_add(&it[i], W->names[g->n], NAME_LEN)) continue;
        if (want && !g->found && !strcmp(it[i].id, want)) { g->start = g->n; g->found = true; }
        W->ptrs[g->n] = W->names[g->n];
        g->n++;
    }
    if (g->n == before && depth > 0)
        for (int i = 0; i < got && g->n < MAX_FILES && g->dirs < UP_MAX_DIRS; i++)
            if (it[i].container) up_gather(sv, it[i].id, NULL, depth - 1, UP_SUB_CAP, g);
    free(it);
}

/* Play a server's folder (everything in it, or below it), or a track with the rest of its folder. */
static const char *play_net(const char *u, bool track)
{
    up_ref_t ref;
    if (!up_parse(u, track, &ref)) return "nothing to play there";
    const upnp_server_t *sv = srv_by_key(ref.key);
    if (!sv) return "That music server isn't on the network now";
    gather_t g = { 0 };
    up_gather(sv, ref.folder, track ? ref.track : NULL, track ? 0 : 2, MAX_FILES, &g);
    if (!g.n) return track ? "The server didn't list that track" : "No tracks in this folder or the folders inside it";
    if (track && !g.found) return "The server didn't list that track";
    player_play_list("", W->ptrs, g.n, g.start);
    webui_host_started(WEBUI_LIST_NONE, NULL);            /* network lists aren't picked up after a restart */
    ESP_LOGI(TAG, "playing %d track(s) from %s", g.n, sv->name);
    return NULL;
}

/* One server track, given its /net path (in out). False if the server doesn't list it. */
static bool net_track_path(const char *u, char *out, size_t cap)
{
    up_ref_t ref;
    if (!up_parse(u, true, &ref)) return false;
    const upnp_server_t *sv = srv_by_key(ref.key);
    if (!sv) return false;
    upnp_item_t *it = heap_caps_malloc(sizeof(upnp_item_t) * MAX_FILES, MALLOC_CAP_SPIRAM);
    if (!it) return false;
    int got = 0;
    uint32_t total = 0;
    const char *why = NULL;
    bool ok = false;
    if (upnp_browse(sv, ref.folder, it, MAX_FILES, &got, &total, &why))
        for (int i = 0; i < got && !ok; i++)
            if (!it[i].container && it[i].playable && !strcmp(it[i].id, ref.track)) ok = netfile_add(&it[i], out, cap);
    free(it);
    return ok;
}

/* A playlist's network track, given a /net path. */
static bool pl_net_path(const pl_entry_t *e, char *out, size_t cap)
{
    upnp_item_t *it = heap_caps_calloc(1, sizeof(upnp_item_t), MALLOC_CAP_SPIRAM);
    if (!it) return false;
    strlcpy(it->url, e->loc, sizeof(it->url));
    strlcpy(it->mime, e->mime, sizeof(it->mime));
    strlcpy(it->title, e->title, sizeof(it->title));
    strlcpy(it->artist, e->artist, sizeof(it->artist));
    strlcpy(it->album, e->album, sizeof(it->album));
    strlcpy(it->art, e->art, sizeof(it->art));
    it->dur_s = e->dur_s;
    bool ok = netfile_add(it, out, cap);
    free(it);
    return ok;
}


/* ------------------------------------------------------------ the bit-perfect check (verify.h) */
#define BP_LIST 100                              /* failed tracks listed */

static esp_err_t bitperfect_get(httpd_req_t *r)
{
    static const char *const k[] = { "", "checking", "verified", "failed", "altered" };
    vfy_status_t vs;
    verify_get_status(&vs);
    vfy_failed_t *fl = heap_caps_malloc(sizeof(vfy_failed_t) * BP_LIST, MALLOC_CAP_SPIRAM);
    int n = fl ? verify_failed_list(fl, BP_LIST) : 0;
    out_begin(r, "application/json");
    out_f("{\"show\":\"%s\",\"verified\":%lu,\"failed\":%lu,\"altered\":%lu,\"last\":",
          vs.show <= VFY_ALTERED ? k[vs.show] : "", (unsigned long)vs.verified, (unsigned long)vs.failed,
          (unsigned long)vs.altered);
    if (vs.last == VFY_NONE) out_s("null");
    else {
        out_f("{\"result\":\"%s\",\"title\":", vs.last <= VFY_ALTERED ? k[vs.last] : "");
        out_js(vs.last_title);
        out_s(",\"artist\":");
        out_js(vs.last_artist);
        out_s(",\"why\":");
        out_js(vs.last_why);
        out_f(",\"ago\":%ld}", (long)((esp_timer_get_time() - vs.last_us) / 1000000));
    }
    out_s(",\"failedList\":[");
    for (int i = 0; i < n && !W->failed; i++) {
        out_s(i ? ",{\"when\":" : "{\"when\":");
        out_js(fl[i].when);
        out_s(",\"title\":");
        out_js(fl[i].title);
        out_s(",\"artist\":");
        out_js(fl[i].artist);
        out_s(",\"where\":");
        out_js(fl[i].where);
        out_s("}");
    }
    out_s("]}");
    free(fl);
    return out_end();
}

/* POST {"action":"clear"}: forget the list of tracks that failed */
static esp_err_t bitperfect_post(httpd_req_t *r)
{
    char *body = read_body(r);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);
    const char *act = j ? cJSON_GetStringValue(cJSON_GetObjectItem(j, "action")) : NULL;
    bool ok = act && !strcmp(act, "clear");
    cJSON_Delete(j);
    if (!ok) return send_json_error(r, "400 Bad Request", "expected {\"action\":\"clear\"}");
    verify_failed_clear();                                   /* no list is fine too */
    return send_ok(r, "clear");
}

/* ------------------------------------------------------------ the album index (albums.h) */
static httpd_handle_t s_httpd;
static const char *play_uri(const char *u, const cJSON *list, int index);

static void play_album_work(void *arg)                   /* on the web server's task */
{
    char *u = arg;
    const char *why = W ? play_uri(u, NULL, -1) : "The web remote isn't running";
    if (why) {
        ESP_LOGW(TAG, "album %s: %s", u, why);
        webui_host_notice(why);
    }
    free(u);
}

bool webui_play_album(const char *uri)
{
    if (!s_httpd || !uri || !uri[0]) return false;
    char *u = strdup(uri);
    if (!u) return false;
    if (httpd_queue_work(s_httpd, play_album_work, u) != ESP_OK) { free(u); return false; }
    return true;
}

/* GET /api/v1/albums: every album in shelf order, and how the index is coming along.
 * ?status=1: only how it's coming along. */
static esp_err_t albums_get_h(httpd_req_t *r)
{
    static const char *const st[] = { "idle", "sd", "servers", "covers" };
    char v[8];
    bool only_status = read_query(r) && qval("status", v, sizeof(v)) && v[0] == '1';
    albums_status_t s;
    albums_get_status(&s);
    out_begin(r, "application/json");
    out_f("{\"state\":\"%s\",\"count\":%d,\"covers\":%d,\"todo\":%d,\"done\":%d,\"ago\":%ld,\"doing\":",
          s.state <= ALB_COVERS ? st[s.state] : "", s.count, s.covers, s.todo, s.done,
          s.last_us ? (long)((esp_timer_get_time() - s.last_us) / 1000000) : -1L);
    out_js(s.doing);
    if (only_status) { out_s("}"); return out_end(); }
    out_s(",\"albums\":[");
    album_t *a = heap_caps_malloc(sizeof(album_t), MALLOC_CAP_SPIRAM);
    for (int i = 0; a && !W->failed && albums_get(i, a); i++) {
        out_f("%s{\"k\":\"%s\",\"artist\":", i ? "," : "", a->key);
        out_js(a->artist);
        out_s(",\"album\":");
        out_js(a->album);
        out_s(",\"uri\":");
        out_js(a->uri);
        if (a->cover) out_f(",\"cover\":\"/albumcover?k=%s&v=%lu\"}", a->key, (unsigned long)a->ver);
        else out_s(",\"cover\":\"\"}");
    }
    free(a);
    out_s("]}");
    return out_end();
}

/* POST {"action":"refresh"}: look through the card and the servers again now;
 * {"action":"covers"}: that, and make every cover again (step 44b) */
static esp_err_t albums_post(httpd_req_t *r)
{
    char *body = read_body(r);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);
    const char *act = j ? cJSON_GetStringValue(cJSON_GetObjectItem(j, "action")) : NULL;
    bool covers = act && !strcmp(act, "covers");
    bool ok = covers || (act && !strcmp(act, "refresh"));
    cJSON_Delete(j);
    if (!ok) return send_json_error(r, "400 Bad Request", "expected {\"action\":\"refresh\"} or {\"action\":\"covers\"}");
    if (covers) albums_remake_covers();
    else albums_refresh();
    return send_ok(r, covers ? "covers" : "refresh");
}

/* GET /albumcover?k=<key>&v=<version>: an album's cover from the card. The address changes when
 * the cover does, so browsers may keep it for good. */
static esp_err_t albumcover(httpd_req_t *r)
{
    char k[12], path[64];
    FILE *f = NULL;
    if (read_query(r) && qval("k", k, sizeof(k)) && albums_cover_path(k, path, sizeof(path))) f = fopen(path, "rb");
    if (!f) {
        httpd_resp_set_status(r, HTTPD_404);
        httpd_resp_set_type(r, "text/plain");
        httpd_resp_set_hdr(r, "Cache-Control", "no-store");
        return httpd_resp_send(r, "no cover", HTTPD_RESP_USE_STRLEN);
    }
    httpd_resp_set_type(r, "image/jpeg");
    httpd_resp_set_hdr(r, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(r, "Cache-Control", "max-age=31536000, immutable");
    esp_err_t e = ESP_OK;
    size_t n;
    while (e == ESP_OK && (n = fread(W->out, 1, OUT_CAP, f)) > 0) e = httpd_resp_send_chunk(r, W->out, (ssize_t)n);
    fclose(f);
    if (e == ESP_OK) e = httpd_resp_send_chunk(r, NULL, 0);
    return e;
}

/* POST {"action":"remove","index":n} */
static esp_err_t songs_post(httpd_req_t *r)
{
    char *body = read_body(r);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);
    const char *act = j ? cJSON_GetStringValue(cJSON_GetObjectItem(j, "action")) : NULL;
    const cJSON *ix = j ? cJSON_GetObjectItem(j, "index") : NULL;
    bool ok = act && !strcmp(act, "remove") && cJSON_IsNumber(ix) && songs_remove(ix->valueint);
    cJSON_Delete(j);
    if (!ok) return send_json_error(r, "400 Bad Request", "Couldn't remove that song");
    return send_ok(r, "remove");
}

/* ------------------------------------------------------------ most played (step 59) */
/* The top 20 tracks, most played first, with the top albums as a folder above them. A track's uri is
 * "mostplayed/<n>": playing it plays the 20 in order from there. */
static esp_err_t browse_most(httpd_req_t *r)
{
    play_t *t = heap_caps_malloc(sizeof(play_t) * PLAYS_TOP, MALLOC_CAP_SPIRAM);
    if (!t) return send_json_error(r, "500 Internal Server Error", "out of memory");
    int n = plays_top(t, PLAYS_TOP);
    out_begin(r, "application/json");
    list_begin("playlists");
    bool first = true;
    if (n) item_folder(&first, "Top 20 albums", "mostplayed/albums", "fa fa-bar-chart");
    for (int i = 0; i < n && !W->failed; i++) {
        out_s(first ? "{" : ",{");
        first = false;
        out_s("\"service\":\"mpd\",\"type\":\"song\",\"title\":");
        out_js(t[i].e.title);
        out_s(",\"artist\":");
        out_js(t[i].e.artist);
        out_s(",\"album\":");
        out_js(t[i].e.album);
        out_f(",\"uri\":\"mostplayed/%d\",\"location\":", i);
        out_js(t[i].e.loc);
        out_s(",\"last\":");
        out_js(t[i].last);
        out_f(",\"plays\":%lu,\"rank\":%d,\"duration\":%u,\"icon\":\"fa fa-music\",\"albumart\":\"\"}",
              (unsigned long)t[i].count, i + 1, (unsigned)t[i].e.dur_s);
    }
    free(t);
    list_end();
    return out_end();
}

/* The top 20 albums, as folders that open (and play) the album itself: its folder on the card or drive,
 * or the music server's, found through the album index. Albums that can't be found are left out. */
static esp_err_t browse_most_albums(httpd_req_t *r)
{
    play_album_t *al = heap_caps_malloc(sizeof(play_album_t) * PLAYS_TOP, MALLOC_CAP_SPIRAM);
    char (*uri)[400] = heap_caps_calloc(PLAYS_TOP, 400, MALLOC_CAP_SPIRAM);
    char (*key)[2][9] = heap_caps_calloc(PLAYS_TOP, sizeof(*key), MALLOC_CAP_SPIRAM);
    if (!al || !uri || !key) {
        free(al); free(uri); free(key);
        return send_json_error(r, "500 Internal Server Error", "out of memory");
    }
    int n = plays_top_albums(al, PLAYS_TOP);
    int want = 0;
    for (int i = 0; i < n; i++) {
        if (al[i].loc[0] == '/') {                           /* the card or drive: the track's folder */
            strlcpy(uri[i], al[i].loc, sizeof(uri[i]));
            char *sl = strrchr(uri[i], '/');
            if (sl) *sl = 0;
        } else {                                             /* a music server: look in the album index */
            albums_key_for(al[i].artist, al[i].album, key[i][0]);
            albums_key_for("Various Artists", al[i].album, key[i][1]);
            want++;
        }
    }
    album_t *a = &W->po_album;
    for (int k = 0, na = albums_count(); want && k < na; k++) {
        if (!albums_get(k, a) || !a->src) continue;
        for (int i = 0; i < n; i++)
            if (!uri[i][0] && al[i].loc[0] != '/' && (!strcmp(a->key, key[i][0]) || !strcmp(a->key, key[i][1]))) {
                strlcpy(uri[i], a->uri, sizeof(uri[i]));
                want--;
            }
    }
    out_begin(r, "application/json");
    list_begin("mostplayed");
    bool first = true;
    for (int i = 0, rank = 0; i < n && !W->failed; i++) {
        if (!uri[i][0]) continue;
        out_s(first ? "{" : ",{");
        first = false;
        out_s("\"service\":\"mpd\",\"type\":\"folder\",\"title\":");
        out_js(al[i].album);
        out_s(",\"artist\":");
        out_js(al[i].artist);
        out_s(",\"uri\":");
        out_js(uri[i]);
        out_s(",\"last\":");
        out_js(al[i].last);
        out_f(",\"plays\":%lu,\"rank\":%d,\"icon\":\"fa fa-folder-open-o\",\"albumart\":\"\"}",
              (unsigned long)al[i].count, ++rank);
    }
    free(al);
    free(uri);
    free(key);
    list_end();
    return out_end();
}

/* POST /api/v1/plays {"action":"clear"}: forget every count */
static esp_err_t plays_post(httpd_req_t *r)
{
    char *body = read_body(r);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);
    const char *act = j ? cJSON_GetStringValue(cJSON_GetObjectItem(j, "action")) : NULL;
    bool clear = act && !strcmp(act, "clear");
    cJSON_Delete(j);
    if (!clear) return send_json_error(r, "400 Bad Request", "expected {\"action\":\"clear\"}");
    if (!storage_mounted(SRC_SD)) return send_json_error(r, "409 Conflict", "There's no SD card: the counts are kept there");
    if (!plays_clear()) return send_json_error(r, "500 Internal Server Error", "Couldn't write to the SD card");
    return send_ok(r, "clear");
}

static esp_err_t browse_uri(httpd_req_t *r, const char *u)
{
    int num;
    const char *rest;
    switch (uri_kind(u, &num, &rest)) {
    case U_ROOT:      return browse_root(r);
    case U_LOCAL:     return browse_local(r, u);
    case U_RADIO_DIR: return browse_radio(r, rest);
    case U_PLAYLISTS: return browse_playlists(r);
    case U_PLAYLIST:  return browse_playlist(r, rest);
    case U_SONGS:     return browse_songs(r);
    case U_MOST:      return browse_most(r);
    case U_MOST_ALB:  return browse_most_albums(r);
    case U_SERVERS:   return browse_servers(r);
    case U_NET_DIR:   return browse_net(r, u);
    default:          return send_json_error(r, "404 Not Found", "nothing to browse there");
    }
}

static esp_err_t browse_get(httpd_req_t *r)
{
    read_query(r);
    if (!qval("uri", W->uri, sizeof(W->uri))) W->uri[0] = 0;
    char v[8];
    s_rescan = qval("rescan", v, sizeof(v)) && (v[0] == '1' || v[0] == 't');
    return browse_uri(r, W->uri);
}

/* POST {"uri": ...}: for paths too long to go in the address */
static esp_err_t browse_post(httpd_req_t *r)
{
    char *body = read_body(r);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);
    const cJSON *u = j ? cJSON_GetObjectItem(j, "uri") : NULL;
    strlcpy(W->uri, cJSON_IsString(u) ? u->valuestring : "", sizeof(W->uri));
    s_rescan = j && cJSON_IsTrue(cJSON_GetObjectItem(j, "rescan"));    /* music servers: look again */
    cJSON_Delete(j);
    return browse_uri(r, W->uri);
}

/* ------------------------------------------------------------ playing */
/* Play the tracks in a folder, starting with `file` (a name in it, or NULL for the first). */
static bool play_folder(const char *dir, const char *file)
{
    int n = read_folder(dir, false);
    if (n <= 0 && !file) {                                   /* no tracks of its own (an artist): everything below */
        n = tree_collect(dir, W->names, MAX_FILES);
        if (n <= 0) return false;
        for (int i = 0; i < n; i++) W->ptrs[i] = W->names[i];
        player_play_list("", W->ptrs, n, 0);
        webui_host_started(WEBUI_LIST_TREE, dir);
        ESP_LOGI(TAG, "playing %d tracks under %s", n, dir);
        return true;
    }
    if (n <= 0) return false;
    int start = 0;
    for (int k = 0; k < n; k++) {
        int i = W->order[k];
        W->ptrs[k] = W->names[i];
        if (file && !strcmp(W->names[i], file)) start = k;
    }
    player_play_list(dir, W->ptrs, n, start);
    webui_host_started(WEBUI_LIST_FOLDER, dir);
    return true;
}

/* A station, with the others in its folder for next / previous. A folder: its first station. */
static bool play_radio(int chan, const char *group)
{
    radio_channel_t *rc = &W->rc;
    if (chan >= 0) {
        if (!radio_channel_get(chan, rc)) return false;
        group = rc->group;
    }
    char g[64];
    strlcpy(g, group, sizeof(g));
    int n = 0, start = 0, total = radio_channel_count();
    for (int i = 0; i < total && n < MAX_CHANS; i++) {
        if (!radio_channel_get(i, rc) || strcmp(rc->group, g)) continue;
        if (i == chan) start = n;
        W->chans[n++] = i;
    }
    if (!n) return false;
    player_play_radio_list(W->chans, n, start);
    webui_host_started(WEBUI_LIST_RADIO, NULL);
    return true;
}

/* Volumio's "list" + "index": play exactly those tracks (local files only). */
static bool play_given_list(const cJSON *list, int index)
{
    int n = 0, start = 0, i = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, list) {
        const cJSON *u = cJSON_GetObjectItem(it, "uri");
        if (cJSON_IsString(u) && n < MAX_FILES && strlen(u->valuestring) < NAME_LEN &&
            local_ok(u->valuestring) && playable(u->valuestring)) {
            if (i == index) start = n;
            strlcpy(W->names[n], u->valuestring, NAME_LEN);
            W->ptrs[n] = W->names[n];
            n++;
        }
        i++;
    }
    if (n < 2) return false;                                 /* one track: its folder is better */
    player_play_list("", W->ptrs, n, start);
    webui_host_started(WEBUI_LIST_NONE, NULL);
    return true;
}

static const char *play_uri(const char *u, const cJSON *list, int index)
{
    int num;
    const char *rest;
    char name[PL_NAME_LEN];
    struct stat sb;
    player_set_origin(PL_FROM_OTHER);                        /* Play on: playlists and the like aren't followed */
    switch (uri_kind(u, &num, &rest)) {
    case U_STATION:   return play_radio(num, NULL) ? NULL : "station not found";
    case U_RADIO_DIR: return rest[0] && play_radio(-1, rest) ? NULL : "no stations in that folder";
    case U_PLAYLIST:
    case U_PL_ENTRY:
        pl_name_of(rest, name, sizeof(name));
        if (num < 0) strlcpy(name, rest, sizeof(name));
        return webui_host_play_playlist(name, num < 0 ? 0 : num) ? NULL : "playlist can't be played";
    case U_LOCAL:
        if (stat(u, &sb) != 0) return "not found";
        if (S_ISDIR(sb.st_mode)) {                           /* a folder (an album, from the shelf or the list) */
            player_set_origin(PL_FROM_ALBUM);
            if (play_folder(u, NULL)) return NULL;
            player_set_origin(PL_FROM_OTHER);
            return "No tracks in this folder or the folders inside it";
        }
        if (!playable(u)) return "can't play that kind of file";
        if (list && cJSON_IsArray(list) && play_given_list(list, index)) return NULL;
        player_set_origin(PL_FROM_TRACK);                    /* a track, with the rest of its folder */
        strlcpy(W->tmp, u, sizeof(W->tmp));
        char *slash = strrchr(W->tmp, '/');
        *slash = 0;
        return play_folder(W->tmp, slash + 1) ? NULL : "not found";
    case U_MOST:                                             /* most played: the 20, from that one */
        return webui_host_play_most(num < 0 ? 0 : num) ? NULL : "can't play that";
    case U_NET_DIR:
    case U_NET_TRACK: {
        player_set_origin(uri_kind(u, &num, &rest) == U_NET_DIR ? PL_FROM_ALBUM : PL_FROM_TRACK);
        const char *why = play_net(u, uri_kind(u, &num, &rest) == U_NET_TRACK);
        if (why) player_set_origin(PL_FROM_OTHER);
        return why;
    }
    default:
        return "nothing to play there";
    }
}

/* ------------------------------------------------------------ Play on (step 44)
 * When a list started from an album or a track ends, with Repeat set to "Play on", the player asks
 * (player_set_more_cb) for more from the same source, and this answers on the web server's task (it
 * shares W with the other handlers):
 *   shuffle off: the next album in shelf order (the album index's order), round to the start at the end;
 *   shuffle on, started from an album: a random album, each played once before any comes round again;
 *   shuffle on, started from a track: a random track from any album there, none of the last 200 again.
 * The source is the SD card or one music server, as the album index knows them (not the USB drive).
 * What has been played is kept in PSRAM (under 13 KB) and on the card, so a restart doesn't forget it. */
#define PO_RECENT    200                         /* tracks remembered */
#define PO_FILE      "/sdcard/.albums/playon.bin"
#define PO_MAGIC     0x504f4e31u                 /* "PON1" */
typedef struct {
    uint32_t magic;
    uint16_t n_played, recent_pos;
    uint16_t n_recent, spare;
    uint32_t recent[PO_RECENT];                  /* random tracks: a fingerprint of each */
    uint32_t played[ALBUMS_MAX];                 /* random albums: the keys played this time round */
} po_state_t;
static po_state_t *s_po;
typedef struct { pl_origin_t origin; bool shuffle; char path[DIR_LEN_PO]; } po_ask_t;

static uint32_t po_hash(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++) { h ^= (uint8_t)*s; h *= 16777619u; }
    return h;
}

static bool po_ready(void)
{
    if (s_po) return true;
    s_po = heap_caps_calloc(1, sizeof(po_state_t), MALLOC_CAP_SPIRAM);
    if (!s_po) return false;
    FILE *f = fopen(PO_FILE, "rb");
    if (f) {
        if (fread(s_po, 1, sizeof(*s_po), f) != sizeof(*s_po) || s_po->magic != PO_MAGIC ||
            s_po->n_played > ALBUMS_MAX || s_po->n_recent > PO_RECENT || s_po->recent_pos >= PO_RECENT)
            memset(s_po, 0, sizeof(*s_po));
        fclose(f);
    }
    s_po->magic = PO_MAGIC;
    return true;
}

static void po_save(void)
{
    FILE *f = fopen(PO_FILE, "wb");                      /* the folder is the album index's */
    if (!f) return;
    fwrite(s_po, 1, sizeof(*s_po), f);
    fclose(f);
}

/* A track's fingerprint: a server's track by its web address (its /net name changes each time). */
static uint32_t po_track_hash(const char *path)
{
    if (netfile_is(path) && netfile_lookup(path, &W->po_nt)) return po_hash(W->po_nt.url);
    return po_hash(path);
}

static uint32_t po_key(const char *hex) { return (uint32_t)strtoul(hex, NULL, 16); }

static bool po_played(uint32_t k)
{
    for (int i = 0; i < s_po->n_played; i++) if (s_po->played[i] == k) return true;
    return false;
}

static void po_mark_album(uint32_t k)
{
    if (!po_played(k) && s_po->n_played < ALBUMS_MAX) s_po->played[s_po->n_played++] = k;
}

static bool po_recent(uint32_t h, int limit)
{
    for (int i = 0; i < s_po->n_recent && i < limit; i++) {
        int j = (s_po->recent_pos - 1 - i + PO_RECENT) % PO_RECENT;     /* newest first */
        if (s_po->recent[j] == h) return true;
    }
    return false;
}

static void po_mark_track(uint32_t h)
{
    s_po->recent[s_po->recent_pos] = h;
    s_po->recent_pos = (uint16_t)((s_po->recent_pos + 1) % PO_RECENT);
    if (s_po->n_recent < PO_RECENT) s_po->n_recent++;
}

/* "scheme://host:port" of a web address, for matching a track to its server. */
static void host_of(const char *url, char *out, size_t cap)
{
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    const char *e = strchr(p, '/');
    size_t n = e ? (size_t)(e - url) : strlen(url);
    if (n >= cap) n = cap - 1;
    memcpy(out, url, n);
    out[n] = 0;
}

/* Where a track is: the source (0 = the SD card, else a server's key; false if neither, e.g. the USB
 * drive) and the album it's in (its place in the index, -1 if not found). */
static bool po_locate(const char *path, uint32_t *src, int *album)
{
    *album = -1;
    album_t *a = &W->po_album;
    int n = albums_count();
    if (netfile_is(path)) {
        netfile_track_t *nt = &W->po_nt;
        if (!netfile_lookup(path, nt)) return false;
        char th[96], sh[96];
        host_of(nt->url, th, sizeof(th));
        srv_look(false);
        bool found = false;
        for (int i = 0; i < s_nsrv && !found; i++) {
            host_of(s_srv[i].control, sh, sizeof(sh));
            if (!strcasecmp(th, sh)) { *src = srv_key(&s_srv[i]); found = true; }
        }
        if (!found) return false;
        char key[9];
        albums_key_for(nt->artist, nt->album, key);
        for (int i = 0; i < n; i++)
            if (albums_get(i, a) && a->src == *src && !strcmp(a->key, key)) { *album = i; break; }
        for (int i = 0; i < n && *album < 0 && nt->album[0]; i++)   /* a compilation: the album's name alone */
            if (albums_get(i, a) && a->src == *src && !strcasecmp(a->album, nt->album)) *album = i;
        return true;
    }
    if (strncmp(path, "/sdcard/", 8)) return false;
    *src = 0;
    size_t best = 0;
    for (int i = 0; i < n; i++) {                        /* the album whose folder holds it most closely */
        if (!albums_get(i, a) || a->src != 0) continue;
        size_t l = strlen(a->uri);
        if (l > best && !strncmp(path, a->uri, l) && path[l] == '/') { best = l; *album = i; }
    }
    return true;
}

/* An album's tracks into W->ptrs (and *dir: the folder they're in, or "" for whole paths). */
static int po_tracks(const album_t *a, const char **dir)
{
    *dir = "";
    if (a->src == 0) {
        int n = read_folder(a->uri, false);
        if (n > 0) {
            for (int k = 0; k < n; k++) W->ptrs[k] = W->names[W->order[k]];
            strlcpy(W->po_dir, a->uri, sizeof(W->po_dir));
            *dir = W->po_dir;
            return n;
        }
        n = tree_collect(a->uri, W->names, MAX_FILES);     /* an album in parts: CD1, CD2 ... */
        for (int i = 0; i < n; i++) W->ptrs[i] = W->names[i];
        return n < 0 ? 0 : n;
    }
    up_ref_t ref;
    if (!up_parse(a->uri, false, &ref)) return 0;
    const upnp_server_t *sv = srv_by_key(ref.key);
    if (!sv) return 0;
    gather_t g = { 0 };
    up_gather(sv, ref.folder, NULL, 2, MAX_FILES, &g);
    return g.n;
}

/* A random album from src that isn't `not` (and, with fresh, hasn't been played this time round). */
static int po_pick_album(uint32_t src, int not, bool fresh)
{
    album_t *a = &W->po_album;
    int n = albums_count(), cands = 0;
    for (int i = 0; i < n; i++)
        if (i != not && albums_get(i, a) && a->src == src && (!fresh || !po_played(po_key(a->key)))) cands++;
    if (!cands) return -1;
    int want = (int)(esp_random() % (uint32_t)cands);
    for (int i = 0; i < n; i++)
        if (i != not && albums_get(i, a) && a->src == src && (!fresh || !po_played(po_key(a->key))))
            if (want-- == 0) return i;
    return -1;
}

static void po_work(void *arg)
{
    po_ask_t *q = arg;
    uint32_t src = 0;
    int cur = -1, n = 0;
    const char *dir = "";
    const char *why = NULL;
    album_t *a = &W->po_album;
    bool append = false;
    if (!po_ready()) why = "no memory";
    else if (!po_locate(q->path, &src, &cur)) why = "the album index doesn't cover that source";
    else if (!q->shuffle) {                                   /* the next album in shelf order */
        int total = albums_count();
        if (cur < 0) why = "couldn't find its album in the index";
        for (int k = 1; !why && k <= total; k++) {
            int i = (cur + k) % total;
            if (!albums_get(i, a) || a->src != src) continue;
            n = po_tracks(a, &dir);
            if (n > 0) break;                                 /* an empty or missing album: the one after */
        }
        if (!why && n <= 0) why = "no other album with tracks";
    } else if (q->origin == PL_FROM_ALBUM) {                  /* random albums */
        if (cur >= 0 && albums_get(cur, a)) po_mark_album(po_key(a->key));
        for (int tries = 0; tries < 8 && n <= 0; tries++) {
            int i = po_pick_album(src, cur, true);
            if (i < 0) {                                      /* all played: a new round */
                s_po->n_played = 0;
                if (cur >= 0 && albums_get(cur, a)) po_mark_album(po_key(a->key));
                i = po_pick_album(src, cur, true);
            }
            if (i < 0 || !albums_get(i, a)) break;
            po_mark_album(po_key(a->key));
            n = po_tracks(a, &dir);
        }
        if (n <= 0) why = "no other album with tracks";
        else po_save();
    } else {                                                  /* random tracks */
        append = true;
        uint32_t last = po_track_hash(q->path);              /* the track playing now counts as played */
        if (!po_recent(last, 1)) po_mark_track(last);
        for (int tries = 0; tries < 12 && n <= 0; tries++) {
            int i = po_pick_album(src, -1, false);
            if (i < 0 || !albums_get(i, a)) break;
            int m = po_tracks(a, &dir);
            if (m <= 0) continue;
            for (int t = 0; t < 4; t++) {
                int j = (int)(esp_random() % (uint32_t)m);
                char whole[DIR_LEN_PO];
                if (dir[0]) snprintf(whole, sizeof(whole), "%s/%s", dir, W->ptrs[j]);
                else strlcpy(whole, W->ptrs[j], sizeof(whole));
                /* a server's track: its web address is the same each time (its /net name isn't) */
                uint32_t h = po_track_hash(whole);
                if (po_recent(h, PO_RECENT) && tries < 11) continue;   /* a small library: in the end, any */
                po_mark_track(h);
                strlcpy(W->po_dir, whole, sizeof(W->po_dir));
                W->ptrs[0] = W->po_dir;
                dir = "";
                n = 1;
                break;
            }
        }
        if (n <= 0) why = "no track found";
        else po_save();
    }
    if (why) {
        ESP_LOGW(TAG, "play on: nothing more after %s (%s)", q->path, why);
        player_offer_next(NULL, NULL, 0, false);
    } else {
        if (append) ESP_LOGI(TAG, "play on: a random track: %s (from %s - %s)", W->ptrs[0], a->artist, a->album);
        else ESP_LOGI(TAG, "play on: next album: %s - %s (%d tracks)", a->artist, a->album, n);
        player_offer_next(dir, W->ptrs, n, append);
    }
    free(q);
}

/* the player's question (player.h): answered on the web server's task */
static void po_ask(pl_origin_t origin, const char *last_path, bool shuffle)
{
    po_ask_t *q = s_httpd ? heap_caps_malloc(sizeof(po_ask_t), MALLOC_CAP_SPIRAM) : NULL;   /* not internal RAM */
    if (q) {
        q->origin = origin;
        q->shuffle = shuffle;
        strlcpy(q->path, last_path, sizeof(q->path));
        if (httpd_queue_work(s_httpd, po_work, q) == ESP_OK) return;
        free(q);
    }
    player_offer_next(NULL, NULL, 0, false);
}

static esp_err_t replace_and_play(httpd_req_t *r)
{
    char *body = read_body(r);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);
    if (!j) return send_json_error(r, "400 Bad Request", "expected JSON {\"item\":{\"uri\":...}}");
    const cJSON *item = cJSON_GetObjectItem(j, "item");
    const cJSON *u = cJSON_GetObjectItem(item ? item : j, "uri");
    const cJSON *idx = cJSON_GetObjectItem(j, "index");
    const char *why = "no uri";
    if (cJSON_IsString(u)) {
        strlcpy(W->uri, u->valuestring, sizeof(W->uri));
        why = play_uri(W->uri, cJSON_GetObjectItem(j, "list"), cJSON_IsNumber(idx) ? idx->valueint : -1);
    }
    cJSON_Delete(j);
    if (why) return send_json_error(r, "404 Not Found", why);
    out_begin(r, "application/json");
    out_s("{\"response\":\"success\"}");
    return out_end();
}

/* POST {"uri":...,"next":true} (or a list of them): after the track playing, or at the end */
static esp_err_t add_to_queue(httpd_req_t *r)
{
    char *body = read_body(r);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);
    if (!j) return send_json_error(r, "400 Bad Request", "expected JSON {\"uri\":...}");
    int added = 0;
    const cJSON *one = cJSON_IsArray(j) ? j->child : j;
    for (; one; one = cJSON_IsArray(j) ? one->next : NULL) {
        const cJSON *u = cJSON_GetObjectItem(one, "uri");
        const cJSON *nx = cJSON_GetObjectItem(one, "next");
        if (!cJSON_IsString(u)) continue;
        int num;
        const char *rest;
        const char *path = NULL;
        ukind_t k = uri_kind(u->valuestring, &num, &rest);
        pl_entry_t *e = NULL;
        char netp[40];
        if (k == U_LOCAL && playable(u->valuestring)) path = u->valuestring;
        else if (k == U_NET_TRACK) {                         /* a music server's track */
            if (net_track_path(u->valuestring, netp, sizeof(netp))) path = netp;
        } else if (k == U_PL_ENTRY) {                        /* a playlist's track: SD, USB or a music server's */
            char name[PL_NAME_LEN];
            pl_name_of(rest, name, sizeof(name));
            if (num < PL_MAX_ENTRIES) e = heap_caps_malloc(sizeof(pl_entry_t) * (num + 1), MALLOC_CAP_SPIRAM);
            if (e && playlist_load(name, e, num + 1) > num) {
                if (e[num].loc[0] == '/') path = e[num].loc;
                else if (!strncasecmp(e[num].loc, "http", 4) && pl_net_path(&e[num], netp, sizeof(netp))) path = netp;
            }
        } else if (k == U_MOST && num >= 0) {                /* a most played track (step 59) */
            play_t *pt = heap_caps_malloc(sizeof(play_t), MALLOC_CAP_SPIRAM);
            if (pt && plays_get_top(num, pt)) {
                e = heap_caps_malloc(sizeof(pl_entry_t), MALLOC_CAP_SPIRAM);
                if (e) {
                    *e = pt->e;
                    if (e->loc[0] == '/') path = e->loc;
                    else if (!strncasecmp(e->loc, "http", 4) && pl_net_path(e, netp, sizeof(netp))) path = netp;
                }
            }
            free(pt);
        }
        if (path) {
            player_queue(path, cJSON_IsTrue(nx));
            added++;
        }
        free(e);
    }
    cJSON_Delete(j);
    if (!added) return send_json_error(r, "404 Not Found", "That track can't be queued");
    return send_ok(r, "addToQueue");
}

/* ------------------------------------------------------------ your stations (stations.txt) */
#define ST_FILE_MAX (64 * 1024)                  /* what radio.c reads of the file */
#define ST_MAX      100                          /* stations it keeps */

/* the whole file (PSRAM, caller frees), with room for `extra` more; *len 0 if there's no file yet */
static char *st_read(const char *path, size_t *len, size_t extra)
{
    char *b = heap_caps_malloc(ST_FILE_MAX + extra + 1, MALLOC_CAP_SPIRAM);
    *len = 0;
    if (!b) return NULL;
    FILE *f = fopen(path, "rb");
    if (f) {
        *len = fread(b, 1, ST_FILE_MAX + 1, f);
        fclose(f);
    }
    b[*len] = 0;
    return b;
}

/* Replace the file safely: new text to .tmp, the old file kept as .bak, then the swap. */
static bool st_write(const char *path, const char *text, size_t len)
{
    char tmp[64], bak[64];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    snprintf(bak, sizeof(bak), "%s.bak", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(text, 1, len, f) == len;
    ok = (fclose(f) == 0) && ok;
    if (!ok) { remove(tmp); return false; }
    struct stat sb;
    bool had = stat(path, &sb) == 0;
    if (had) {
        remove(bak);
        if (rename(path, bak) != 0) { remove(tmp); return false; }
    }
    if (rename(tmp, path) != 0) {
        if (had) rename(bak, path);                          /* put the old one back */
        remove(tmp);
        return false;
    }
    return true;
}

/* where new stations go: the SD card, else the USB drive */
static bool st_path(char *out, size_t cap)
{
    source_t s = storage_mounted(SRC_SD) ? SRC_SD : storage_mounted(SRC_USB) ? SRC_USB : SRC_COUNT;
    if (s == SRC_COUNT) return false;
    snprintf(out, cap, "%s/stations.txt", storage_root(s));
    return true;
}

/* GET: the folders there are (for the "add a station" form) */
static esp_err_t stations_get(httpd_req_t *r)
{
    radio_load_stations();
    radio_channel_t *rc = &W->rc;
    char (*seen)[64] = (char (*)[64])W->names;
    int ns = 0, total = radio_channel_count();
    for (int i = radio_rp_count(); i < total && ns < MAX_FILES - 8; i++) {
        if (!radio_channel_get(i, rc) || !rc->group[0]) continue;
        /* the folder and each folder above it: "UK", "UK/BBC" */
        const char *gp = rc->group;
        for (const char *p = gp; ; p++) {
            if (*p != '/' && *p) continue;
            size_t len = (size_t)(p - gp);
            char full[64];
            if (len >= sizeof(full)) break;
            memcpy(full, gp, len);
            full[len] = 0;
            bool dup = false;
            for (int k = 0; k < ns && !dup; k++) dup = !strcmp(seen[k], full);
            if (!dup && full[0] && ns < MAX_FILES - 8) strlcpy(seen[ns++], full, 64);
            if (!*p) break;
        }
    }
    char where[40];
    bool can = st_path(where, sizeof(where));
    out_begin(r, "application/json");
    out_f("{\"count\":%d,\"max\":%d,\"canSave\":%s,\"file\":", total - radio_rp_count(), ST_MAX, can ? "true" : "false");
    out_js(can ? where : "");
    out_s(",\"folders\":[");
    for (int k = 0; k < ns; k++) { if (k) out_s(","); out_js(seen[k]); }
    out_s("]}");
    return out_end();
}

/* POST {"action":"add","name":..,"url":..,"folder":..} or {"action":"remove","uri":"radio://N"} */
static esp_err_t stations_post(httpd_req_t *r)
{
    char *body = read_body(r);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);
    if (!j) return send_json_error(r, "400 Bad Request", "expected JSON");
    const char *act = cJSON_GetStringValue(cJSON_GetObjectItem(j, "action"));
    const char *why = NULL;
    int new_chan = -1;
    char path[40];
    if (act && !strcmp(act, "add")) {
        char name[STATION_NAME_LEN], url[STATION_URL_LEN], group[STATION_GROUP_LEN];
        const char *n = cJSON_GetStringValue(cJSON_GetObjectItem(j, "name"));
        const char *u = cJSON_GetStringValue(cJSON_GetObjectItem(j, "url"));
        const char *g = cJSON_GetStringValue(cJSON_GetObjectItem(j, "folder"));
        const cJSON *rpj = cJSON_GetObjectItem(j, "rp");      /* optional: a Radio Paradise channel's number */
        int rp = -1;
        if (cJSON_IsNumber(rpj)) rp = rpj->valueint;
        else if (cJSON_IsString(rpj) && rpj->valuestring[0]) rp = atoi(rpj->valuestring);
        radio_load_stations();
        if (!n || !stations_clean(n, name, sizeof(name), STATION_NAME)) why = "Give the station a name (up to 47 letters)";
        else if (!u || !stations_clean(u, url, sizeof(url), STATION_URL))
            why = "The stream address must start with http:// or https:// and have no spaces";
        else if (!stations_clean(g ? g : "", group, sizeof(group), STATION_GROUP)) why = "That folder name is too long";
        else if (rpj && !cJSON_IsNull(rpj) && (rp < 0 || rp > STATION_RP_MAX) &&
                 !(cJSON_IsString(rpj) && !rpj->valuestring[0])) why = "The Radio Paradise channel number should be 0 to 99999";
        else if (radio_channel_count() - radio_rp_count() >= ST_MAX) why = "stations.txt is full (100 stations)";
        else if (!st_path(path, sizeof(path))) why = "No SD card or USB drive to save stations on";
        else {
            size_t len, extra = strlen(name) + strlen(url) + strlen(group) + 32;
            char *old = st_read(path, &len, 0);
            char *neu = heap_caps_malloc(len + extra + 1, MALLOC_CAP_SPIRAM);
            size_t nl = 0;
            if (!old || !neu) why = "Out of memory";
            else if (len + extra > ST_FILE_MAX) why = "stations.txt is too big to add to";
            else if (!(nl = stations_add(old, len, group, name, url, rp, neu, len + extra + 1))) why = "Out of memory";
            else if (!st_write(path, neu, nl)) why = "Couldn't save stations.txt";
            free(old);
            free(neu);
            if (!why) {
                radio_load_stations();
                radio_channel_t *rc = &W->rc;
                for (int i = radio_channel_count() - 1; i >= radio_rp_count() && new_chan < 0; i--)
                    if (radio_channel_get(i, rc) && !strcmp(rc->url, url) && !strcmp(rc->group, group)) new_chan = i;
                ESP_LOGI(TAG, "added station %s (%s) to %s", name, url, path);
            }
        }
    } else if (act && !strcmp(act, "remove")) {
        const char *u = cJSON_GetStringValue(cJSON_GetObjectItem(j, "uri"));
        int num;
        const char *rest;
        radio_load_stations();
        if (!u || uri_kind(u, &num, &rest) != U_STATION) why = "No such station";
        else if (num < radio_rp_count()) why = "The Radio Paradise channels are built in";
        else {
            station_t want;
            radio_channel_t *rc = &W->rc;
            radio_channel_get(num, rc);
            strlcpy(want.name, rc->name, sizeof(want.name));
            strlcpy(want.url, rc->url, sizeof(want.url));
            strlcpy(want.group, rc->group, sizeof(want.group));
            why = "Couldn't find it in stations.txt";
            for (int s = 0; s < SRC_COUNT; s++) {                /* whichever file it came from */
                if (!storage_mounted((source_t)s)) continue;
                snprintf(path, sizeof(path), "%s/stations.txt", storage_root((source_t)s));
                size_t len;
                char *old = st_read(path, &len, 0);
                char *neu = old ? heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM) : NULL;
                size_t nl = (old && neu && len <= ST_FILE_MAX) ? stations_remove(old, len, &want, neu, len + 1) : (size_t)-1;
                if (nl != (size_t)-1) why = st_write(path, neu, nl) ? NULL : "Couldn't save stations.txt";
                free(old);
                free(neu);
                if (nl != (size_t)-1) break;
            }
            if (!why) { radio_load_stations(); ESP_LOGI(TAG, "removed station %s from %s", want.name, path); }
        }
    } else {
        why = "action must be add or remove";
    }
    cJSON_Delete(j);
    if (why) return send_json_error(r, "400 Bad Request", why);
    out_begin(r, "application/json");
    if (new_chan >= 0) out_f("{\"response\":\"success\",\"uri\":\"radio://%d\"}", new_chan);
    else out_s("{\"response\":\"success\"}");
    return out_end();
}

/* ------------------------------------------------------------ uploading music to the card */
#define UP_CHUNK     (32 * 1024)                 /* received into PSRAM, written to the card in these */
#define UP_LOW_RAM   (40 * 1024)                 /* below this much internal RAM, wait (Wi-Fi needs it) */

static bool name_ok(const char *c, size_t n)    /* one path part: FAT-safe, not hidden */
{
    if (n == 0 || n > 255 || c[0] == '.' || c[n - 1] == ' ' || c[n - 1] == '.') return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)c[i];
        if (ch < 0x20 || strchr("<>:\"\\|?*", ch)) return false;
    }
    return true;
}

/* "/sdcard/..." or "/usb/...": every part checked; false for anything else */
static bool upload_path_ok(const char *p)
{
    const char *rest;
    if (!strncmp(p, "/sdcard/", 8)) rest = p + 8;
    else if (!strncmp(p, "/usb/", 5)) rest = p + 5;
    else return false;
    if (!storage_mounted(p[1] == 's' ? SRC_SD : SRC_USB) || strlen(p) >= 500) return false;
    while (*rest) {
        const char *sl = strchr(rest, '/');
        size_t n = sl ? (size_t)(sl - rest) : strlen(rest);
        if (!name_ok(rest, n)) return false;
        if (!sl) break;
        rest = sl + 1;
        if (!*rest) return false;                    /* a path ending in "/" */
    }
    return true;
}

static bool make_dirs(const char *path)         /* every folder above the file */
{
    char d[512];
    strlcpy(d, path, sizeof(d));
    char *start = d + (d[1] == 's' ? 8 : 5);
    for (char *q = start; *q; q++) {
        if (*q != '/') continue;
        *q = 0;
        struct stat sb;
        if (stat(d, &sb) != 0 && mkdir(d, 0775) != 0 && errno != EEXIST) return false;
        *q = '/';
    }
    return true;
}

/* GET: how much room there is */
static esp_err_t space_get(httpd_req_t *r)
{
    out_begin(r, "application/json");
    out_s("{");
    bool first = true;
    for (int s = 0; s < SRC_COUNT; s++) {
        uint64_t total = 0, free_b = 0;
        if (!storage_mounted((source_t)s) || esp_vfs_fat_info(storage_root((source_t)s), &total, &free_b) != ESP_OK) continue;
        out_f("%s\"%s\":{\"total\":%llu,\"free\":%llu}", first ? "" : ",", s == SRC_SD ? "sd" : "usb",
              (unsigned long long)total, (unsigned long long)free_b);
        first = false;
    }
    out_s("}");
    return out_end();
}

/* POST /api/v1/upload?path=/sdcard/Artist/Album/01.flac[&replace=1], the file as the body.
 * Written as "<name>.part" and renamed when complete, so a broken upload leaves nothing behind.
 * Never deletes anything except a file it is told to replace. */
static esp_err_t upload_post(httpd_req_t *r)
{
    static char path[512], part[520];
    char val[4] = "";
    read_query(r);
    if (!qval("path", path, sizeof(path)) || !upload_path_ok(path))
        return send_json_error(r, "400 Bad Request", "That name can't be used on the card");
    bool replace = qval("replace", val, sizeof(val)) && val[0] == '1';
    size_t len = r->content_len;
    struct stat sb;
    bool exists = stat(path, &sb) == 0;
    if (exists && S_ISDIR(sb.st_mode)) return send_json_error(r, "409 Conflict", "There's a folder with that name");
    if (exists && !replace) return send_json_error(r, "409 Conflict", "exists");
    uint64_t total = 0, free_b = 0;
    if (esp_vfs_fat_info(path[1] == 's' ? "/sdcard" : "/usb", &total, &free_b) == ESP_OK &&
        free_b < (uint64_t)len + 2 * 1024 * 1024)
        return send_json_error(r, "507 Insufficient Storage", "The card is full");
    if (len > 0xFFFFFFFFu - 1) return send_json_error(r, "413 Payload Too Large", "Files over 4 GB don't fit on FAT32");
    if (!make_dirs(path)) return send_json_error(r, "500 Internal Server Error", "Couldn't make the folder");
    snprintf(part, sizeof(part), "%s.part", path);
    uint8_t *buf = heap_caps_malloc(UP_CHUNK, MALLOC_CAP_SPIRAM);
    FILE *f = buf ? fopen(part, "wb") : NULL;
    if (!f) { free(buf); return send_json_error(r, "500 Internal Server Error", "Couldn't write to the card"); }
    setvbuf(f, NULL, _IOFBF, 8192);
    size_t got = 0, low = (size_t)-1;
    int waits = 0;
    bool ok = true;
    int64_t t0 = esp_timer_get_time();
    while (got < len) {
        size_t free_now = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        if (free_now < low) low = free_now;
        if (free_now < UP_LOW_RAM) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }   /* let Wi-Fi breathe */
        size_t want = len - got < UP_CHUNK ? len - got : UP_CHUNK;
        int k = httpd_req_recv(r, (char *)buf, want);
        if (k == HTTPD_SOCK_ERR_TIMEOUT) { if (++waits < 6) continue; ok = false; break; }
        if (k <= 0) { ok = false; break; }
        waits = 0;
        if (fwrite(buf, 1, (size_t)k, f) != (size_t)k) { ok = false; break; }
        got += (size_t)k;
    }
    free(buf);
    if (fclose(f) != 0) ok = false;
    if (ok && exists) ok = remove(path) == 0;
    if (ok) ok = rename(part, path) == 0;
    if (!ok) {
        remove(part);
        ESP_LOGW(TAG, "upload of %s failed after %u of %u bytes", path, (unsigned)got, (unsigned)len);
        return send_json_error(r, "500 Internal Server Error", got < len ? "The upload stopped" : "Couldn't write to the card");
    }
    int ms = (int)((esp_timer_get_time() - t0) / 1000);
    ESP_LOGI(TAG, "uploaded %s: %u bytes in %d ms (%.1f MB/s), internal RAM low %u", path, (unsigned)len, ms,
             ms ? len / 1000.0 / ms : 0.0, (unsigned)low);
    out_begin(r, "application/json");
    out_f("{\"response\":\"success\",\"bytes\":%u,\"ms\":%d}", (unsigned)len, ms);
    return out_end();
}

/* ------------------------------------------------------------ settings from the web page
 * The POSTs below change the board itself (its network, its firmware, a restart), so they
 * want a header that a page on some other site can't send without asking the board first -
 * and nothing here says yes to that. So only this board's own page can use them. There is
 * no password: anyone on the same network can open the page, as with the rest of it. */
static bool from_our_page(httpd_req_t *r)
{
    return httpd_req_get_hdr_value_len(r, "X-Requested-With") > 0;
}

/* like out_begin, but not readable by pages on other sites */
static void out_begin_own(httpd_req_t *r)
{
    W->req = r;
    W->out_len = 0;
    W->chunked = false;
    W->failed = false;
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
}

/* a fixed-size string field from outside (a firmware file), safely */
static void out_jsn(const char *s, size_t cap)
{
    char b[64];
    size_t n = strnlen(s, cap);
    if (n >= sizeof(b)) n = sizeof(b) - 1;
    memcpy(b, s, n);
    b[n] = 0;
    out_js(b);
}

static const char *signal_word(int rssi)          /* as on the screen */
{
    return rssi >= -55 ? "excellent" : rssi >= -67 ? "good" : rssi >= -75 ? "fair" : "weak";
}

/* ---- restarting */
static esp_timer_handle_t s_restart_timer;
static volatile bool s_restarting;

static void restart_now(void *arg)
{
    (void)arg;
    esp_restart();
}

/* after the answer has gone: stop the music, then restart */
static void restart_soon(const char *why)
{
    s_restarting = true;
    ESP_LOGW(TAG, "restarting in 2 s: %s", why);
    webui_host_restarting();
    const esp_timer_create_args_t a = { .callback = restart_now, .name = "restart" };
    if (!s_restart_timer && esp_timer_create(&a, &s_restart_timer) != ESP_OK) { esp_restart(); return; }
    esp_timer_start_once(s_restart_timer, 2000 * 1000);
}

static esp_err_t reboot_post(httpd_req_t *r)
{
    if (!from_our_page(r)) return send_json_error(r, "403 Forbidden", "Use the player's own page");
    out_begin_own(r);
    out_s("{\"response\":\"success\"}");
    esp_err_t e = out_end();
    restart_soon("asked by the web page");
    return e;
}

/* ---- the player's name (name.h): the page's title, and its names on the network */

/* the network name it's at: "lounge.local" - or "lounge-2.local" if mDNS found another player with
 * the name and moved this one aside; "" without mDNS */
static void host_now(char *out, size_t cap)
{
    out[0] = 0;
#if HAVE_MDNS
    char h[MDNS_NAME_BUF_LEN] = "";
    if (!s_mdns_on || mdns_hostname_get(h) != ESP_OK || !h[0]) name_host(h, sizeof(h));
    snprintf(out, cap, "%.64s.local", h);
#endif
}

#if HAVE_MDNS
/* hand the name to mDNS: the host name (lounge.local), and the name its page is listed under */
static void mdns_names(bool first)
{
    char host[NAME_HOST_LEN + 1], nm[NAME_MAX_LEN + 1];
    name_host(host, sizeof(host));
    name_get(nm, sizeof(nm));
    mdns_hostname_set(host);
    mdns_instance_name_set(nm);
    if (first) mdns_service_add(nm, "_http", "_tcp", 80, NULL, 0);
    else mdns_service_instance_name_set("_http", "_tcp", nm);
}
#endif

esp_err_t webui_rename(const char *name)
{
    esp_err_t e = name_set(name);
    if (e != ESP_OK) return e;
    net_name_changed();
#if HAVE_MDNS
    if (s_mdns_on) mdns_names(false);
#endif
    return ESP_OK;
}

/* GET: {"name","chosen","host" (where it is now),"wants" (where its name puts it),"defaultName","max"}
 * GET ?for=<a name>: {"host"} - where that name would put it (the rename box's preview) */
/* GET /api/v1/musicbrainz: {"contact":"...","saved":bool} - the contact sent with cover lookups
 * ("saved": set in Settings; otherwise it's config.h's, or none) */
static esp_err_t mb_get(httpd_req_t *r)
{
    bool saved = false;
    const char *c = coverart_contact(&saved);
    out_begin_own(r);
    out_s("{\"contact\":");
    out_js(c);
    out_f(",\"saved\":%s,\"max\":%d}", saved ? "true" : "false", COVERART_CONTACT_MAX);
    return out_end();
}

/* GET /api/v1/mic[?listen=N]: the measurement microphone. listen=N keeps it recording for N more
 * seconds (at most 60; 0 stops it), so the page asks again while its level meter shows. */
static esp_err_t mic_get(httpd_req_t *r)
{
    char v[8];
    if (read_query(r) && qval("listen", v, sizeof v)) {
        int n = atoi(v);
        usb_mic_listen(n < 0 ? 0 : n > 60 ? 60 : n);
    }
    mic_status_t m;
    usb_mic_get_status(&m);
    out_begin_own(r);
    out_f("{\"present\":%s,\"listening\":%s,\"name\":", m.present ? "true" : "false", m.listening ? "true" : "false");
    out_js(m.name);
    out_f(",\"rate\":%lu,\"bits\":%u,\"channels\":%u,\"peak\":%.1f,\"rms\":%.1f,\"hold\":%.1f,"
          "\"clipped\":%lu,\"packets\":%lu,\"errors\":%lu,\"problem\":",
          (unsigned long)m.rate, m.bits, m.channels, m.peak_db, m.rms_db, m.peak_hold_db,
          (unsigned long)m.clipped, (unsigned long)m.packets, (unsigned long)m.errors);
    out_js(m.problem);
    out_s("}");
    return out_end();
}

/* GET /api/v1/measure: the state and the list of results; ?id=N: one result's response
 * (MEAS_POINTS dB values on the 1/48-octave grid from 20 Hz); ?cal=1: the mic calibration. */
static void out_db_list(const int16_t *db100)
{
    out_s("[");
    for (int k = 0; k < MEAS_POINTS; k++) out_f("%s%.2f", k ? "," : "", db100[k] / 100.0);
    out_s("]");
}

static esp_err_t measure_get_h(httpd_req_t *r)
{
    char v[12];
    bool q = read_query(r);
    if (q && qval("id", v, sizeof v)) {
        int id = atoi(v);
        meas_t *m = heap_caps_malloc(sizeof(meas_t), MALLOC_CAP_SPIRAM);
        if (!m) return send_json_error(r, "500 Internal Server Error", "Out of memory");
        bool found = false;
        for (int i = 0; i < measure_count() && !found; i++) found = measure_get(i, m) && m->id == id;
        if (!found) { free(m); return send_json_error(r, "404 Not Found", "No such measurement"); }
        out_begin_own(r);
        out_f("{\"id\":%u,\"db\":", m->id);
        out_db_list(m->db100);
        out_s("}");
        free(m);
        return out_end();
    }
    if (q && qval("cal", v, sizeof v)) {
        char name[MEAS_CAL_NAME];
        int16_t *db = heap_caps_malloc(sizeof(int16_t) * MEAS_POINTS, MALLOC_CAP_SPIRAM);
        if (!db) return send_json_error(r, "500 Internal Server Error", "Out of memory");
        bool have = measure_cal(name, sizeof name, db);
        out_begin_own(r);
        if (have) { out_s("{\"name\":"); out_js(name); out_s(",\"db\":"); out_db_list(db); out_s("}"); }
        else out_s("null");
        free(db);
        return out_end();
    }
    static const char *const st[] = { "idle", "busy", "done", "failed" };
    meas_status_t ms;
    measure_status(&ms);
    char cal[MEAS_CAL_NAME];
    bool have_cal = measure_cal(cal, sizeof cal, NULL);
    out_begin_own(r);
    out_f("{\"state\":\"%s\",\"progress\":%d,\"msg\":", st[ms.state & 3], ms.progress);
    out_js(ms.msg);
    out_f(",\"points\":%d,\"f0\":20,\"perOct\":48,\"cal\":", MEAS_POINTS);
    if (have_cal) out_js(cal); else out_s("null");
    out_s(",\"list\":[");
    meas_t *m = heap_caps_malloc(sizeof(meas_t), MALLOC_CAP_SPIRAM);
    for (int i = 0; m && i < measure_count(); i++) {
        if (!measure_get(i, m)) break;
        out_f("%s{\"id\":%u,\"ch\":\"%s\",\"level\":%d,\"ago\":%lu,\"peak\":%.1f,\"noise\":%.1f,\"clipped\":%lu,\"delay\":%.1f,\"eq\":%s}",
              i ? "," : "", m->id, m->ch ? "right" : "left", m->level_db,
              (unsigned long)(esp_timer_get_time() / 1000000 - m->when), m->peak_db, m->noise_db,
              (unsigned long)m->clipped, m->delay_ms, m->with_eq ? "true" : "false");
    }
    free(m);
    out_s("]}");
    return out_end();
}

/* POST {"start":{"ch":"left"|"right"|"both","level":-20,"eq":false}} | {"delete":id} | {"clear":true}
 *      | {"cal":{"name":"...","db":[MEAS_POINTS numbers]}} | {"cal":null} */
static esp_err_t measure_post_h(httpd_req_t *r)
{
    if (!from_our_page(r)) return send_json_error(r, "403 Forbidden", "Use the player's own page");
    char *b = read_body(r);
    cJSON *j = b ? cJSON_Parse(b) : NULL;
    free(b);
    if (!j) return send_json_error(r, "400 Bad Request", "Not JSON");
    char why[96] = "";
    bool ok = true;
    cJSON *x;
    if ((x = cJSON_GetObjectItem(j, "start"))) {
        const char *ch = cJSON_GetStringValue(cJSON_GetObjectItem(x, "ch"));
        cJSON *lv = cJSON_GetObjectItem(x, "level");
        int c = ch && !strcmp(ch, "left") ? 0 : ch && !strcmp(ch, "right") ? 1 : 2;
        ok = measure_start(c, cJSON_IsNumber(lv) ? lv->valueint : -20, cJSON_IsTrue(cJSON_GetObjectItem(x, "eq")), why, sizeof why);
    } else if ((x = cJSON_GetObjectItem(j, "delete")) && cJSON_IsNumber(x)) {
        measure_delete((uint16_t)x->valueint);
    } else if ((x = cJSON_GetObjectItem(j, "clear")) && cJSON_IsTrue(x)) {
        measure_clear();
    } else if ((x = cJSON_GetObjectItem(j, "cal"))) {
        if (cJSON_IsNull(x)) {
            ok = measure_set_cal(NULL, NULL);
            if (!ok) snprintf(why, sizeof why, "Couldn't save it - try again");
        } else {
            const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(x, "name"));
            cJSON *db = cJSON_GetObjectItem(x, "db");
            int16_t *v = heap_caps_malloc(sizeof(int16_t) * MEAS_POINTS, MALLOC_CAP_SPIRAM);
            ok = v && name && name[0] && cJSON_IsArray(db) && cJSON_GetArraySize(db) == MEAS_POINTS;
            for (int k = 0; ok && k < MEAS_POINTS; k++) {
                cJSON *e = cJSON_GetArrayItem(db, k);
                if (!cJSON_IsNumber(e) || fabs(e->valuedouble) > 60) ok = false;
                else v[k] = (int16_t)lrint(e->valuedouble * 100);
            }
            if (!ok) snprintf(why, sizeof why, "That calibration doesn't look right");
            else if (!(ok = measure_set_cal(name, v))) snprintf(why, sizeof why, "Couldn't save it - try again");
            free(v);
        }
    }
    cJSON_Delete(j);
    if (!ok) return send_json_error(r, "409 Conflict", why);
    return measure_get_h(r);
}

/* POST {"contact":"you@example.com"} ("" = forget the saved one) */
static esp_err_t mb_post(httpd_req_t *r)
{
    if (!from_our_page(r)) return send_json_error(r, "403 Forbidden", "Use the player's own page");
    char *b = read_body(r);
    cJSON *j = b ? cJSON_Parse(b) : NULL;
    free(b);
    const char *c = cJSON_GetStringValue(cJSON_GetObjectItem(j, "contact"));
    int e = c ? coverart_set_contact(c) : -1;
    cJSON_Delete(j);
    if (e == -1) return send_json_error(r, "400 Bad Request",
                                        "That doesn't look like an email or web address (95 characters at most, no brackets)");
    if (e != 0) return send_json_error(r, "500 Internal Server Error", "Couldn't save it - try again");
    return mb_get(r);
}

static esp_err_t name_get_handler(httpd_req_t *r)
{
    char t[NAME_MAX_LEN * 3 + 8], h[NAME_HOST_LEN + 1];
    if (read_query(r) && qval("for", t, sizeof(t))) {
        name_to_host(t, h, sizeof(h));
        out_begin_own(r);
        out_s("{\"host\":");
        snprintf(t, sizeof(t), "%s.local", h);
        out_js(HAVE_MDNS ? t : "");
        out_s("}");
        return out_end();
    }
    out_begin_own(r);
    name_get(t, sizeof(t));
    out_s("{\"name\":");
    out_js(t);
    out_f(",\"chosen\":%s,\"host\":", name_chosen() ? "true" : "false");
    host_now(W->tmp, sizeof(W->tmp));
    out_js(W->tmp);
    name_host(h, sizeof(h));
    snprintf(t, sizeof(t), "%s.local", h);
    out_s(",\"wants\":");
    out_js(HAVE_MDNS ? t : "");
    out_f(",\"defaultName\":\"%s\",\"max\":%d}", NAME_DEFAULT, NAME_MAX_LEN);
    return out_end();
}

/* POST {"name":"Lounge"} ("" = back to the default) */
static esp_err_t name_post(httpd_req_t *r)
{
    if (!from_our_page(r)) return send_json_error(r, "403 Forbidden", "Use the player's own page");
    char *b = read_body(r);
    cJSON *j = b ? cJSON_Parse(b) : NULL;
    free(b);
    const char *n = cJSON_GetStringValue(cJSON_GetObjectItem(j, "name"));
    size_t len = 0;
    if (n) {                                              /* the length name_set will see */
        const char *a = n;
        while (*a == ' ') a++;
        len = strlen(a);
        while (len && a[len - 1] == ' ') len--;
    }
    esp_err_t e = n ? webui_rename(n) : ESP_ERR_INVALID_ARG;
    cJSON_Delete(j);
    if (!n) return send_json_error(r, "400 Bad Request", "What should it be called?");
    if (e == ESP_ERR_INVALID_ARG)
        return send_json_error(r, "400 Bad Request", len > NAME_MAX_LEN ?
                               "That's too long: 32 letters at most (accented letters count as two)" :
                               "Names can't have tabs or line breaks");
    if (e != ESP_OK) return send_json_error(r, "500 Internal Server Error", "Couldn't save the name - try again");
    char nm[NAME_MAX_LEN + 1], h[NAME_HOST_LEN + 1];
    name_get(nm, sizeof(nm));
    name_host(h, sizeof(h));
    ESP_LOGI(TAG, "renamed: %s, at http://%s.local/", nm, h);
    out_begin_own(r);
    out_s("{\"response\":\"success\",\"name\":");
    out_js(nm);
    out_f(",\"chosen\":%s,\"host\":", name_chosen() ? "true" : "false");
    snprintf(W->tmp, sizeof(W->tmp), "%s.local", h);
    out_js(HAVE_MDNS ? W->tmp : "");
    out_s("}");
    return out_end();
}

/* ---- the DAC: GET {"present","name","streaming","rate","bits","clockHz","volHw","drops","usbGlitches",
 *      "lastDrop" (s ago, -1 = none),"since" (s since it was plugged in),"rates":[[min,max],...]} */
static esp_err_t dac_get(httpd_req_t *r)
{
    webui_dac_t d;
    webui_host_get_dac(&d);
    out_begin_own(r);
    out_f("{\"present\":%s,\"name\":", d.present ? "true" : "false");
    out_js(d.present ? d.name : "");
    out_f(",\"streaming\":%s,\"rate\":%lu,\"bits\":%u,\"clockHz\":%.1f,\"volHw\":%s",
          d.streaming ? "true" : "false", (unsigned long)d.rate, (unsigned)d.bits, d.clock_hz, d.vol_hw ? "true" : "false");
    out_f(",\"drops\":%lu,\"usbGlitches\":%lu,\"lastDrop\":%ld,\"since\":%ld,\"rates\":[",
          (unsigned long)d.drops, (unsigned long)d.usb_glitches, (long)d.last_glitch_s, (long)d.since_s);
    for (int i = 0; i < d.nrates && i < 16; i++)
        out_f("%s[%lu,%lu]", i ? "," : "", (unsigned long)d.rate_min[i], (unsigned long)d.rate_max[i]);
    out_f("],\"output\":\"%s\",\"usbPresent\":%s,\"usbName\":", d.output == 1 ? "i2s" : "usb", d.usb_present ? "true" : "false");
    out_js(d.usb_name);
    out_f(",\"filter\":%d}", d.output == 1 ? tone2_filter() : 0);   /* the Tone2's DAC filter (step 61), 0: none/unknown */
    return out_end();
}

/* POST /api/v1/output {"output":"usb"|"i2s"} (step 51): where the music goes.
 *                   or {"filter":1-5|7|8} (step 61): the Tone2 DAC's digital filter.  Answers as GET /api/v1/dac. */
static esp_err_t output_post(httpd_req_t *r)
{
    if (!from_our_page(r)) return send_json_error(r, "403 Forbidden", "Use the player's own page");
    char *body = read_body(r);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);
    const cJSON *o = j ? cJSON_GetObjectItem(j, "output") : NULL;
    const cJSON *fl = j ? cJSON_GetObjectItem(j, "filter") : NULL;
    if (cJSON_IsNumber(fl)) {
        int f = fl->valueint;
        cJSON_Delete(j);
        if (!tone2_filter_valid(f)) return send_json_error(r, "400 Bad Request", "filter: 1-5, 7 or 8");
        if (!tone2_set_filter(f)) return send_json_error(r, "409 Conflict", "The Tone2 isn't answering on its serial link");
        vTaskDelay(pdMS_TO_TICKS(400));                  /* let it answer, so the reply shows the new filter */
        return dac_get(r);
    }
    int want = !cJSON_IsString(o) ? -1 : !strcmp(o->valuestring, "i2s") ? 1 : !strcmp(o->valuestring, "usb") ? 0 : -1;
    cJSON_Delete(j);
    if (want < 0) return send_json_error(r, "400 Bad Request", "expected {\"output\":\"usb\"} or {\"output\":\"i2s\"}");
    webui_host_set_output(want);
    return dac_get(r);
}

/* ---- Wi-Fi: the same jobs as the screen's Settings */
#define WIFI_OFF_TEXT "The Wi-Fi is off while the network cable is in - unplug it to change the Wi-Fi"
static esp_err_t network_get(httpd_req_t *r)
{
    static const char *const states[] = { "none", "connecting", "up", "failed" };
    static const char *const tries[] = { "", "trying", "joined", "wentBack" };
    net_info_t ni;
    net_try_t t;
    net_get_info(&ni);
    net_last_try(&t);
    out_begin_own(r);
    out_s("{\"state\":");
    out_js(states[ni.state]);
    out_s(",\"ssid\":");
    out_js(ni.ssid);
    out_s(",\"ip\":");
    out_js(ni.ip);
    out_f(",\"rssi\":%d,\"signal\":", ni.rssi);
    out_js(ni.state == NET_UP && ni.rssi ? signal_word(ni.rssi) : "");
    out_f(",\"fromSettings\":%s,\"fallback\":", ni.from_settings ? "true" : "false");
    out_js(net_fallback_ssid());
    out_s(",\"problem\":");
    if (ni.problem) out_js(ni.problem); else out_s("null");
    out_s(",\"host\":");
    host_now(W->tmp, sizeof(W->tmp));
    out_js(W->tmp);
    name_get(W->tmp, sizeof(W->tmp));
    out_s(",\"name\":");
    out_js(W->tmp);
    out_s(",\"setupName\":");                          /* the setup network's name, open or not */
    out_js(net_setup_ssid());
    if (ni.has_eth) {                                    /* POE-ETH: the network cable */
        out_f(",\"ethernet\":true,\"cable\":%s", ni.cable ? "true" : "false");
        if (ni.wired) out_f(",\"wired\":{\"mbps\":%d,\"full\":%s}", ni.eth_mbps, ni.eth_full ? "true" : "false");
    }
    if (ni.setup_on) {                                   /* the board's own setup network is open */
        out_s(",\"setup\":{\"ssid\":");
        out_js(net_setup_ssid());
        out_s(",\"address\":");
        out_js(net_setup_address());
        out_f(",\"clients\":%d}", ni.setup_clients);
    }
    if (t.state != NET_TRY_NONE) {
        out_s(",\"try\":{\"state\":");
        out_js(tries[t.state]);
        out_s(",\"ssid\":");
        out_js(t.ssid);
        out_s(",\"backTo\":");
        out_js(t.back_to);
        out_s(",\"problem\":");
        if (t.problem) out_js(t.problem); else out_s("null");
        out_s("}");
    }
    out_s("}");
    return out_end();
}

static esp_err_t network_scan(httpd_req_t *r)
{
    net_info_t ni;
    net_get_info(&ni);
    if (ni.wired) return send_json_error(r, "409 Conflict", WIFI_OFF_TEXT);
    int n = net_scan(W->aps, MAX_SCAN);                   /* 2-4 s; the radio briefly listens around */
    if (n < 0) return send_json_error(r, "503 Service Unavailable", "Couldn't look for networks - try again");
    out_begin_own(r);
    out_s("{\"networks\":[");
    for (int i = 0; i < n; i++) {
        out_s(i ? ",{\"ssid\":" : "{\"ssid\":");
        out_js(W->aps[i].ssid);
        out_f(",\"rssi\":%d,\"signal\":", W->aps[i].rssi);
        out_js(signal_word(W->aps[i].rssi));
        out_f(",\"secure\":%s,\"current\":%s}", W->aps[i].secure ? "true" : "false",
              ni.state == NET_UP && !strcmp(ni.ssid, W->aps[i].ssid) ? "true" : "false");
    }
    out_s("]}");
    return out_end();
}

static esp_err_t network_join(httpd_req_t *r, const cJSON *j)
{
    const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItem(j, "ssid"));
    const char *pass = cJSON_GetStringValue(cJSON_GetObjectItem(j, "pass"));
    if (!pass) pass = "";
    size_t ls = ssid ? strlen(ssid) : 0, lp = strlen(pass);
    if (ls < 1 || ls > 32) return send_json_error(r, "400 Bad Request", "Network names have 1 to 32 characters");
    if (lp && (lp < 8 || lp > 64)) return send_json_error(r, "400 Bad Request", "Wi-Fi passwords have 8 to 63 characters");
    net_info_t ni;
    net_get_info(&ni);
    if (ni.wired) return send_json_error(r, "409 Conflict", WIFI_OFF_TEXT);
    if (!net_try_network(ssid, pass))
        return send_json_error(r, "409 Conflict", "The player is already trying a network - wait half a minute");
    out_begin_own(r);
    out_s("{\"response\":\"success\",\"ssid\":");
    out_js(ssid);
    out_s(",\"backTo\":");
    out_js(ni.ssid);
    out_s(",\"seconds\":30}");
    return out_end();
}

static esp_err_t network_forget(httpd_req_t *r)
{
    net_info_t ni;
    net_get_info(&ni);
    if (!ni.from_settings)
        return send_json_error(r, "409 Conflict", "There's no saved network to forget: the player is using the one in config.h");
    net_forget_later();
    out_begin_own(r);
    out_s("{\"response\":\"success\",\"fallback\":");
    out_js(net_fallback_ssid());
    out_s("}");
    return out_end();
}

/* POST {"action":"scan"} | {"action":"join","ssid":...,"pass":...} | {"action":"forget"} */
static esp_err_t network_post(httpd_req_t *r)
{
    if (!from_our_page(r)) return send_json_error(r, "403 Forbidden", "Use the player's own page");
    char *b = read_body(r);
    cJSON *j = b ? cJSON_Parse(b) : NULL;
    if (b) { memset(b, 0, strlen(b)); free(b); }        /* it may hold a password */
    const char *action = cJSON_GetStringValue(cJSON_GetObjectItem(j, "action"));
    esp_err_t e;
    if (!action) e = send_json_error(r, "400 Bad Request", "What should it do?");
    else if (!strcmp(action, "scan")) e = network_scan(r);
    else if (!strcmp(action, "join")) e = network_join(r, j);
    else if (!strcmp(action, "forget")) e = network_forget(r);
    else e = send_json_error(r, "400 Bad Request", "Unknown action");
    cJSON *p = cJSON_GetObjectItem(j, "pass");
    if (cJSON_IsString(p) && p->valuestring) memset(p->valuestring, 0, strlen(p->valuestring));
    cJSON_Delete(j);
    return e;
}

/* ---- firmware
 * The new firmware goes into the other app slot while this one keeps running (and playing),
 * then the board restarts into it. The bootloader keeps the old one: if the new one doesn't
 * start properly (see trial_tick) the board goes back to the old one by itself. */
#define FW_HEAD (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))
#if defined(CONFIG_SPIRAM_FETCH_INSTRUCTIONS) && defined(CONFIG_SPIRAM_RODATA)
#define FW_XIP 1                                         /* see firmware_post */
#else
#define FW_XIP 0
#endif
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
#define FW_ROLLBACK 1
#else
#define FW_ROLLBACK 0
#endif
#define KEEP_AFTER_S 60                                  /* the trial: see trial_tick */
#define GIVE_UP_S    300

/* ---- the firmware helper
 * Plain flash writes and erases are fine from the server's task (its stack is in PSRAM): with the
 * program running from PSRAM they don't pause the cache. But anything that *maps* flash into
 * memory - reading the OTA state, checking a whole image, choosing the slot to boot - always
 * pauses the cache for a moment, and a task whose stack is in PSRAM mustn't be running then
 * (that was step 26's crash). So those jobs run on a short-lived helper task with its stack in
 * internal RAM (6 KB, only while it runs). */
typedef enum { FW_STATE, FW_BEGIN, FW_FINISH, FW_BOOT, FW_KEEP, FW_GIVE_UP } fw_op_t;
typedef struct {
    fw_op_t op;
    const esp_partition_t *slot;         /* FW_BEGIN, FW_FINISH, FW_BOOT */
    esp_ota_handle_t oh;                 /* FW_BEGIN out, FW_FINISH in */
    esp_err_t err;
    /* FW_STATE: */
    bool pending;                        /* this version is on trial */
    bool prev_ok, failed_ok;             /* the other slot can be gone back to / a version was rolled back */
    esp_app_desc_t prev, failed;
    SemaphoreHandle_t done;              /* NULL: nobody waits */
} fw_job_t;
static SemaphoreHandle_t s_fw_done;
static fw_job_t s_fw_job, s_trial_job;   /* the server's (one at a time), the trial's */

static void fw_state(fw_job_t *j)
{
    esp_ota_img_states_t st;
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    j->pending = run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
    j->prev_ok = other && esp_ota_get_partition_description(other, &j->prev) == ESP_OK &&
                 !(esp_ota_get_state_partition(other, &st) == ESP_OK &&
                   (st == ESP_OTA_IMG_INVALID || st == ESP_OTA_IMG_ABORTED));
    const esp_partition_t *bad = esp_ota_get_last_invalid_partition();
    j->failed_ok = bad && esp_ota_get_partition_description(bad, &j->failed) == ESP_OK;
}

static void fw_task(void *arg)
{
    fw_job_t *j = arg;
    j->err = ESP_OK;
    switch (j->op) {
    case FW_STATE:  fw_state(j); break;
    case FW_BEGIN:  j->err = esp_ota_begin(j->slot, OTA_WITH_SEQUENTIAL_WRITES, &j->oh); break;
    case FW_FINISH:
        j->err = esp_ota_end(j->oh);                     /* checks the whole image */
        if (j->err == ESP_OK) j->err = esp_ota_set_boot_partition(j->slot);
        break;
    case FW_BOOT:   j->err = esp_ota_set_boot_partition(j->slot); break;   /* checks the image first */
    case FW_KEEP:
        j->err = esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "the new version is working: kept (%s)", esp_err_to_name(j->err));
        break;
    case FW_GIVE_UP:
        if (!esp_ota_check_rollback_is_possible()) {
            ESP_LOGW(TAG, "no network after an update, but there's no previous version to go back to");
            break;
        }
        ESP_LOGW(TAG, "no network %d minutes after an update - going back to the previous version", GIVE_UP_S / 60);
        webui_host_restarting();
        vTaskDelay(pdMS_TO_TICKS(1500));
        esp_ota_mark_app_invalid_rollback_and_reboot();
        break;
    }
    if (j->done) xSemaphoreGive(j->done);
    vTaskDelete(NULL);
}

/* Start job j on the helper; wait for it if done is set. ESP_ERR_NO_MEM if there's no room. */
static esp_err_t fw_start(fw_job_t *j, SemaphoreHandle_t done)
{
    j->done = done;
    if (xTaskCreate(fw_task, "fw", 6144, j, 2, NULL) != pdPASS) {   /* plain xTaskCreate: internal RAM */
        ESP_LOGE(TAG, "no internal RAM for the firmware helper");
        return ESP_ERR_NO_MEM;
    }
    if (done) xSemaphoreTake(done, portMAX_DELAY);
    return ESP_OK;
}

/* the server's jobs (the server runs one request at a time) */
static esp_err_t fw_run(fw_op_t op, const esp_partition_t *slot, esp_ota_handle_t oh)
{
    if (!s_fw_done) return ESP_ERR_NO_MEM;
    s_fw_job.op = op;
    s_fw_job.slot = slot;
    s_fw_job.oh = oh;
    esp_err_t e = fw_start(&s_fw_job, s_fw_done);
    return e != ESP_OK ? e : s_fw_job.err;
}

/* in words, for messages (id NULL: firmware from before boards were marked - all for the 7" screen) */
static const char *board_words(const char *id)
{
    if (!id || !strcmp(id, "lcd-7b")) return "the 7-inch touchscreen player";
    if (!strcmp(id, "poe-eth")) return "the POE-ETH board (no screen)";
    return id;
}

static void build_id(const esp_app_desc_t *d, char out[9])   /* the start of the program's fingerprint */
{
    for (int i = 0; i < 4; i++) snprintf(out + 2 * i, 3, "%02x", d->app_elf_sha256[i]);
}

static void out_app(const char *key, const esp_app_desc_t *d)
{
    char id[9];
    build_id(d, id);
    out_f(",\"%s\":{\"version\":", key);
    out_jsn(d->version, sizeof(d->version));
    out_s(",\"project\":");
    out_jsn(d->project_name, sizeof(d->project_name));
    out_s(",\"date\":");
    out_jsn(d->date, sizeof(d->date));
    out_s(",\"time\":");
    out_jsn(d->time, sizeof(d->time));
    out_s(",\"idf\":");
    out_jsn(d->idf_ver, sizeof(d->idf_ver));
    out_s(",\"build\":");
    out_js(id);
    out_s("}");
}

/* Where an update would go, or NULL (and why). */
static const esp_partition_t *update_slot(const char **why)
{
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    *why = NULL;
    if (!next || !esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL))
        *why = "This player's partition table has no room for updates. Flash it once by USB with the "
               "partition table from step 26.";
    else if (!FW_XIP)
        *why = "Web updates need the program to run from PSRAM (menuconfig: Component config > ESP PSRAM > "
               "Enable Executable in place from PSRAM).";
    return *why ? NULL : next;
}

/* GET /api/v1/memory (step 46): the player's memory, as the monitor's health line gives it, for Settings.
 * Internal and DMA memory are small, so finding their largest free block is quick; PSRAM's isn't (it holds
 * interrupts off long enough to disturb the USB audio: step 42c), so only its free total. */
static esp_err_t memory_get(httpd_req_t *r)
{
    out_begin_own(r);
    out_f("{\"internal\":%u,\"internalLargest\":%u,\"internalLowest\":%u,\"dma\":%u,\"dmaLargest\":%u,"
          "\"psram\":%lu,\"upMin\":%lu}",
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
          (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
          (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
          (unsigned long)(esp_timer_get_time() / 60000000));
    return out_end();
}

/* GET /api/v1/eq (step 48): room correction's settings and what it's doing now. */
static void out_eq_list(const eq_filter_t *f, int n)
{
    out_s("[");
    for (int i = 0; i < n; i++) {
        out_f("%s{\"type\":\"%s\",\"on\":%s,\"fc\":%.2f", i ? "," : "", eq_type_name(f[i].type),
              f[i].on ? "true" : "false", (double)f[i].fc);
        if (eq_type_has_gain(f[i].type)) out_f(",\"gain\":%.2f", (double)f[i].gain);
        if (eq_type_has_q(f[i].type)) out_f(",\"q\":%.3f", (double)f[i].q);
        out_s("}");
    }
    out_s("]");
}

static esp_err_t eq_get_h(httpd_req_t *r)
{
    eq_cfg_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM);
    if (!c) return send_json_error(r, "500 Internal Server Error", "out of memory");
    eq_get(c);
    eq_status_t st;
    eq_get_status(&st);
    out_begin_own(r);
    out_f("{\"on\":%s,\"same\":%s,\"preamp\":%.1f,\"preampAuto\":%s,\"margin\":%.1f,\"max\":%d,\"left\":",
          c->on ? "true" : "false", c->same ? "true" : "false", (double)c->preamp, c->auto_pre ? "true" : "false",
          (double)EQ_AUTO_MARGIN_DB, EQ_MAX_FILTERS);
    out_eq_list(c->l, c->nl);
    out_s(",\"right\":");
    out_eq_list(c->r, c->nr);
    out_f(",\"status\":{\"active\":%s,\"rate\":%lu,\"load\":%.1f,\"clips\":%lu}", st.active ? "true" : "false",
          (unsigned long)st.rate, (double)st.load_pct, (unsigned long)st.clips);
    {                                                 /* the memories (step 54): null = empty */
        eq_mem_info_t mi[EQ_MEMORIES];
        eq_mem_list(mi);
        out_s(",\"memories\":[");
        for (int i = 0; i < EQ_MEMORIES; i++) {
            if (i) out_s(",");
            if (!mi[i].used) { out_s("null"); continue; }
            out_s("{\"name\":");
            out_js(mi[i].name);
            out_f(",\"current\":%s}", mi[i].current ? "true" : "false");
        }
        out_s("]}");
    }
    free(c);
    return out_end();
}

/* A list of filters from JSON: [{"type":"PK","on":true,"fc":63,"gain":-6.5,"q":4}, ...]. NULL if fine,
 * else what's wrong. */
static const char *eq_read_list(const cJSON *a, eq_filter_t *out, uint8_t *n)
{
    if (!cJSON_IsArray(a)) return "a filter list must be an array";
    int k = 0;
    for (const cJSON *it = a->child; it; it = it->next) {
        if (k >= EQ_MAX_FILTERS) return "too many filters (16 per channel at most)";
        const cJSON *t = cJSON_GetObjectItem(it, "type"), *fc = cJSON_GetObjectItem(it, "fc");
        int type = cJSON_IsString(t) ? eq_type_of(t->valuestring) : -1;
        if (type < 0) return "unknown filter type";
        if (!cJSON_IsNumber(fc)) return "a filter needs a frequency (fc)";
        const cJSON *g = cJSON_GetObjectItem(it, "gain"), *q = cJSON_GetObjectItem(it, "q"), *on = cJSON_GetObjectItem(it, "on");
        eq_filter_t *f = &out[k++];
        f->type = (uint8_t)type;
        f->on = on ? cJSON_IsTrue(on) : 1;
        f->fc = (float)fc->valuedouble;
        f->gain = cJSON_IsNumber(g) ? (float)g->valuedouble : 0.0f;
        f->q = cJSON_IsNumber(q) ? (float)q->valuedouble : 0.7071f;
    }
    *n = (uint8_t)k;
    return NULL;
}

/* POST /api/v1/eq: any of {"on":bool,"same":bool,"preamp":dB,"preampAuto":bool,"left":[...],"right":[...]}; what's left out
 * stays as it is. Answers with the settings as taken (values out of range are pulled in). */
static esp_err_t eq_post_h(httpd_req_t *r)
{
    if (!from_our_page(r)) return send_json_error(r, "403 Forbidden", "Use the player's own page");
    char *body = read_body(r);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);
    if (!j) return send_json_error(r, "400 Bad Request", "expected JSON");
    eq_cfg_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM);
    if (!c) { cJSON_Delete(j); return send_json_error(r, "500 Internal Server Error", "out of memory"); }
    eq_get(c);
    const char *why = NULL;
    const cJSON *v;
    if ((v = cJSON_GetObjectItem(j, "on")) != NULL) c->on = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(j, "same")) != NULL) c->same = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(j, "preamp")) != NULL && cJSON_IsNumber(v)) c->preamp = (float)v->valuedouble;
    if ((v = cJSON_GetObjectItem(j, "preampAuto")) != NULL) c->auto_pre = cJSON_IsTrue(v);
    if (!why && (v = cJSON_GetObjectItem(j, "left")) != NULL) why = eq_read_list(v, c->l, &c->nl);
    if (!why && (v = cJSON_GetObjectItem(j, "right")) != NULL) why = eq_read_list(v, c->r, &c->nr);
    /* memories (step 54): {"memory":{"save":n,"name":"..."}}, {"load":n} or {"delete":n} (n 0..7). A save
     * stores the settings as they are after the rest of this request. */
    int mem_save = -1, mem_load = -1, mem_del = -1;
    char mem_name[EQ_MEM_NAME] = "";
    const cJSON *mo = cJSON_GetObjectItem(j, "memory");
    if (!why && mo) {
        const cJSON *x;
        if ((x = cJSON_GetObjectItem(mo, "save")) != NULL && cJSON_IsNumber(x)) mem_save = x->valueint;
        if ((x = cJSON_GetObjectItem(mo, "load")) != NULL && cJSON_IsNumber(x)) mem_load = x->valueint;
        if ((x = cJSON_GetObjectItem(mo, "delete")) != NULL && cJSON_IsNumber(x)) mem_del = x->valueint;
        if ((x = cJSON_GetObjectItem(mo, "name")) != NULL && cJSON_IsString(x)) strlcpy(mem_name, x->valuestring, sizeof(mem_name));
        int bad = (mem_save >= EQ_MEMORIES) || (mem_load >= EQ_MEMORIES) || (mem_del >= EQ_MEMORIES);
        if (bad || (mem_save < 0 && mem_load < 0 && mem_del < 0)) why = "memory: expected save, load or delete with a slot 0..7";
    }
    bool changed_cfg = cJSON_GetObjectItem(j, "on") || cJSON_GetObjectItem(j, "same") || cJSON_GetObjectItem(j, "preamp") ||
                       cJSON_GetObjectItem(j, "preampAuto") || cJSON_GetObjectItem(j, "left") || cJSON_GetObjectItem(j, "right");
    cJSON_Delete(j);
    if (!why && mem_load >= 0) {
        free(c);
        if (!eq_mem_load(mem_load)) return send_json_error(r, "404 Not Found", "that memory is empty");
        ESP_LOGI(TAG, "room correction: memory %d loaded", mem_load + 1);
        return eq_get_h(r);
    }
    if (!why && mem_del >= 0) {
        free(c);
        eq_mem_delete(mem_del);
        ESP_LOGI(TAG, "room correction: memory %d cleared", mem_del + 1);
        return eq_get_h(r);
    }
    if (!why && !changed_cfg && mem_save >= 0) {      /* save only: what's in use now */
        free(c);
        eq_mem_save(mem_save, mem_name);
        ESP_LOGI(TAG, "room correction: saved as memory %d (%s)", mem_save + 1, mem_name);
        return eq_get_h(r);
    }
    if (!why) {
        eq_set(c);
        eq_get(c);                                    /* with the automatic preamp worked out */
        ESP_LOGI(TAG, "room correction %s: %d%s filters, preamp %.1f dB%s", c->on ? "on" : "off", c->nl,
                 c->same ? "" : " + right", (double)c->preamp, c->auto_pre ? " (automatic)" : "");
    }
    free(c);
    if (why) return send_json_error(r, "400 Bad Request", why);
    if (mem_save >= 0) {                              /* settings and a save in one: save what was just set */
        eq_mem_save(mem_save, mem_name);
        ESP_LOGI(TAG, "room correction: saved as memory %d (%s)", mem_save + 1, mem_name);
    }
    return eq_get_h(r);
}

/* GET /api/v1/norm (step 54): level normalisation's settings, and the gain for the track heard now. */
static esp_err_t norm_get_h(httpd_req_t *r)
{
    static const char *const modes[] = { "off", "track", "album", "auto" };
    norm_cfg_t c;
    norm_get(&c);
    pl_state_t *st = heap_caps_malloc(sizeof(pl_state_t), MALLOC_CAP_SPIRAM);
    if (!st) return send_json_error(r, "500 Internal Server Error", "out of memory");
    player_get_state(st);
    out_begin_own(r);
    out_f("{\"mode\":\"%s\",\"preamp\":%.1f,\"untagged\":%.1f", modes[c.mode <= NORM_AUTO ? c.mode : 0],
          (double)c.preamp_db, (double)c.untagged_db);
    if (st->status != PL_STOPPED && st->path[0])
        out_f(",\"now\":{\"db\":%.2f,\"src\":\"%s\",\"limited\":%s}", (double)st->norm_db,
              norm_src_name((norm_src_t)st->norm_src), st->norm_limited ? "true" : "false");
    out_s("}");
    free(st);
    return out_end();
}

/* POST /api/v1/norm: any of {"mode":"off|track|album|auto","preamp":dB,"untagged":dB}. Answers as GET. */
static esp_err_t norm_post_h(httpd_req_t *r)
{
    if (!from_our_page(r)) return send_json_error(r, "403 Forbidden", "Use the player's own page");
    char *body = read_body(r);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);
    if (!j) return send_json_error(r, "400 Bad Request", "expected JSON");
    norm_cfg_t c;
    norm_get(&c);
    const cJSON *v;
    if ((v = cJSON_GetObjectItem(j, "mode")) != NULL && cJSON_IsString(v)) {
        const char *m = v->valuestring;
        c.mode = !strcmp(m, "track") ? NORM_TRACK : !strcmp(m, "album") ? NORM_ALBUM : !strcmp(m, "auto") ? NORM_AUTO : NORM_OFF;
    }
    if ((v = cJSON_GetObjectItem(j, "preamp")) != NULL && cJSON_IsNumber(v)) c.preamp_db = (float)v->valuedouble;
    if ((v = cJSON_GetObjectItem(j, "untagged")) != NULL && cJSON_IsNumber(v)) c.untagged_db = (float)v->valuedouble;
    cJSON_Delete(j);
    norm_set(&c);
    norm_get(&c);
    static const char *const modes[] = { "off", "track", "album", "auto" };
    ESP_LOGI(TAG, "level normalisation %s (preamp %+.1f dB, untagged %+.1f dB)", modes[c.mode], (double)c.preamp_db,
             (double)c.untagged_db);
    return norm_get_h(r);
}

/* GET /api/v1/crossfeed (step 57): {"level":"off|light|medium|strong","trim":dB,"active":bool} */
static esp_err_t xfeed_get_h(httpd_req_t *r)
{
    int l = xfeed_get();
    out_begin_own(r);
    out_f("{\"level\":\"%s\",\"trim\":%.1f,\"active\":%s}", xfeed_name(l), (double)xfeed_trim_db(l),
          xfeed_active() ? "true" : "false");
    return out_end();
}

/* POST /api/v1/crossfeed {"level":"off|light|medium|strong"}. Answers as GET. */
static esp_err_t xfeed_post_h(httpd_req_t *r)
{
    if (!from_our_page(r)) return send_json_error(r, "403 Forbidden", "Use the player's own page");
    char *body = read_body(r);
    cJSON *j = body ? cJSON_Parse(body) : NULL;
    free(body);
    const cJSON *v = j ? cJSON_GetObjectItem(j, "level") : NULL;
    int l = -1;
    if (cJSON_IsString(v)) for (int i = XF_OFF; i <= XF_STRONG; i++) if (!strcmp(v->valuestring, xfeed_name(i))) l = i;
    cJSON_Delete(j);
    if (l < 0) return send_json_error(r, "400 Bad Request", "expected {\"level\":\"off|light|medium|strong\"}");
    xfeed_set(l);
    ESP_LOGI(TAG, "headphone crossfeed %s", xfeed_name(l));
    return xfeed_get_h(r);
}

static esp_err_t firmware_get(httpd_req_t *r)
{
    const char *why;
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *slot = update_slot(&why);
    bool have_otadata = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL) != NULL;
    bool state = have_otadata && fw_run(FW_STATE, NULL, 0) == ESP_OK;
    out_begin_own(r);
    out_s("{\"running\":");
    out_js(run ? run->label : "");
    out_f(",\"canUpdate\":%s,\"why\":", slot ? "true" : "false");
    if (why) out_js(why); else out_s("null");
    out_f(",\"slotSize\":%lu,\"rollback\":%s,\"pendingVerify\":%s", (unsigned long)(slot ? slot->size : 0),
          FW_ROLLBACK ? "true" : "false", state && s_fw_job.pending ? "true" : "false");
    out_s(",\"board\":");
    out_js(board_id());
    out_app("app", esp_app_get_description());
    if (FW_XIP && state && s_fw_job.prev_ok) out_app("previous", &s_fw_job.prev);
    if (state && s_fw_job.failed_ok) out_app("failed", &s_fw_job.failed);
    out_s("}");
    return out_end();
}

/* NULL if the start of a file is firmware for this player; else what's wrong (in W->tmp or fixed) */
static const char *check_image(const uint8_t *b, size_t n, esp_app_desc_t *d)
{
    const esp_app_desc_t *me = esp_app_get_description();
    esp_image_header_t h;
    snprintf(W->tmp, sizeof(W->tmp), "That isn't a firmware file for this player - use %s",
             "build/music-only.bin");   /* main/CMakeLists.txt */
    if (n < FW_HEAD) return W->tmp;
    memcpy(&h, b, sizeof(h));
    memcpy(d, b + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), sizeof(*d));
    if (h.magic != ESP_IMAGE_HEADER_MAGIC || d->magic_word != ESP_APP_DESC_MAGIC_WORD) return W->tmp;
    if (h.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) return "That firmware is for a different kind of ESP32";
    if (strncmp(d->project_name, me->project_name, sizeof(d->project_name)) != 0) {
        snprintf(W->tmp, sizeof(W->tmp), "That's firmware for \"%.31s\", not this player (\"%.31s\")",
                 d->project_name, me->project_name);
        return W->tmp;
    }
    if (!memcmp(d->app_elf_sha256, me->app_elf_sha256, sizeof(d->app_elf_sha256)))
        return "That's the version running now";
    return NULL;
}

/* POST /api/v1/firmware, the .bin file as the body. Written straight into the other slot as it
 * arrives (nothing is changed until the whole file has arrived and checked out). This board runs
 * from PSRAM (FW_XIP), so the writes don't pause the cache: the music, the screen and Wi-Fi carry
 * on meanwhile. The start and the end (which map flash) go to the helper. */
static esp_err_t firmware_post(httpd_req_t *r)
{
    if (!from_our_page(r)) return send_json_error(r, "403 Forbidden", "Use the player's own page");
    if (s_restarting) return send_json_error(r, "409 Conflict", "The player is restarting");
    const char *why;
    const esp_partition_t *slot = update_slot(&why);
    if (!slot) return send_json_error(r, "409 Conflict", why);
    if (fw_run(FW_STATE, NULL, 0) != ESP_OK) return send_json_error(r, "503 Service Unavailable", "The player is short of memory - try again");
    if (s_fw_job.pending)                                /* esp_ota_begin won't, until the trial is over */
        return send_json_error(r, "409 Conflict", "This version is still on trial - try again in a minute");
    size_t len = r->content_len;
    if (len > slot->size) {
        snprintf(W->tmp, sizeof(W->tmp), "That file (%u KB) is bigger than the space for firmware (%u KB)",
                 (unsigned)((len + 1023) / 1024), (unsigned)(slot->size / 1024));
        return send_json_error(r, "413 Payload Too Large", W->tmp);
    }
    uint8_t *buf = heap_caps_malloc(UP_CHUNK, MALLOC_CAP_SPIRAM);
    if (!buf) return send_json_error(r, "500 Internal Server Error", "Out of memory");

    /* the start: is it ours? */
    size_t have = 0, first = len < UP_CHUNK ? len : UP_CHUNK;
    int waits = 0;
    while (have < first) {
        int k = httpd_req_recv(r, (char *)buf + have, first - have);
        if (k == HTTPD_SOCK_ERR_TIMEOUT && ++waits < 6) continue;
        if (k <= 0) { free(buf); return send_json_error(r, "400 Bad Request", "The upload stopped"); }
        have += (size_t)k;
    }
    const char *bad = check_image(buf, have, &W->desc);
    if (bad) {
        free(buf);
        ESP_LOGW(TAG, "firmware upload refused: %s", bad);
        return send_json_error(r, "415 Unsupported Media Type", bad);
    }
    char id[9];
    build_id(&W->desc, id);
    ESP_LOGI(TAG, "firmware update: %u bytes, build %s (version %.31s), into %s", (unsigned)len, id,
             W->desc.version, slot->label);

    esp_err_t e = fw_run(FW_BEGIN, slot, 0);
    esp_ota_handle_t oh = s_fw_job.oh;
    if (e != ESP_OK) {
        free(buf);
        ESP_LOGE(TAG, "esp_ota_begin: %s", esp_err_to_name(e));
        return send_json_error(r, "500 Internal Server Error", "Couldn't start the update");
    }
    webui_host_notice("Installing an update from the web page...");
    size_t got = have, low = (size_t)-1;
    int shown = 0;
    int64_t t0 = esp_timer_get_time();
    board_mark_scan_t scan = { 0 };                      /* which board it's for: its mark, wherever it is */
    board_mark_scan(&scan, buf, have);
    e = esp_ota_write(oh, buf, have);
    while (e == ESP_OK && got < len) {
        size_t free_now = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        if (free_now < low) low = free_now;
        if (free_now < UP_LOW_RAM) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }   /* let Wi-Fi breathe */
        size_t want = len - got < UP_CHUNK ? len - got : UP_CHUNK;
        int k = httpd_req_recv(r, (char *)buf, want);
        if (k == HTTPD_SOCK_ERR_TIMEOUT) { if (++waits < 6) continue; e = ESP_ERR_TIMEOUT; break; }
        if (k <= 0) { e = ESP_FAIL; break; }
        waits = 0;
        board_mark_scan(&scan, buf, (size_t)k);
        e = esp_ota_write(oh, buf, (size_t)k);
        got += (size_t)k;
        int pct = (int)((uint64_t)got * 100 / len);
        if (pct / 20 != shown / 20 && pct < 100) {
            shown = pct;
            snprintf(W->tmp, sizeof(W->tmp), "Installing an update from the web page: %d%%", pct);
            webui_host_notice(W->tmp);
        }
    }
    free(buf);
    bool arrived = got >= len;
    const char *for_board = board_mark_found(&scan);
    if (e == ESP_OK && (for_board ? strcmp(for_board, board_id()) != 0 : !BOARD_HAS_SCREEN)) {
        esp_ota_abort(oh);                               /* firmware for the other board: not this one's */
        esp_partition_erase_range(slot, 0, slot->erase_size);
        snprintf(W->tmp, sizeof(W->tmp), "That firmware is for %s, and this is %s - nothing has changed",
                 board_words(for_board), board_words(board_id()));
        ESP_LOGW(TAG, "firmware upload refused: %s", W->tmp);
        webui_host_notice("The update didn't install - nothing has changed");
        return send_json_error(r, "415 Unsupported Media Type", W->tmp);
    }
    if (e == ESP_OK) e = fw_run(FW_FINISH, slot, oh);    /* esp_ota_end (frees oh either way), then boot it */
    else esp_ota_abort(oh);
    if (e != ESP_OK) {
        /* the slot's old contents are gone; don't leave half a program there to be offered */
        esp_partition_erase_range(slot, 0, slot->erase_size);
        ESP_LOGW(TAG, "firmware update failed after %u of %u bytes: %s", (unsigned)got, (unsigned)len,
                 esp_err_to_name(e));
        webui_host_notice("The update didn't install - nothing has changed");
        return send_json_error(r, "500 Internal Server Error",
                               !arrived ? "The upload stopped - nothing has changed" :
                               e == ESP_ERR_OTA_VALIDATE_FAILED ? "That file is damaged or incomplete - nothing has changed" :
                               "Couldn't install it - nothing has changed");
    }
    int ms = (int)((esp_timer_get_time() - t0) / 1000);
    ESP_LOGI(TAG, "firmware written in %d ms (%.0f KB/s), internal RAM low %u", ms, ms ? len / 1.024 / ms : 0.0,
             (unsigned)low);
    out_begin_own(r);
    out_s("{\"response\":\"success\",\"build\":");
    out_js(id);
    out_s(",\"version\":");
    out_jsn(W->desc.version, sizeof(W->desc.version));
    out_f(",\"ms\":%d}", ms);
    e = out_end();
    restart_soon("new firmware installed");
    return e;
}

/* POST: start the version in the other slot instead */
static esp_err_t firmware_previous(httpd_req_t *r)
{
    if (!from_our_page(r)) return send_json_error(r, "403 Forbidden", "Use the player's own page");
    if (s_restarting) return send_json_error(r, "409 Conflict", "The player is restarting");
    const char *why;
    const esp_partition_t *slot = update_slot(&why);
    if (!slot) return send_json_error(r, "409 Conflict", why);
    if (fw_run(FW_STATE, NULL, 0) != ESP_OK) return send_json_error(r, "503 Service Unavailable", "The player is short of memory - try again");
    if (!s_fw_job.prev_ok) return send_json_error(r, "409 Conflict", "There's no previous version to go back to");
    char id[9];
    build_id(&s_fw_job.prev, id);
    esp_err_t e = fw_run(FW_BOOT, slot, 0);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "going back failed: %s", esp_err_to_name(e));
        return send_json_error(r, "500 Internal Server Error", "The previous version is damaged - staying with this one");
    }
    out_begin_own(r);
    out_s("{\"response\":\"success\",\"build\":");
    out_js(id);
    out_s("}");
    e = out_end();
    restart_soon("going back to the previous version");
    return e;
}

/* ---- after an update: keep it, or go back
 * With rollback on (menuconfig), the bootloader starts a new version on trial: if the board
 * restarts before the trial ends - a crash, a hang the watchdog catches - it goes back to the
 * old version by itself. The trial ends well once the new version has run a minute with the
 * network up (so it can be updated again from here). If it hasn't got on the network after
 * five minutes, it's sent back to the old one. */
static esp_timer_handle_t s_trial;

static void trial_tick(void *arg)                        /* esp_timer task */
{
    (void)arg;
    int64_t up = esp_timer_get_time() / 1000000;
    fw_op_t op;
    if (net_is_up() && up >= KEEP_AFTER_S) op = FW_KEEP;
    else if (!net_is_up() && up >= GIVE_UP_S) op = FW_GIVE_UP;
    else return;
    s_trial_job.op = op;
    if (fw_start(&s_trial_job, NULL) == ESP_OK) esp_timer_stop(s_trial);   /* else again in 5 s */
}

static void trial_start(void)                            /* app_main's task, via webui_start */
{
    if (fw_run(FW_STATE, NULL, 0) != ESP_OK || !s_fw_job.pending) return;
    ESP_LOGI(TAG, "new version on trial: kept once it has run %d s with the network up", KEEP_AFTER_S);
    const esp_timer_create_args_t a = { .callback = trial_tick, .name = "fw_trial" };
    if (esp_timer_create(&a, &s_trial) == ESP_OK) esp_timer_start_periodic(s_trial, 5 * 1000 * 1000);
}

/* ------------------------------------------------------------ the cover, the page */
static esp_err_t albumart(httpd_req_t *r)
{
    uint8_t *jpg = NULL;
    size_t n = art_jpeg_copy(&jpg, NULL);
    if (!n) {
        /* no cover yet (a station just changed, its cover still downloading): a plain 404,
         * without httpd_resp_send_err's warning in the log - the page asks again when it arrives */
        httpd_resp_set_status(r, HTTPD_404);
        httpd_resp_set_type(r, "text/plain");
        httpd_resp_set_hdr(r, "Cache-Control", "no-store");
        return httpd_resp_send(r, "no cover", HTTPD_RESP_USE_STRLEN);
    }
    httpd_resp_set_type(r, "image/jpeg");
    httpd_resp_set_hdr(r, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");      /* always the cover on screen now: never cache it */
    esp_err_t e = httpd_resp_send(r, (const char *)jpg, (ssize_t)n);
    free(jpg);
    return e;
}

static esp_err_t page(httpd_req_t *r)
{
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");
    return httpd_resp_send(r, k_webui_page, HTTPD_RESP_USE_STRLEN);
}

/* the page's two typefaces, from flash; they never change, so browsers keep them */
static esp_err_t font(httpd_req_t *r)
{
    const webui_font_t *f = r->user_ctx;
    httpd_resp_set_type(r, "font/woff2");
    httpd_resp_set_hdr(r, "Cache-Control", "max-age=31536000, immutable");
    return httpd_resp_send(r, (const char *)f->data, (ssize_t)f->len);
}

static esp_err_t ping(httpd_req_t *r)
{
    httpd_resp_set_type(r, "text/plain");
    httpd_resp_set_hdr(r, "Access-Control-Allow-Origin", "*");
    return httpd_resp_sendstr(r, "pong");
}

/* Not one of ours. While the setup network is open, everything a phone asks for - its "am I online?"
 * checks (/generate_204, /hotspot-detect.html, ...) - is sent to the page, so the phone opens it. */
static esp_err_t not_found(httpd_req_t *r, httpd_err_code_t err)
{
    if (!net_setup_on()) {
        httpd_resp_send_err(r, HTTPD_404_NOT_FOUND, NULL);
        return ESP_FAIL;
    }
    if (!strncmp(r->uri, "/captive-portal", 15)) {         /* the DHCP offer names this (RFC 8910 / 8908) */
        snprintf(W->tmp, sizeof(W->tmp), "{\"captive\":true,\"user-portal-url\":\"http://%s/\"}", net_setup_address());
        httpd_resp_set_type(r, "application/captive+json");
        httpd_resp_set_hdr(r, "Cache-Control", "private");
        return httpd_resp_sendstr(r, W->tmp);
    }
    snprintf(W->tmp, sizeof(W->tmp), "http://%s/", net_setup_address());
    httpd_resp_set_status(r, "302 Found");
    httpd_resp_set_hdr(r, "Location", W->tmp);
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_set_type(r, "text/html");
    return httpd_resp_sendstr(r, "<a href=\"/\">Open the player's page</a>");
}

/* lets pages elsewhere POST JSON here */
static esp_err_t options(httpd_req_t *r)
{
    httpd_resp_set_hdr(r, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(r, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(r, "Access-Control-Allow-Headers", "Content-Type");
    httpd_resp_set_status(r, "204 No Content");
    return httpd_resp_send(r, NULL, 0);
}

/* ------------------------------------------------------------ start */
void webui_start(void)
{
    static bool started;
    if (started) return;
    W = heap_caps_calloc(1, sizeof(web_t), MALLOC_CAP_SPIRAM);
    player_set_more_cb(po_ask);                          /* Play on (step 44) */
    s_boot = esp_random();
    s_fw_done = xSemaphoreCreateBinary();                    /* the firmware helper's "finished" */
    if (!W) { ESP_LOGE(TAG, "no memory for the web remote"); return; }

    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.task_priority = 2;                                     /* below audio, the screen and the art task */
    c.stack_size = 16384;                                    /* music servers are browsed from here (upnp.c) */
    c.task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;       /* the stack in PSRAM: no internal RAM */
    c.max_open_sockets = 3;
    c.lru_purge_enable = true;                               /* a new visitor closes the oldest idle connection */
    c.max_uri_handlers = 56;                                 /* 51 in use (47 + 4 fonts) */
    c.max_req_hdr_len = 1536;                                /* phones send long headers */
    c.max_uri_len = 3200;                                    /* deep folders, %-encoded */
    httpd_handle_t h = NULL;
    esp_err_t e = httpd_start(&h, &c);
    if (e == ESP_OK) s_httpd = h;
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "web server didn't start (%s)", esp_err_to_name(e));
        free(W);
        W = NULL;
        return;
    }
    started = true;
    static const httpd_uri_t uris[] = {
        { .uri = "/",                        .method = HTTP_GET,     .handler = page },
        { .uri = "/api/v1/getState",         .method = HTTP_GET,     .handler = get_state },
        { .uri = "/api/v1/commands/",        .method = HTTP_GET,     .handler = commands },
        { .uri = "/api/v1/commands",         .method = HTTP_GET,     .handler = commands },
        { .uri = "/api/v1/browse",           .method = HTTP_GET,     .handler = browse_get },
        { .uri = "/api/v1/browse",           .method = HTTP_POST,    .handler = browse_post },
        { .uri = "/api/v1/replaceAndPlay",   .method = HTTP_POST,    .handler = replace_and_play },
        { .uri = "/api/v1/addToQueue",       .method = HTTP_POST,    .handler = add_to_queue },
        { .uri = "/albumart",                .method = HTTP_GET,     .handler = albumart },
        { .uri = "/api/v1/ping",             .method = HTTP_GET,     .handler = ping },
        { .uri = "/api/v1/replaceAndPlay",   .method = HTTP_OPTIONS, .handler = options },
        { .uri = "/api/v1/addToQueue",       .method = HTTP_OPTIONS, .handler = options },
        { .uri = "/api/v1/stations",         .method = HTTP_GET,     .handler = stations_get },
        { .uri = "/api/v1/stations",         .method = HTTP_POST,    .handler = stations_post },
        { .uri = "/api/v1/stations",         .method = HTTP_OPTIONS, .handler = options },
        { .uri = "/api/v1/radiosongs",       .method = HTTP_POST,    .handler = songs_post },
        { .uri = "/api/v1/plays",            .method = HTTP_POST,    .handler = plays_post },
        { .uri = "/api/v1/bitperfect",       .method = HTTP_GET,     .handler = bitperfect_get },
        { .uri = "/api/v1/bitperfect",       .method = HTTP_POST,    .handler = bitperfect_post },
        { .uri = "/api/v1/albums",           .method = HTTP_GET,     .handler = albums_get_h },
        { .uri = "/api/v1/albums",           .method = HTTP_POST,    .handler = albums_post },
        { .uri = "/albumcover",              .method = HTTP_GET,     .handler = albumcover },
        { .uri = "/api/v1/upload",           .method = HTTP_POST,    .handler = upload_post },
        { .uri = "/api/v1/space",            .method = HTTP_GET,     .handler = space_get },
        { .uri = "/api/v1/network",          .method = HTTP_GET,     .handler = network_get },
        { .uri = "/api/v1/network",          .method = HTTP_POST,    .handler = network_post },
        { .uri = "/api/v1/firmware",         .method = HTTP_GET,     .handler = firmware_get },
        { .uri = "/api/v1/firmware",         .method = HTTP_POST,    .handler = firmware_post },
        { .uri = "/api/v1/memory",           .method = HTTP_GET,     .handler = memory_get },
        { .uri = "/api/v1/eq",               .method = HTTP_GET,     .handler = eq_get_h },
        { .uri = "/api/v1/eq",               .method = HTTP_POST,    .handler = eq_post_h },
        { .uri = "/api/v1/output",           .method = HTTP_POST,    .handler = output_post },
        { .uri = "/api/v1/norm",             .method = HTTP_GET,     .handler = norm_get_h },
        { .uri = "/api/v1/norm",             .method = HTTP_POST,    .handler = norm_post_h },
        { .uri = "/api/v1/crossfeed",        .method = HTTP_GET,     .handler = xfeed_get_h },
        { .uri = "/api/v1/crossfeed",        .method = HTTP_POST,    .handler = xfeed_post_h },
        { .uri = "/api/v1/firmware/previous", .method = HTTP_POST,   .handler = firmware_previous },
        { .uri = "/api/v1/reboot",           .method = HTTP_POST,    .handler = reboot_post },
        { .uri = "/api/v1/name",             .method = HTTP_GET,     .handler = name_get_handler },
        { .uri = "/api/v1/dac",              .method = HTTP_GET,     .handler = dac_get },
        { .uri = "/api/v1/name",             .method = HTTP_POST,    .handler = name_post },
        { .uri = "/api/v1/musicbrainz",      .method = HTTP_GET,     .handler = mb_get },
        { .uri = "/api/v1/musicbrainz",      .method = HTTP_POST,    .handler = mb_post },
        { .uri = "/api/v1/mic",              .method = HTTP_GET,     .handler = mic_get },
        { .uri = "/api/v1/measure",          .method = HTTP_GET,     .handler = measure_get_h },
        { .uri = "/api/v1/measure",          .method = HTTP_POST,    .handler = measure_post_h },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) httpd_register_uri_handler(h, &uris[i]);
    httpd_register_err_handler(h, HTTPD_404_NOT_FOUND, not_found);
    for (size_t i = 0; i < sizeof(k_webui_fonts) / sizeof(k_webui_fonts[0]); i++) {
        httpd_uri_t u = { .uri = k_webui_fonts[i].uri, .method = HTTP_GET, .handler = font,
                          .user_ctx = (void *)&k_webui_fonts[i] };
        httpd_register_uri_handler(h, &u);
    }
    trial_start();

#if HAVE_MDNS
    if (mdns_init() == ESP_OK) {
        s_mdns_on = true;
        mdns_names(true);
        char h[NAME_HOST_LEN + 1];
        name_host(h, sizeof(h));
        ESP_LOGI(TAG, "web remote at http://%s.local/", h);
    }
#else
    ESP_LOGI(TAG, "web remote on port 80 (add espressif/mdns for http://<name>.local/)");
#endif
}

bool webui_has_mdns(void) { return HAVE_MDNS; }

void webui_host(char *out, size_t cap) { host_now(out, cap); }
