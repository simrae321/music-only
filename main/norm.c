/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/* Level normalisation from ReplayGain tags (norm.h). Step 54. */
#include "norm.h"
#include <math.h>
#include <string.h>

#ifdef NORM_HOST
static inline int64_t now_us(void) { return 0; }
#else
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs.h"
static inline int64_t now_us(void) { return esp_timer_get_time(); }
#endif

static norm_cfg_t s_cfg;                 /* small, and written whole: read without a lock */
static volatile uint32_t s_ver;
static volatile int64_t s_save_at_us;

#define NORM_MAGIC 0x4E4F5231u           /* "NOR1" */
typedef struct { uint32_t magic; norm_cfg_t c; } norm_saved_t;

static float clampf(float v, float lo, float hi) { return v != v ? 0.0f : v < lo ? lo : v > hi ? hi : v; }

void norm_set(const norm_cfg_t *in)
{
    norm_cfg_t c = *in;
    if (c.mode > NORM_AUTO) c.mode = NORM_OFF;
    c.preamp_db = clampf(c.preamp_db, -15.0f, 15.0f);
    c.untagged_db = clampf(c.untagged_db, -20.0f, 0.0f);
    s_cfg = c;
    s_ver++;
    s_save_at_us = now_us() + 2000000;
    if (!s_save_at_us) s_save_at_us = 1;
}

void norm_get(norm_cfg_t *out) { *out = s_cfg; }
uint32_t norm_version(void) { return s_ver; }

void norm_init(void)
{
    norm_cfg_t c = { .mode = NORM_OFF, .preamp_db = 0.0f, .untagged_db = 0.0f };
#ifndef NORM_HOST
    nvs_handle_t h;
    if (nvs_open("media", NVS_READONLY, &h) == ESP_OK) {
        norm_saved_t sv;
        size_t len = sizeof(sv);
        if (nvs_get_blob(h, "norm", &sv, &len) == ESP_OK && len == sizeof(sv) && sv.magic == NORM_MAGIC) c = sv.c;
        nvs_close(h);
    }
#endif
    norm_set(&c);
    s_save_at_us = 0;
#ifndef NORM_HOST
    static const char *const modes[] = { "off", "track", "album", "auto" };
    ESP_LOGI("norm", "level normalisation %s (preamp %+.1f dB, untagged %+.1f dB)", modes[c.mode],
             (double)c.preamp_db, (double)c.untagged_db);
#endif
}

void norm_save_if_due(void)
{
    int64_t at = s_save_at_us;
    if (!at || now_us() < at) return;
    s_save_at_us = 0;
#ifndef NORM_HOST
    norm_saved_t sv = { .magic = NORM_MAGIC, .c = s_cfg };
    nvs_handle_t h;
    if (nvs_open("media", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "norm", &sv, sizeof(sv));
    nvs_commit(h);
    nvs_close(h);
#endif
}

const char *norm_src_name(norm_src_t s)
{
    static const char *const n[] = { "off", "track", "album", "untagged", "radio" };
    return s <= NSRC_RADIO ? n[s] : "off";
}

float norm_gain_db(const norm_tags_t *t, norm_src_t *src, bool *limited)
{
    norm_cfg_t c = s_cfg;
    *limited = false;
    if (c.mode == NORM_OFF) { *src = NSRC_OFF; return 0.0f; }
    if (t->radio) { *src = NSRC_RADIO; return 0.0f; }
    bool want_album = c.mode == NORM_ALBUM || (c.mode == NORM_AUTO && t->album_ok);
    float g, peak;
    if ((want_album && t->has_a) || (!t->has_t && t->has_a)) {     /* album, or album as the fallback */
        *src = NSRC_ALBUM;
        g = t->a_db + c.preamp_db;
        peak = t->a_peak > 0.0f ? t->a_peak : t->t_peak;
    } else if (t->has_t) {
        *src = NSRC_TRACK;
        g = t->t_db + c.preamp_db;
        peak = t->t_peak > 0.0f ? t->t_peak : t->a_peak;
    } else {
        *src = NSRC_UNTAGGED;
        return c.untagged_db;                                       /* 0 or less: can't clip */
    }
    if (peak > 0.0f) {                                              /* never above full scale at the peak */
        float most = -20.0f * log10f(peak);
        if (g > most) { g = most; *limited = true; }
    } else if (g > 0.0f) {                                          /* no peak tag: no boost */
        g = 0.0f;
        *limited = true;
    }
    return g;
}
