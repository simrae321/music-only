/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/* Headphone crossfeed, bs2b style (xfeed.h). Step 57. */
#include "xfeed.h"
#include <math.h>
#include <string.h>

#ifdef XF_HOST
static inline int64_t now_us(void) { return 0; }
#else
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs.h"
static inline int64_t now_us(void) { return esp_timer_get_time(); }
#endif

typedef struct { float fc, feed_db; } xf_preset_t;
static const xf_preset_t k_presets[4] = { { 0, 0 }, { 650.0f, 9.5f }, { 700.0f, 6.0f }, { 700.0f, 4.5f } };

static volatile int s_level;
static volatile uint32_t s_ver;
static volatile int64_t s_save_at_us;

/* ------------------------------------------------------------ the filters (bs2b's coefficients) */
typedef struct { float a0_lo, b1_lo, a0_hi, a1_hi, b1_hi; } xf_coef_t;

static void coefs(int level, float fs, xf_coef_t *c)
{
    const float fc_lo = k_presets[level].fc, feed = k_presets[level].feed_db;
    /* bs2b: the cross path's level and the direct path's high-shelf, from fc and the feed level */
    const float gb_lo = feed * -5.0f / 6.0f - 3.0f;          /* dB */
    const float gb_hi = feed / 6.0f - 3.0f;                   /* dB */
    const float g_lo = powf(10.0f, gb_lo / 20.0f);
    const float g_hi = 1.0f - powf(10.0f, gb_hi / 20.0f);
    const float fc_hi = fc_lo * powf(2.0f, (gb_lo - 20.0f * log10f(g_hi)) / 12.0f);
    float x = expf(-2.0f * (float)M_PI * fc_lo / fs);
    c->b1_lo = x;
    c->a0_lo = g_lo * (1.0f - x);
    x = expf(-2.0f * (float)M_PI * fc_hi / fs);
    c->b1_hi = x;
    c->a0_hi = 1.0f - g_hi * (1.0f - x);
    c->a1_hi = -x;
}

/* The most crossfeed can raise a signal's peak (dB): the sum of the sizes of the impulse responses
 * reaching one output (its own channel's and the other's), at 48 kHz, as for room correction's preamp. */
float xfeed_trim_db(int level)
{
    if (level <= XF_OFF || level > XF_STRONG) return 0.0f;
    xf_coef_t c;
    coefs(level, 48000.0f, &c);
    double sum = 0;
    float lo = 0, hi = 0, asis = 0;
    for (int n = 0; n < 48000; n++) {             /* both paths decay within a few ms */
        float in = n == 0 ? 1.0f : 0.0f;
        lo = c.a0_lo * in + c.b1_lo * lo;
        hi = c.a0_hi * in + c.a1_hi * asis + c.b1_hi * hi;
        asis = in;
        sum += fabsf(lo) + fabsf(hi);
    }
    float db = (float)(20.0 * log10(sum));
    return db > 0.0f ? -(ceilf(db * 10.0f) / 10.0f + 0.1f) : 0.0f;
}

/* ------------------------------------------------------------ settings */
void xfeed_set(int level)
{
    if (level < XF_OFF || level > XF_STRONG) level = XF_OFF;
    s_level = level;
    s_ver++;
    s_save_at_us = now_us() + 2000000;
    if (!s_save_at_us) s_save_at_us = 1;
}

int xfeed_get(void) { return s_level; }

const char *xfeed_name(int level)
{
    static const char *const n[] = { "off", "light", "medium", "strong" };
    return level >= 0 && level <= XF_STRONG ? n[level] : "off";
}

void xfeed_init(void)
{
    uint8_t v = 0;
#ifndef XF_HOST
    nvs_handle_t h;
    if (nvs_open("media", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, "xfeed", &v) != ESP_OK) v = 0;
        nvs_close(h);
    }
#endif
    xfeed_set(v);
    s_save_at_us = 0;
#ifndef XF_HOST
    ESP_LOGI("xfeed", "headphone crossfeed %s", xfeed_name(v));
#endif
}

void xfeed_save_if_due(void)
{
    int64_t at = s_save_at_us;
    if (!at || now_us() < at) return;
    s_save_at_us = 0;
#ifndef XF_HOST
    nvs_handle_t h;
    if (nvs_open("media", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "xfeed", (uint8_t)s_level);
    nvs_commit(h);
    nvs_close(h);
#endif
}

/* ------------------------------------------------------------ the audio (the output's task only) */
static xf_coef_t s_c;
static float s_trim = 1.0f;
static float s_lo[2], s_hi[2], s_asis[2];
static uint32_t s_seen_ver = 0xFFFFFFFFu, s_seen_rate;
static int s_cur;                              /* the level the filters are set for */
static float s_mix;                            /* 0 = untouched ... 1 = crossfed */
static int s_want_after;                       /* -1, or a level to change to once faded out */

bool xfeed_active(void) { return s_mix > 0.0f; }

static void set_filters(int level, uint32_t rate)
{
    s_cur = level;
    memset(s_lo, 0, sizeof(s_lo));
    memset(s_hi, 0, sizeof(s_hi));
    memset(s_asis, 0, sizeof(s_asis));
    if (level == XF_OFF) return;
    coefs(level, (float)rate, &s_c);
    s_trim = powf(10.0f, xfeed_trim_db(level) / 20.0f);
}

bool xfeed_process(int32_t *pcm, int frames, uint32_t rate)
{
    if (rate == 0 || frames <= 0) return false;
    uint32_t ver = s_ver;
    if (rate != s_seen_rate) {                    /* a new stream: set straight away */
        s_seen_rate = rate;
        s_seen_ver = ver;
        set_filters(s_level, rate);
        s_mix = s_cur ? 1.0f : 0.0f;
    } else if (ver != s_seen_ver) {
        s_seen_ver = ver;
        if (s_cur == XF_OFF) { set_filters(s_level, rate); s_mix = 0.0f; }   /* fades in from untouched */
        else if (s_level != s_cur) s_want_after = 1;                          /* fade out, then change */
    }
    if (s_want_after && s_mix <= 0.0f) { set_filters(s_level, rate); s_want_after = 0; }
    const float target = (s_cur != XF_OFF && !s_want_after) ? 1.0f : 0.0f;
    if (s_mix <= 0.0f && target == 0.0f) return false;         /* off: untouched */

    const float step = 1.0f / (0.02f * (float)rate);           /* a 20 ms fade */
    const float in_scale = 1.0f / 2147483648.0f;
    float mix = s_mix;
    for (int f = 0; f < frames; f++) {
        if (mix != target) {
            mix += target > mix ? step : -step;
            if (mix > 1.0f) mix = 1.0f;
            if (mix < 0.0f) mix = 0.0f;
        }
        const float l = (float)pcm[2 * f] * in_scale, r = (float)pcm[2 * f + 1] * in_scale;
        for (int ch = 0; ch < 2; ch++) {
            const float in = ch ? r : l;
            s_lo[ch] = s_c.a0_lo * in + s_c.b1_lo * s_lo[ch];
            s_hi[ch] = s_c.a0_hi * in + s_c.a1_hi * s_asis[ch] + s_c.b1_hi * s_hi[ch];
            s_asis[ch] = in;
        }
        for (int ch = 0; ch < 2; ch++) {
            const float dry = ch ? r : l;
            const float wet = (s_hi[ch] + s_lo[ch ^ 1]) * s_trim;
            const float y = dry + mix * (wet - dry);
            pcm[2 * f + ch] = y >= 1.0f ? INT32_MAX : y < -1.0f ? INT32_MIN : (int32_t)(y * 2147483648.0f);
        }
    }
    s_mix = mix;
    for (int ch = 0; ch < 2; ch++) {                           /* no denormals in silence */
        if (fabsf(s_lo[ch]) < 1e-20f) s_lo[ch] = 0;
        if (fabsf(s_hi[ch]) < 1e-20f) s_hi[ch] = 0;
    }
    return true;
}

#ifdef XF_HOST
void xfeed_host_reset(void) { s_seen_rate = 0; s_mix = 0; s_want_after = 0; }
#endif
