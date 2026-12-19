/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "esp_attr.h"
#include "art.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "driver/jpeg_decode.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "meta.h"
#include "art_scale.h"
#include "art_png.h"
#include "net.h"
#include "netfile.h"
#include "storage.h"
#include "coverart.h"
#include "art_jpeg.h"
#include "art_jenc.h"
#include "freertos/semphr.h"
#include "cJSON.h"


static const char *TAG = "art";

#define ART_IN_MAX   (6 * 1024 * 1024)      /* largest cover file we will read (PNGs run big) */
#define DECODED_MAX  (12 * 1024 * 1024)     /* largest decoded picture (about 2450 x 2450) */
#define PATH_LEN     700

typedef struct { char path[PATH_LEN]; } art_req_t;

static QueueHandle_t s_q;                   /* length 1: the newest request wins */
static int s_size;                          /* the square the cover is shrunk to fit */
typedef struct { int w, h; } pic_dim_t;
static pic_dim_t s_dim[2];                  /* two slots, so the old picture stays valid until swapped */
static uint16_t *s_pix[2];
static int s_cur = -1;

static jpeg_decoder_handle_t s_jpeg;
static uint8_t *s_in;                       /* file bytes, in decoder-friendly memory */
static size_t s_in_cap;
EXT_RAM_BSS_ATTR static char s_shown_key[PATH_LEN + 16];

/* the web remote's copy of the cover: encoded when first asked for */
static SemaphoreHandle_t s_pic_lock;        /* guards the picture slots against the encoder */
static volatile uint32_t s_ver = 1;         /* goes up whenever the cover changes */
static bool s_showing;                      /* a picture (not a message) is on screen */
static uint8_t *s_jpg;                      /* baseline JPEG of version s_jpg_ver */
static size_t s_jpg_len;
static uint32_t s_jpg_ver;

/* ------------------------------------------------------------ the current cover (no screen: kept for the web page) */
/* No picture: the web page shows its own "no cover". The text is for the monitor only. */
static void show_message(const char *text)
{
    xSemaphoreTake(s_pic_lock, portMAX_DELAY);
    if (s_showing) { s_showing = false; s_ver++; }
    xSemaphoreGive(s_pic_lock);
    ESP_LOGD(TAG, "no cover: %s", text);
}

/* Takes ownership of pix. */
static void show_picture(uint16_t *pix, int w, int h)
{
    xSemaphoreTake(s_pic_lock, portMAX_DELAY);
    int slot = (s_cur == 0) ? 1 : 0;
    s_dim[slot].w = w;
    s_dim[slot].h = h;
    s_pix[slot] = pix;

    int old = s_cur;
    s_cur = slot;
    if (old >= 0 && s_pix[old]) {
        heap_caps_free(s_pix[old]);
        s_pix[old] = NULL;
    }
    s_showing = true;
    s_ver++;
    xSemaphoreGive(s_pic_lock);
}

/* ------------------------------------------------------------ finding the cover */
typedef struct {
    char file[PATH_LEN];
    uint32_t offset, length;
} art_src_t;

static bool is_image_name(const char *nm, const char **dot_out)
{
    const char *dot = strrchr(nm, '.');
    *dot_out = dot;
    return dot && (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0 || strcasecmp(dot, ".png") == 0);
}

/* Look beside the track for a picture:
 *   1. folder / cover / front / albumart / album (in that order of preference)
 *   2. otherwise any .jpg, .jpeg or .png - the largest if there are several */
static bool find_folder_image(const char *dir, art_src_t *out)
{
    static const char *const stems[] = { "folder", "cover", "front", "albumart", "album" };
    const int n_stems = (int)(sizeof(stems) / sizeof(stems[0]));
    DIR *d = opendir(dir);
    if (!d) return false;
    int best_rank = 100;
    off_t best_size = -1;
    char cand[PATH_LEN];
    struct stat st;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *nm = de->d_name, *dot;
        if (nm[0] == '.' || !is_image_name(nm, &dot)) continue;
        if (snprintf(cand, sizeof(cand), "%s/%s", dir, nm) >= (int)sizeof(cand)) continue;

        int rank = n_stems;                                   /* "any picture" */
        size_t stem_len = (size_t)(dot - nm);
        for (int i = 0; i < n_stems; i++) {
            if (stem_len == strlen(stems[i]) && strncasecmp(nm, stems[i], stem_len) == 0) { rank = i; break; }
        }
        if (rank > best_rank) continue;
        if (stat(cand, &st) != 0 || st.st_size <= 0) continue;
        if (rank == best_rank && st.st_size <= best_size) continue;   /* same rank: keep the larger */
        best_rank = rank;
        best_size = st.st_size;
        strlcpy(out->file, cand, sizeof(out->file));
    }
    closedir(d);
    if (best_rank == 100) return false;
    out->offset = 0;
    out->length = (uint32_t)best_size;
    return true;
}

/* Fills out, or returns a short reason why there's no usable cover. */
EXT_RAM_BSS_ATTR static flac_meta_t s_meta;                  /* the last track's tags, for the archive lookup (art task) */
static bool s_have_meta;

static const char *find_cover(const char *track, art_src_t *out)
{
    flac_meta_t *m = &s_meta;
    const char *why = NULL;
    bool have_meta = meta_read(track, m, &why);
    s_have_meta = have_meta;
    const char *embedded_problem = NULL;

    if (have_meta && m->has_picture) {
        bool jpeg = strstr(m->picture_mime, "jpeg") || strstr(m->picture_mime, "jpg");
        bool png = strstr(m->picture_mime, "png") != NULL;
        if (jpeg || png) {                                    /* progressive JPEGs: software decoder */
            strlcpy(out->file, track, sizeof(out->file));
            out->offset = m->picture_offset;
            out->length = m->picture_bytes;
            return NULL;
        }
        embedded_problem = jpeg ? "Cover art is a progressive JPEG" : "Cover art isn't a JPEG or PNG";
    }

    char dir[PATH_LEN];
    strlcpy(dir, track, sizeof(dir));
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    if (find_folder_image(dir, out)) return NULL;
    return embedded_problem ? embedded_problem : "No artwork";
}

/* ------------------------------------------------------------ decoding */
static bool load_bytes(const art_src_t *src, size_t *n)
{
    if (src->length == 0 || src->length > s_in_cap) {
        ESP_LOGW(TAG, "cover is %u bytes (limit %u)", (unsigned)src->length, (unsigned)s_in_cap);
        return false;
    }
    FILE *f = fopen(src->file, "rb");
    if (!f) return false;
    bool ok = fseek(f, (long)src->offset, SEEK_SET) == 0 && fread(s_in, 1, src->length, f) == src->length;
    fclose(f);
    *n = src->length;
    return ok;
}

/* PNG: software decode, then shrink. Returns NULL on success, else a short reason. */
static const char *decode_png_and_show(size_t n)
{
    uint16_t *small = NULL;
    int dw = 0, dh = 0;
    unsigned w = 0, h = 0;
    int64_t t0 = esp_timer_get_time();
    const char *why = png_decode_fit(s_in, n, s_size, &small, &dw, &dh, &w, &h);
    if (why) {
        ESP_LOGW(TAG, "PNG %ux%u: %s", w, h, why);
        return why;
    }
    ESP_LOGI(TAG, "%ux%u PNG cover -> %dx%d in %d ms", w, h, dw, dh,
             (int)((esp_timer_get_time() - t0) / 1000));
    if (uxQueueMessagesWaiting(s_q) > 0) {                   /* already out of date */
        heap_caps_free(small);
        return NULL;
    }
    show_picture(small, dw, dh);
    return NULL;
}

/* JPEGs the hardware decoder can't take (progressive ones), in software. */
static const char *decode_sw_and_show(size_t n)
{
    uint16_t *small = NULL;
    int dw = 0, dh = 0, w = 0, h = 0;
    int64_t t0 = esp_timer_get_time();
    const char *why = jpeg_sw_decode_fit(s_in, n, s_size, &small, &dw, &dh, &w, &h);
    if (why) {
        ESP_LOGW(TAG, "JPEG %dx%d (software): %s", w, h, why);
        return why;
    }
    ESP_LOGI(TAG, "%dx%d JPEG cover (software) -> %dx%d in %d ms", w, h, dw, dh,
             (int)((esp_timer_get_time() - t0) / 1000));
    if (uxQueueMessagesWaiting(s_q) > 0) { heap_caps_free(small); return NULL; }
    show_picture(small, dw, dh);
    return NULL;
}

/* Returns NULL on success, else a short reason. */
static const char *decode_and_show(size_t n)
{
    static const uint8_t png_sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    if (n >= 8 && memcmp(s_in, png_sig, 8) == 0) return decode_png_and_show(n);
    if (n < 4 || s_in[0] != 0xFF || s_in[1] != 0xD8) return "Cover art isn't a JPEG or PNG";

    jpeg_decode_picture_info_t info;
    if (jpeg_decoder_get_info(s_in, (uint32_t)n, &info) != ESP_OK) return decode_sw_and_show(n);   /* progressive */
    uint32_t w = info.width, h = info.height;
    /* the hardware decoder refuses pictures whose width x height isn't a multiple of 8 (250x250), with
     * red lines in the monitor: those go straight to the software decoder (step 44) */
    if (((size_t)w * h) % 8) return decode_sw_and_show(n);
    bool padded = (info.sample_method == JPEG_DOWN_SAMPLING_YUV420 ||
                   info.sample_method == JPEG_DOWN_SAMPLING_YUV422);
    uint32_t pad = padded ? 16 : 8;                        /* the decoder writes whole blocks: 16 for */
    uint32_t aw = (w + pad - 1) & ~(pad - 1);              /* 4:2:0 / 4:2:2, 8 otherwise (a 500x500 */
    uint32_t ah = (h + pad - 1) & ~(pad - 1);              /* 4:4:4 cover comes out 504x504) */
    if ((size_t)aw * ah * 2 > DECODED_MAX) return "Cover art is too large";

    jpeg_decode_memory_alloc_cfg_t rx = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
    size_t got = 0;
    uint16_t *big = (uint16_t *)jpeg_alloc_decoder_mem((size_t)aw * ah * 2, &rx, &got);
    if (!big) return "Not enough memory for the cover";

    jpeg_decode_cfg_t dc = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,           /* matches LVGL's RGB565 layout */
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t out_len = 0;
    int64_t t0 = esp_timer_get_time();
    esp_err_t e = jpeg_decoder_process(s_jpeg, &dc, s_in, (uint32_t)n, (uint8_t *)big, (uint32_t)got, &out_len);
    if (e != ESP_OK) {
        heap_caps_free(big);
        return decode_sw_and_show(n);                          /* something the hardware won't take */
    }

    int dw, dh;
    fit_in_square((int)w, (int)h, s_size, &dw, &dh);
    uint16_t *small = heap_caps_malloc((size_t)dw * dh * 2, MALLOC_CAP_SPIRAM);
    if (!small) { heap_caps_free(big); return "Not enough memory for the cover"; }
    rgb565_resize(big, (int)w, (int)h, (int)aw, small, dw, dh);
    heap_caps_free(big);
    ESP_LOGI(TAG, "%ux%u cover -> %dx%d in %d ms", (unsigned)w, (unsigned)h, dw, dh,
             (int)((esp_timer_get_time() - t0) / 1000));

    if (uxQueueMessagesWaiting(s_q) > 0) {                   /* already out of date */
        heap_caps_free(small);
        return NULL;
    }
    show_picture(small, dw, dh);
    return NULL;
}

/* ------------------------------------------------------------ covers from the web (radio) */
typedef struct { uint8_t *buf; size_t len, cap; bool overflow; int64_t t0; } dl_t;
/* Covers arrive at most this fast. Taken at full network speed, the burst kept both cores busy in the
 * network tasks long enough to starve the audio output (clicks at song changes). */
#define DL_BYTES_PER_S (512 * 1024)

static esp_err_t dl_event(esp_http_client_event_t *e)
{
    dl_t *d = e->user_data;
    /* the client passes on the body of every answer, redirects included (the Cover Art
     * Archive sends two before the picture): keep only the final 200's */
    if (e->event_id == HTTP_EVENT_ON_DATA && d && esp_http_client_get_status_code(e->client) == 200) {
        if (d->len + (size_t)e->data_len > d->cap) { d->overflow = true; return ESP_OK; }
        memcpy(d->buf + d->len, e->data, e->data_len);
        d->len += e->data_len;
        int64_t now = esp_timer_get_time();
        if (!d->t0) d->t0 = now;
        int64_t due = d->t0 + (int64_t)d->len * 1000000 / DL_BYTES_PER_S;
        if (due - now >= 2000) vTaskDelay(pdMS_TO_TICKS((due - now) / 1000));   /* the server waits (TCP window) */
    }
    return ESP_OK;
}

/* GET url into buf (follows redirects). Returns the byte count, 0 on failure; *status = HTTP status. */
static size_t fetch(const char *url, const char *user_agent, uint8_t *buf, size_t cap, int *status)
{
    dl_t d = { buf, 0, cap, false, 0 };
    int64_t t_start = esp_timer_get_time();
    esp_http_client_config_t cfg = {
        .url = url,
        .event_handler = dl_event,
        .user_data = &d,
        .timeout_ms = 10000,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .user_agent = user_agent,
        .crt_bundle_attach = esp_crt_bundle_attach,           /* verifies https */
    };
    *status = -1;
    net_https_begin();                                        /* never two TLS sessions at once */
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { net_https_end(); return 0; }
    esp_err_t e = esp_http_client_perform(c);
    int code = (e == ESP_OK) ? esp_http_client_get_status_code(c) : -1;
    esp_http_client_cleanup(c);
    net_https_end();
    *status = code;
    if (code == 200 && d.len)                                 /* to line up with any output dropouts */
        ESP_LOGI(TAG, "cover: %u KB in %d ms", (unsigned)(d.len / 1024), (int)((esp_timer_get_time() - t_start) / 1000));
    if (code != 200 || d.overflow || d.len == 0) {
        if (code != 404) ESP_LOGW(TAG, "download failed (%s, HTTP %d%s)", esp_err_to_name(e), code,
                                  d.overflow ? ", too big" : "");
        return 0;
    }
    return d.len;
}

static size_t download(const char *url)
{
    int status;
    return fetch(url, NULL, s_in, s_in_cap, &status);
}

/* ------------------------------------------------------------ covers from the Cover Art Archive */
static SemaphoreHandle_t s_cov_lock;     /* coverart.c serves one caller at a time (its search buffer, MusicBrainz's pace) */

size_t art_archive_cover(const char *artist, const char *album, uint8_t *buf, size_t cap)
{
    if (!s_cov_lock || !album || !album[0]) return 0;
    cover_query_t q = { .artist = artist, .albumartist = artist, .album = album, .mb_album = "", .mb_group = "" };
    xSemaphoreTake(s_cov_lock, portMAX_DELAY);
    size_t n = coverart_get(&q, buf, cap);
    xSemaphoreGive(s_cov_lock);
    return n;
}

int art_archive_state(const char *artist, const char *album)
{
    if (!s_cov_lock || !album || !album[0]) return 0;
    cover_query_t q = { .artist = artist, .albumartist = artist, .album = album, .mb_album = "", .mb_group = "" };
    return coverart_state(&q);
}

/* For a track with no picture of its own. True if it handled the request
 * (showing the cover, or it was already showing). */
static bool from_archive(const char *track)
{
    EXT_RAM_BSS_ATTR static netfile_track_t nt;
    bool net = netfile_lookup(track, &nt);
    const flac_meta_t *m = s_have_meta ? &s_meta : NULL;
    const char *album = m && m->album[0] ? m->album : net ? nt.album : "";
    const char *artist = m && m->artist[0] ? m->artist : net ? nt.artist : "";
    cover_query_t q = {
        .artist = artist, .albumartist = m ? m->albumartist : "", .album = album,
        .mb_album = m ? m->mb_album : "", .mb_group = m ? m->mb_group : "",
    };
    if (!coverart_possible(&q)) return false;
    EXT_RAM_BSS_ATTR static char key[PATH_LEN + 16];
    snprintf(key, sizeof(key), "caa:%.200s|%.200s|%.40s", q.albumartist[0] ? q.albumartist : artist, album,
             q.mb_group[0] ? q.mb_group : q.mb_album);
    if (strcmp(key, s_shown_key) == 0) return true;          /* the same album as the last track */
    if (!coverart_known(&q)) {
        if (!net_is_up()) return false;
        show_message("Looking for the cover...");
    }
    xSemaphoreTake(s_cov_lock, portMAX_DELAY);               /* the album index may be looking too */
    size_t n = coverart_get(&q, s_in, s_in_cap);
    xSemaphoreGive(s_cov_lock);
    if (!n) return false;
    const char *bad = decode_and_show(n);
    if (bad) return false;
    strlcpy(s_shown_key, key, sizeof(s_shown_key));
    return true;
}

static bool sd_ready(void) { return storage_mounted(SRC_SD); }
static int64_t ms_now(void) { return esp_timer_get_time() / 1000; }
static void ms_sleep(int ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }
static void *psram_malloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }

/* ------------------------------------------------------------ task */
static void art_task(void *arg)
{
    (void)arg;
    jpeg_decode_engine_cfg_t ec = { .intr_priority = 0, .timeout_ms = 1000 };
    esp_err_t e = jpeg_new_decoder_engine(&ec, &s_jpeg);
    jpeg_decode_memory_alloc_cfg_t tx = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
    s_in = jpeg_alloc_decoder_mem(ART_IN_MAX, &tx, &s_in_cap);
    bool usable = (e == ESP_OK && s_in != NULL);
    if (!usable) {
        ESP_LOGE(TAG, "JPEG decoder not available (%s)", esp_err_to_name(e));
        show_message("Artwork unavailable");
    }

    EXT_RAM_BSS_ATTR static art_req_t req;
    EXT_RAM_BSS_ATTR static art_src_t src;
    EXT_RAM_BSS_ATTR static char key[PATH_LEN + 16];
    for (;;) {
        xQueueReceive(s_q, &req, portMAX_DELAY);
        if (!usable) continue;

        if (!req.path[0]) {
            s_shown_key[0] = 0;
            show_message("Nothing playing");
            continue;
        }
        if (strncmp(req.path, "radio:", 6) == 0) {           /* radio, no cover (yet) */
            EXT_RAM_BSS_ATTR static char msg[PATH_LEN];
            snprintf(msg, sizeof(msg), "%s", req.path + 6);
            s_shown_key[0] = 0;
            show_message(msg);
            continue;
        }
        if (strncmp(req.path, "http", 4) == 0) {             /* radio cover from the web */
            if (strcmp(req.path, s_shown_key) == 0) continue;
            size_t got = download(req.path);
            const char *bad = got ? decode_and_show(got) : "Cover art unavailable";
            if (bad) { s_shown_key[0] = 0; show_message(bad); }
            else strlcpy(s_shown_key, req.path, sizeof(s_shown_key));
            continue;
        }
        const char *why = find_cover(req.path, &src);
        if (why && from_archive(req.path)) continue;         /* nothing of its own: the Cover Art Archive */
        if (why && netfile_is(req.path)) {                   /* network track: the server's cover */
            EXT_RAM_BSS_ATTR static netfile_track_t nt;
            if (netfile_lookup(req.path, &nt) && nt.art[0]) {
                if (strcmp(nt.art, s_shown_key) == 0) continue;
                size_t got = download(nt.art);
                const char *bad = got ? decode_and_show(got) : "Cover art unavailable";
                if (bad) { s_shown_key[0] = 0; show_message(bad); }
                else strlcpy(s_shown_key, nt.art, sizeof(s_shown_key));
                continue;
            }
        }
        if (why) {
            s_shown_key[0] = 0;
            show_message(why);
            continue;
        }
        snprintf(key, sizeof(key), "%s@%u", src.file, (unsigned)src.offset);
        if (strcmp(key, s_shown_key) == 0) continue;          /* same cover as now */

        size_t n = 0;
        if (!load_bytes(&src, &n)) {
            s_shown_key[0] = 0;
            show_message(src.length > s_in_cap ? "Cover art file is too large" : "Cover art can't be read");
            continue;
        }
        why = decode_and_show(n);
        if (why) {
            s_shown_key[0] = 0;
            show_message(why);
        } else {
            strlcpy(s_shown_key, key, sizeof(s_shown_key));
        }
    }
}

/* ------------------------------------------------------------ public */
bool art_find_folder_image(const char *dir, char *out, size_t cap)
{
    EXT_RAM_BSS_ATTR static art_src_t src;                       /* only the browser task calls this */
    if (!find_folder_image(dir, &src)) return false;
    strlcpy(out, src.file, cap);
    return true;
}

void art_start(int size)
{
    s_size = size;
    s_q = xQueueCreate(1, sizeof(art_req_t));
    s_pic_lock = xSemaphoreCreateMutex();
    /* cJSON (MusicBrainz and Radio Paradise answers) makes many small allocations: keep them out of internal RAM */
    cJSON_Hooks hooks = { .malloc_fn = psram_malloc, .free_fn = free };
    cJSON_InitHooks(&hooks);
    static const coverart_env_t env = {
        .fetch = fetch, .cache_dir = "/sdcard/.covers", .cache_ok = sd_ready, .online = net_is_up,
        .now_ms = ms_now, .sleep_ms = ms_sleep,
    };
    s_cov_lock = xSemaphoreCreateMutex();
    coverart_init(&env);
    /* TLS (https covers) needs the room; the stack lives in PSRAM to spare internal RAM */
    xTaskCreateWithCaps(art_task, "art", 12288, NULL, 3, NULL, MALLOC_CAP_SPIRAM);
}

void art_show_for(const char *track_path)
{
    art_req_t r;
    if (!s_q) return;
    strlcpy(r.path, track_path ? track_path : "", sizeof(r.path));
    xQueueOverwrite(s_q, &r);
}


/* ------------------------------------------------------------ the web remote's cover */
uint32_t art_version(void)
{
    return s_ver;
}

size_t art_jpeg_copy(uint8_t **out, uint32_t *ver)
{
    *out = NULL;
    if (!s_pic_lock) return 0;
    size_t n = 0;
    xSemaphoreTake(s_pic_lock, portMAX_DELAY);
    bool showing = s_showing && s_cur >= 0 && s_pix[s_cur];
    if (ver) *ver = s_ver;
    if (!showing) {
        free(s_jpg);
        s_jpg = NULL;
        s_jpg_len = 0;
    } else {
        if (!s_jpg || s_jpg_ver != s_ver) {
            free(s_jpg);
            s_jpg = NULL;
            int64_t t0 = esp_timer_get_time();
            const pic_dim_t *d = &s_dim[s_cur];
            s_jpg = jpeg_encode_rgb565(s_pix[s_cur], d->w, d->h, 88, &s_jpg_len, psram_malloc);
            s_jpg_ver = s_ver;
            if (s_jpg) ESP_LOGI(TAG, "cover for the web: %dx%d JPEG, %u bytes in %d ms", d->w,
                                d->h, (unsigned)s_jpg_len, (int)((esp_timer_get_time() - t0) / 1000));
        }
        if (s_jpg) {
            *out = heap_caps_malloc(s_jpg_len, MALLOC_CAP_SPIRAM);
            if (*out) { memcpy(*out, s_jpg, s_jpg_len); n = s_jpg_len; }
        }
    }
    xSemaphoreGive(s_pic_lock);
    return n;
}
