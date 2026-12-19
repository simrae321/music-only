/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * USB Audio Class 2 DAC driver - from the step 2 test-tone code.
 * Tested with the Topping E30 II at 44.1 - 192 kHz.
 * Audio comes from a pull function (the FLAC player, or the built-in tone).
 *
 * ESP-IDF limits that shaped this (see usb-audio-findings.md):
 *   - CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE=4096 (big audio descriptors)
 *   - FIFO split in usb_core.c (776-byte audio packets)
 *   - packets x interval <= 61 per isochronous transfer
 */
#include "eq.h"
#include "xfeed.h"
#include "usb_audio.h"
#include "usb_mic.h"
#include "out.h"                  /* g_out_raw */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "usb/usb_host.h"

static const char *TAG = "usb_audio";

#define TONE_HZ        1000.0f
#define TONE_DBFS      (-20.0f)

#define OUT_XFERS      4          /* transfers kept queued (4 x 4 ms = 16 ms of audio) */
#define OUT_PKTS       32         /* packets per transfer, one per 125 us microframe */
#define MAX_FRAMES_PKT 26         /* enough for 192 kHz (24 per packet + drift) */
#define FB_XFERS       2          /* feedback: packets x 8 microframes must be <= 61 */
#define FB_PKTS        4

static ua_log_fn s_log_cb;
static ua_change_fn s_change_cb;

static void ua_log(const char *fmt, ...)
{
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (s_log_cb) s_log_cb("%s", line);
    else ESP_LOGI(TAG, "%s", line);
}

static void changed(void)
{
    if (s_change_cb) s_change_cb();
}

/* ------------------------------------------------------------ commands to the audio task */
typedef enum { EV_NEW_DEV, EV_GONE, EV_PLAY, EV_STOP, EV_VOLUME } ev_kind_t;
typedef struct {
    ev_kind_t kind;
    uint32_t arg;
    ua_pull_fn pull;                 /* EV_PLAY: NULL = test tone */
    void *ctx;
    bool sync;                       /* caller waits on s_sync_done */
} ev_t;
static QueueHandle_t s_ev_q;
static SemaphoreHandle_t s_sync_lock, s_sync_done;
static esp_err_t s_sync_result;

static void post(ev_kind_t k, uint32_t arg)
{
    ev_t e = { .kind = k, .arg = arg };
    if (s_ev_q) xQueueSend(s_ev_q, &e, 0);
}

/* Post and wait for the audio task to finish handling it. */
static esp_err_t post_sync(ev_t *e)
{
    if (!s_ev_q) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_sync_lock, portMAX_DELAY);
    xSemaphoreTake(s_sync_done, 0);                  /* clear any stale signal */
    e->sync = true;
    s_sync_result = ESP_FAIL;
    esp_err_t r = ESP_ERR_TIMEOUT;
    if (xQueueSend(s_ev_q, e, pdMS_TO_TICKS(1000)) == pdTRUE &&
        xSemaphoreTake(s_sync_done, pdMS_TO_TICKS(5000)) == pdTRUE) {
        r = s_sync_result;
    }
    xSemaphoreGive(s_sync_lock);
    return r;
}

/* ------------------------------------------------------------ what we learned about the DAC */
typedef struct {
    bool ok;
    uint8_t ac_iface, clock_id;
    uint8_t as_iface, alt;
    uint8_t channels, subslot, bits;
    uint8_t ep_out, ep_fb;
    uint16_t out_mps;
    uint8_t fu_id;                   /* feature unit on the playback path, 0 if none */
    uint8_t fu_vol_ch, fu_mute_ch;   /* channel masks (bit 0 = master) with a settable volume / mute */
} uac_info_t;

typedef struct { uint32_t min, max, res; } rate_range_t;

static usb_host_client_handle_t s_client;
static usb_device_handle_t s_dev;
static uac_info_t s_uac;
static rate_range_t s_ranges[32];
static int s_nranges;
static bool s_claimed;
static char s_name[48];

bool usb_audio_rate_supported(uint32_t r)
{
    if (!s_dev) return false;
    for (int i = 0; i < s_nranges; i++) {
        const rate_range_t *g = &s_ranges[i];
        if (r < g->min || r > g->max) continue;
        if (g->res == 0) {
            if (r == g->min || r == g->max || g->min != g->max) return true;
        } else if ((r - g->min) % g->res == 0) {
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------ streaming state */
static usb_transfer_t *s_out[OUT_XFERS], *s_fb[FB_XFERS];
static volatile bool s_running;
static volatile int s_inflight;
static volatile uint32_t s_rate;
static volatile uint32_t s_fb_q16;              /* samples per microframe, 16.16 fixed point */
static uint32_t s_nominal_q16, s_acc;
static int s_frame_bytes;
static uint32_t s_mask;                         /* keeps the DAC's bit depth from a 32-bit sample */
static ua_pull_fn s_pull;
static void *s_pull_ctx;
static bool s_is_tone;
static int32_t s_pcm[MAX_FRAMES_PKT * 2];      /* one packet of stereo frames */

static float s_phase, s_phase_inc, s_amp;      /* test tone */

static volatile uint32_t s_pkts_sent, s_pkt_errs, s_fb_count, s_fb_bad, s_submit_errs, s_short;
/* diagnostics, logged every 10 s while streaming */
static volatile uint32_t s_capped;               /* packets cut short by the endpoint's size limit */
static volatile int64_t s_last_cb_us;
static volatile int32_t s_max_gap_us;            /* longest wait between OUT callbacks */
static volatile int32_t s_fb_min, s_fb_max;      /* feedback seen (16.16), this period */
static volatile int32_t s_gain_q30 = 1 << 30;      /* digital volume: applied in fill_out */
/* since the DAC was plugged in: dropouts the listener would hear (see ua_status_t) */
static volatile uint32_t s_drops, s_usb_glitches;
static volatile int64_t s_last_glitch_us, s_since_us, s_stream_t0_us;
static bool s_in_short, s_in_err;                /* in a run of them: one dropout, not many */
#define GLITCH_SETTLE_US 1000000                 /* a stream's first second: USB errors are expected */
#define GLITCH_GAP_US    14000                   /* OUT callbacks come every 4 ms with 16 ms queued: this late and it ran dry */
static volatile bool s_gain_unity = true;
static ua_tap_fn s_tap;                          /* the bit-perfect check (verify.h) */
static void *s_tap_ctx;
static int s_keep = 32;                          /* bits of each sample the DAC gets */

void usb_audio_set_tap(ua_tap_fn fn, void *ctx)
{
    s_tap_ctx = ctx;
    s_tap = fn;
}

static int tone_pull(int32_t *dst, int frames, void *ctx)
{
    (void)ctx;
    for (int f = 0; f < frames; f++) {
        int32_t v = (int32_t)(sinf(s_phase) * s_amp);
        s_phase += s_phase_inc;
        if (s_phase >= 6.2831853f) s_phase -= 6.2831853f;
        dst[2 * f] = v;
        dst[2 * f + 1] = v;
    }
    return frames;
}

static void inflight_add(int d) { __atomic_add_fetch(&s_inflight, d, __ATOMIC_SEQ_CST); }

/* Fill one OUT transfer, sizing each packet from the DAC's feedback and
 * taking the samples from the pull function. */
static void fill_out(usb_transfer_t *t)
{
    uint8_t *p = t->data_buffer;
    int total = 0;
    int max_frames = MAX_FRAMES_PKT;
    if (max_frames * s_frame_bytes > s_uac.out_mps) max_frames = s_uac.out_mps / s_frame_bytes;
    const int slot = s_uac.subslot, chans = s_uac.channels;
    const int top = 8 * (4 - slot);              /* which bytes of the 32-bit sample to send */

    for (int i = 0; i < OUT_PKTS; i++) {
        s_acc += s_fb_q16;
        int n = (int)(s_acc >> 16);
        s_acc &= 0xFFFF;
        if (n > max_frames) { n = max_frames; s_capped++; }

        int got = s_pull ? s_pull(s_pcm, n, s_pull_ctx) : 0;
        if (got < 0) got = 0;
        if (got < n) {
            memset(&s_pcm[got * 2], 0, (size_t)(n - got) * 2 * sizeof(int32_t));
            s_short += (uint32_t)(n - got);
            if (!s_in_short && !s_is_tone) {             /* (the player sends silence on purpose when it means to) */
                s_drops++;
                s_last_glitch_us = esp_timer_get_time();
            }
            s_in_short = true;
        } else {
            s_in_short = false;
        }
        unsigned changed = 0;
        if (!s_is_tone && !(g_out_raw & OUT_RAW_XFEED) && got > 0 && xfeed_process(s_pcm, got, s_rate)) changed |= UA_CHANGED_XFEED;   /* crossfeed */
        if (!s_is_tone && !(g_out_raw & OUT_RAW_EQ) && got > 0 && eq_process(s_pcm, got, s_rate)) changed |= UA_CHANGED_EQ;   /* room correction */
        const bool unity = s_gain_unity;
        if (!unity) {                                /* digital volume (DACs without their own) */
            const int64_t g = s_gain_q30;
            for (int k = 0; k < 2 * got; k++) s_pcm[k] = (int32_t)(((int64_t)s_pcm[k] * g) >> 30);
            changed |= UA_CHANGED_VOLUME;
        }
        if (s_tap && !s_is_tone && !g_out_raw) s_tap(s_pcm, got, changed, s_keep, s_tap_ctx);   /* what's about to be sent */
        for (int f = 0; f < n; f++) {
            for (int ch = 0; ch < chans; ch++) {
                uint32_t u = ch < 2 ? ((uint32_t)s_pcm[2 * f + ch] & s_mask) : 0;
                for (int b = 0; b < slot; b++) *p++ = (uint8_t)(u >> (top + 8 * b));
            }
        }
        t->isoc_packet_desc[i].num_bytes = n * s_frame_bytes;
        total += n * s_frame_bytes;
    }
    t->num_bytes = total;
}

static bool xfer_dead(const usb_transfer_t *t)
{
    return t->status == USB_TRANSFER_STATUS_NO_DEVICE || t->status == USB_TRANSFER_STATUS_CANCELED;
}

static void out_cb(usb_transfer_t *t)
{
    int64_t now = esp_timer_get_time();
    bool bad = false;
    if (s_last_cb_us) {
        int32_t gap = (int32_t)(now - s_last_cb_us);
        if (gap > s_max_gap_us) s_max_gap_us = gap;
        if (gap > GLITCH_GAP_US) bad = true;
    }
    s_last_cb_us = now;
    for (int i = 0; i < OUT_PKTS; i++) {
        if (t->isoc_packet_desc[i].status != USB_TRANSFER_STATUS_COMPLETED) { s_pkt_errs++; bad = true; }
    }
    if (bad && !xfer_dead(t) && !s_is_tone && now - s_stream_t0_us > GLITCH_SETTLE_US) {
        if (!s_in_err) {
            s_usb_glitches++;
            s_last_glitch_us = now;
        }
        s_in_err = true;
    } else {
        s_in_err = false;
    }
    s_pkts_sent += OUT_PKTS;
    if (s_running && !xfer_dead(t)) {
        fill_out(t);
        if (usb_host_transfer_submit(t) == ESP_OK) return;
        s_submit_errs++;
    }
    inflight_add(-1);
}

static void fb_cb(usb_transfer_t *t)
{
    for (int i = 0; i < FB_PKTS; i++) {
        const usb_isoc_packet_desc_t *d = &t->isoc_packet_desc[i];
        if (d->status != USB_TRANSFER_STATUS_COMPLETED || d->actual_num_bytes < 3) continue;
        const uint8_t *b = t->data_buffer + i * 4;
        uint32_t v = b[0] | (b[1] << 8) | (b[2] << 16) | (d->actual_num_bytes >= 4 ? ((uint32_t)b[3] << 24) : 0);
        uint32_t lo = s_nominal_q16 - s_nominal_q16 / 50, hi = s_nominal_q16 + s_nominal_q16 / 50;
        if ((int32_t)v < s_fb_min || s_fb_min == 0) s_fb_min = (int32_t)v;
        if ((int32_t)v > s_fb_max) s_fb_max = (int32_t)v;
        if (v >= lo && v <= hi) {
            s_fb_q16 = v;
            s_fb_count++;
        } else {
            s_fb_bad++;
        }
    }
    if (s_running && !xfer_dead(t)) {
        if (usb_host_transfer_submit(t) == ESP_OK) return;
        s_submit_errs++;
    }
    inflight_add(-1);
}

/* ------------------------------------------------------------ control requests */
static usb_transfer_t *s_ctrl;
static SemaphoreHandle_t s_ctrl_done;

static void ctrl_cb(usb_transfer_t *t)
{
    (void)t;
    xSemaphoreGive(s_ctrl_done);
}

static esp_err_t ctrl(uint8_t bm, uint8_t req, uint16_t val, uint16_t idx, void *data, uint16_t len, int *got)
{
    usb_setup_packet_t *sp = (usb_setup_packet_t *)s_ctrl->data_buffer;
    sp->bmRequestType = bm;
    sp->bRequest = req;
    sp->wValue = val;
    sp->wIndex = idx;
    sp->wLength = len;
    bool in = (bm & 0x80) != 0;
    if (!in && len) memcpy(s_ctrl->data_buffer + sizeof(usb_setup_packet_t), data, len);
    int mps = 64;
    s_ctrl->num_bytes = sizeof(usb_setup_packet_t) + (in ? ((len + mps - 1) / mps) * mps : len);
    s_ctrl->device_handle = s_dev;
    s_ctrl->bEndpointAddress = 0;
    s_ctrl->callback = ctrl_cb;
    s_ctrl->context = NULL;
    s_ctrl->timeout_ms = 1000;

    esp_err_t e = usb_host_transfer_submit_control(s_client, s_ctrl);
    if (e != ESP_OK) return e;
    if (xSemaphoreTake(s_ctrl_done, pdMS_TO_TICKS(2000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (s_ctrl->status != USB_TRANSFER_STATUS_COMPLETED) return ESP_FAIL;
    int n = s_ctrl->actual_num_bytes - (int)sizeof(usb_setup_packet_t);
    if (n < 0) n = 0;
    if (n > len) n = len;
    if (in && data) memcpy(data, s_ctrl->data_buffer + sizeof(usb_setup_packet_t), n);
    if (got) *got = n;
    return ESP_OK;
}

static esp_err_t set_interface(uint8_t iface, uint8_t alt)
{
    return ctrl(0x01, 0x0B, alt, iface, NULL, 0, NULL);
}

static uint16_t clock_index(void) { return ((uint16_t)s_uac.clock_id << 8) | s_uac.ac_iface; }

static esp_err_t set_rate(uint32_t hz)
{
    uint8_t d[4] = { hz & 0xFF, (hz >> 8) & 0xFF, (hz >> 16) & 0xFF, hz >> 24 };
    return ctrl(0x21, 0x01, 0x0100, clock_index(), d, 4, NULL);           /* CUR, sample freq */
}

static uint32_t get_rate(void)
{
    uint8_t d[4] = {0};
    if (ctrl(0xA1, 0x01, 0x0100, clock_index(), d, 4, NULL) != ESP_OK) return 0;
    return d[0] | (d[1] << 8) | (d[2] << 16) | ((uint32_t)d[3] << 24);
}

static void read_rate_ranges(void)
{
    static uint8_t d[2 + 12 * 32];
    int got = 0;
    s_nranges = 0;
    if (ctrl(0xA1, 0x02, 0x0100, clock_index(), d, 2, &got) != ESP_OK || got < 2) {
        ua_log("Could not ask the DAC for its sample rates");
        return;
    }
    int n = d[0] | (d[1] << 8);
    if (n > 32) n = 32;
    if (ctrl(0xA1, 0x02, 0x0100, clock_index(), d, 2 + 12 * n, &got) != ESP_OK) {
        ua_log("Could not read the sample-rate list");
        return;
    }
    n = (got - 2) / 12;
    char line[200];
    int o = snprintf(line, sizeof(line), "DAC sample rates:");
    for (int i = 0; i < n; i++) {
        const uint8_t *r = d + 2 + i * 12;
        rate_range_t *g = &s_ranges[s_nranges++];
        g->min = r[0] | (r[1] << 8) | (r[2] << 16) | ((uint32_t)r[3] << 24);
        g->max = r[4] | (r[5] << 8) | (r[6] << 16) | ((uint32_t)r[7] << 24);
        g->res = r[8] | (r[9] << 8) | (r[10] << 16) | ((uint32_t)r[11] << 24);
        if (o < (int)sizeof(line) - 16) {
            if (g->min == g->max) o += snprintf(line + o, sizeof(line) - o, " %lu", (unsigned long)g->min);
            else o += snprintf(line + o, sizeof(line) - o, " %lu-%lu", (unsigned long)g->min, (unsigned long)g->max);
        }
    }
    ESP_LOGI(TAG, "%s", line);
}

/* ------------------------------------------------------------ volume */
#define DIG_MIN  (-80 * 256)                         /* digital volume: -80 dB ... 0 dB in 0.5 dB steps */
static bool s_vol_hw;
static int32_t s_vol_min = DIG_MIN, s_vol_max = 0, s_vol_res = 128, s_vol_now;
static bool s_mute_now;
static volatile int32_t s_vol_want;                   /* what the app asked for */
static volatile bool s_mute_want, s_vol_asked, s_vol_pending;

static uint16_t fu_index(void) { return ((uint16_t)s_uac.fu_id << 8) | s_uac.ac_iface; }

/* The DAC's volume range and setting, for the first channel that has one. */
static void probe_volume(void)
{
    s_vol_hw = false;
    if (!s_uac.fu_id) { ESP_LOGI(TAG, "no volume control in the DAC: digital volume"); return; }
    int ch = 0;
    while (ch < 8 && !(s_uac.fu_vol_ch & (1u << ch))) ch++;
    uint8_t d[2 + 6 * 4];
    int got = 0;
    if (ctrl(0xA1, 0x02, (uint16_t)(0x0200 | ch), fu_index(), d, sizeof(d), &got) != ESP_OK || got < 8) {
        ESP_LOGW(TAG, "DAC volume range unreadable: digital volume");
        return;
    }
    int n = d[0] | (d[1] << 8);
    if (n < 1) return;
    int last = (got - 2) / 6 - 1;
    if (last > n - 1) last = n - 1;
    s_vol_min = (int16_t)(d[2] | (d[3] << 8));
    s_vol_max = (int16_t)(d[2 + 6 * last + 2] | (d[2 + 6 * last + 3] << 8));
    s_vol_res = (int16_t)(d[6] | (d[7] << 8));
    if (s_vol_res <= 0) s_vol_res = 256;
    if (s_vol_min >= s_vol_max) return;
    uint8_t c[2];
    if (ctrl(0xA1, 0x01, (uint16_t)(0x0200 | ch), fu_index(), c, 2, &got) == ESP_OK && got == 2)
        s_vol_now = (int16_t)(c[0] | (c[1] << 8));
    s_vol_hw = true;
    ESP_LOGI(TAG, "DAC volume control: %.1f to %.1f dB in %.2f dB steps, now %.1f dB",
             s_vol_min / 256.0, s_vol_max / 256.0, s_vol_res / 256.0, s_vol_now / 256.0);
}

/* Apply what the app asked for (audio task). */
static void apply_volume(void)
{
    s_vol_pending = false;
    if (!s_vol_asked) {                               /* nothing asked yet: leave the DAC as it is */
        if (!s_vol_hw) { s_vol_now = 0; s_gain_unity = true; }
        return;
    }
    int32_t want = s_vol_want;
    bool mute = s_mute_want;
    if (want > s_vol_max) want = s_vol_max;
    if (want < s_vol_min) want = s_vol_min;
    if (s_vol_res > 0) want = s_vol_min + ((want - s_vol_min + s_vol_res / 2) / s_vol_res) * s_vol_res;
    if (s_vol_hw && s_dev) {
        for (int ch = 0; ch < 8; ch++) {
            if (!(s_uac.fu_vol_ch & (1u << ch))) continue;
            int32_t v = (mute && !s_uac.fu_mute_ch) ? s_vol_min : want;     /* no mute control: turn it right down */
            uint8_t d[2] = { (uint8_t)(v & 0xFF), (uint8_t)((v >> 8) & 0xFF) };
            ctrl(0x21, 0x01, (uint16_t)(0x0200 | ch), fu_index(), d, 2, NULL);
        }
        for (int ch = 0; ch < 8; ch++) {
            if (!(s_uac.fu_mute_ch & (1u << ch))) continue;
            uint8_t m = mute ? 1 : 0;
            ctrl(0x21, 0x01, (uint16_t)(0x0100 | ch), fu_index(), &m, 1, NULL);
        }
        s_gain_unity = true;
    } else {
        double g = mute ? 0.0 : pow(10.0, (want / 256.0) / 20.0);
        s_gain_q30 = (int32_t)(g * (double)(1 << 30));
        s_gain_unity = !mute && want >= 0;
    }
    s_vol_now = want;
    s_mute_now = mute;
}

/* ------------------------------------------------------------ descriptor parsing */
typedef struct {
    bool active;
    uint8_t iface, alt, channels, subslot, bits, ep_out, ep_fb;
    uint16_t mps;
    uint32_t formats;
} cand_t;

static int cand_score(const cand_t *c)
{
    if (!c->active || !(c->formats & 1) || !c->ep_out || !c->subslot) return 0;
    if (c->bits == 24) return 3;
    if (c->bits == 32) return 2;
    return 1;
}

static void consider(cand_t *c, uac_info_t *best, int *best_score)
{
    int s = cand_score(c);
    if (s > *best_score) {
        *best_score = s;
        best->as_iface = c->iface; best->alt = c->alt;
        best->channels = c->channels ? c->channels : 2;
        best->subslot = c->subslot; best->bits = c->bits;
        best->ep_out = c->ep_out; best->ep_fb = c->ep_fb; best->out_mps = c->mps;
    }
    c->active = false;
}

static bool parse_uac2(const usb_config_desc_t *cfg, uac_info_t *u)
{
    memset(u, 0, sizeof(*u));
    const uint8_t *p = (const uint8_t *)cfg, *end = p + cfg->wTotalLength;
    uint8_t cls = 0, sub = 0, proto = 0;
    bool have_clock = false, have_ac = false;
    int best = 0;
    cand_t c = {0};
    uint8_t usb_it = 0;                              /* the input terminal fed by USB (playback) */
    struct { uint8_t id, src, vol, mute; } fu[8];
    int nfu = 0;

    while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end) {
        uint8_t len = p[0], type = p[1];
        if (type == 0x04 && len >= 9) {
            consider(&c, u, &best);
            cls = p[5]; sub = p[6]; proto = p[7];
            if (cls == 1 && sub == 1 && proto == 0x20 && !have_ac) { u->ac_iface = p[2]; have_ac = true; }
            if (cls == 1 && sub == 2 && proto == 0x20 && p[3] > 0) {
                memset(&c, 0, sizeof(c));
                c.active = true; c.iface = p[2]; c.alt = p[3];
            }
        } else if (type == 0x24 && cls == 1 && proto == 0x20 && len >= 3) {
            if (sub == 1 && p[2] == 0x0A && len >= 8 && !have_clock) { u->clock_id = p[3]; have_clock = true; }
            if (sub == 1 && p[2] == 0x02 && len >= 17 && (p[4] | (p[5] << 8)) == 0x0101 && !usb_it) usb_it = p[3];
            if (sub == 1 && p[2] == 0x06 && len >= 10 && nfu < 8) {     /* feature unit: per-channel controls */
                int nch = (len - 6) / 4;                   /* master + channels */
                uint8_t vol = 0, mute = 0;
                for (int ch = 0; ch < nch && ch < 8; ch++) {
                    const uint8_t *b = p + 5 + 4 * ch;
                    if ((b[0] & 0x0C) == 0x0C) vol |= (uint8_t)(1u << ch);   /* volume: host can set it */
                    if ((b[0] & 0x03) == 0x03) mute |= (uint8_t)(1u << ch);
                }
                fu[nfu].id = p[3]; fu[nfu].src = p[4]; fu[nfu].vol = vol; fu[nfu].mute = mute;
                nfu++;
            }
            if (sub == 2 && c.active && p[2] == 0x01 && len >= 16) {
                c.formats = p[6] | (p[7] << 8) | (p[8] << 16) | ((uint32_t)p[9] << 24);
                c.channels = p[10];
            }
            if (sub == 2 && c.active && p[2] == 0x02 && len >= 6) { c.subslot = p[4]; c.bits = p[5]; }
        } else if (type == 0x05 && len >= 7 && c.active && (p[3] & 3) == 1) {
            uint8_t addr = p[2], attr = p[3];
            if (!(addr & 0x80)) { c.ep_out = addr; c.mps = (p[4] | (p[5] << 8)) & 0x7FF; }
            else if (((attr >> 4) & 3) == 1) c.ep_fb = addr;
        }
        p += len;
    }
    consider(&c, u, &best);
    for (int i = 0; i < nfu && usb_it; i++) {        /* the one on the way from USB to the outputs */
        if (fu[i].src == usb_it && fu[i].vol) {
            u->fu_id = fu[i].id;
            u->fu_vol_ch = fu[i].vol;
            u->fu_mute_ch = fu[i].mute;
            break;
        }
    }
    u->ok = best > 0 && have_ac && have_clock;
    return u->ok;
}

/* ------------------------------------------------------------ start / stop */
static void free_transfers(void)
{
    for (int i = 0; i < OUT_XFERS; i++) if (s_out[i]) { usb_host_transfer_free(s_out[i]); s_out[i] = NULL; }
    for (int i = 0; i < FB_XFERS; i++) if (s_fb[i]) { usb_host_transfer_free(s_fb[i]); s_fb[i] = NULL; }
}

static bool alloc_transfers(void)
{
    s_frame_bytes = s_uac.channels * s_uac.subslot;
    int pkt_cap = MAX_FRAMES_PKT * s_frame_bytes;
    if (pkt_cap > s_uac.out_mps) pkt_cap = s_uac.out_mps;
    for (int i = 0; i < OUT_XFERS; i++) {
        if (usb_host_transfer_alloc(OUT_PKTS * pkt_cap, OUT_PKTS, &s_out[i]) != ESP_OK) return false;
        s_out[i]->device_handle = s_dev;
        s_out[i]->bEndpointAddress = s_uac.ep_out;
        s_out[i]->callback = out_cb;
    }
    if (s_uac.ep_fb) {
        for (int i = 0; i < FB_XFERS; i++) {
            if (usb_host_transfer_alloc(FB_PKTS * 4, FB_PKTS, &s_fb[i]) != ESP_OK) return false;
            s_fb[i]->device_handle = s_dev;
            s_fb[i]->bEndpointAddress = s_uac.ep_fb;
            s_fb[i]->callback = fb_cb;
        }
    }
    return true;
}

static void wait_drained(void)
{
    for (int i = 0; i < 100 && __atomic_load_n(&s_inflight, __ATOMIC_SEQ_CST) > 0; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_inflight > 0) ESP_LOGW(TAG, "%d transfers still in flight after 1 s", s_inflight);
}

static void stream_stop(bool device_present)
{
    if (!s_running && s_inflight == 0 && s_rate == 0) return;
    s_running = false;
    wait_drained();
    if (device_present) set_interface(s_uac.as_iface, 0);
    s_rate = 0;
    s_stream_t0_us = 0;
    s_pull = NULL;
    s_is_tone = false;
}

static esp_err_t stream_start(uint32_t hz, ua_pull_fn pull, void *ctx)
{
    stream_stop(true);

    if (set_rate(hz) != ESP_OK) {
        ua_log("DAC refused %lu Hz", (unsigned long)hz);
        return ESP_FAIL;
    }
    vTaskDelay(pdMS_TO_TICKS(50));                    /* let the DAC's clock settle */
    uint32_t now = get_rate();
    ESP_LOGI(TAG, "Clock set to %lu Hz (DAC reports %lu)", (unsigned long)hz, (unsigned long)now);

    if (set_interface(s_uac.as_iface, s_uac.alt) != ESP_OK) {
        ua_log("Could not select streaming setting %u", s_uac.alt);
        return ESP_FAIL;
    }
    if (!s_claimed) {
        esp_err_t e = usb_host_interface_claim(s_client, s_dev, s_uac.as_iface, s_uac.alt);
        if (e != ESP_OK) {
            ua_log("Could not claim the streaming interface (%s)", esp_err_to_name(e));
            return e;
        }
        s_claimed = true;
    }

    s_nominal_q16 = (uint32_t)(((uint64_t)hz << 16) / 8000);    /* per 125 us microframe */
    s_fb_q16 = s_nominal_q16;
    s_acc = 0;
    s_is_tone = (pull == NULL);
    if (s_is_tone) {
        s_phase = 0;
        s_phase_inc = 6.2831853f * TONE_HZ / (float)hz;
        s_amp = 2147483647.0f * powf(10.0f, TONE_DBFS / 20.0f);
        s_pull = tone_pull;
        s_pull_ctx = NULL;
    } else {
        s_pull = pull;
        s_pull_ctx = ctx;
    }
    int keep = s_uac.bits < 32 ? s_uac.bits : 32;
    if (keep > s_uac.subslot * 8) keep = s_uac.subslot * 8;
    s_mask = keep >= 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> keep);
    s_keep = keep;
    s_pkts_sent = s_pkt_errs = s_fb_count = s_fb_bad = s_submit_errs = s_short = 0;
    s_capped = 0; s_last_cb_us = 0; s_max_gap_us = 0; s_fb_min = s_fb_max = 0;
    s_rate = hz;
    s_in_short = s_in_err = false;
    s_stream_t0_us = esp_timer_get_time();

    s_running = true;
    for (int i = 0; i < OUT_XFERS; i++) {
        fill_out(s_out[i]);
        inflight_add(1);
        if (usb_host_transfer_submit(s_out[i]) != ESP_OK) { inflight_add(-1); s_submit_errs++; }
    }
    for (int i = 0; i < FB_XFERS && s_fb[i]; i++) {
        s_fb[i]->num_bytes = FB_PKTS * 4;
        for (int k = 0; k < FB_PKTS; k++) s_fb[i]->isoc_packet_desc[k].num_bytes = 4;
        inflight_add(1);
        if (usb_host_transfer_submit(s_fb[i]) != ESP_OK) { inflight_add(-1); s_submit_errs++; }
    }
    if (s_is_tone) ua_log("Test tone: 1 kHz at %lu Hz", (unsigned long)hz);
    else ESP_LOGI(TAG, "Streaming at %lu Hz", (unsigned long)hz);
    return ESP_OK;
}

/* ------------------------------------------------------------ device arrival / removal */
static bool has_audio_interface(const usb_config_desc_t *cd)
{
    const uint8_t *p = (const uint8_t *)cd, *end = p + cd->wTotalLength;
    while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end) {
        if (p[1] == 0x04 && p[0] >= 9 && p[5] == 0x01) return true;
        p += p[0];
    }
    return false;
}

static void dac_open(uint8_t addr)
{
    if (s_dev) return;                               /* one DAC at a time */
    if (usb_host_device_open(s_client, addr, &s_dev) != ESP_OK) {
        s_dev = NULL;
        return;
    }
    const usb_config_desc_t *cd;
    usb_device_info_t info;
    char prod[48] = "";
    usb_host_device_info(s_dev, &info);
    if (info.str_desc_product) {
        int n = (info.str_desc_product->bLength - 2) / 2, o = 0;
        for (int i = 0; i < n && o < (int)sizeof(prod) - 1; i++) {
            uint16_t ch = info.str_desc_product->wData[i];
            prod[o++] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : '?';
        }
        prod[o] = 0;
    }

    bool got_cfg = usb_host_get_active_config_descriptor(s_dev, &cd) == ESP_OK;
    if (!got_cfg || !parse_uac2(cd, &s_uac)) {
        /* Not ours (a USB drive, a hub or a microphone, say): close quietly unless it's a
         * playback device we can't drive. Microphones are usb_mic.c's. */
        if (got_cfg && has_audio_interface(cd) && !usb_mic_is_input_only(cd)) ua_log("'%s' is an audio device this player can't drive (not UAC2)", prod);
        usb_host_device_close(s_client, s_dev);
        s_dev = NULL;
        return;
    }
    ESP_LOGI(TAG, "DAC %s: interface %u alt %u, %u-bit in %u-byte slots, OUT 0x%02X (%u bytes), feedback 0x%02X, clock %u",
             prod, s_uac.as_iface, s_uac.alt, s_uac.bits, s_uac.subslot,
             s_uac.ep_out, s_uac.out_mps, s_uac.ep_fb, s_uac.clock_id);
    if (info.speed != USB_SPEED_HIGH) ua_log("DAC is not connected at high speed");

    if (!alloc_transfers()) {
        ua_log("Out of USB memory for the DAC");
        free_transfers();
        usb_host_device_close(s_client, s_dev);
        s_dev = NULL;
        return;
    }
    read_rate_ranges();
    s_vol_min = DIG_MIN; s_vol_max = 0; s_vol_res = 128; s_vol_now = 0; s_mute_now = false;
    probe_volume();
    apply_volume();                                  /* the saved volume, if the app set one */
    set_interface(s_uac.as_iface, 0);
    strlcpy(s_name, prod[0] ? prod : "USB DAC", sizeof(s_name));
    s_drops = s_usb_glitches = 0;                    /* its own record starts now */
    s_last_glitch_us = 0;
    s_since_us = esp_timer_get_time();
    ua_log("DAC connected: %s", s_name);
    changed();
}

static void dac_gone(void)
{
    if (!s_dev) return;
    s_running = false;
    wait_drained();
    if (s_claimed) {
        usb_host_interface_release(s_client, s_dev, s_uac.as_iface);
        s_claimed = false;
    }
    free_transfers();
    usb_host_device_close(s_client, s_dev);
    s_dev = NULL;
    s_rate = 0;
    s_stream_t0_us = 0;
    s_nranges = 0;
    s_vol_hw = false;
    ua_log("DAC unplugged");
    changed();
}

/* ------------------------------------------------------------ tasks */
static void client_event_cb(const usb_host_client_event_msg_t *msg, void *arg)
{
    (void)arg;
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        post(EV_NEW_DEV, msg->new_dev.address);
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE && msg->dev_gone.dev_hdl == s_dev) {
        s_running = false;                       /* stop resubmitting straight away */
        post(EV_GONE, 0);
    }
}

/* Runs every USB callback for this client (transfers and device events). */
static void client_task(void *arg)
{
    TaskHandle_t audio = (TaskHandle_t)arg;
    usb_host_client_config_t cc = {
        .is_synchronous = false,
        .max_num_event_msg = 8,
        .async = { .client_event_callback = client_event_cb, .callback_arg = NULL },
    };
    ESP_ERROR_CHECK(usb_host_client_register(&cc, &s_client));
    ESP_ERROR_CHECK(usb_host_transfer_alloc(512, 0, &s_ctrl));
    xTaskNotifyGive(audio);
    for (;;) usb_host_client_handle_events(s_client, portMAX_DELAY);
}

/* Every 10 s while streaming: what the USB side is doing (to chase glitches). The OUT
 * callbacks should come every 4 ms; a gap near 16 ms means the DAC ran out of queued audio. */
static void stats_log(void)
{
    if (!s_running || !s_rate || s_is_tone) return;
    static uint32_t last_sent, last_errs, last_short, last_capped, last_fbbad, last_sub;
    uint32_t sent = s_pkts_sent, errs = s_pkt_errs, sh = s_short, cap = s_capped, fbb = s_fb_bad, sub = s_submit_errs;
    if (sent < last_sent) last_sent = last_errs = last_short = last_capped = last_fbbad = last_sub = 0;   /* restarted */
    ESP_LOGI(TAG, "%lu Hz: %lu packets, %lu errors, %lu cut short, %lu frames missing, %lu submit errors, "
                  "feedback %.3f..%.3f (nominal %.3f, %lu rejected), longest gap %.1f ms, max packet %u",
             (unsigned long)s_rate, (unsigned long)(sent - last_sent), (unsigned long)(errs - last_errs),
             (unsigned long)(cap - last_capped), (unsigned long)(sh - last_short), (unsigned long)(sub - last_sub),
             s_fb_min / 65536.0, s_fb_max / 65536.0, s_nominal_q16 / 65536.0, (unsigned long)(fbb - last_fbbad),
             s_max_gap_us / 1000.0, (unsigned)s_uac.out_mps);
    last_sent = sent; last_errs = errs; last_short = sh; last_capped = cap; last_fbbad = fbb; last_sub = sub;
    s_max_gap_us = 0;
    s_fb_min = s_fb_max = 0;
}

/* Does everything slow: opening the DAC, control requests, start/stop. */
static void audio_task(void *arg)
{
    (void)arg;
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    for (;;) {
        ev_t e;
        if (xQueueReceive(s_ev_q, &e, pdMS_TO_TICKS(10000)) != pdTRUE) {
            stats_log();
            continue;
        }
        switch (e.kind) {
        case EV_NEW_DEV: dac_open((uint8_t)e.arg); break;
        case EV_GONE:    dac_gone(); break;
        case EV_PLAY: {
            esp_err_t r = ESP_ERR_INVALID_STATE;
            if (s_dev) { r = stream_start(e.arg, e.pull, e.ctx); changed(); }
            if (e.sync) { s_sync_result = r; xSemaphoreGive(s_sync_done); }
            break;
        }
        case EV_VOLUME:
            if (s_dev) { apply_volume(); changed(); }
            else s_vol_pending = false;
            break;
        case EV_STOP:
            if (s_dev && s_rate) {
                bool was_tone = s_is_tone;
                stream_stop(true);
                if (was_tone) ua_log("Tone stopped (%lu packets, %lu errors)",
                                     (unsigned long)s_pkts_sent, (unsigned long)s_pkt_errs);
                changed();
            }
            if (e.sync) { s_sync_result = ESP_OK; xSemaphoreGive(s_sync_done); }
            break;
        }
    }
}

/* ------------------------------------------------------------ public */
esp_err_t usb_audio_start(ua_log_fn log, ua_change_fn on_change)
{
    s_log_cb = log;
    s_change_cb = on_change;
    s_ev_q = xQueueCreate(8, sizeof(ev_t));
    s_ctrl_done = xSemaphoreCreateBinary();
    s_sync_lock = xSemaphoreCreateMutex();
    s_sync_done = xSemaphoreCreateBinary();
    if (!s_ev_q || !s_ctrl_done || !s_sync_lock || !s_sync_done) return ESP_ERR_NO_MEM;

    TaskHandle_t audio;
    xTaskCreate(audio_task, "usb_audio", 8192, NULL, 5, &audio);   /* also updates the DAC label */
    xTaskCreate(client_task, "ua_client", 6144, audio, 24, NULL);   /* the OUT callbacks: the top, above lwIP (18) and ESP-Hosted (23); was 10 */
    return ESP_OK;
}

void usb_audio_play_tone(uint32_t hz) { post(EV_PLAY, hz); }

void usb_audio_set_volume(int32_t db256, bool mute)
{
    s_vol_want = db256;
    s_mute_want = mute;
    s_vol_asked = true;
    if (!s_vol_pending && s_ev_q) {                  /* while dragging: one request at a time, latest value wins */
        s_vol_pending = true;
        ev_t e = { .kind = EV_VOLUME };
        if (xQueueSend(s_ev_q, &e, 0) != pdTRUE) s_vol_pending = false;
    }
}

esp_err_t usb_audio_stream_start(uint32_t hz, ua_pull_fn pull, void *ctx)
{
    if (!pull) return ESP_ERR_INVALID_ARG;
    ev_t e = { .kind = EV_PLAY, .arg = hz, .pull = pull, .ctx = ctx };
    return post_sync(&e);
}

void usb_audio_stream_stop(void)
{
    ev_t e = { .kind = EV_STOP };
    post_sync(&e);
}

void usb_audio_get_status(ua_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->present = s_dev != NULL;
    if (!out->present) return;
    strlcpy(out->name, s_name, sizeof(out->name));
    out->bits = s_uac.bits;
    out->rate = s_rate;
    out->tone = s_is_tone;
    out->short_frames = s_short;
    out->dac_hz = (double)s_fb_q16 * 8000.0 / 65536.0;
    out->pkts = s_pkts_sent;
    out->pkt_errs = s_pkt_errs;
    out->fb_ok = s_fb_count;
    out->fb_bad = s_fb_bad;
    out->submit_errs = s_submit_errs;
    out->vol_hw = s_vol_hw;
    out->vol_min = s_vol_min;
    out->vol_max = s_vol_max;
    out->vol_res = s_vol_res;
    out->vol = s_vol_now;
    out->mute = s_mute_now;
    out->drops = s_drops;
    out->usb_glitches = s_usb_glitches;
    out->last_glitch_us = s_last_glitch_us;
    out->since_us = s_since_us;
    out->stream_us = s_rate ? s_stream_t0_us : 0;
    int n = s_nranges < 16 ? s_nranges : 16;
    for (int i = 0; i < n; i++) {
        out->rate_min[i] = s_ranges[i].min;
        out->rate_max[i] = s_ranges[i].max;
    }
    out->nrates = (uint8_t)n;
}
