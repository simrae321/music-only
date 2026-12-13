/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "esp_attr.h"
#include "radio.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/idf_additions.h"
#include "cJSON.h"
#include "net.h"
#include "ogg_flac.h"
#include "stations.h"
#include "storage.h"
#include "segments.h"
#include "esp_timer.h"

static const char *TAG = "radio";

#define STREAM_BUF    (1024 * 1024)      /* ~10 s of lossless radio, a minute of MP3; in PSRAM */
#define READ_CHUNK    8192
#define PLAYLIST_MAX  (16 * 1024)
#define MAX_STATIONS  100
#define STATIONS_FILE "stations.txt"
#define USER_AGENT    "MusicOnly/1.0 (ESP32-P4)"

/* The Radio Paradise channels, in Radio Paradise's own order, with the channel numbers the
 * now-playing service uses (from api.radioparadise.com/api/list_chan and the channel picker on
 * radioparadise.com/listen/stream-links, checked 13 Dec 2026). If one stops working, check that
 * page for its current address. All are lossless (FLAC in Ogg) except Sanctuary, which Radio
 * Paradise sends only as 64k AAC+; it goes through the ordinary stream reader. url_alt (the
 * "with metadata" spelling) is tried if the first address won't connect. */
typedef struct { const char *name, *url, *alt; int api; bool aac; } rp_t;
#define RP "http://stream.radioparadise.com/"
static const rp_t k_rp[] = {
    { "Main Mix",   RP "flac",           NULL,                 0,    false },
    { "Mellow Mix", RP "mellow-flac",    NULL,                 1,    false },
    { "RockIt!",    RP "rock-flac",      NULL,                 2,    false },
    { "The Globe",  RP "global-flac",    NULL,                 3,    false },
    { "Beyond...",  RP "beyond-flacm",   RP "beyond-flac",     5,    false },
    { "Velvet",     RP "velvet-flac",    RP "velvet-flacm",    9,    false },   /* new, Dec 2026 */
    { "ParaSoul",   RP "parasoul-flac",  RP "parasoul-flacm",  13,   false },   /* new */
    { "Sanctuary",  RP "sanctuary",      NULL,                 11,   true  },   /* new: AAC+ only */
    { "Serenity",   RP "serenity-flac",  RP "serenity-flacm",  42,   false },   /* now offered as plain FLAC */
    { "KFAT",       RP "kfat-flacm",     RP "kfat-flac",       945,  false },
    { "Radio 2050", RP "radio2050-flac", RP "radio2050-flacm", 2050, false },   /* new */
};
#undef RP
#define N_RP ((int)(sizeof(k_rp) / sizeof(k_rp[0])))

/* ------------------------------------------------------------ shared state */
static StreamBufferHandle_t s_sb;
static SemaphoreHandle_t s_lock, s_list_lock, s_reader_done, s_reader_go, s_fmt_ready;
static TaskHandle_t s_meta_task;
static volatile bool s_stop, s_active, s_failed, s_fmt_changed;
static volatile audio_fmt_t s_fmt;
static volatile uint32_t s_kbps;
EXT_RAM_BSS_ATTR static radio_channel_t s_cur;            /* the channel being played (reader + meta tasks) */
EXT_RAM_BSS_ATTR static radio_now_t s_now;
static bool s_have_stream_tags;
static char s_problem[80];

static station_t *s_custom;              /* stations.txt, in PSRAM */
static int s_ncustom;

static void now_update(void (*fn)(radio_now_t *n, const void *arg), const void *arg)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    fn(&s_now, arg);
    xSemaphoreGive(s_lock);
}

static void set_problem(const char *p)
{
    strlcpy(s_problem, p, sizeof(s_problem));
    ESP_LOGW(TAG, "%s", p);
}

/* ------------------------------------------------------------ channel list */
int radio_rp_count(void) { return N_RP; }

int radio_channel_count(void)
{
    return N_RP + s_ncustom;
}

bool radio_channel_get(int i, radio_channel_t *out)
{
    memset(out, 0, sizeof(*out));
    if (i < 0) return false;
    if (i < N_RP) {
        strlcpy(out->name, k_rp[i].name, sizeof(out->name));
        strlcpy(out->url, k_rp[i].url, sizeof(out->url));
        out->url_alt = k_rp[i].alt;
        strlcpy(out->group, "Radio Paradise", sizeof(out->group));
        out->api_chan = k_rp[i].api;
        out->rp_plain = k_rp[i].aac;
        return true;
    }
    bool ok = false;
    if (s_list_lock) xSemaphoreTake(s_list_lock, portMAX_DELAY);
    if (i - N_RP < s_ncustom) {
        strlcpy(out->name, s_custom[i - N_RP].name, sizeof(out->name));
        strlcpy(out->url, s_custom[i - N_RP].url, sizeof(out->url));
        strlcpy(out->group, s_custom[i - N_RP].group, sizeof(out->group));
        out->api_chan = s_custom[i - N_RP].rp;          /* -1, or "| rp=N": Radio Paradise's song details */
        out->rp_plain = true;
        ok = true;
    }
    if (s_list_lock) xSemaphoreGive(s_list_lock);
    return ok;
}

static int load_file(const char *path, station_t *out, int cap)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char *text = heap_caps_malloc(64 * 1024, MALLOC_CAP_SPIRAM);
    int n = 0;
    if (text) {
        size_t len = fread(text, 1, 64 * 1024 - 1, f);
        n = stations_parse(text, len, out, cap);
        heap_caps_free(text);
    }
    fclose(f);
    ESP_LOGI(TAG, "%s: %d stations", path, n);
    return n;
}

int radio_load_stations(void)
{
    if (!s_custom) return 0;
    station_t *tmp = heap_caps_calloc(MAX_STATIONS, sizeof(station_t), MALLOC_CAP_SPIRAM);
    if (!tmp) return s_ncustom;
    int n = 0;
    char path[48];
    for (int s = 0; s < SRC_COUNT; s++) {
        if (!storage_mounted((source_t)s)) continue;
        snprintf(path, sizeof(path), "%s/%s", storage_root((source_t)s), STATIONS_FILE);
        n += load_file(path, tmp + n, MAX_STATIONS - n);
    }
    xSemaphoreTake(s_list_lock, portMAX_DELAY);
    memcpy(s_custom, tmp, sizeof(station_t) * n);
    s_ncustom = n;
    xSemaphoreGive(s_list_lock);
    heap_caps_free(tmp);
    return n;
}

/* ------------------------------------------------------------ into the buffer */
static void push(const uint8_t *d, size_t n)
{
    while (n > 0 && !s_stop && !s_fmt_changed) {
        size_t sent = xStreamBufferSend(s_sb, d, n, pdMS_TO_TICKS(100));    /* waits while the buffer is full */
        d += sent;
        n -= sent;
    }
}

static void on_flac(const uint8_t *d, size_t n, void *ctx) { (void)ctx; push(d, n); }

typedef struct { const char *t, *a, *al; } tags_t;
static void set_tags(radio_now_t *now, const void *arg)
{
    const tags_t *g = arg;
    if (strcmp(now->title, g->t) != 0) now->cover_url[0] = 0;     /* new song: old cover no longer fits */
    strlcpy(now->title, g->t, sizeof(now->title));
    strlcpy(now->artist, g->a, sizeof(now->artist));
    strlcpy(now->album, g->al, sizeof(now->album));
}

static void on_tags(const char *t, const char *a, const char *al, void *ctx)
{
    (void)ctx;
    tags_t g = { t, a, al };
    now_update(set_tags, &g);
    s_have_stream_tags = true;
    ESP_LOGI(TAG, "song: %s - %s", a, t);
    if (s_meta_task && s_cur.api_chan >= 0) xTaskNotifyGive(s_meta_task);   /* fetch the cover */
}

static void on_format(uint32_t rate, uint8_t bits, uint8_t ch, void *ctx)
{
    (void)ctx;
    ESP_LOGW(TAG, "next song is %u Hz %u-bit %u ch - restarting the decoder", (unsigned)rate, bits, ch);
    s_fmt_changed = true;
}

/* ICY "StreamTitle" from an internet station */
static void on_icy(const char *st, void *ctx)
{
    (void)ctx;
    char artist[128], title[128];
    icy_split(st, artist, sizeof(artist), title, sizeof(title));
    if (!title[0] && !artist[0]) return;
    tags_t g = { title, artist, "" };
    now_update(set_tags, &g);
    s_have_stream_tags = true;
    ESP_LOGI(TAG, "song: %s", st);
}

/* ------------------------------------------------------------ HTTP */
typedef struct {
    char ctype[64];
    char icy_name[48];
    char location[SEG_URL_LEN];          /* redirect target */
    uint32_t metaint, kbps;
} hdr_t;

static esp_err_t hdr_cb(esp_http_client_event_t *e)
{
    hdr_t *h = e->user_data;
    if (e->event_id != HTTP_EVENT_ON_HEADER || !h || !e->header_key || !e->header_value) return ESP_OK;
    if (!strcasecmp(e->header_key, "Content-Type")) strlcpy(h->ctype, e->header_value, sizeof(h->ctype));
    else if (!strcasecmp(e->header_key, "icy-metaint")) h->metaint = (uint32_t)strtoul(e->header_value, NULL, 10);
    else if (!strcasecmp(e->header_key, "icy-br")) h->kbps = (uint32_t)strtoul(e->header_value, NULL, 10);
    else if (!strcasecmp(e->header_key, "icy-name")) strlcpy(h->icy_name, e->header_value, sizeof(h->icy_name));
    else if (!strcasecmp(e->header_key, "Location")) strlcpy(h->location, e->header_value, sizeof(h->location));
    return ESP_OK;
}

static bool is_redirect(int code) { return code == 301 || code == 302 || code == 303 || code == 307 || code == 308; }

/* Connect and follow redirects. icy: ask for song titles in the stream.
 * Redirects are followed by hand with a fresh connection each time, because
 * ESP-IDF refuses an https -> http redirect (some stations do exactly that). */
static esp_http_client_handle_t open_stream(const char *url, bool icy, hdr_t *h)
{
    static char cur[SEG_URL_LEN], next[SEG_URL_LEN];       /* only the reader task opens streams */
    strlcpy(cur, url, sizeof(cur));
    for (int hop = 0; hop < 6; hop++) {
        memset(h, 0, sizeof(*h));
        esp_http_client_config_t cfg = {
            .url = cur,
            .timeout_ms = 10000,
            .buffer_size = READ_CHUNK,
            .user_agent = USER_AGENT,
            .event_handler = hdr_cb,
            .user_data = h,
            .disable_auto_redirect = true,
            .crt_bundle_attach = esp_crt_bundle_attach,       /* https stations */
        };
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        if (!c) return NULL;
        if (icy) esp_http_client_set_header(c, "Icy-MetaData", "1");
        esp_err_t oe = esp_http_client_open(c, 0);
        if (oe != ESP_OK) {
            ESP_LOGW(TAG, "can't reach %s (%s)", cur, esp_err_to_name(oe));
            esp_http_client_cleanup(c);
            return NULL;
        }
        esp_http_client_fetch_headers(c);
        int code = esp_http_client_get_status_code(c);
        if (code == 200) return c;
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        if (is_redirect(code) && h->location[0]) {
            url_resolve(cur, h->location, next, sizeof(next));
            ESP_LOGI(TAG, "redirected to %s", next);
            strlcpy(cur, next, sizeof(cur));
            continue;
        }
        ESP_LOGW(TAG, "stream answered HTTP %d", code);
        return NULL;
    }
    return NULL;
}

static void close_stream(esp_http_client_handle_t c)
{
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
}

static void set_connected(radio_now_t *now, const void *arg) { now->connected = *(const bool *)arg; }
static void count_reconnect(radio_now_t *now, const void *arg) { (void)arg; now->reconnects++; }

static void format_known(audio_fmt_t fmt)
{
    if (s_fmt != FMT_UNKNOWN) return;
    s_fmt = fmt;
    xSemaphoreGive(s_fmt_ready);
}

static void fail(const char *why)
{
    set_problem(why);
    s_failed = true;
    xSemaphoreGive(s_fmt_ready);                              /* wake the player: nothing is coming */
}

/* ------------------------------------------------------------ Radio Paradise session */
static void rp_session(const radio_channel_t *chan)
{
    ogg_flac_cb_t cb = { on_flac, on_tags, on_format, NULL };
    ogg_flac_t *ogg = ogg_flac_new(&cb);
    uint8_t *buf = heap_caps_malloc(READ_CHUNK, MALLOC_CAP_SPIRAM);
    bool t = true, f = false;
    int fails = 0;
    hdr_t h;

    const char *url = chan->url;
    while (!s_stop && ogg && buf) {
        if (!net_is_up()) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
        esp_http_client_handle_t c = open_stream(url, false, &h);
        if (!c) {
            ESP_LOGW(TAG, "could not connect to %s", url);
            if (chan->url_alt) url = (url == chan->url) ? chan->url_alt : chan->url;   /* try the other spelling */
            now_update(count_reconnect, NULL);
            if (++fails == 6 && s_fmt == FMT_UNKNOWN) { fail("Can't connect to the station"); break; }
            vTaskDelay(pdMS_TO_TICKS(url == chan->url ? 3000 : 200));
            continue;
        }
        fails = 0;
        ESP_LOGI(TAG, "connected: %s", chan->name);
        now_update(set_connected, &t);
        bool first = true, native = false;
        while (!s_stop && !s_fmt_changed) {
            int r = esp_http_client_read(c, (char *)buf, READ_CHUNK);
            if (r <= 0) break;                                     /* dropped or closed */
            if (first) {                                           /* plain FLAC (no Ogg wrapper)? pass it straight on */
                first = false;
                native = r >= 4 && memcmp(buf, "fLaC", 4) == 0;
                if (native) ESP_LOGI(TAG, "%s sends plain FLAC", chan->name);
                format_known(FMT_FLAC);
            }
            if (native) { push(buf, (size_t)r); continue; }
            if (!ogg_flac_feed(ogg, buf, (size_t)r)) {
                close_stream(c);
                c = NULL;
                fail("Not a FLAC stream");
                break;
            }
        }
        if (c) close_stream(c);
        now_update(set_connected, &f);
        if (s_stop || s_failed || s_fmt_changed) break;
        ESP_LOGW(TAG, "stream dropped - reconnecting");
        now_update(count_reconnect, NULL);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    ogg_flac_free(ogg);
    heap_caps_free(buf);
}

/* ------------------------------------------------------------ your own stations */
/* Connect, following .pls / .m3u playlists. Returns the open stream with its
 * first bytes already read into buf (*got of them). */
static playlist_kind_t s_seg_kind;      /* open_station found HLS / DASH at `resolved` */

static esp_http_client_handle_t open_station(const char *start_url, hdr_t *h, uint8_t *buf, int *got,
                                             char *resolved, size_t rcap)
{
    strlcpy(resolved, start_url, rcap);
    s_seg_kind = PL_NONE;
    for (int depth = 0; depth < 4 && !s_stop; depth++) {
        esp_http_client_handle_t c = open_stream(resolved, true, h);
        if (!c) return NULL;
        int r = esp_http_client_read(c, (char *)buf, READ_CHUNK);
        if (r <= 0) { close_stream(c); return NULL; }
        playlist_kind_t pk = playlist_kind(h->ctype, resolved);
        if (pk == PL_NONE && (!strncasecmp(h->ctype, "text/", 5) || !strncasecmp(h->ctype, "application/", 12) ||
                              !h->ctype[0]))
            pk = playlist_kind_of_body((const char *)buf, (size_t)r);
        if (pk == PL_NONE) { *got = r; return c; }             /* audio */
        if (pk == PL_HLS || pk == PL_DASH) {                    /* segmented: handled separately */
            close_stream(c);
            s_seg_kind = pk;
            return NULL;
        }
        /* a .pls or .m3u: gather it and take the first stream address */
        char *body = heap_caps_malloc(PLAYLIST_MAX + 1, MALLOC_CAP_SPIRAM);
        if (!body) { close_stream(c); return NULL; }
        int len = r < PLAYLIST_MAX ? r : PLAYLIST_MAX;
        memcpy(body, buf, len);
        while (len < PLAYLIST_MAX) {
            int k = esp_http_client_read(c, body + len, PLAYLIST_MAX - len);
            if (k <= 0) break;
            len += k;
        }
        body[len] = 0;
        close_stream(c);
        char next[STATION_URL_LEN];
        bool found = playlist_first_url(body, (size_t)len, next, sizeof(next));
        heap_caps_free(body);
        if (!found) { fail("The playlist has no stream address in it"); return NULL; }
        ESP_LOGI(TAG, "playlist -> %s", next);
        strlcpy(resolved, next, rcap);
    }
    return NULL;
}

/* ================================================================ HLS and DASH (BBC) */
#define SEG_BUF      (1536 * 1024)       /* one segment: 6.4 s at 320 kbps is ~260 KB */
#define DOC_BUF      (128 * 1024)        /* playlists, manifests, init segments */
#define HLS_MAX_SEGS 64

typedef struct {
    esp_http_client_handle_t c;          /* kept open between requests (same server) */
    char location[SEG_URL_LEN];          /* redirect target from the last response */
    int64_t date;                        /* server's Date header, Unix seconds */
    int64_t date_at_us;                  /* esp_timer time when it arrived */
    char final_url[SEG_URL_LEN];         /* after redirects */
} fetcher_t;

static esp_err_t fetch_hdr_cb(esp_http_client_event_t *e)
{
    fetcher_t *f = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_HEADER && f && e->header_key && e->header_value) {
        if (!strcasecmp(e->header_key, "Date")) {
            int64_t d = http_date(e->header_value);
            if (d > 0) { f->date = d; f->date_at_us = esp_timer_get_time(); }
        } else if (!strcasecmp(e->header_key, "Location")) {
            strlcpy(f->location, e->header_value, sizeof(f->location));
        }
    }
    return ESP_OK;
}

static void fetcher_close(fetcher_t *f)
{
    if (f->c) { esp_http_client_close(f->c); esp_http_client_cleanup(f->c); f->c = NULL; }
}

/* GET a whole document or segment into buf. Returns the HTTP status (200 = ok;
 * -1 = no connection, -2 = bigger than cap). Reuses the connection when it can. */
static int fetch(fetcher_t *f, const char *url, uint8_t *buf, size_t cap, size_t *len)
{
    static char cur[SEG_URL_LEN], next[SEG_URL_LEN];       /* only the reader task fetches */
    *len = 0;
    strlcpy(cur, url, sizeof(cur));
    int hops = 0;
    for (int attempt = 0; attempt < 2 && !s_stop; attempt++) {
        if (!f->c) {
            esp_http_client_config_t cfg = {
                .url = cur,
                .timeout_ms = 10000,
                .buffer_size = READ_CHUNK,
                .buffer_size_tx = 1024,
                .user_agent = USER_AGENT,
                .event_handler = fetch_hdr_cb,
                .user_data = f,
                .disable_auto_redirect = true,
                .crt_bundle_attach = esp_crt_bundle_attach,
            };
            f->c = esp_http_client_init(&cfg);
            if (!f->c) return -1;
        } else {
            esp_http_client_set_url(f->c, cur);
        }
        f->location[0] = 0;
        if (esp_http_client_open(f->c, 0) != ESP_OK || esp_http_client_fetch_headers(f->c) < 0) {
            fetcher_close(f);                               /* stale kept-alive connection: once more, fresh */
            continue;
        }
        int code = esp_http_client_get_status_code(f->c);
        if (is_redirect(code) && f->location[0] && hops < 5) {
            int junk;
            esp_http_client_flush_response(f->c, &junk);
            url_resolve(cur, f->location, next, sizeof(next));
            strlcpy(cur, next, sizeof(cur));
            fetcher_close(f);                               /* maybe another server or scheme: start clean */
            hops++;
            attempt--;
            continue;
        }
        if (code != 200) {
            int junk;
            esp_http_client_flush_response(f->c, &junk);
            return code;
        }
        size_t n = 0;
        bool over = false;
        for (;;) {
            if (n >= cap) { over = true; break; }
            int r = esp_http_client_read(f->c, (char *)buf + n, (int)(cap - n));
            if (r < 0) { fetcher_close(f); return -1; }
            if (r == 0) break;
            n += (size_t)r;
        }
        if (over) { fetcher_close(f); return -2; }
        strlcpy(f->final_url, cur, sizeof(f->final_url));
        if (!esp_http_client_is_complete_data_received(f->c)) fetcher_close(f);
        *len = n;
        return 200;
    }
    return -1;
}

static double fetch_now(const fetcher_t *f)              /* server time now, Unix seconds */
{
    return (double)f->date + (double)(esp_timer_get_time() - f->date_at_us) / 1e6;
}

/* Sleep up to ms, waking early if asked to stop. */
static void nap(int ms)
{
    while (ms > 0 && !s_stop) { vTaskDelay(pdMS_TO_TICKS(ms < 100 ? ms : 100)); ms -= 100; }
}

/* ---- turning segments into one ADTS / MP3 stream */
typedef struct {
    ts_t ts;
    fmp4_t f4;
    bool have_init;
} segout_t;

static void es_push(const uint8_t *d, size_t n, void *ctx) { (void)ctx; push(d, n); }

/* Feed one downloaded segment. Returns false if it isn't something we can play. */
static bool feed_segment(segout_t *o, const uint8_t *d, size_t n)
{
    seg_kind_t k = seg_sniff(d, n);
    switch (k) {
    case SEG_TS:
        ts_feed(&o->ts, d, n);
        if (s_fmt == FMT_UNKNOWN && o->ts.audio_pid >= 0) {
            if (o->ts.stream_type == 0x11) { fail("This stream uses LATM AAC, which isn't supported"); return false; }
            format_known(ts_is_mp3(&o->ts) ? FMT_MP3 : FMT_AAC);
        }
        return true;
    case SEG_FMP4:
        if (!o->have_init && fmp4_init(&o->f4, d, n)) o->have_init = true;   /* init + media in one file */
        if (!o->have_init) { fail("Segment has no audio settings"); return false; }
        format_known(FMT_AAC);
        fmp4_segment(&o->f4, d, n, es_push, NULL);
        return true;
    case SEG_ADTS:
    case SEG_MP3: {
        format_known(k == SEG_MP3 ? FMT_MP3 : FMT_AAC);
        size_t s = id3_skip(d, n);
        push(d + s, n - s);
        return true;
    }
    default:
        fail("Unrecognised segment format");
        return false;
    }
}

/* Working state for one HLS / DASH session, in PSRAM (keeps it off internal RAM and the stack). */
typedef struct {
    hls_variant_t vars[8];
    hls_seg_t segs[HLS_MAX_SEGS];
    mpd_t m;
    segout_t o;
    char media_url[SEG_URL_LEN], base_url[SEG_URL_LEN], master[SEG_URL_LEN];
    char u[SEG_URL_LEN], t[SEG_URL_LEN], rel[SEG_URL_LEN], map_loaded[SEG_URL_LEN];
} segctx_t;

/* ---- HLS */
static void hls_session(const char *start_url, uint8_t *seg, uint8_t *doc, fetcher_t *f, segctx_t *x)
{
    hls_variant_t *vars = x->vars;
    hls_seg_t *segs = x->segs;
    char *media_url = x->media_url, *u = x->u;
    segout_t *op = &x->o;
    ts_init(&op->ts, es_push, NULL);
    size_t len;

    int code = fetch(f, start_url, doc, DOC_BUF - 1, &len);
    if (code != 200) { fail("Can't load the stream's playlist"); return; }
    doc[len] = 0;
    strlcpy(media_url, f->final_url, SEG_URL_LEN);
    int nv = hls_variants((const char *)doc, len, vars, 8);
    if (nv > 0) {                                           /* master playlist: best quality that loads */
        bool used[8] = { false };
        bool ok = false;
        for (int tries = 0; tries < nv && !ok && !s_stop; tries++) {
            int best = -1;
            for (int i = 0; i < nv; i++)
                if (!used[i] && (best < 0 || vars[i].bandwidth > vars[best].bandwidth)) best = i;
            used[best] = true;
            char *master = x->master;
            strlcpy(master, f->final_url, SEG_URL_LEN);
            url_resolve(master, vars[best].uri, u, SEG_URL_LEN);
            code = fetch(f, u, doc, DOC_BUF - 1, &len);
            if (code == 200) {
                ok = true;
                strlcpy(media_url, f->final_url, SEG_URL_LEN);
                s_kbps = vars[best].bandwidth / 1000;
                ESP_LOGI(TAG, "HLS: %u kbps variant", (unsigned)s_kbps);
            } else {
                ESP_LOGW(TAG, "HLS variant %u kbps: HTTP %d", (unsigned)(vars[best].bandwidth / 1000), code);
            }
        }
        if (!ok) { fail("No playable quality in the playlist"); return; }
    }

    uint64_t next_seq = 0;
    bool started = false;
    char *map_loaded = x->map_loaded;
    map_loaded[0] = 0;
    int misses = 0;
    while (!s_stop && !s_failed) {
        doc[len] = 0;
        hls_media_t m;
        if (!hls_media((const char *)doc, len, &m, segs, HLS_MAX_SEGS) || m.nseg == 0) {
            if (++misses > 5) { fail("The playlist is empty"); break; }
        } else {
            misses = 0;
            if (m.map_uri[0] && strcmp(m.map_uri, map_loaded)) {       /* fMP4 init segment */
                url_resolve(media_url, m.map_uri, u, SEG_URL_LEN);
                size_t il;
                if (fetch(f, u, seg, SEG_BUF, &il) == 200 && fmp4_init(&op->f4, seg, il)) {
                    op->have_init = true;
                    strlcpy(map_loaded, m.map_uri, SEG_URL_LEN);
                }
            }
            if (!started) {                                 /* live: start three segments back */
                next_seq = m.media_seq + (uint64_t)(m.endlist || m.nseg <= 3 ? 0 : m.nseg - 3);
                started = true;
            }
            if (next_seq < m.media_seq) next_seq = m.media_seq;  /* fell behind the window */
            bool got_any = false;
            for (int i = 0; i < m.nseg && !s_stop && !s_failed; i++) {
                uint64_t seq = m.media_seq + (uint64_t)i;
                if (seq < next_seq) continue;
                url_resolve(media_url, segs[i].uri, u, SEG_URL_LEN);
                size_t sl;
                int c = fetch(f, u, seg, SEG_BUF, &sl);
                if (c == 200) feed_segment(op, seg, sl);
                else ESP_LOGW(TAG, "segment %llu: HTTP %d", (unsigned long long)seq, c);
                next_seq = seq + 1;
                got_any = true;
            }
            if (m.endlist && next_seq >= m.media_seq + (uint64_t)m.nseg) break;   /* finished (not live) */
            if (!got_any) nap((int)(m.target_s * 1000 / 2));
        }
        if (s_stop || s_failed) break;
        code = fetch(f, media_url, doc, DOC_BUF - 1, &len);  /* reload the live playlist */
        if (code != 200) { len = 0; nap(2000); }
    }
}

/* ---- DASH */
static void dash_session(const char *mpd_url, uint8_t *seg, uint8_t *doc, fetcher_t *f, segctx_t *x)
{
    mpd_t *mp = &x->m;
    segout_t *op = &x->o;
    char *base_url = x->base_url, *u = x->u, *t = x->t, *rel = x->rel;
    ts_init(&op->ts, es_push, NULL);
    size_t len;

    f->date = 0;
    int code = fetch(f, mpd_url, doc, DOC_BUF - 1, &len);
    if (code != 200) { fail("Can't load the stream's manifest"); return; }
    doc[len] = 0;
    strlcpy(base_url, f->final_url, SEG_URL_LEN);
    if (!mpd_parse((const char *)doc, len, mp)) { fail("Manifest not understood"); return; }
    if (mp->dynamic && f->date <= 0) { fail("No clock from the server"); return; }

    /* what the manifest offers, so the log shows why a quality was chosen */
    {
        char offer[128] = "";
        for (int i = 0; i < mp->nreps; i++) {
            char one[24];
            snprintf(one, sizeof(one), "%s%u", i ? ", " : "", (unsigned)(mp->reps[i].bandwidth / 1000));
            strlcat(offer, one, sizeof(offer));
        }
        ESP_LOGI(TAG, "DASH offers %s kbps", offer);
    }

    /* best quality whose initialisation segment loads (some are UK-only) */
    int order[MPD_MAX_REPS], n = mp->nreps, rep = -1;
    for (int i = 0; i < n; i++) order[i] = i;
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++)
            if (mp->reps[order[j]].bandwidth > mp->reps[order[i]].bandwidth) { int x = order[i]; order[i] = order[j]; order[j] = x; }
    for (int k = 0; k < n && rep < 0 && !s_stop; k++) {
        const mpd_rep_t *r = &mp->reps[order[k]];
        if (!mp->init[0]) { rep = order[k]; break; }
        mpd_fill(mp->init, r, 0, 0, t, SEG_URL_LEN);
        strlcpy(rel, mp->base, SEG_URL_LEN);
        strlcat(rel, t, SEG_URL_LEN);
        url_resolve(base_url, rel, u, SEG_URL_LEN);
        size_t il;
        int c = fetch(f, u, seg, SEG_BUF, &il);
        if (c == 200 && fmp4_init(&op->f4, seg, il)) { op->have_init = true; rep = order[k]; }
        else ESP_LOGW(TAG, "DASH %s: HTTP %d", r->id, c);
    }
    if (rep < 0) { fail("No playable quality in the manifest"); return; }
    const mpd_rep_t *r = &mp->reps[rep];
    s_kbps = r->bandwidth / 1000;
    ESP_LOGI(TAG, "DASH: %s (%u kbps), %s", r->id, (unsigned)s_kbps, mp->dynamic ? "live" : "on demand");

    double seg_s = mp->duration ? (double)mp->duration / mp->timescale : 0;
    /* where to start */
    uint64_t number = mp->start_number, time = 0;
    int tl_i = 0;
    uint32_t tl_r = 0;
    if (mp->ntl) {
        /* count through the timeline to three segments from the end (live) or the start */
        uint64_t total = 0;
        for (int i = 0; i < mp->ntl; i++) total += (uint64_t)mp->tl[i].r + 1;
        uint64_t skip = (mp->dynamic && total > 3) ? total - 3 : 0;
        time = mp->tl[0].t;
        number = mp->start_number;
        while (skip--) {
            time += mp->tl[tl_i].d;
            number++;
            if (++tl_r > mp->tl[tl_i].r) { tl_r = 0; tl_i++; }
        }
    } else if (mp->dynamic) {
        uint64_t edge = mpd_live_number(mp, fetch_now(f));
        number = edge > mp->start_number + 2 ? edge - 2 : mp->start_number;
    }

    int misses = 0;
    while (!s_stop && !s_failed) {
        if (mp->duration && mp->dynamic) {                      /* wait until the segment exists */
            double ready = (double)mp->ast + mp->period_start + (double)(number - mp->start_number + 1) * seg_s;
            double wait = ready - fetch_now(f) + 0.3;
            if (wait > 0) { nap((int)(wait * 1000)); continue; }
        }
        mpd_fill(mp->media, r, number, time, t, SEG_URL_LEN);
        strlcpy(rel, mp->base, SEG_URL_LEN);
        strlcat(rel, t, SEG_URL_LEN);
        url_resolve(base_url, rel, u, SEG_URL_LEN);
        size_t sl;
        int c = fetch(f, u, seg, SEG_BUF, &sl);
        if (c == 200) {
            misses = 0;
            if (!feed_segment(op, seg, sl)) break;
            uint64_t d = mp->ntl ? mp->tl[tl_i < mp->ntl ? tl_i : mp->ntl - 1].d : mp->duration;
            number++;
            time += d;
            if (mp->ntl && tl_i < mp->ntl && ++tl_r > mp->tl[tl_i].r) { tl_r = 0; tl_i++; }
            continue;
        }
        if (!mp->dynamic) break;                              /* on demand: the end */
        ESP_LOGW(TAG, "segment %llu: HTTP %d", (unsigned long long)number, c);
        if (++misses >= 4) {                                /* lost our place: back to the live edge */
            misses = 0;
            if (mp->duration) {
                uint64_t edge = mpd_live_number(mp, fetch_now(f));
                number = edge > mp->start_number + 1 ? edge - 1 : mp->start_number;
            }
        }
        nap(1500);
    }
}

/* Decide which, with the big buffers in PSRAM. */
static void segmented_session(const radio_channel_t *chan, playlist_kind_t kind, const char *url)
{
    uint8_t *seg = heap_caps_malloc(SEG_BUF, MALLOC_CAP_SPIRAM);
    uint8_t *doc = heap_caps_malloc(DOC_BUF, MALLOC_CAP_SPIRAM);
    fetcher_t *f = heap_caps_calloc(1, sizeof(fetcher_t), MALLOC_CAP_SPIRAM);
    segctx_t *x = heap_caps_calloc(1, sizeof(segctx_t), MALLOC_CAP_SPIRAM);
    bool t = true, fl = false;
    if (seg && doc && f && x) {
        ESP_LOGI(TAG, "%s: %s stream", chan->name, kind == PL_HLS ? "HLS" : "DASH");
        now_update(set_connected, &t);
        if (kind == PL_HLS) hls_session(url, seg, doc, f, x);
        else dash_session(url, seg, doc, f, x);
        now_update(set_connected, &fl);
        fetcher_close(f);
        if (!s_stop && !s_failed && s_fmt == FMT_UNKNOWN) fail("The stream sent no audio");
    } else {
        fail("Not enough memory for this stream");
    }
    heap_caps_free(seg);
    heap_caps_free(doc);
    heap_caps_free(f);
    heap_caps_free(x);
}

static void web_session(const radio_channel_t *chan)
{
    ogg_flac_cb_t cb = { on_flac, on_tags, on_format, NULL };
    ogg_flac_t *ogg = NULL;
    uint8_t *buf = heap_caps_malloc(READ_CHUNK, MALLOC_CAP_SPIRAM);
    icy_t *icy = heap_caps_malloc(sizeof(icy_t), MALLOC_CAP_SPIRAM);
    char *resolved = heap_caps_malloc(STATION_URL_LEN, MALLOC_CAP_SPIRAM);
    bool t = true, f = false, ogg_mode = false;
    int fails = 0;
    hdr_t h;

    while (!s_stop && !s_failed && buf && icy && resolved) {
        if (!net_is_up()) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
        int got = 0;
        esp_http_client_handle_t c = open_station(chan->url, &h, buf, &got, resolved, STATION_URL_LEN);
        if (!c && s_seg_kind != PL_NONE && !s_stop) {              /* HLS / DASH (BBC) */
            segmented_session(chan, s_seg_kind, resolved);
            if (s_stop || s_failed) break;
            ESP_LOGW(TAG, "segmented stream ended - reconnecting");
            now_update(count_reconnect, NULL);
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        if (!c) {
            if (s_failed || s_stop) break;
            ESP_LOGW(TAG, "could not connect to %s", chan->url);
            now_update(count_reconnect, NULL);
            if (++fails >= 3 && s_fmt == FMT_UNKNOWN) { fail("Can't connect to the station"); break; }
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        fails = 0;
        s_kbps = h.kbps;
        ESP_LOGI(TAG, "connected: %s (%s, %u kbps, titles every %u bytes)", chan->name,
                 h.ctype[0] ? h.ctype : "no type", (unsigned)h.kbps, (unsigned)h.metaint);
        now_update(set_connected, &t);
        icy_init(icy, h.metaint, on_icy, NULL);
        size_t n = icy_strip(icy, buf, (size_t)got);

        if (s_fmt == FMT_UNKNOWN) {                            /* first connection: what is it? */
            bool ogg_flac = false;
            audio_fmt_t fmt = stream_sniff(buf, n, &ogg_flac);
            if (fmt == FMT_UNKNOWN) fmt = fmt_from_mime(h.ctype);
            if (fmt == FMT_FLAC && !ogg_flac && n >= 4 && !memcmp(buf, "OggS", 4)) ogg_flac = true;
            if (fmt == FMT_UNKNOWN) { close_stream(c); fail("Unrecognised audio format"); break; }
            ogg_mode = ogg_flac;
            if (ogg_mode) ogg = ogg_flac_new(&cb);
            ESP_LOGI(TAG, "format: %s%s", fmt == FMT_MP3 ? "MP3" : fmt == FMT_AAC ? "AAC" : fmt == FMT_FLAC ? "FLAC" :
                                          fmt == FMT_OGG ? "Ogg" : fmt == FMT_WAV ? "WAV" : "?",
                     ogg_mode ? " (in Ogg)" : "");
            format_known(fmt);
        } else if (ogg_mode && ogg) {                          /* reconnected: start the Ogg reader afresh */
            ogg_flac_free(ogg);
            ogg = ogg_flac_new(&cb);
        }

        for (;;) {
            if (n) {
                if (ogg_mode) {
                    if (!ogg || !ogg_flac_feed(ogg, buf, n)) { fail("Not a FLAC stream"); break; }
                } else {
                    push(buf, n);
                }
            }
            if (s_stop || s_fmt_changed) break;
            int r = esp_http_client_read(c, (char *)buf, READ_CHUNK);
            if (r <= 0) break;                                 /* dropped or closed */
            n = icy_strip(icy, buf, (size_t)r);
        }
        close_stream(c);
        now_update(set_connected, &f);
        if (s_stop || s_failed || s_fmt_changed) break;
        ESP_LOGW(TAG, "stream dropped - reconnecting");
        now_update(count_reconnect, NULL);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (ogg) ogg_flac_free(ogg);
    heap_caps_free(buf);
    heap_caps_free(icy);
    heap_caps_free(resolved);
}

/* Lives for ever (its stack is in PSRAM, which can't be freed by the task
 * itself): waits for radio_open(), streams, signals radio_close(). */
static void reader_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_reader_go, portMAX_DELAY);
        if (s_cur.api_chan >= 0 && !s_cur.rp_plain) rp_session(&s_cur);   /* Sanctuary, and yours, read like any station */
        else web_session(&s_cur);
        if (s_fmt == FMT_UNKNOWN && !s_failed) fail("Stopped");
        xSemaphoreGive(s_reader_done);
    }
}

/* ------------------------------------------------------------ Radio Paradise now-playing service */
typedef struct { char t[128], a[128], al[128], cover[256]; } api_t;

static void apply_api(radio_now_t *now, const void *arg)
{
    const api_t *x = arg;
    if (!s_have_stream_tags) {                                    /* stream has no tags: use the service's */
        bool named = x->t[0] || x->a[0];
        /* Sanctuary and Radio 2050 answer with no song, just a programme name in "album": show that */
        strlcpy(now->title, named ? x->t : x->al, sizeof(now->title));
        strlcpy(now->artist, x->a, sizeof(now->artist));
        strlcpy(now->album, named ? x->al : "", sizeof(now->album));
        strlcpy(now->cover_url, x->cover, sizeof(now->cover_url));
    } else if (strcasecmp(now->title, x->t) == 0) {               /* same song as the stream says */
        strlcpy(now->cover_url, x->cover, sizeof(now->cover_url));
    }
}

typedef struct { char *buf; int len, cap; } resp_t;
static esp_err_t http_cb(esp_http_client_event_t *e)
{
    resp_t *r = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_DATA && r) {
        int room = r->cap - 1 - r->len, n = e->data_len < room ? e->data_len : room;
        if (n > 0) { memcpy(r->buf + r->len, e->data, n); r->len += n; r->buf[r->len] = 0; }
    }
    return ESP_OK;
}

static void json_str(cJSON *o, const char *k, char *dst, size_t cap)
{
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    strlcpy(dst, (cJSON_IsString(i) && i->valuestring) ? i->valuestring : "", cap);
}

/* Returns seconds until it's worth asking again. */
static int poll_now_playing(int api_chan)
{
    EXT_RAM_BSS_ATTR static char body[4096];
    char url[96];
    snprintf(url, sizeof(url), "https://api.radioparadise.com/api/now_playing?chan=%d", api_chan);
    resp_t r = { body, 0, sizeof(body) };
    body[0] = 0;
    esp_http_client_config_t cfg = {
        .url = url, .event_handler = http_cb, .user_data = &r,
        .timeout_ms = 8000, .crt_bundle_attach = esp_crt_bundle_attach,
    };
    net_https_begin();                                        /* never two TLS sessions at once */
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { net_https_end(); return 20; }
    esp_err_t e = esp_http_client_perform(c);
    int code = (e == ESP_OK) ? esp_http_client_get_status_code(c) : -1;
    esp_http_client_cleanup(c);
    net_https_end();
    if (code != 200) { ESP_LOGW(TAG, "now playing: HTTP %d", code); return 30; }

    cJSON *root = cJSON_Parse(body);
    if (!root) return 30;
    static api_t x;
    json_str(root, "title", x.t, sizeof(x.t));
    json_str(root, "artist", x.a, sizeof(x.a));
    json_str(root, "album", x.al, sizeof(x.al));
    json_str(root, "cover", x.cover, sizeof(x.cover));
    const cJSON *tm = cJSON_GetObjectItemCaseSensitive(root, "time");
    int wait = cJSON_IsNumber(tm) ? (int)tm->valuedouble + 3 : 20;   /* "time": seconds left in the song */
    cJSON_Delete(root);
    now_update(apply_api, &x);
    if (wait < 5) wait = 5;
    if (wait > 60) wait = 60;
    return wait;
}

static void meta_task(void *arg)
{
    (void)arg;
    int wait_s = 5;
    for (;;) {
        bool kicked = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_s * 1000)) > 0;
        if (kicked) vTaskDelay(pdMS_TO_TICKS(2000));              /* let the service catch up with the song change */
        int api = s_cur.api_chan;
        if (!s_active || !net_is_up() || api < 0) { wait_s = 5; continue; }
        wait_s = poll_now_playing(api);
    }
}

/* ------------------------------------------------------------ public */
void radio_init(void)
{
    if (s_lock) return;
    s_lock = xSemaphoreCreateMutex();
    s_list_lock = xSemaphoreCreateMutex();
    s_reader_done = xSemaphoreCreateBinary();
    s_reader_go = xSemaphoreCreateBinary();
    s_fmt_ready = xSemaphoreCreateBinary();
    s_sb = xStreamBufferCreateWithCaps(STREAM_BUF, 1, MALLOC_CAP_SPIRAM);
    s_custom = heap_caps_calloc(MAX_STATIONS, sizeof(station_t), MALLOC_CAP_SPIRAM);
    /* stacks in PSRAM: internal RAM is needed for Wi-Fi and USB DMA */
    xTaskCreateWithCaps(meta_task, "rp_meta", 8192, NULL, 2, &s_meta_task, MALLOC_CAP_SPIRAM);
    xTaskCreateWithCaps(reader_task, "rp_stream", 10240, NULL, 5, NULL, MALLOC_CAP_SPIRAM);
}

static void reset_now(radio_now_t *now, const void *arg)
{
    memset(now, 0, sizeof(*now));
    strlcpy(now->station, (const char *)arg, sizeof(now->station));
}

bool radio_open(int ch)
{
    radio_init();
    radio_close();
    radio_channel_t c;
    if (!s_sb || !radio_channel_get(ch, &c)) return false;
    xStreamBufferReset(s_sb);
    s_stop = s_failed = s_fmt_changed = false;
    s_fmt = FMT_UNKNOWN;
    s_kbps = 0;
    s_problem[0] = 0;
    s_have_stream_tags = false;
    s_cur = c;
    char station[48];
    if (c.api_chan >= 0) {
        strlcpy(station, "Radio Paradise - ", sizeof(station));
        strlcat(station, c.name, sizeof(station));
    }
    else strlcpy(station, c.name, sizeof(station));
    now_update(reset_now, station);
    xSemaphoreTake(s_reader_done, 0);
    xSemaphoreTake(s_fmt_ready, 0);
    s_active = true;
    xSemaphoreGive(s_reader_go);
    if (c.api_chan >= 0) xTaskNotifyGive(s_meta_task);
    return true;
}

audio_fmt_t radio_wait_format(volatile bool *stop)
{
    for (;;) {
        if (s_fmt != FMT_UNKNOWN) return s_fmt;
        if (s_failed || (stop && *stop)) return FMT_UNKNOWN;
        xSemaphoreTake(s_fmt_ready, pdMS_TO_TICKS(200));
    }
}

size_t radio_read(void *dst, size_t n, volatile bool *stop)
{
    for (;;) {
        if (*stop) return 0;
        size_t got = xStreamBufferReceive(s_sb, dst, n, pdMS_TO_TICKS(200));
        if (got) return got;
        if (s_failed || s_fmt_changed) return 0;                    /* nothing more is coming */
    }
}

bool radio_format_changed(void) { return s_fmt_changed; }
uint32_t radio_stream_kbps(void) { return s_kbps; }
const char *radio_problem(void) { return s_problem; }

void radio_close(void)
{
    if (!s_active) return;
    s_stop = true;
    if (xSemaphoreTake(s_reader_done, pdMS_TO_TICKS(12000)) != pdTRUE) ESP_LOGW(TAG, "reader slow to stop");
    s_active = false;
}

void radio_get_now(radio_now_t *out)
{
    if (!s_lock) { memset(out, 0, sizeof(*out)); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_now;
    xSemaphoreGive(s_lock);
}
