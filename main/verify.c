/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/* "Bit-perfect, verified": see verify.h.
 *
 * The player registers each track as its decoding starts (where it begins in the ring buffer, and
 * its fingerprint), and marks where it ends once it's fully decoded. The DAC driver hands over the
 * frames it sends, with their ring positions. Only that task touches the fingerprints being built;
 * the two sides share a short list of tracks under a spinlock. A finished check goes to a small
 * task of its own, which logs it, counts it and writes failures to the SD card. */
#include "verify.h"
#include <string.h>
#include <stdio.h>
#include <time.h>

#ifndef VERIFY_HOST
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_attr.h"
static const char *TAG = "verify";
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
#define LOCK()   taskENTER_CRITICAL(&s_mux)
#define UNLOCK() taskEXIT_CRITICAL(&s_mux)
static int64_t now_us(void) { return esp_timer_get_time(); }
#else                                            /* the PC test */
#define LOCK()
#define UNLOCK()
#define EXT_RAM_BSS_ATTR
int64_t verify_host_now_us(void);
static int64_t now_us(void) { return verify_host_now_us(); }
#endif

#ifndef FAILED_FILE
#define FAILED_FILE "/sdcard/bitperfect-failed.txt"
#endif
#define FAILED_KEEP 200                          /* the file is trimmed to the newest this many */
#define NE          8                            /* tracks waiting in the ring at once */
#define NO_END      UINT64_MAX

/* ------------------------------------------------------------ MD5 (RFC 1321) */
typedef struct { uint32_t a, b, c, d; uint64_t len; uint8_t buf[64]; } md5_t;
static const uint32_t K_[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
static const uint8_t R_[64] = { 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                                5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
                                4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };

static void md5_block(md5_t *m, const uint8_t *p)
{
    uint32_t w[16];
    for (int i = 0; i < 16; i++) w[i] = p[4 * i] | p[4 * i + 1] << 8 | p[4 * i + 2] << 16 | (uint32_t)p[4 * i + 3] << 24;
    uint32_t a = m->a, b = m->b, c = m->c, d = m->d;
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
        else { f = c ^ (b | ~d); g = (7 * i) & 15; }
        uint32_t t = d;
        d = c;
        c = b;
        uint32_t x = a + f + K_[i] + w[g];
        b = b + ((x << R_[i]) | (x >> (32 - R_[i])));
        a = t;
    }
    m->a += a; m->b += b; m->c += c; m->d += d;
}

static void md5_init(md5_t *m) { m->a = 0x67452301; m->b = 0xefcdab89; m->c = 0x98badcfe; m->d = 0x10325476; m->len = 0; }

static void md5_update(md5_t *m, const uint8_t *p, size_t n)
{
    size_t have = (size_t)(m->len & 63);
    m->len += n;
    if (have) {
        size_t k = 64 - have < n ? 64 - have : n;
        memcpy(m->buf + have, p, k);
        p += k;
        n -= k;
        if (have + k < 64) return;
        md5_block(m, m->buf);
    }
    while (n >= 64) { md5_block(m, p); p += 64; n -= 64; }
    memcpy(m->buf, p, n);
}

static void md5_final(md5_t *m, uint8_t out[16])
{
    uint64_t bits = m->len * 8;
    uint8_t pad = 0x80, z = 0, l[8];
    md5_update(m, &pad, 1);
    while ((m->len & 63) != 56) md5_update(m, &z, 1);
    for (int i = 0; i < 8; i++) l[i] = (uint8_t)(bits >> (8 * i));
    md5_update(m, l, 8);
    uint32_t v[4] = { m->a, m->b, m->c, m->d };
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)(v[i / 4] >> (8 * (i % 4)));
}

/* ------------------------------------------------------------ the tracks in the ring */
typedef struct {
    uint32_t gen;                        /* the ring's flush count when it was added */
    uint64_t start, end;                 /* ring frames [start, end); end = NO_END until decoded */
    bool checkable;
    /* the DAC driver's side only */
    bool broken;                         /* frames went missing (never expected; then no judgement) */
    bool volume, eq, norm, xfeed, short_bits;  /* changed on purpose: digital volume / room correction / level
                                            normalisation / crossfeed / the DAC's bit depth */
    int keep_bits;
    uint64_t next;                       /* the next frame expected */
    md5_t md5;
    vfy_track_t t;
} entry_t;

EXT_RAM_BSS_ATTR static entry_t s_e[NE];
static uint32_t s_head, s_tail;          /* entries [head, tail) in s_e[i % NE]; tail moves on the player's side */
static uint32_t s_gen;
static bool s_busy;                      /* the DAC driver is working on the head entry (under the lock) */
static volatile bool s_cur_checkable, s_cur_altered;   /* the entry being heard */

/* Entries left from before a flush, dropped from the head - unless the DAC driver is working on
 * one (then it drops them itself). Caller holds the lock. */
static void drop_old_locked(void)
{
    while (!s_busy && s_head < s_tail && s_e[s_head % NE].gen != s_gen) s_head++;
}

typedef struct {
    vfy_result_t result;
    char why[96];
    vfy_track_t t;
} done_t;

static void emit(const done_t *d);        /* to the results task (or the PC test) */

void verify_track(uint64_t start, const vfy_track_t *t)
{
    LOCK();
    drop_old_locked();
    bool full = s_tail - s_head >= NE;
    UNLOCK();
    if (full) return;                    /* very short tracks queued deep: this one goes unchecked */
    entry_t *e = &s_e[s_tail % NE];      /* free: the DAC driver only reads [head, tail) */
    memset(e, 0, sizeof(*e));
    e->start = start;
    e->end = NO_END;
    e->next = start;
    e->checkable = t != NULL && t->bits >= 4 && t->bits <= 32 && t->channels >= 1 && t->channels <= 2;
    if (e->checkable) {
        e->t = *t;
        md5_init(&e->md5);
    }
    LOCK();
    /* the previous track ends where this one starts, if its end wasn't marked (a stop mid-track) */
    if (s_tail > s_head) {
        entry_t *p = &s_e[(s_tail - 1) % NE];
        if (p->end == NO_END) p->end = start;
    }
    e->gen = s_gen;
    s_tail++;
    UNLOCK();
}

void verify_track_end(uint64_t end)
{
    LOCK();
    if (s_tail > s_head) {
        entry_t *p = &s_e[(s_tail - 1) % NE];
        if (p->end == NO_END) p->end = end;
    }
    UNLOCK();
}

void verify_flush(void)
{
    LOCK();
    s_gen++;
    drop_old_locked();                   /* (if it's busy, the DAC driver drops them itself) */
    UNLOCK();
    s_cur_checkable = false;
    s_cur_altered = false;
}

/* The judgement, once the track's last frame has gone to the DAC. */
static void finish(entry_t *e)
{
    if (!e->checkable) return;
    done_t d;
    memset(&d, 0, sizeof(d));
    d.t = e->t;
    if (e->broken) return;               /* not judged */
    uint8_t got[16];
    md5_final(&e->md5, got);
    if (memcmp(got, e->t.md5, 16) == 0) d.result = VFY_VERIFIED;
    else if (e->eq || e->volume || e->norm || e->xfeed) {   /* changed on purpose: say by what */
        d.result = VFY_ALTERED;
        const char *what[4] = { "", "", "", "" };
        int n = 0;
        if (e->norm) what[n++] = "level normalisation";
        if (e->xfeed) what[n++] = "crossfeed";
        if (e->eq) what[n++] = "room correction";
        if (e->volume) what[n++] = "digital volume";
        d.why[0] = 0;
        for (int i = 0; i < n; i++)                    /* "a", "a and b", "a, b and c" */
            snprintf(d.why + strlen(d.why), sizeof(d.why) - strlen(d.why), "%s%s",
                     i == 0 ? "" : i == n - 1 ? " and " : ", ", what[i]);
    }
    else if (e->short_bits) { d.result = VFY_ALTERED; snprintf(d.why, sizeof(d.why), "the DAC takes %d-bit audio", e->keep_bits); }
    else { d.result = VFY_FAILED; strcpy(d.why, "fingerprint doesn't match"); }
    emit(&d);
}

/* n frames of one entry into its fingerprint: the file's own channels and bit depth,
 * signed little-endian, (bits + 7) / 8 bytes each - the way FLAC defines it. */
static void hash_frames(entry_t *e, const int32_t *pcm, int n, uint32_t mask)
{
    uint8_t buf[480];
    size_t o = 0;
    const int bits = e->t.bits, nb = (bits + 7) / 8, ch = e->t.channels, sh = 32 - bits;
    for (int f = 0; f < n; f++) {
        for (int c = 0; c < ch; c++) {                      /* mono: the left side (the ring has it on both) */
            int32_t v = (int32_t)((uint32_t)pcm[2 * f + c] & mask) >> sh;
            for (int b = 0; b < nb; b++) buf[o++] = (uint8_t)((uint32_t)v >> (8 * b));
        }
        if (o > sizeof(buf) - 8) { md5_update(&e->md5, buf, o); o = 0; }
    }
    if (o) md5_update(&e->md5, buf, o);
}

void verify_frames(uint64_t first, const int32_t *pcm, int n, unsigned changed, int keep_bits)
{
    if (keep_bits <= 0 || keep_bits > 32) keep_bits = 32;
    const uint32_t mask = keep_bits >= 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> keep_bits);
    while (n > 0) {
        LOCK();
        while (s_head < s_tail && s_e[s_head % NE].gen != s_gen) s_head++;   /* flushed: dropped */
        bool any = s_head < s_tail;
        entry_t *e = any ? &s_e[s_head % NE] : NULL;
        uint64_t end = any ? e->end : 0;
        s_busy = any;
        UNLOCK();
        if (!any) { s_cur_checkable = false; return; }
        bool over = false;
        if (first < e->start) {                             /* frames from before it (left over): not its */
            uint64_t k = e->start - first;
            if (k >= (uint64_t)n) { LOCK(); s_busy = false; UNLOCK(); return; }
            first += k; pcm += 2 * k; n -= (int)k;
        }
        if (end != NO_END && first >= end) {
            over = true;                                    /* it's over: judge it, move on */
        } else {
            int k = n;
            if (end != NO_END && end - first < (uint64_t)k) k = (int)(end - first);
            if (e->checkable) {
                if (first != e->next) e->broken = true;
                if (changed & VFY_CHANGED_VOLUME) e->volume = true;
                if (changed & VFY_CHANGED_EQ) e->eq = true;
                if (changed & VFY_CHANGED_NORM) e->norm = true;
                if (changed & VFY_CHANGED_XFEED) e->xfeed = true;
                if (keep_bits < e->t.bits) { e->short_bits = true; e->keep_bits = keep_bits; }
                if (!e->broken) hash_frames(e, pcm, k, mask);
                e->next = first + (uint64_t)k;
            }
            s_cur_checkable = e->checkable && !e->broken;
            s_cur_altered = e->checkable && (e->volume || e->eq || e->norm || e->xfeed || e->short_bits);
            first += (uint64_t)k;
            pcm += 2 * k;
            n -= k;
            over = end != NO_END && first >= end;           /* its last frame just went: judge it now */
        }
        if (over) finish(e);
        LOCK();
        if (over && s_head < s_tail && &s_e[s_head % NE] == e) s_head++;
        s_busy = false;
        UNLOCK();
    }
}

/* ------------------------------------------------------------ results */
static vfy_status_t s_st;

static void count(const done_t *d)
{
    if (d->result == VFY_VERIFIED) s_st.verified++;
    else if (d->result == VFY_FAILED) s_st.failed++;
    else if (d->result == VFY_ALTERED) s_st.altered++;
    s_st.last = d->result;
    strlcpy(s_st.last_title, d->t.title, sizeof(s_st.last_title));
    strlcpy(s_st.last_artist, d->t.artist, sizeof(s_st.last_artist));
    strlcpy(s_st.last_why, d->why, sizeof(s_st.last_why));
    s_st.last_us = now_us();
}

static void show_locked(vfy_status_t *out)
{
    if (!s_cur_checkable) out->show = VFY_NONE;
    else if (s_cur_altered) out->show = VFY_ALTERED;
    else if (out->last == VFY_VERIFIED) out->show = VFY_VERIFIED;
    else if (out->last == VFY_FAILED) out->show = VFY_FAILED;
    else out->show = VFY_CHECKING;
}

/* a field for the failed-list file: no tabs or line breaks */
static void clean(char *dst, const char *src, size_t cap)
{
    size_t o = 0;
    for (; *src && o + 1 < cap; src++) dst[o++] = (*src == '\t' || *src == '\n' || *src == '\r') ? ' ' : *src;
    dst[o] = 0;
}

static void when_now(char *out, size_t cap)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    if (tm.tm_year < 120) snprintf(out, cap, "-");                 /* the clock isn't set yet */
    else strftime(out, cap, "%Y-%m-%d %H:%M", &tm);
}

static void remember_failed(const done_t *d)
{
    FILE *f = fopen(FAILED_FILE, "a");
    if (!f) return;                                                 /* no SD card: the log has it */
    char when[20], title[96], artist[96], where[400];
    when_now(when, sizeof(when));
    clean(title, d->t.title, sizeof(title));
    clean(artist, d->t.artist, sizeof(artist));
    clean(where, d->t.where, sizeof(where));
    fprintf(f, "%s\t%s\t%s\t%s\n", when, title, artist, where);
    fclose(f);
}

int verify_failed_list(vfy_failed_t *out, int cap)
{
    FILE *f = fopen(FAILED_FILE, "r");
    if (!f) return 0;
    char line[700];
    int n = 0, total = 0;
    while (fgets(line, sizeof(line), f)) {                          /* newest last in the file */
        char *p[4] = { line, NULL, NULL, NULL };
        for (int i = 1; i < 4; i++) {
            p[i] = p[i - 1] ? strchr(p[i - 1], '\t') : NULL;
            if (p[i]) *p[i]++ = 0;
        }
        if (!p[3]) continue;
        p[3][strcspn(p[3], "\r\n")] = 0;
        total++;
        /* keep the newest `cap`, newest first: shift down, put this one at the top */
        int keep = n < cap ? n : cap - 1;
        if (cap <= 0) continue;
        memmove(&out[1], &out[0], sizeof(vfy_failed_t) * (size_t)keep);
        vfy_failed_t *x = &out[0];
        memset(x, 0, sizeof(*x));
        strlcpy(x->when, p[0], sizeof(x->when));
        strlcpy(x->title, p[1], sizeof(x->title));
        strlcpy(x->artist, p[2], sizeof(x->artist));
        strlcpy(x->where, p[3], sizeof(x->where));
        if (n < cap) n++;
    }
    fclose(f);
    (void)total;
    return n;
}

bool verify_failed_clear(void)
{
    return remove(FAILED_FILE) == 0;
}

#ifndef VERIFY_HOST
static QueueHandle_t s_q;
static SemaphoreHandle_t s_lock;

static void emit(const done_t *d)
{
    if (s_q) xQueueSend(s_q, d, 0);                                 /* full: that one isn't counted */
}

/* keep the file to the newest FAILED_KEEP lines */
static void trim_failed(void)
{
    vfy_failed_t *v = heap_caps_malloc(sizeof(vfy_failed_t) * (FAILED_KEEP + 1), MALLOC_CAP_SPIRAM);
    if (!v) return;
    int n = verify_failed_list(v, FAILED_KEEP + 1);
    if (n > FAILED_KEEP) {
        FILE *f = fopen(FAILED_FILE ".tmp", "w");
        if (f) {
            for (int i = FAILED_KEEP - 1; i >= 0; i--)
                fprintf(f, "%s\t%s\t%s\t%s\n", v[i].when, v[i].title, v[i].artist, v[i].where);
            fclose(f);
            remove(FAILED_FILE);
            rename(FAILED_FILE ".tmp", FAILED_FILE);
        }
    }
    free(v);
}

static void results_task(void *arg)
{
    (void)arg;
    EXT_RAM_BSS_ATTR static done_t d;
    for (;;) {
        if (xQueueReceive(s_q, &d, portMAX_DELAY) != pdTRUE) continue;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        count(&d);
        xSemaphoreGive(s_lock);
        if (d.result == VFY_VERIFIED)
            ESP_LOGI(TAG, "bit-perfect: %s (%u-bit, %u Hz) - the DAC got exactly what was recorded", d.t.title,
                     d.t.bits, (unsigned)d.t.rate);
        else if (d.result == VFY_ALTERED)
            ESP_LOGI(TAG, "not bit-perfect, on purpose: %s (%s)", d.t.title, d.why);
        else {
            ESP_LOGW(TAG, "CHECK FAILED: %s - the file's audio doesn't match its fingerprint: it may be damaged (%s)",
                     d.t.title, d.t.where);
            remember_failed(&d);
            trim_failed();
        }
    }
}

void verify_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_q = xQueueCreateWithCaps(4, sizeof(done_t), MALLOC_CAP_SPIRAM);
    if (!s_lock || !s_q ||
        xTaskCreateWithCaps(results_task, "verify", 4096, NULL, 2, NULL, MALLOC_CAP_SPIRAM) != pdPASS)
        ESP_LOGE(TAG, "no memory for the bit-perfect check");
}

void verify_get_status(vfy_status_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_lock);
    show_locked(out);
}
#else                                            /* the PC test: results straight to it */
void verify_host_result(vfy_result_t r, const char *title, const char *why);
static void emit(const done_t *d) { count(d); verify_host_result(d->result, d->t.title, d->why); if (d->result == VFY_FAILED) remember_failed(d); }
void verify_start(void) {}
void verify_get_status(vfy_status_t *out) { *out = s_st; show_locked(out); }
#endif
