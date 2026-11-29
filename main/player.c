/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Player core: decodes FLAC into a ring buffer that the DAC driver pulls from.
 *
 *   player task  --decode-->  ring buffer (PSRAM)  --pull (USB callback)-->  DAC
 *
 * - Consecutive tracks at the same sample rate play gaplessly: the decoder
 *   simply carries on into the next file while the DAC keeps streaming.
 * - When the rate changes, the ring is played out, the DAC is switched to
 *   the new rate, and streaming restarts.
 * - "Which track am I hearing?" is answered from track boundaries recorded
 *   in the ring, because the decoder runs a few seconds ahead of the DAC.
 */
#include "esp_attr.h"
#include "player.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "dec.h"
#include "meta.h"
#include "usb_audio.h"
#include "out.h"                   /* USB or I2S (step 51) */
#include "radio.h"
#include "netfile.h"
#include "verify.h"                 /* the bit-perfect check */
#include "norm.h"                   /* level normalisation (step 54) */
#include "esp_random.h"

static const char *TAG = "player";

#define RING_FRAMES   (512 * 1024)       /* 4 MB: ~12 s at 44.1 kHz, ~2.7 s at 192 kHz (cover for network hiccups) */
#define CHUNK_FRAMES  4096               /* decoded per step */
#define MAX_TRACKS    1000
#define NAME_LEN      256
#define DIR_LEN       384
#define PREFILL_MS    250                /* buffered before the DAC starts */
#define MAX_BOUNDS    6
#define RADIO_PREFILL_MS 4000            /* radio: more cushion against network hiccups (step 44: was 2 s) */
#define NEXT_MAX      300                /* Play on: tracks in one list handed over (an album) */

/* ------------------------------------------------------------ ring buffer */
static int32_t *s_ring;                  /* stereo interleaved, RING_FRAMES frames */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* Level normalisation (step 54): each track's tags, by where it starts in the ring, for ring_pull to read
 * without the player's mutex (under s_mux, briefly). Kept in step with s_bounds. */
typedef struct {
    uint64_t start;
    uint32_t id;
    norm_tags_t nt;
} gmark_t;
static gmark_t s_gm[MAX_BOUNDS];
static int s_gm_n;
static uint32_t s_gm_id;
static uint64_t s_w, s_r;                /* frames written / read since boot (never wrap) */
static uint32_t s_gen;                   /* bumped on flush, so a pull in progress is discarded */
static volatile bool s_paused;
static volatile bool s_holding;          /* refilling after a skip: silence isn't a dropout */
static volatile bool s_draining;         /* playing out the end: running dry isn't a dropout */
static uint64_t s_tap_r;                 /* the last pull (DAC driver's task only): ring frame it started at */
static int s_tap_n;                      /*   ... and how many real ring frames it gave (not silence) */

static uint32_t ring_used(void)
{
    taskENTER_CRITICAL(&s_mux);
    uint64_t u = s_w - s_r;
    taskEXIT_CRITICAL(&s_mux);
    return (uint32_t)u;
}

static uint64_t ring_read_pos(void)
{
    taskENTER_CRITICAL(&s_mux);
    uint64_t r = s_r;
    taskEXIT_CRITICAL(&s_mux);
    return r;
}

/* Producer only. Caller has checked there is room. */
static void ring_write(const int32_t *src, uint32_t frames)
{
    taskENTER_CRITICAL(&s_mux);
    uint64_t w = s_w;
    taskEXIT_CRITICAL(&s_mux);
    uint32_t pos = (uint32_t)(w % RING_FRAMES);
    uint32_t first = frames < RING_FRAMES - pos ? frames : RING_FRAMES - pos;
    memcpy(&s_ring[pos * 2], src, (size_t)first * 8);
    if (frames > first) memcpy(s_ring, src + first * 2, (size_t)(frames - first) * 8);
    taskENTER_CRITICAL(&s_mux);
    s_w += frames;
    taskEXIT_CRITICAL(&s_mux);
}

/* Throw away everything not yet played (producer side). */
static void ring_flush(void)
{
    taskENTER_CRITICAL(&s_mux);
    s_r = s_w;
    s_gen++;
    taskEXIT_CRITICAL(&s_mux);
    verify_flush();                      /* checks not finished are dropped */
}

/* ------------------------------------------------------------ level normalisation (step 54) */
static volatile bool s_tap_norm;          /* the last pull's frames had a gain other than 0 dB */
static uint32_t s_ng_id, s_ng_ver = 0xFFFFFFFFu;   /* the mark and settings the target below is for */
static int32_t s_ng_target = 1 << 30, s_ng_now = 1 << 30;   /* Q30 gains: wanted, and now (ramps) */

static int32_t gain_q30(const norm_tags_t *t)
{
    norm_src_t src;
    bool lim;
    float db = norm_gain_db(t, &src, &lim);
    if (db == 0.0f) return 1 << 30;
    return (int32_t)lrintf(powf(10.0f, db / 20.0f) * (float)(1 << 30));
}

/* The gain, applied to n frames starting at ring frame r: each track's own, from its first frame.
 * A change of setting mid-track ramps over ~20 ms; a new track's gain starts at once. */
static void apply_norm(int32_t *dst, uint32_t n, uint64_t r)
{
    bool any = false;
    uint32_t done = 0;
    while (done < n) {
        uint64_t pos = r + done, next = UINT64_MAX;
        gmark_t m;
        bool have = false;
        taskENTER_CRITICAL(&s_mux);
        for (int i = 0; i < s_gm_n; i++) {
            if (s_gm[i].start <= pos) { m = s_gm[i]; have = true; }
            else if (s_gm[i].start < next) next = s_gm[i].start;
        }
        taskEXIT_CRITICAL(&s_mux);
        uint32_t seg = n - done;
        if (next != UINT64_MAX && next - pos < seg) seg = (uint32_t)(next - pos);
        uint32_t ver = norm_version();
        if (!have) { s_ng_target = s_ng_now = 1 << 30; }
        else if (m.id != s_ng_id || ver != s_ng_ver) {
            int32_t t = gain_q30(&m.nt);
            if (m.id != s_ng_id) s_ng_now = t;               /* a new track: its gain from its first sample */
            s_ng_target = t;
            s_ng_id = m.id;
            s_ng_ver = ver;
        }
        if (s_ng_now != (1 << 30) || s_ng_target != (1 << 30)) {
            any = true;
            int32_t *p = dst + done * 2;
            const int32_t step = (1 << 30) / 960 + 1;          /* 0 dB to silence in 960 frames (~20 ms) */
            for (uint32_t k = 0; k < seg; k++) {
                if (s_ng_now != s_ng_target) {
                    int32_t d = s_ng_target - s_ng_now;
                    s_ng_now += d > step ? step : d < -step ? -step : d;
                }
                const int64_t g = s_ng_now;
                for (int c = 0; c < 2; c++) {
                    int64_t v = ((int64_t)p[2 * k + c] * g) >> 30;
                    p[2 * k + c] = v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : (int32_t)v;
                }
            }
        }
        done += seg;
    }
    s_tap_norm = any;
}

/* Consumer: called by the DAC driver every 125 us. Never blocks. */
static int ring_pull(int32_t *dst, int frames, void *ctx)
{
    (void)ctx;
    s_tap_n = 0;
    s_tap_norm = false;
    if (s_paused || s_holding) {
        memset(dst, 0, (size_t)frames * 8);
        return frames;                   /* silence on purpose, not a shortfall */
    }
    taskENTER_CRITICAL(&s_mux);
    uint64_t r = s_r, avail = s_w - s_r;
    uint32_t gen = s_gen;
    taskEXIT_CRITICAL(&s_mux);

    uint32_t n = avail < (uint64_t)frames ? (uint32_t)avail : (uint32_t)frames;
    uint32_t pos = (uint32_t)(r % RING_FRAMES);
    uint32_t first = n < RING_FRAMES - pos ? n : RING_FRAMES - pos;
    memcpy(dst, &s_ring[pos * 2], (size_t)first * 8);
    if (n > first) memcpy(dst + first * 2, s_ring, (size_t)(n - first) * 8);

    taskENTER_CRITICAL(&s_mux);
    if (gen == s_gen) s_r += n;
    else n = 0;                          /* flushed while copying: drop it */
    taskEXIT_CRITICAL(&s_mux);
    s_tap_r = r;
    s_tap_n = (int)n;
    if (n) apply_norm(dst, n, r);        /* level normalisation (step 54): 0 dB leaves the samples untouched */
    if (n < (uint32_t)frames && s_draining) {
        memset(dst + n * 2, 0, (size_t)(frames - n) * 8);
        return frames;
    }
    return (int)n;
}

_Static_assert(UA_CHANGED_VOLUME == VFY_CHANGED_VOLUME && UA_CHANGED_EQ == VFY_CHANGED_EQ &&
               UA_CHANGED_XFEED == VFY_CHANGED_XFEED, "tap flags");

/* The DAC driver's tap: the frames of the last pull, after room correction and the digital volume. */
static void ring_tap(const int32_t *pcm, int frames, unsigned changed, int keep_bits, void *ctx)
{
    (void)frames;
    (void)ctx;
    if (s_tap_norm) changed |= VFY_CHANGED_NORM;
    if (s_tap_n > 0) verify_frames(s_tap_r, pcm, s_tap_n, changed, keep_bits);
    s_tap_n = 0;
}

/* ------------------------------------------------------------ track boundaries */
typedef struct {
    int idx;
    uint64_t start;                      /* ring frame where the track begins */
    uint32_t rate, dur_s;
    uint8_t bits, channels;
    char codec[8];
    bool lossless;
    uint32_t kbps;
    uint32_t base_ms;                    /* where in the track the decoding started (after a jump) */
    bool can_seek;
    char title[128], artist[128], album[128];
    char path[640];
    norm_tags_t nt;                      /* its ReplayGain tags (step 54) */
} bound_t;


static SemaphoreHandle_t s_lock;         /* guards everything below */
EXT_RAM_BSS_ATTR static bound_t s_bounds[MAX_BOUNDS];
static int s_nbounds;
static pl_status_t s_status;
static char s_error[96];
static int s_count;
static char s_resume_title[128];         /* stopped with somewhere to resume: what it is */

static void set_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_error(const char *fmt, ...)
{
    char msg[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_error, msg, sizeof(s_error));
    xSemaphoreGive(s_lock);
    ESP_LOGW(TAG, "%s", msg);
}

static void set_status(pl_status_t st)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status = st;
    xSemaphoreGive(s_lock);
}

static void bounds_clear(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_nbounds = 0;
    xSemaphoreGive(s_lock);
    taskENTER_CRITICAL(&s_mux);
    s_gm_n = 0;
    taskEXIT_CRITICAL(&s_mux);
}

static void bounds_push(const bound_t *b)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_nbounds == MAX_BOUNDS) {
        memmove(&s_bounds[0], &s_bounds[1], sizeof(bound_t) * (MAX_BOUNDS - 1));
        s_nbounds--;
    }
    s_bounds[s_nbounds++] = *b;
    xSemaphoreGive(s_lock);
    taskENTER_CRITICAL(&s_mux);
    if (s_gm_n == MAX_BOUNDS) { memmove(&s_gm[0], &s_gm[1], sizeof(gmark_t) * (MAX_BOUNDS - 1)); s_gm_n--; }
    s_gm[s_gm_n].start = b->start;
    s_gm[s_gm_n].id = ++s_gm_id;
    s_gm[s_gm_n].nt = b->nt;
    s_gm_n++;
    taskEXIT_CRITICAL(&s_mux);
}

/* The boundary being heard right now. Caller holds s_lock. NULL if none. */
static const bound_t *heard_locked(uint64_t r)
{
    const bound_t *h = NULL;
    for (int i = 0; i < s_nbounds; i++) {
        if (s_bounds[i].start <= r) h = &s_bounds[i];
    }
    if (!h && s_nbounds) h = &s_bounds[0];
    return h;
}

/* ms into the track being heard. Caller holds s_lock. */
static uint32_t heard_ms_locked(const bound_t *h, uint64_t r)
{
    if (!h || !h->rate) return 0;
    uint64_t in = r > h->start ? (r - h->start) * 1000 / h->rate : 0;
    return h->base_ms + (uint32_t)in;
}

static void heard_pos(int *idx, uint32_t *pos_s)
{
    uint64_t r = ring_read_pos();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bound_t *h = heard_locked(r);
    *idx = h ? h->idx : -1;
    *pos_s = heard_ms_locked(h, r) / 1000;
    xSemaphoreGive(s_lock);
}

/* The track being heard: index, position (ms) and title, for stopping and resuming later. */
static void heard_full(int *idx, uint32_t *ms, char *title, size_t cap)
{
    uint64_t r = ring_read_pos();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bound_t *h = heard_locked(r);
    *idx = h ? h->idx : -1;
    *ms = heard_ms_locked(h, r);
    strlcpy(title, h ? h->title : "", cap);
    xSemaphoreGive(s_lock);
}

/* ------------------------------------------------------------ playlist */
static char (*s_names)[NAME_LEN];        /* the list being played (player task) */
EXT_RAM_BSS_ATTR static char s_dir[DIR_LEN];
static char (*s_pend_names)[NAME_LEN];   /* the next list, handed over under s_lock */
EXT_RAM_BSS_ATTR static char s_pend_dir[DIR_LEN];
static int s_pend_count, s_pend_start;
static volatile int s_radio_ch = -1;     /* >= 0: the "list" is this radio channel */
static int s_pend_radio = -1;
#define MAX_RADIO 128                    /* stations in one folder: next / previous step through them */
static int s_radio_list[MAX_RADIO], s_radio_n, s_radio_pos;
static int s_pend_rlist[MAX_RADIO], s_pend_rn, s_pend_rpos;
static volatile bool s_cmd_pending;      /* a command is waiting (lets a network read give up) */

/* play order: s_order[n] is the list index played n-th; s_posof is the inverse (both under s_lock) */
static int16_t *s_order, *s_posof;
static bool s_shuffle;
static pl_repeat_t s_repeat;
static volatile int s_dec_idx = -1;      /* the track being decoded (the player runs ahead of what's heard) */

/* Play on (step 44): how the list was started, and the next list being found meanwhile */
static pl_origin_t s_origin, s_pend_origin;
static player_more_fn s_more_cb;
static bool s_more_asked;                /* player task: asked for what comes after this list */
static volatile bool s_next_ready, s_next_none;   /* the answer: a list in s_next_*, or nothing more */
static char (*s_next_names)[NAME_LEN];   /* under s_lock; NEXT_MAX names, allocated on first use */
EXT_RAM_BSS_ATTR static char s_next_dir[DIR_LEN];
static int s_next_count;
static bool s_next_append;
static uint64_t s_list_w0;               /* ring position where the list now in s_names begins (Play on) */

/* Caller holds s_lock. The order for s_count tracks, `first` playing first when shuffled. */
static void order_build_locked(int first)
{
    for (int i = 0; i < s_count; i++) s_order[i] = (int16_t)i;
    /* Play on from an album: shuffle means albums in random order, each album's tracks in order */
    bool album_order = s_repeat == PL_PLAY_ON && s_origin == PL_FROM_ALBUM;
    if (s_shuffle && s_count > 1 && !album_order) {
        if (first < 0 || first >= s_count) first = 0;
        s_order[0] = (int16_t)first;                 /* the chosen track first, the rest in random order */
        s_order[first] = 0;
        for (int i = s_count - 1; i > 1; i--) {
            int j = 1 + (int)(esp_random() % (uint32_t)i);
            int16_t t = s_order[i]; s_order[i] = s_order[j]; s_order[j] = t;
        }
    }
    for (int i = 0; i < s_count; i++) s_posof[s_order[i]] = (int16_t)i;
}

/* The track `dir` places from idx in play order; -1 past either end (wraps with repeat all). */
static int step(int idx, int dir)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int r = -1;
    if (idx >= 0 && idx < s_count) {
        int p = s_posof[idx] + dir;
        if (p >= 0 && p < s_count) r = s_order[p];
        else if (s_repeat == PL_REPEAT_ALL && s_count > 0) r = s_order[dir > 0 ? 0 : s_count - 1];
    }
    xSemaphoreGive(s_lock);
    return r;
}

/* After a track ends by itself: the same again (repeat one) or the next. */
static int next_auto(int idx)
{
    if (s_repeat == PL_REPEAT_ONE && s_radio_ch < 0) return idx;
    return step(idx, +1);
}

/* queued tracks waiting for the player task to add them */
#define QUEUE_IN 8
static char (*s_qin)[NAME_LEN];
static bool s_qin_next[QUEUE_IN];
static int s_qin_n;
static uint32_t s_pend_start_ms;         /* the first track starts here (resume) */
static uint32_t s_start_ms;              /* player task: where to start the next track opened */
static volatile uint32_t s_seek_ms;      /* the jump asked for */
static uint32_t s_resume_ms;             /* where it stopped (play resumes there) */
static bool s_prepared;                  /* a list is waiting in s_pend_* for play */

typedef enum { PC_PLAY, PC_NEXT, PC_PREV, PC_STOP, PC_SEEK, PC_QUEUE } pc_kind_t;
static QueueHandle_t s_cmd_q;

typedef enum { ACT_NONE, ACT_END, ACT_NEXT, ACT_PREV, ACT_STOP, ACT_PLAY, ACT_SEEK, ACT_CONT } act_t;

/* Player task: add queued tracks to the list (new entries go at the end of the
 * list, so the indices of everything already there stay put; only the order changes). */
static void apply_queue(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int q = 0; q < s_qin_n && s_count < MAX_TRACKS; q++) {
        int idx = s_count++;
        strlcpy(s_names[idx], s_qin[q], NAME_LEN);
        int at = s_count - 1;                                   /* end of the order */
        if (s_qin_next[q] && s_dec_idx >= 0 && s_dec_idx < idx) at = s_posof[s_dec_idx] + 1;
        for (int i = s_count - 1; i > at; i--) s_order[i] = s_order[i - 1];
        s_order[at] = (int16_t)idx;
        for (int i = 0; i < s_count; i++) s_posof[s_order[i]] = (int16_t)i;
    }
    s_qin_n = 0;
    xSemaphoreGive(s_lock);
}

static act_t take_cmd(TickType_t wait)
{
    pc_kind_t c;
    for (;;) {
        if (xQueueReceive(s_cmd_q, &c, wait) != pdTRUE) return ACT_NONE;
        if (c != PC_QUEUE) break;
        apply_queue();                                           /* doesn't interrupt the music */
        s_cmd_pending = uxQueueMessagesWaiting(s_cmd_q) > 0;
        wait = 0;
    }
    s_cmd_pending = uxQueueMessagesWaiting(s_cmd_q) > 0;
    switch (c) {
    case PC_PLAY: return ACT_PLAY;
    case PC_NEXT: return ACT_NEXT;
    case PC_PREV: return ACT_PREV;
    case PC_STOP: return ACT_STOP;
    case PC_SEEK: return ACT_SEEK;
    case PC_QUEUE: return ACT_NONE;
    }
    return ACT_NONE;
}

/* Swap in the pending list. Returns the start index. */
static int adopt_pending(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    char (*t)[NAME_LEN] = s_names;
    s_names = s_pend_names;
    s_pend_names = t;
    strlcpy(s_dir, s_pend_dir, sizeof(s_dir));
    s_count = s_pend_count;
    s_radio_ch = s_pend_radio;
    memcpy(s_radio_list, s_pend_rlist, sizeof(int) * s_pend_rn);
    s_radio_n = s_pend_rn;
    s_radio_pos = s_pend_rpos;
    int start = s_pend_start;
    s_origin = s_pend_origin;
    s_pend_origin = PL_FROM_OTHER;
    s_more_asked = false;
    s_next_ready = s_next_none = false;
    /* Play on with shuffle, started from a track: that track, then random tracks from anywhere on its
     * source (not the rest of its folder), so the list starts as just the one track */
    if (s_repeat == PL_PLAY_ON && s_shuffle && s_origin == PL_FROM_TRACK && s_radio_ch < 0 && s_count > 1) {
        if (start != 0) memcpy(s_names[0], s_names[start], NAME_LEN);
        s_count = 1;
        start = 0;
    }
    order_build_locked(start);
    s_start_ms = s_pend_start_ms;
    s_pend_start_ms = 0;
    s_prepared = false;
    s_resume_title[0] = 0;
    s_error[0] = 0;
    xSemaphoreGive(s_lock);
    return start;
}

/* Play on: is this list one to carry on from? */
static bool playon_active(void)
{
    return s_repeat == PL_PLAY_ON && s_more_cb && s_radio_ch < 0 && s_origin != PL_FROM_OTHER;
}

/* Player task: ask for what comes after the list (once), naming track idx (the last one). */
static void ask_more(int idx)
{
    if (s_more_asked || !playon_active() || idx < 0 || idx >= s_count) return;
    s_more_asked = true;
    s_next_ready = s_next_none = false;
    EXT_RAM_BSS_ATTR static char last[DIR_LEN + NAME_LEN];
    if (s_dir[0] && s_names[idx][0] != '/') snprintf(last, sizeof(last), "%s/%s", s_dir, s_names[idx]);
    else strlcpy(last, s_names[idx], sizeof(last));
    ESP_LOGI(TAG, "play on: finding what comes after %s", last);
    s_more_cb(s_origin, last, s_shuffle);
}

/* Player task: take the list offered after this one. Returns the index to play next. */
static int adopt_next(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int idx;
    if (s_next_append && s_count + s_next_count <= MAX_TRACKS) {      /* random tracks: added on */
        idx = s_count;
        for (int i = 0; i < s_next_count; i++) {
            strlcpy(s_names[s_count], s_next_names[i], NAME_LEN);
            s_order[s_count] = (int16_t)s_count;
            s_posof[s_count] = (int16_t)s_count;
            s_count++;
        }
        /* the order: everything already there as it was, then the new ones */
        for (int i = 0; i < s_count; i++) s_posof[s_order[i]] = (int16_t)i;
    } else {                                                            /* an album: a new list */
        taskENTER_CRITICAL(&s_mux);
        s_list_w0 = s_w;                 /* what's still to be heard before here is the old list's */
        taskEXIT_CRITICAL(&s_mux);
        strlcpy(s_dir, s_next_dir, sizeof(s_dir));
        for (int i = 0; i < s_next_count; i++) strlcpy(s_names[i], s_next_names[i], NAME_LEN);
        s_count = s_next_count;
        order_build_locked(0);
        idx = s_order[0];
    }
    s_more_asked = false;
    s_next_ready = s_next_none = false;
    s_error[0] = 0;
    xSemaphoreGive(s_lock);
    return idx;
}

void player_set_origin(pl_origin_t o) { s_pend_origin = o; }
void player_set_more_cb(player_more_fn fn) { s_more_cb = fn; }

void player_offer_next(const char *dir, const char *const *names, int count, bool append)
{
    if (!s_lock) return;
    if (count > NEXT_MAX) count = NEXT_MAX;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (count > 0 && !s_next_names) s_next_names = heap_caps_calloc(NEXT_MAX, NAME_LEN, MALLOC_CAP_SPIRAM);
    if (count > 0 && s_next_names) {
        strlcpy(s_next_dir, dir ? dir : "", sizeof(s_next_dir));
        for (int i = 0; i < count; i++) strlcpy(s_next_names[i], names[i], NAME_LEN);
        s_next_count = count;
        s_next_append = append;
        s_next_ready = true;
    } else {
        s_next_none = true;
    }
    xSemaphoreGive(s_lock);
}

/* ------------------------------------------------------------ streaming control */
static uint32_t s_stream_rate;           /* rate the DAC is running at, 0 = stopped */
static volatile int s_last_heard;        /* where play/pause resumes after a stop */
static int32_t *s_dec;                   /* decode buffer, CHUNK_FRAMES stereo frames */

static bool dac_alive(void)
{
    ua_status_t st;
    out_get_status(&st);
    return st.present && st.rate != 0 && !st.tone;
}

static void stream_stop(void)
{
    if (s_stream_rate) out_stream_stop();
    s_stream_rate = 0;
}

/* Wait until everything decoded has been played, still obeying commands. With cont (the end of a
 * list), Play on's next list arriving ends the wait too (ACT_CONT). */
static act_t drain_ex(bool cont)
{
    int idle_ticks = 0;
    act_t a = ACT_NONE;
    s_holding = false;
    s_draining = true;
    while (ring_used() > 0 && s_stream_rate) {
        if (cont && s_more_asked && s_next_ready) { a = ACT_CONT; break; }     /* Play on: the next list is here */
        a = take_cmd(pdMS_TO_TICKS(20));
        if (a != ACT_NONE) break;
        if (!dac_alive()) break;
        if (!s_paused && ++idle_ticks > 500) break;      /* 10 s without progress */
    }
    s_draining = false;
    return a;
}

static act_t drain(void) { return drain_ex(false); }

/* Decode from f into the ring until the decoder runs dry (ACT_END) or a
 * command arrives. Starts the DAC once prefill_ms of audio is queued. */
static act_t pump(dec_t *d, uint32_t rate, uint32_t prefill_ms, bool *need_start)
{
    const uint32_t prefill = rate * prefill_ms / 1000;
    for (;;) {
        int n = dec_read(d, s_dec, CHUNK_FRAMES);       /* always stereo */
        if (n <= 0) return ACT_END;
        while (RING_FRAMES - ring_used() < (uint32_t)n) { /* ring full: wait for the DAC */
            act_t a = take_cmd(pdMS_TO_TICKS(10));
            if (a != ACT_NONE) return a;
            if (s_stream_rate && !dac_alive()) {
                set_error("%s", "DAC stopped or was unplugged");
                return ACT_STOP;
            }
        }
        ring_write(s_dec, (uint32_t)n);
        if (s_holding && ring_used() >= prefill) s_holding = false;

        if (*need_start && ring_used() >= prefill) {
            if (out_stream_start(rate, ring_pull, NULL) != ESP_OK) {
                set_error("%s", "The DAC would not start");
                return ACT_STOP;
            }
            s_stream_rate = rate;
            *need_start = false;
        }
        act_t a = take_cmd(0);
        if (a != ACT_NONE) return a;
    }
}

/* Decode one track into the ring. */
static act_t play_radio(int ch);

/* The file name without its folder and extension, for files with no title tag. */
static void title_from_name(const char *name, char *out, size_t cap)
{
    const char *slash = strrchr(name, '/');
    strlcpy(out, slash ? slash + 1 : name, cap);
    char *dot = strrchr(out, '.');
    if (dot && dot != out) *dot = 0;
}

static void fill_format(bound_t *b, const char *codec, bool lossless, uint32_t kbps, uint8_t bits, uint8_t ch)
{
    strlcpy(b->codec, codec, sizeof(b->codec));
    b->lossless = lossless;
    b->kbps = lossless ? 0 : kbps;
    b->bits = bits;
    b->channels = ch;
}

static act_t play_track(int idx)
{
    if (s_radio_ch >= 0) return play_radio(s_radio_ch);
    EXT_RAM_BSS_ATTR static char path[DIR_LEN + NAME_LEN + 2];
    s_dec_idx = idx;
    if (s_dir[0] && s_names[idx][0] != '/') snprintf(path, sizeof(path), "%s/%s", s_dir, s_names[idx]);
    else strlcpy(path, s_names[idx], sizeof(path));          /* a playlist: names are whole paths */

    audio_fmt_t fmt = fmt_from_name(s_names[idx]);
    EXT_RAM_BSS_ATTR static flac_meta_t m;
    EXT_RAM_BSS_ATTR static netfile_track_t nt;                           /* network track: the server's details */
    const bool net = netfile_lookup(path, &nt);
    const char *base = strrchr(s_names[idx], '/');
    const char *shown = net ? nt.title : base ? base + 1 : s_names[idx];   /* name for messages */
    const char *why = NULL;
    if (!meta_read(path, &m, &why)) {
        if (net) set_error("Skipped %s: %s", shown, "can't reach it on the server");
        else set_error("Skipped %s: %s", shown, why ? why : "unreadable");
        return ACT_END;
    }
    if (net) {                                           /* untagged files: the server's names */
        if (!m.title[0]) strlcpy(m.title, nt.title, sizeof(m.title));
        if (!m.artist[0]) strlcpy(m.artist, nt.artist, sizeof(m.artist));
        if (!m.album[0]) strlcpy(m.album, nt.album, sizeof(m.album));
        if (!m.duration_s) m.duration_s = nt.dur_s;
    }
    if (fmt == FMT_FLAC && m.channels > 2) { set_error("Skipped %s: more than 2 channels", shown); return ACT_END; }

    dec_t *d = dec_open_file(path, fmt, fmt == FMT_MP3 ? m.audio_offset : 0, &why);
    if (!d) { set_error("Could not play %s: %s", shown, why ? why : "unknown format"); return ACT_END; }
    uint32_t rate = dec_rate(d);
    if (!out_rate_supported(rate)) {
        dec_close(d);
        ua_status_t st;
        out_get_status(&st);
        if (!st.present) { set_error("%s", "No DAC connected"); return ACT_STOP; }
        set_error("Skipped %s: the DAC can't play %u Hz", shown, (unsigned)rate);
        return ACT_END;
    }

    /* A different sample rate: play out what's queued, then restart the DAC. */
    bool need_start = (s_stream_rate != rate);
    if (need_start && s_stream_rate) {
        act_t a = drain();
        if (a != ACT_NONE) { dec_close(d); return a; }
        stream_stop();
    }

    /* seeking: what the decoder needs to know, then the jump if this track starts part-way */
    uint64_t total = m.total_samples ? m.total_samples : (uint64_t)m.duration_s * rate;
    dec_set_layout(d, m.audio_offset, total, (fmt == FMT_WAV && m.channels && m.bits) ? m.channels * (m.bits / 8u) : 0);
    uint32_t base_ms = 0;
    if (s_start_ms) {
        if (s_start_ms < m.duration_s * 1000u && dec_seek(d, (uint64_t)s_start_ms * rate / 1000)) base_ms = s_start_ms;
        else if (s_start_ms < m.duration_s * 1000u) set_error("Can't jump within %s", shown);
        s_start_ms = 0;
    }

    bound_t b = { .idx = idx, .rate = rate, .dur_s = m.duration_s, .base_ms = base_ms,
                  .can_seek = fmt != FMT_OGG && m.duration_s > 0 };
    fill_format(&b, m.codec[0] ? m.codec : "?", m.lossless || dec_lossless(d),
                m.kbps ? m.kbps : dec_kbps(d), m.bits ? m.bits : dec_bits(d), dec_channels(d));
    taskENTER_CRITICAL(&s_mux);
    b.start = s_w;
    taskEXIT_CRITICAL(&s_mux);
    if (m.title[0]) strlcpy(b.title, m.title, sizeof(b.title));
    else title_from_name(s_names[idx], b.title, sizeof(b.title));
    strlcpy(b.artist, m.artist, sizeof(b.artist));
    strlcpy(b.album, m.album, sizeof(b.album));
    strlcpy(b.path, path, sizeof(b.path));
    b.nt.has_t = m.has_rg_track;                       /* ReplayGain tags (step 54) */
    b.nt.has_a = m.has_rg_album;
    b.nt.t_db = m.rg_track_db;
    b.nt.a_db = m.rg_album_db;
    b.nt.t_peak = m.rg_track_peak;
    b.nt.a_peak = m.rg_album_peak;
    b.nt.album_ok = !s_shuffle || (s_repeat == PL_PLAY_ON && s_origin == PL_FROM_ALBUM);   /* in album order */
    bounds_push(&b);
    ESP_LOGI(TAG, "decoding %s (%s, %u Hz, %u-bit)", s_names[idx], b.codec, (unsigned)rate, b.bits);
    if (b.nt.has_t || b.nt.has_a)
        ESP_LOGD(TAG, "ReplayGain: track %+.2f dB (peak %.3f), album %+.2f dB (peak %.3f)", (double)b.nt.t_db,
                 (double)b.nt.t_peak, (double)b.nt.a_db, (double)b.nt.a_peak);

    /* the bit-perfect check: FLAC with a fingerprint, played from its first sample */
    EXT_RAM_BSS_ATTR static vfy_track_t vt;
    bool check = fmt == FMT_FLAC && m.has_md5 && base_ms == 0 && dec_channels(d) <= 2;
    if (check) {
        memset(&vt, 0, sizeof(vt));
        memcpy(vt.md5, m.md5, sizeof(vt.md5));
        vt.bits = dec_bits(d);
        vt.channels = dec_channels(d);
        vt.rate = rate;
        strlcpy(vt.title, b.title, sizeof(vt.title));
        strlcpy(vt.artist, b.artist, sizeof(vt.artist));
        strlcpy(vt.where, net ? nt.url : path, sizeof(vt.where));
    }
    verify_track(b.start, check ? &vt : NULL);

    act_t result = pump(d, rate, PREFILL_MS, &need_start);
    if (result == ACT_END) {                             /* all of it is in the ring: where it stops */
        taskENTER_CRITICAL(&s_mux);
        uint64_t end = s_w;
        taskEXIT_CRITICAL(&s_mux);
        verify_track_end(end);
    }
    if (result == ACT_END) {
        s_holding = false;                               /* whole track queued */
        if (need_start) {                                /* track shorter than the pre-fill */
            if (out_stream_start(rate, ring_pull, NULL) == ESP_OK) s_stream_rate = rate;
            else { set_error("%s", "The DAC would not start"); result = ACT_STOP; }
        }
    }
    dec_close(d);
    return result;
}

/* A network read gave up because a command seemed to be waiting: that command, or ACT_NONE
 * if none comes (a false alarm - carry on). */
static act_t pending_cmd(void)
{
    act_t a = take_cmd(pdMS_TO_TICKS(200));
    if (a == ACT_NONE) s_cmd_pending = uxQueueMessagesWaiting(s_cmd_q) > 0;
    return a;
}

/* ------------------------------------------------------------ radio */
/* One read from the radio buffer; gives up (0) when a command arrives. */
static size_t radio_src(void *ctx, void *buf, size_t n)
{
    (void)ctx;
    return radio_read(buf, n, &s_cmd_pending);
}

static act_t play_radio(int ch)
{
    radio_channel_t rc;
    if (!radio_channel_get(ch, &rc)) return ACT_STOP;
    const bool rp = rc.api_chan >= 0;
    int false_alarms = 0;
    for (;;) {                                           /* goes round again if the stream's format changes */
        if (!radio_open(ch)) { set_error("%s", "Could not start the radio"); return ACT_STOP; }
        audio_fmt_t fmt = radio_wait_format(&s_cmd_pending);   /* connects, follows playlists */
        dec_t *d = NULL;
        const char *why = NULL;
        if (fmt == FMT_FLAC) d = dec_open_flac_stream(radio_src, NULL);
        else if (fmt != FMT_UNKNOWN) d = dec_open_stream(fmt, radio_src, NULL, &why);
        if (!d) {
            bool interrupted = s_cmd_pending || !strcmp(radio_problem(), "Stopped");
            radio_close();
            if (interrupted) {
                act_t a = pending_cmd();
                if (a != ACT_NONE) return a;
                if (++false_alarms <= 2) continue;           /* nothing there after all: connect again */
            }
            const char *p = radio_problem();
            set_error("%s: %s", rc.name, p[0] ? p : why ? why : "no playable stream");
            return ACT_STOP;
        }
        uint32_t rate = dec_rate(d);
        if (dec_channels(d) > 2 && fmt == FMT_FLAC) {
            dec_close(d);
            radio_close();
            set_error("%s", "The station is more than 2 channels");
            return ACT_STOP;
        }
        if (!out_rate_supported(rate)) {
            dec_close(d);
            radio_close();
            set_error("The DAC can't play %u Hz", (unsigned)rate);
            return ACT_STOP;
        }
        bool need_start = (s_stream_rate != rate);
        if (need_start && s_stream_rate) {
            act_t a = drain();
            if (a != ACT_NONE) { dec_close(d); radio_close(); return a; }
            stream_stop();
        }

        bound_t b = { .idx = ch, .rate = rate, .dur_s = 0 };
        uint32_t kbps = dec_kbps(d) ? dec_kbps(d) : radio_stream_kbps();
        fill_format(&b, fmt_label(fmt), fmt == FMT_FLAC || fmt == FMT_WAV, kbps, dec_bits(d), dec_channels(d));
        taskENTER_CRITICAL(&s_mux);
        b.start = s_w;
        taskEXIT_CRITICAL(&s_mux);
        if (rp) snprintf(b.title, sizeof(b.title), "Radio Paradise - %s", rc.name);
        else strlcpy(b.title, rc.name, sizeof(b.title));
        snprintf(b.path, sizeof(b.path), "radio://%d", ch);
        b.nt.radio = true;                               /* normalisation leaves radio alone */
        bounds_push(&b);
        verify_track(b.start, NULL);                     /* radio isn't checked; it marks where a track ended */
        ESP_LOGI(TAG, "radio: %s (%s, %u Hz, %u-bit)", rc.name, b.codec, (unsigned)rate, b.bits);

        s_holding = true;                                /* silence, not dropouts, until the cushion is in */
        act_t a = pump(d, rate, RADIO_PREFILL_MS, &need_start);
        dec_close(d);
        if (a != ACT_END) { radio_close(); return a; }

        /* the decoder ran dry: a command, a format change, or the stream gave up */
        if (s_cmd_pending) {
            act_t c = pending_cmd();
            if (c != ACT_NONE) { radio_close(); return c; }
            if (++false_alarms <= 2) { radio_close(); continue; }
        }
        if (radio_format_changed()) { radio_close(); continue; }
        radio_close();
        set_error("The %s stream ended", rc.name);
        return ACT_STOP;
    }
}

/* Play from `idx` until the list ends or something stops it. */
static void run(int idx)
{
    s_paused = false;
    s_holding = false;
    set_status(PL_PLAYING);
    for (;;) {
        while (idx >= 0 && idx < s_count) {
            if (step(idx, +1) < 0) ask_more(idx);                     /* Play on: the last track, find what's next */
            act_t a = play_track(idx);
            int heard;
            uint32_t pos;
            if (a == ACT_END) {
                idx = next_auto(idx);                                 /* gapless: straight on */
                if (idx < 0 && s_more_asked && s_next_ready) idx = adopt_next();   /* Play on, already found */
                continue;
            }
            uint32_t heard_ms = 0;
            char heard_title[128];
            bool old_list = ring_read_pos() < s_list_w0;            /* still hearing the album before (Play on) */
            heard_full(&heard, &heard_ms, heard_title, sizeof(heard_title));
            pos = heard_ms / 1000;
            if (heard < 0) heard = idx;
            s_last_heard = heard;
            ring_flush();
            bounds_clear();
            s_paused = false;
            s_holding = true;
            set_status(PL_PLAYING);
            if (s_radio_ch >= 0 && (a == ACT_NEXT || a == ACT_PREV)) {     /* radio: next station in the folder */
                int n = s_radio_n > 0 ? s_radio_n : 1;
                s_radio_pos = (s_radio_pos + (a == ACT_NEXT ? 1 : n - 1)) % n;
                if (s_radio_n > 0) s_radio_ch = s_radio_list[s_radio_pos];
                idx = 0;
            }
            else if (old_list && (a == ACT_NEXT || a == ACT_PREV)) idx = s_order[0];   /* the new album's start */
            else if (a == ACT_NEXT) idx = step(heard, +1);
            else if (a == ACT_PREV) { int p = step(heard, -1); idx = (pos > 3 || p < 0) ? heard : p; }
            else if (a == ACT_PLAY) idx = adopt_pending();
            else if (a == ACT_SEEK) { idx = heard; s_start_ms = s_seek_ms; }   /* same track, from there */
            else {                                                   /* ACT_STOP: remember where */
                stream_stop();
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_resume_ms = (s_radio_ch >= 0) ? 0 : heard_ms;
                strlcpy(s_resume_title, heard_title, sizeof(s_resume_title));
                xSemaphoreGive(s_lock);
                set_status(PL_STOPPED);
                return;
            }
        }
        /* End of the list: let the last track finish. */
        if (!s_more_asked && s_dec_idx >= 0) ask_more(s_dec_idx);   /* Play on turned on during the last track */
        act_t a = drain_ex(true);
        if (a == ACT_NEXT && s_more_asked) {                            /* Play on: next = on to what comes after */
            bool old_list = ring_read_pos() < s_list_w0;                /* still hearing the album before */
            int heard;
            uint32_t pos;
            heard_pos(&heard, &pos);
            int nx = old_list ? s_order[0] : step(heard, +1);           /* a track decoded but not heard yet */
            ring_flush();
            bounds_clear();
            s_holding = true;
            s_paused = false;
            if (nx >= 0 && nx < s_count) { idx = nx; continue; }
            a = ACT_NONE;
        }
        if (a == ACT_NONE && s_more_asked && !s_next_ready && !s_next_none) {
            /* Play on: the music has run out before the next list was found (a slow server): wait
             * for it in silence (not counted as dropouts), still obeying the keys, up to 20 s */
            s_holding = true;
            for (int t = 0; t < 400 && !s_next_ready && !s_next_none && a == ACT_NONE; t++) a = take_cmd(pdMS_TO_TICKS(50));
        }
        if (a == ACT_NONE && s_more_asked && s_next_ready) a = ACT_CONT;   /* found already (e.g. a skip past the end) */
        if (a == ACT_CONT) { idx = adopt_next(); continue; }         /* Play on: straight into the next list */
        if (a == ACT_PLAY) { ring_flush(); bounds_clear(); idx = adopt_pending(); s_paused = false; s_holding = true; continue; }
        if (a == ACT_SEEK) {                                        /* a jump in the last track */
            int heard; uint32_t pos;
            heard_pos(&heard, &pos);
            ring_flush(); bounds_clear();
            idx = heard < 0 ? s_count - 1 : heard;
            s_start_ms = s_seek_ms;
            s_paused = false;
            s_holding = true;
            continue;
        }
        if (a == ACT_PREV) {
            int heard; uint32_t pos;
            heard_pos(&heard, &pos);
            ring_flush(); bounds_clear();
            int p = step(heard, -1);
            idx = heard < 0 ? s_count - 1 : ((pos > 3 || p < 0) ? heard : p);
            s_paused = false;
            s_holding = true;
            continue;
        }
        if (a == ACT_NONE) {                                         /* queued while the last track played out */
            int nx = step(s_dec_idx, +1);
            if (nx >= 0) { idx = nx; continue; }
        }
        stream_stop();
        ring_flush();
        bounds_clear();
        s_more_asked = false;
        s_last_heard = 0;                /* finished: play/pause starts the list again */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_resume_ms = 0;
        s_resume_title[0] = 0;
        xSemaphoreGive(s_lock);
        set_status(PL_STOPPED);
        return;
    }
}

static void player_task(void *arg)
{
    (void)arg;
    for (;;) {
        act_t a = take_cmd(portMAX_DELAY);
        if (a == ACT_PLAY) run(adopt_pending());
        /* next / prev / stop while stopped: nothing to do */
    }
}

/* ------------------------------------------------------------ public */
void player_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_cmd_q = xQueueCreate(8, sizeof(pc_kind_t));
    s_ring = heap_caps_calloc(RING_FRAMES * 2, sizeof(int32_t), MALLOC_CAP_SPIRAM);
    s_dec = heap_caps_calloc(CHUNK_FRAMES * 2, sizeof(int32_t), MALLOC_CAP_SPIRAM);
    s_names = heap_caps_calloc(MAX_TRACKS, NAME_LEN, MALLOC_CAP_SPIRAM);
    s_pend_names = heap_caps_calloc(MAX_TRACKS, NAME_LEN, MALLOC_CAP_SPIRAM);
    s_order = heap_caps_calloc(MAX_TRACKS + 1, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    s_posof = heap_caps_calloc(MAX_TRACKS + 1, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    s_qin = heap_caps_calloc(QUEUE_IN, NAME_LEN, MALLOC_CAP_SPIRAM);
    if (!s_lock || !s_cmd_q || !s_ring || !s_dec || !s_names || !s_pend_names || !s_order || !s_posof || !s_qin) {
        ESP_LOGE(TAG, "not enough memory for the player");
        return;
    }
    out_set_tap(ring_tap, NULL);                   /* the bit-perfect check sees what goes to the DAC */
    /* decoding is the heaviest job after USB; keep it off the USB task's priority */
    xTaskCreateWithCaps(player_task, "player", 20480, NULL, 6, NULL, MALLOC_CAP_SPIRAM);   /* stack in PSRAM; AAC decoding needs room */
}

static void post(pc_kind_t c);

void player_play_list(const char *dir, const char *const *names, int count, int start)
{
    if (!s_cmd_q || count <= 0) return;
    if (count > MAX_TRACKS) count = MAX_TRACKS;
    if (start < 0 || start >= count) start = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_pend_dir, dir, sizeof(s_pend_dir));
    for (int i = 0; i < count; i++) strlcpy(s_pend_names[i], names[i], NAME_LEN);
    s_pend_count = count;
    s_pend_start = start;
    s_pend_start_ms = 0;
    s_pend_radio = -1;
    xSemaphoreGive(s_lock);
    post(PC_PLAY);
}

void player_prepare_list(const char *dir, const char *const *names, int count, int start, uint32_t start_ms,
                         const char *title)
{
    if (!s_cmd_q || count <= 0) return;
    if (count > MAX_TRACKS) count = MAX_TRACKS;
    if (start < 0 || start >= count) start = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_status == PL_STOPPED) {                    /* never disturbs something already playing */
        strlcpy(s_pend_dir, dir, sizeof(s_pend_dir));
        for (int i = 0; i < count; i++) strlcpy(s_pend_names[i], names[i], NAME_LEN);
        s_pend_count = count;
        s_pend_start = start;
        s_pend_start_ms = start_ms;
        s_pend_radio = -1;
        s_pend_rn = 0;
        s_prepared = true;
        strlcpy(s_resume_title, title ? title : "", sizeof(s_resume_title));
    }
    xSemaphoreGive(s_lock);
}

void player_prepare_radio(const int *channels, int n, int start, const char *title)
{
    if (!s_cmd_q || n <= 0) return;
    if (n > MAX_RADIO) n = MAX_RADIO;
    if (start < 0 || start >= n) start = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_status == PL_STOPPED) {
        s_pend_dir[0] = 0;
        s_pend_count = 1;
        s_pend_start = 0;
        s_pend_start_ms = 0;
        s_pend_radio = channels[start];
        memcpy(s_pend_rlist, channels, sizeof(int) * n);
        s_pend_rn = n;
        s_pend_rpos = start;
        s_prepared = true;
        strlcpy(s_resume_title, title ? title : "", sizeof(s_resume_title));
    }
    xSemaphoreGive(s_lock);
}

void player_seek(uint32_t pos_ms)
{
    if (!s_lock || s_radio_ch >= 0 || s_status == PL_STOPPED) return;
    s_seek_ms = pos_ms;
    post(PC_SEEK);
}

void player_play_radio_list(const int *channels, int n, int start)
{
    radio_channel_t rc;
    if (!s_cmd_q || n <= 0) return;
    if (n > MAX_RADIO) n = MAX_RADIO;
    if (start < 0 || start >= n) start = 0;
    if (!radio_channel_get(channels[start], &rc)) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_pend_dir[0] = 0;
    s_pend_count = 1;
    s_pend_start = 0;
    s_pend_radio = channels[start];
    s_pend_start_ms = 0;
    memcpy(s_pend_rlist, channels, sizeof(int) * n);
    s_pend_rn = n;
    s_pend_rpos = start;
    xSemaphoreGive(s_lock);
    post(PC_PLAY);
}

void player_play_radio(int channel)
{
    player_play_radio_list(&channel, 1, 0);
}

static void post(pc_kind_t c)
{
    if (!s_cmd_q) return;
    /* The flag goes up before the command is queued: the player task has a higher priority, so if it
     * were set after, the player could take the command and get going, and only then see the flag go
     * up - with no command behind it (the web remote's radio stopped like that). */
    s_cmd_pending = true;
    if (xQueueSend(s_cmd_q, &c, 0) != pdTRUE) s_cmd_pending = uxQueueMessagesWaiting(s_cmd_q) > 0;
}

void player_next(void) { post(PC_NEXT); }
void player_prev(void) { post(PC_PREV); }
void player_stop(void) { post(PC_STOP); }

void player_toggle(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    pl_status_t st = s_status;
    int count = s_count;
    bool prepared = s_prepared;
    xSemaphoreGive(s_lock);

    if (st == PL_STOPPED && prepared) {              /* set up at power-on: start it */
        post(PC_PLAY);
        return;
    }
    if (st == PL_STOPPED) {
        if (count <= 0) return;
        /* play the last list again from where it stopped */
        int heard = s_last_heard;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(s_pend_dir, s_dir, sizeof(s_pend_dir));
        for (int i = 0; i < count; i++) memcpy(s_pend_names[i], s_names[i], NAME_LEN);
        s_pend_count = count;
        s_pend_start = (heard >= 0 && heard < count) ? heard : 0;
        s_pend_start_ms = s_resume_ms;               /* where it was stopped */
        s_pend_radio = s_radio_ch;
        s_pend_origin = s_origin;                    /* Play on carries on as before */
        memcpy(s_pend_rlist, s_radio_list, sizeof(int) * s_radio_n);
        s_pend_rn = s_radio_n;
        s_pend_rpos = s_radio_pos;
        xSemaphoreGive(s_lock);
        post(PC_PLAY);
        return;
    }
    s_paused = !s_paused;
    set_status(s_paused ? PL_PAUSED : PL_PLAYING);
}

void player_get_state(pl_state_t *out)
{
    memset(out, 0, sizeof(*out));
    out->index = -1;
    if (!s_lock) return;
    uint64_t r = ring_read_pos();
    uint32_t used = ring_used();
    ua_status_t ua;
    out_get_status(&ua);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->status = s_status;
    out->count = s_count;
    strlcpy(out->error, s_error, sizeof(out->error));
    const bound_t *h = (s_status != PL_STOPPED) ? heard_locked(r) : NULL;
    if (h) {
        out->index = (h->idx >= 0 && h->idx < s_count) ? s_posof[h->idx] : h->idx;   /* place in the play order */
        strlcpy(out->title, h->title, sizeof(out->title));
        strlcpy(out->artist, h->artist, sizeof(out->artist));
        strlcpy(out->album, h->album, sizeof(out->album));
        strlcpy(out->path, h->path, sizeof(out->path));
        out->rate = h->rate;
        out->bits = h->bits;
        out->channels = h->channels;
        strlcpy(out->codec, h->codec, sizeof(out->codec));
        out->lossless = h->lossless;
        out->kbps = h->kbps;
        out->dur_s = h->dur_s;
        out->pos_s = heard_ms_locked(h, r) / 1000;
        out->can_seek = h->can_seek;
        if (out->dur_s && out->pos_s > out->dur_s) out->pos_s = out->dur_s;
        out->buffered_ms = h->rate ? (uint32_t)((uint64_t)used * 1000 / h->rate) : 0;
        norm_src_t ns;
        bool lim;
        out->norm_db = norm_gain_db(&h->nt, &ns, &lim);  /* level normalisation's gain for it (step 54) */
        out->norm_src = (uint8_t)ns;
        out->norm_limited = lim;
    }
    if (s_status == PL_STOPPED) strlcpy(out->resume_title, s_resume_title, sizeof(out->resume_title));
    xSemaphoreGive(s_lock);
    out->short_frames = ua.tone ? 0 : ua.short_frames;

    /* radio: the song details come from the stream / Radio Paradise, not the "track" */
    if (h && strncmp(out->path, "radio://", 8) == 0) {
        EXT_RAM_BSS_ATTR static radio_now_t now;                      /* only the LVGL task asks */
        radio_get_now(&now);
        out->is_radio = true;
        out->can_seek = false;
        out->radio_channel = atoi(out->path + 8);
        out->count = s_radio_n;
        out->index = s_radio_pos;
        strlcpy(out->station, now.station[0] ? now.station : out->title, sizeof(out->station));
        if (now.title[0]) {
            strlcpy(out->title, now.title, sizeof(out->title));
            strlcpy(out->artist, now.artist, sizeof(out->artist));
            strlcpy(out->album, now.album, sizeof(out->album));
        }
        strlcpy(out->cover_url, now.cover_url, sizeof(out->cover_url));
    }
}

void player_get_position(char *path, size_t cap, uint32_t *pos_ms, pl_status_t *status, int *index)
{
    path[0] = 0;
    *pos_ms = 0;
    *status = PL_STOPPED;
    *index = -1;
    if (!s_lock) return;
    uint64_t r = ring_read_pos();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *status = s_status;
    const bound_t *h = (s_status != PL_STOPPED) ? heard_locked(r) : NULL;
    if (h) {
        strlcpy(path, h->path, cap);
        *pos_ms = heard_ms_locked(h, r);
        *index = (s_radio_ch >= 0) ? s_radio_pos : h->idx;
    }
    xSemaphoreGive(s_lock);
}

void player_set_shuffle(bool on)
{
    if (!s_lock) { s_shuffle = on; return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (on != s_shuffle) {
        s_shuffle = on;
        if (s_count > 0 && s_order) {                 /* re-order from the track being decoded */
            int cur = (s_dec_idx >= 0 && s_dec_idx < s_count) ? s_dec_idx : 0;
            order_build_locked(cur);
        }
    }
    xSemaphoreGive(s_lock);
}

void player_set_repeat(pl_repeat_t r) { s_repeat = r; }
bool player_get_shuffle(void) { return s_shuffle; }
pl_repeat_t player_get_repeat(void) { return s_repeat; }

void player_queue(const char *path, bool next)
{
    if (!s_lock || !path || !path[0] || strlen(path) >= NAME_LEN) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool idle = (s_status == PL_STOPPED) || s_radio_ch >= 0 || s_count <= 0;
    bool room = s_qin_n < QUEUE_IN;
    if (!idle && room) {
        strlcpy(s_qin[s_qin_n], path, NAME_LEN);
        s_qin_next[s_qin_n] = next;
        s_qin_n++;
    }
    xSemaphoreGive(s_lock);
    if (idle) {                                       /* nothing to queue behind: just play it */
        const char *one[1] = { path };
        player_play_list("", one, 1, 0);
    } else if (room) {
        post(PC_QUEUE);
    }
}
