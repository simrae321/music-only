/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Room correction: parametric EQ before the DAC (eq.h). Step 48.
 *
 * Each filter is a "state-variable" filter solved with the trapezoidal rule (Andrew Simper, Cytomic,
 * "Linear Trapezoidal Integrated State Variable Filter", 2013). It gives exactly the responses of the
 * usual biquad cookbook filters, but its coefficients stay well-behaved for bass filters at high sample
 * rates (a 20 Hz bell at 192 kHz), where an ordinary biquad in single-precision float loses accuracy.
 * The P4 has a single-precision FPU, so this is both fast and clean.
 *
 * Shelves "with corner frequency" (LS/HS 6dB, 12dB) are made as 1 + (gain-1) x a low- or high-pass at
 * the corner: a 6 dB/oct one-pole, or a 12 dB/oct Butterworth.
 */
#include "eq.h"
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef EQ_HOST
/* the PC test build (no FreeRTOS, NVS or timers) */
static unsigned long long s_host_cycles;
#define LOCK()   do { } while (0)
#define UNLOCK() do { } while (0)
static inline uint32_t cycles_now(void) { return (uint32_t)s_host_cycles; }
static inline int64_t now_us(void) { return 0; }
#define CPU_HZ 400000000u
#else
#include "freertos/FreeRTOS.h"
#include "esp_timer.h"
#include "esp_cpu.h"
#include "esp_log.h"
#include "nvs.h"
#include "esp_heap_caps.h"
#include "sdkconfig.h"
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
#define LOCK()   portENTER_CRITICAL(&s_mux)
#define UNLOCK() portEXIT_CRITICAL(&s_mux)
static inline uint32_t cycles_now(void) { return (uint32_t)esp_cpu_get_cycle_count(); }
static inline int64_t now_us(void) { return esp_timer_get_time(); }
#define CPU_HZ ((uint32_t)CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ * 1000000u)
static const char *TAG = "eq";
#endif

/* ------------------------------------------------------------ filter kinds */
static const char *const k_names[EQ_NTYPES] = {
    "PK", "LP", "HP", "BP", "NO", "AP", "LS", "HS", "LS6", "HS6", "LS12", "HS12",
};

const char *eq_type_name(int type) { return type >= 0 && type < EQ_NTYPES ? k_names[type] : ""; }

int eq_type_of(const char *name)
{
    for (int i = 0; i < EQ_NTYPES; i++) if (name && !strcmp(name, k_names[i])) return i;
    return -1;
}

bool eq_type_has_gain(int t)
{
    return t == EQ_PK || t == EQ_LS || t == EQ_HS || t == EQ_LS6 || t == EQ_HS6 || t == EQ_LS12 || t == EQ_HS12;
}

bool eq_type_has_q(int t)
{
    return t != EQ_LS6 && t != EQ_HS6 && t != EQ_LS12 && t != EQ_HS12;
}

/* ------------------------------------------------------------ settings (shared, under the lock) */
static eq_cfg_t s_cfg;                   /* written by eq_set, copied out by the audio callback */
static volatile uint32_t s_cfg_ver;      /* +1 on each change */
static volatile int64_t s_save_at_us;    /* save then (0: nothing to save) */

static float clampf(float v, float lo, float hi) { return v != v ? lo : v < lo ? lo : v > hi ? hi : v; }

static void tidy(eq_filter_t *f)
{
    if (f->type >= EQ_NTYPES) { f->type = EQ_PK; f->on = 0; }
    f->on = f->on ? 1 : 0;
    f->fc = clampf(f->fc, 10.0f, 40000.0f);
    f->gain = eq_type_has_gain(f->type) ? clampf(f->gain, -24.0f, 24.0f) : 0.0f;
    f->q = clampf(f->q, 0.1f, 40.0f);
}

static float worst_gain_db(const eq_filter_t *f, int n);   /* below, with the filters */
static void mem_load_all(void);                             /* the memories (below) */

void eq_set(const eq_cfg_t *in)
{
    eq_cfg_t c = *in;
    c.on = c.on ? true : false;
    c.same = c.same ? true : false;
    c.auto_pre = c.auto_pre ? true : false;
    if (c.nl > EQ_MAX_FILTERS) c.nl = EQ_MAX_FILTERS;
    if (c.nr > EQ_MAX_FILTERS) c.nr = EQ_MAX_FILTERS;
    for (int i = 0; i < c.nl; i++) tidy(&c.l[i]);
    for (int i = 0; i < c.nr; i++) tidy(&c.r[i]);
    if (c.auto_pre) {                             /* the worst case either speaker's filters can reach: never clips */
        float g = worst_gain_db(c.l, c.nl);
        if (!c.same) { float gr = worst_gain_db(c.r, c.nr); if (gr > g) g = gr; }
        bool any = false;                         /* no filter on: nothing to make room for (step 52) */
        for (int i = 0; i < c.nl; i++) if (c.l[i].on) any = true;
        if (!c.same) for (int i = 0; i < c.nr; i++) if (c.r[i].on) any = true;
        c.preamp = any ? -ceilf((g + EQ_AUTO_MARGIN_DB) * 10.0f - 0.001f) / 10.0f : 0.0f;   /* down to the next 0.1 dB */
    }
    c.preamp = clampf(c.preamp, -30.0f, 12.0f);
    LOCK();
    s_cfg = c;
    s_cfg_ver++;
    UNLOCK();
    s_save_at_us = now_us() + 2000000;          /* a moment after the last change */
    if (!s_save_at_us) s_save_at_us = 1;
}

void eq_get(eq_cfg_t *out)
{
    LOCK();
    *out = s_cfg;
    UNLOCK();
}

/* ------------------------------------------------------------ saving (NVS "media", key "eq") */
#define EQ_MAGIC 0x45513032u                     /* "EQ02": the layout of what's saved (step 50: auto_pre) */
typedef struct { uint32_t magic; eq_cfg_t c; } eq_saved_t;
/* step 48's layout, read once and moved on */
#define EQ_MAGIC_1 0x45513031u
typedef struct {
    bool on, same; float preamp; uint8_t nl, nr; eq_filter_t l[EQ_MAX_FILTERS], r[EQ_MAX_FILTERS];
} eq_cfg_v1_t;
typedef struct { uint32_t magic; eq_cfg_v1_t c; } eq_saved_v1_t;

void eq_init(void)
{
    mem_load_all();
    eq_cfg_t c;
    memset(&c, 0, sizeof(c));
    c.same = true;
    c.auto_pre = true;
    bool moved = false;
#ifndef EQ_HOST
    nvs_handle_t h;
    if (nvs_open("media", NVS_READONLY, &h) == ESP_OK) {
        static union { eq_saved_t now; eq_saved_v1_t v1; } sv;   /* only start-up uses it */
        size_t len = sizeof(sv);
        if (nvs_get_blob(h, "eq", &sv, &len) == ESP_OK) {
            if (len == sizeof(sv.now) && sv.now.magic == EQ_MAGIC) c = sv.now.c;
            else if (len == sizeof(sv.v1) && sv.v1.magic == EQ_MAGIC_1) {   /* step 48's: the preamp becomes automatic */
                c.on = sv.v1.c.on; c.same = sv.v1.c.same; c.preamp = sv.v1.c.preamp; c.nl = sv.v1.c.nl; c.nr = sv.v1.c.nr;
                memcpy(c.l, sv.v1.c.l, sizeof(c.l));
                memcpy(c.r, sv.v1.c.r, sizeof(c.r));
                c.auto_pre = true;
                moved = true;
            }
        }
        nvs_close(h);
    }
#endif
    eq_set(&c);
    if (!moved) s_save_at_us = 0;                /* nothing new to save (moved: saved in the new layout) */
#ifndef EQ_HOST
    eq_get(&c);
    ESP_LOGI(TAG, "room correction %s: %d + %d filters, preamp %.1f dB%s", c.on ? "on" : "off", c.nl,
             c.same ? 0 : c.nr, c.preamp, c.auto_pre ? " (automatic)" : "");
#endif
}

/* ------------------------------------------------------------ memories (step 54): 8 named settings */
#define MEM_MAGIC 0x45514D31u                    /* "EQM1": a slot in use */
typedef struct { uint32_t magic; char name[EQ_MEM_NAME]; eq_cfg_t c; } eq_mem_t;
static eq_mem_t *s_mem;                          /* EQ_MEMORIES of them, PSRAM, read at start-up */
static volatile uint32_t s_mem_dirty;            /* slots to write (bit per slot) */

static void mem_load_all(void)
{
#ifdef EQ_HOST
    s_mem = calloc(EQ_MEMORIES, sizeof(eq_mem_t));
#else
    s_mem = heap_caps_calloc(EQ_MEMORIES, sizeof(eq_mem_t), MALLOC_CAP_SPIRAM);
    if (!s_mem) return;
    nvs_handle_t h;
    if (nvs_open("media", NVS_READONLY, &h) != ESP_OK) return;
    int n = 0;
    for (int i = 0; i < EQ_MEMORIES; i++) {
        char key[8];
        snprintf(key, sizeof(key), "eqm%d", i);
        size_t len = sizeof(eq_mem_t);
        if (nvs_get_blob(h, key, &s_mem[i], &len) != ESP_OK || len != sizeof(eq_mem_t) || s_mem[i].magic != MEM_MAGIC)
            memset(&s_mem[i], 0, sizeof(eq_mem_t));
        else n++;
    }
    nvs_close(h);
    if (n) ESP_LOGI(TAG, "%d room correction memories", n);
#endif
}

void eq_mem_list(eq_mem_info_t out[EQ_MEMORIES])
{
    eq_cfg_t now;
    eq_get(&now);
    for (int i = 0; i < EQ_MEMORIES; i++) {
        memset(&out[i], 0, sizeof(out[i]));
        if (!s_mem) continue;
        LOCK();
        out[i].used = s_mem[i].magic == MEM_MAGIC;
        if (out[i].used) {
            strlcpy(out[i].name, s_mem[i].name, sizeof(out[i].name));
            out[i].current = memcmp(&s_mem[i].c.l, &now.l, sizeof(now.l)) == 0 && s_mem[i].c.nl == now.nl &&
                             s_mem[i].c.same == now.same && (now.same || (s_mem[i].c.nr == now.nr &&
                             memcmp(&s_mem[i].c.r, &now.r, sizeof(now.r)) == 0)) &&
                             s_mem[i].c.auto_pre == now.auto_pre && (now.auto_pre || s_mem[i].c.preamp == now.preamp);
        }
        UNLOCK();
    }
}

bool eq_mem_save(int slot, const char *name)
{
    if (!s_mem || slot < 0 || slot >= EQ_MEMORIES) return false;
    eq_cfg_t now;
    eq_get(&now);
    LOCK();
    s_mem[slot].magic = MEM_MAGIC;
    strlcpy(s_mem[slot].name, name && name[0] ? name : "Memory", EQ_MEM_NAME);
    s_mem[slot].c = now;
    UNLOCK();
    s_mem_dirty |= 1u << slot;
    s_save_at_us = now_us() + 500000;
    return true;
}

bool eq_mem_load(int slot)
{
    if (!s_mem || slot < 0 || slot >= EQ_MEMORIES) return false;
    static eq_cfg_t c;                           /* only the web server loads */
    bool ok;
    LOCK();
    ok = s_mem[slot].magic == MEM_MAGIC;
    if (ok) c = s_mem[slot].c;
    UNLOCK();
    if (!ok) return false;
    eq_cfg_t now;
    eq_get(&now);
    c.on = now.on;                               /* the switch stays as it is */
    eq_set(&c);
    return true;
}

bool eq_mem_delete(int slot)
{
    if (!s_mem || slot < 0 || slot >= EQ_MEMORIES) return false;
    LOCK();
    memset(&s_mem[slot], 0, sizeof(eq_mem_t));
    UNLOCK();
    s_mem_dirty |= 1u << slot;
    s_save_at_us = now_us() + 500000;
    return true;
}

static void mem_write_dirty(void)
{
#ifndef EQ_HOST
    uint32_t d = s_mem_dirty;
    if (!d || !s_mem) return;
    s_mem_dirty = 0;
    static eq_mem_t m;                           /* only the core task saves */
    nvs_handle_t h;
    if (nvs_open("media", NVS_READWRITE, &h) != ESP_OK) { s_mem_dirty |= d; return; }
    for (int i = 0; i < EQ_MEMORIES; i++) {
        if (!(d & (1u << i))) continue;
        char key[8];
        snprintf(key, sizeof(key), "eqm%d", i);
        LOCK(); m = s_mem[i]; UNLOCK();
        esp_err_t e = m.magic == MEM_MAGIC ? nvs_set_blob(h, key, &m, sizeof(m)) : nvs_erase_key(h, key);
        if (e != ESP_OK && e != ESP_ERR_NVS_NOT_FOUND) ESP_LOGW(TAG, "memory %d not saved (%s)", i + 1, esp_err_to_name(e));
    }
    nvs_commit(h);
    nvs_close(h);
#endif
}

void eq_save_if_due(void)
{
    int64_t at = s_save_at_us;
    if (!at || now_us() < at) return;
    s_save_at_us = 0;
    mem_write_dirty();
#ifndef EQ_HOST
    static eq_saved_t sv;                        /* only the core task saves */
    sv.magic = EQ_MAGIC;
    eq_get(&sv.c);
    nvs_handle_t h;
    if (nvs_open("media", NVS_READWRITE, &h) != ESP_OK) return;
    esp_err_t e = nvs_set_blob(h, "eq", &sv, sizeof(sv));
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    if (e != ESP_OK) ESP_LOGW(TAG, "settings not saved (%s)", esp_err_to_name(e));
#endif
}

/* ------------------------------------------------------------ the filters (the audio callback's own) */
typedef struct {
    float d1, a2, a3;                            /* the solver's coefficients (d1 = 1 - a1, kept exact) */
    float m0, m1, m2;                            /* the mix of input, band-pass and low-pass */
    float ic1, ic2;                              /* state ... */
    float c1, c2;                                /* ... and what rounding took off it (true = ic - c) */
    uint8_t one_pole;                            /* LS6 / HS6: a2 = g/(1+g), ic1 the state */
} sect_t;

typedef struct {
    sect_t s[EQ_MAX_FILTERS];
    int n;
} chain_t;

static chain_t s_ch[2];
static float s_pre = 1.0f;                       /* preamp, as a gain */
static bool s_want;                              /* the settings say: on, with something to do */
static float s_mix;                              /* 0 = untouched ... 1 = fully corrected */
static uint32_t s_seen_ver = 0xFFFFFFFFu, s_seen_rate;
static uint32_t s_pending_ver;                   /* new settings waiting for the fade-out */
static bool s_pending;
static volatile uint32_t s_clips, s_rate_now;
static volatile float s_load;

static void design(sect_t *s, const eq_filter_t *f, float fs)
{
    float fc = f->fc;
    if (fc > 0.49f * fs) fc = 0.49f * fs;
    const float w = tanf((float)M_PI * fc / fs);
    const float q = f->q > 0.0f ? f->q : 0.7071f;
    float g = w, k = 1.0f / q;
    float A = powf(10.0f, f->gain / 40.0f);      /* the cookbook's A: sqrt of the linear gain */
    float G = A * A;                             /* the linear gain */
    memset(s, 0, sizeof(*s));
    switch (f->type) {
    case EQ_PK:  k = 1.0f / (q * A); s->m0 = 1; s->m1 = k * (A * A - 1.0f); break;
    case EQ_LP:  s->m2 = 1; break;
    case EQ_HP:  s->m0 = 1; s->m1 = -k; s->m2 = -1; break;
    case EQ_BP:  s->m1 = k; break;
    case EQ_NO:  s->m0 = 1; s->m1 = -k; break;
    case EQ_AP:  s->m0 = 1; s->m1 = -2.0f * k; break;
    case EQ_LS:  g = w / sqrtf(A); s->m0 = 1; s->m1 = k * (A - 1.0f); s->m2 = A * A - 1.0f; break;
    case EQ_HS:  g = w * sqrtf(A); s->m0 = A * A; s->m1 = k * (1.0f - A) * A; s->m2 = 1.0f - A * A; break;
    case EQ_LS12: k = 1.41421356f; s->m0 = 1; s->m2 = G - 1.0f; break;
    case EQ_HS12: k = 1.41421356f; s->m0 = G; s->m1 = -(G - 1.0f) * k; s->m2 = -(G - 1.0f); break;
    case EQ_LS6: s->one_pole = 1; s->a2 = w / (1.0f + w); s->m0 = 1; s->m2 = G - 1.0f; return;
    case EQ_HS6: s->one_pole = 1; s->a2 = w / (1.0f + w); s->m0 = G; s->m2 = 1.0f - G; return;
    default:     s->m0 = 1; break;               /* (can't happen: tidy() checked) */
    }
    const float e = g * (g + k);
    const float a1 = 1.0f / (1.0f + e);
    s->d1 = e * a1;                              /* 1 - a1, without the rounding of a subtraction */
    s->a2 = g * a1;
    s->a3 = g * s->a2;
}

static void build(const eq_cfg_t *c, uint32_t rate)
{
    const float fs = (float)rate;
    for (int ch = 0; ch < 2; ch++) {
        const eq_filter_t *fl = (ch == 0 || c->same) ? c->l : c->r;
        int nf = (ch == 0 || c->same) ? c->nl : c->nr, n = 0;
        for (int i = 0; i < nf; i++) if (fl[i].on) design(&s_ch[ch].s[n++], &fl[i], fs);
        s_ch[ch].n = n;
    }
    s_pre = powf(10.0f, c->preamp / 20.0f);
    s_want = c->on && (s_ch[0].n || s_ch[1].n || c->preamp != 0.0f);
    s_clips = 0;
}

/* Adds a small step to a state, keeping what rounding loses (Kahan). Bass filters at high sample rates
 * barely move their state each sample: in plain single precision the rounding piles up into audible-in-
 * principle noise (-100 dBFS); with this it stays near -130 dBFS. */
static inline void add_to(float *ic, float *c, float step)
{
    float y = step - *c;
    float t = *ic + y;
    *c = (t - *ic) - y;
    *ic = t;
}

static inline float run(sect_t *s, float x)
{
    if (s->one_pole) {                            /* trapezoidal one-pole low-pass */
        float lp_state = s->ic1 - s->c1;
        float v = (x - lp_state) * s->a2;
        float lp = lp_state + v;
        add_to(&s->ic1, &s->c1, 2.0f * v);
        return s->m0 * x + s->m2 * lp;
    }
    /* Simper's SVF, written as increments: v1 = ic1 + (a2 v3 - d1 ic1), v2 = ic2 + (a2 ic1 + a3 v3),
     * and the states move on by twice those increments. */
    const float i1 = s->ic1, i2 = s->ic2;
    const float v3 = (x - i2) + s->c2;
    const float s1 = s->a2 * v3 - s->d1 * i1;
    const float s2 = s->a2 * i1 + s->a3 * v3;
    const float v1 = (i1 - s->c1) + s1;
    const float v2 = (i2 - s->c2) + s2;
    add_to(&s->ic1, &s->c1, 2.0f * s1);
    add_to(&s->ic2, &s->c2, 2.0f * s2);
    return s->m0 * x + s->m1 * v1 + s->m2 * v2;
}

static void flush_tiny(void)                      /* no denormals in long silences */
{
    for (int ch = 0; ch < 2; ch++) {
        for (int i = 0; i < s_ch[ch].n; i++) {
            sect_t *s = &s_ch[ch].s[i];
            if (fabsf(s->ic1) < 1e-20f) s->ic1 = s->c1 = 0;
            if (fabsf(s->ic2) < 1e-20f) s->ic2 = s->c2 = 0;
        }
    }
}

/* The most the filters can raise any signal's peak (dB, 0 or more): the sum of the sizes of their impulse
 * response, at 48 kHz. Unlike the largest boost on the curve, this also counts the peaks that the filters'
 * phase shifts can build up, so music at full scale can never clip after a preamp this far down. Runs on
 * the caller's task (the web server), with sections of its own: up to ~0.1 s for long, sharp bass filters. */
static float worst_gain_db(const eq_filter_t *f, int n)
{
    static sect_t sec[EQ_MAX_FILTERS];            /* only eq_set() uses it, one caller at a time */
    static volatile bool busy;
    if (busy) return 12.0f;                       /* (never expected: be safe) */
    busy = true;
    int m = 0;
    for (int i = 0; i < n && i < EQ_MAX_FILTERS; i++) if (f[i].on) design(&sec[m++], &f[i], 48000.0f);
    if (!m) { busy = false; return 0.0f; }
    double total = 0, block = 0;
    for (int k = 0; k < 4 * 48000; k++) {         /* up to 4 s, until the response has died away */
        float x = k == 0 ? 1.0f : 0.0f;
        for (int i = 0; i < m; i++) x = run(&sec[i], x);
        block += fabsf(x);
        if (k % 4800 == 4799) {
            total += block;
            if (block < 1e-7 * total) { block = 0; break; }
            block = 0;
        }
    }
    total += block;
    busy = false;
    return total > 1.0 ? (float)(20.0 * log10(total)) : 0.0f;
}

bool eq_process(int32_t *pcm, int frames, uint32_t rate)
{
    if (rate == 0 || frames <= 0) return false;
    uint32_t ver = s_cfg_ver;
    if (rate != s_seen_rate) {                   /* a new stream: start afresh at once */
        static eq_cfg_t c;                       /* only this callback uses it */
        LOCK(); c = s_cfg; ver = s_cfg_ver; UNLOCK();
        memset(s_ch, 0, sizeof(s_ch));
        build(&c, rate);
        s_seen_rate = rate;
        s_rate_now = rate;
        s_seen_ver = ver;
        s_pending = false;
        s_mix = s_want ? 1.0f : 0.0f;
    } else if (ver != s_seen_ver && !s_pending) {
        s_pending = true;                        /* fade to the plain sound, then change */
        s_pending_ver = ver;
    }
    if (s_pending && s_mix <= 0.0f) {
        static eq_cfg_t c;
        LOCK(); c = s_cfg; s_pending_ver = s_cfg_ver; UNLOCK();
        memset(s_ch, 0, sizeof(s_ch));
        build(&c, rate);
        s_seen_ver = s_pending_ver;
        s_pending = false;
    }
    const float target = (s_want && !s_pending) ? 1.0f : 0.0f;
    if (s_mix <= 0.0f && target == 0.0f) return false;           /* off: untouched, bit-perfect */

    const uint32_t t0 = cycles_now();
    const float step = 1.0f / (0.02f * (float)rate);              /* a 20 ms fade */
    const float in_scale = 1.0f / 2147483648.0f;
    float mix = s_mix;
    uint32_t clips = 0;
    for (int f = 0; f < frames; f++) {
        if (mix != target) {
            mix += target > mix ? step : -step;
            if (mix > 1.0f) mix = 1.0f;
            if (mix < 0.0f) mix = 0.0f;
        }
        for (int ch = 0; ch < 2; ch++) {
            const float dry = (float)pcm[2 * f + ch] * in_scale;
            float y = dry;
            if (mix > 0.0f) {
                float x = dry * s_pre;
                chain_t *c = &s_ch[ch];
                for (int i = 0; i < c->n; i++) x = run(&c->s[i], x);
                y = dry + mix * (x - dry);
            }
            int32_t v;
            if (y >= 1.0f) { v = INT32_MAX; clips++; }
            else if (y < -1.0f) { v = INT32_MIN; clips++; }
            else v = (int32_t)(y * 2147483648.0f);
            pcm[2 * f + ch] = v;
        }
    }
    s_mix = mix;
    flush_tiny();
    if (clips) s_clips += clips;
    const uint32_t used = cycles_now() - t0;
    const float budget = (float)frames * (float)CPU_HZ / (float)rate;
    s_load = 0.98f * s_load + 0.02f * (100.0f * (float)used / budget);
    return true;
}

void eq_get_status(eq_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->active = s_mix > 0.0f;
    out->rate = s_rate_now;
    out->load_pct = out->active ? s_load : 0.0f;
    out->clips = s_clips;
}

#ifdef EQ_HOST
void eq_host_reset(void)                          /* the tests: forget the stream */
{
    s_seen_rate = 0;
    s_mix = 0;
    s_pending = false;
    s_load = 0;
}
#endif
