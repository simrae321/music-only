/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * A USB measurement microphone: see usb_mic.h.
 *
 * USB Audio Class 1 recording: an AudioStreaming interface whose alternate setting has an
 * isochronous IN endpoint and a Type I PCM format. The mic sends one packet a millisecond
 * (full speed), about rate/1000 frames each; the first channel is kept.
 * The sample rate is set on the endpoint (UAC1 SET_CUR SAMPLING_FREQ) only if the mic says
 * it can be (most mics have one rate and don't).
 */
#include "usb_mic.h"
#include <string.h>
#include <math.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

static const char *TAG = "usb_mic";

#define XFERS        4            /* transfers kept queued */
#define PKTS         8            /* packets per transfer: 8 ms at full speed */
#define RING_SECS    8            /* recorded samples kept for a reader */
#define WANT_RATE    48000

typedef struct {
    bool ok;
    uint8_t iface, alt;
    uint8_t ep_in;
    uint16_t mps;
    uint8_t channels, subframe, bits;
    uint32_t rate;                /* the one chosen */
    bool rate_settable;           /* the endpoint has a sampling-frequency control */
} mic_info_t;

/* ------------------------------------------------------------ state */
static usb_host_client_handle_t s_client;
static usb_device_handle_t s_dev;
static mic_info_t s_mic;
static char s_name[48];
static char s_problem[80];
static bool s_claimed;

static usb_transfer_t *s_x[XFERS];
static usb_transfer_t *s_ctrl;
static SemaphoreHandle_t s_ctrl_done;
static QueueHandle_t s_ev_q;

static volatile bool s_running;
static volatile int s_inflight;
static volatile int64_t s_listen_until_us;

/* the ring of recorded samples (PSRAM) */
static float *s_ring;
static uint32_t s_ring_len;
static volatile uint64_t s_wpos;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* levels */
static float s_blk_peak;
static double s_blk_sq;
static uint32_t s_blk_n, s_blk_len;
static volatile float s_peak_db = -120.0f, s_rms_db = -120.0f, s_hold_db = -120.0f;
static volatile uint32_t s_clipped, s_packets, s_errors;

typedef enum { EV_NEW_DEV, EV_GONE, EV_TICK } ev_kind_t;
typedef struct { ev_kind_t kind; uint8_t addr; } ev_t;

/* ------------------------------------------------------------ descriptors */
static uint32_t rd24(const uint8_t *p) { return p[0] | (p[1] << 8) | ((uint32_t)p[2] << 16); }

typedef struct {
    bool active;
    uint8_t iface, alt;
    bool pcm;
    uint8_t ep_in; uint16_t mps; bool settable;
    uint8_t channels, subframe, bits;
    uint32_t rates[16]; int nrates;
    uint32_t cont_lo, cont_hi;    /* a continuous range (nrates 0) */
} cand_t;

static uint32_t cand_rate(const cand_t *c)
{
    if (c->nrates == 0) {
        if (c->cont_hi == 0) return 0;
        if (WANT_RATE >= c->cont_lo && WANT_RATE <= c->cont_hi) return WANT_RATE;
        return c->cont_hi;
    }
    uint32_t best = 0;
    for (int i = 0; i < c->nrates; i++) {
        if (c->rates[i] == WANT_RATE) return WANT_RATE;
        if (c->rates[i] == 44100 && best != 44100) best = 44100;
        else if (best != 44100 && c->rates[i] > best) best = c->rates[i];
    }
    return best;
}

/* A score for a recording setting: 48 kHz first, then more bits, then fewer channels. */
static int cand_score(const cand_t *c)
{
    if (!c->active || !c->pcm || !c->ep_in || !c->mps || !c->subframe || c->subframe > 4 || !c->channels) return 0;
    uint32_t r = cand_rate(c);
    if (r < 8000 || r > 96000) return 0;
    int s = 100;
    if (r == WANT_RATE) s += 1000; else if (r == 44100) s += 500;
    s += c->bits * 4;
    s -= c->channels;
    return s;
}

static void consider(cand_t *c, mic_info_t *best, int *best_score)
{
    int s = cand_score(c);
    if (s > *best_score) {
        *best_score = s;
        best->iface = c->iface; best->alt = c->alt;
        best->ep_in = c->ep_in; best->mps = c->mps;
        best->channels = c->channels; best->subframe = c->subframe;
        best->bits = c->bits ? c->bits : (uint8_t)(c->subframe * 8);
        best->rate = cand_rate(c);
        best->rate_settable = c->settable && (c->nrates != 1);
    }
    c->active = false;
}

/* Finds the best UAC1 recording setting. Returns false if there isn't one. */
static bool parse_uac1_in(const usb_config_desc_t *cfg, mic_info_t *m)
{
    memset(m, 0, sizeof(*m));
    const uint8_t *p = (const uint8_t *)cfg, *end = p + cfg->wTotalLength;
    uint8_t cls = 0, sub = 0, proto = 0;
    int best = 0;
    cand_t c = {0};
    while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end) {
        uint8_t len = p[0], type = p[1];
        if (type == 0x04 && len >= 9) {                       /* interface */
            consider(&c, m, &best);
            cls = p[5]; sub = p[6]; proto = p[7];
            if (cls == 1 && sub == 2 && proto == 0x00 && p[3] > 0) {
                memset(&c, 0, sizeof(c));
                c.active = true; c.iface = p[2]; c.alt = p[3];
            }
        } else if (type == 0x24 && c.active && cls == 1 && sub == 2 && len >= 3) {
            if (p[2] == 0x01 && len >= 7) c.pcm = (p[5] | (p[6] << 8)) == 0x0001;   /* AS general: PCM */
            if (p[2] == 0x02 && len >= 8 && p[3] == 0x01) {   /* format type I */
                c.channels = p[4]; c.subframe = p[5]; c.bits = p[6];
                int n = p[7];
                if (n == 0 && len >= 14) { c.cont_lo = rd24(p + 8); c.cont_hi = rd24(p + 11); }
                for (int i = 0; i < n && i < 16 && 8 + 3 * i + 3 <= len; i++) c.rates[c.nrates++] = rd24(p + 8 + 3 * i);
            }
        } else if (type == 0x05 && len >= 7 && c.active && (p[3] & 3) == 1 && (p[2] & 0x80)) {
            if (((p[3] >> 4) & 3) != 1) {                      /* data, not a feedback endpoint */
                c.ep_in = p[2];
                c.mps = (p[4] | (p[5] << 8)) & 0x7FF;
            }
        } else if (type == 0x25 && c.active && len >= 4 && p[2] == 0x01) {
            c.settable = (p[3] & 0x01) != 0;                   /* class endpoint: sampling-frequency control */
        }
        p += len;
    }
    consider(&c, m, &best);
    m->ok = best > 0;
    return m->ok;
}

/* Recording-only: an audio streaming interface with an IN endpoint, and none with an OUT one.
 * (UAC1 or UAC2: the DAC driver asks so it can stay quiet about a mic it can't play to.) */
bool usb_mic_is_input_only(const usb_config_desc_t *cfg)
{
    const uint8_t *p = (const uint8_t *)cfg, *end = p + cfg->wTotalLength;
    bool in_as = false, in = false, out = false;
    while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end) {
        if (p[1] == 0x04 && p[0] >= 9) in_as = p[5] == 1 && p[6] == 2;
        else if (p[1] == 0x05 && p[0] >= 7 && in_as && (p[3] & 3) == 1) {
            if (p[2] & 0x80) { if (((p[3] >> 4) & 3) != 1) in = true; }
            else out = true;
        }
        p += p[0];
    }
    return in && !out;
}

/* ------------------------------------------------------------ control requests */
static void ctrl_cb(usb_transfer_t *t) { (void)t; xSemaphoreGive(s_ctrl_done); }

static esp_err_t ctrl(uint8_t bm, uint8_t req, uint16_t val, uint16_t idx, const void *data, uint16_t len)
{
    usb_setup_packet_t *sp = (usb_setup_packet_t *)s_ctrl->data_buffer;
    sp->bmRequestType = bm;
    sp->bRequest = req;
    sp->wValue = val;
    sp->wIndex = idx;
    sp->wLength = len;
    if (len) memcpy(s_ctrl->data_buffer + sizeof(usb_setup_packet_t), data, len);
    s_ctrl->num_bytes = sizeof(usb_setup_packet_t) + len;
    s_ctrl->device_handle = s_dev;
    s_ctrl->bEndpointAddress = 0;
    s_ctrl->callback = ctrl_cb;
    s_ctrl->context = NULL;
    s_ctrl->timeout_ms = 1000;
    esp_err_t e = usb_host_transfer_submit_control(s_client, s_ctrl);
    if (e != ESP_OK) return e;
    if (xSemaphoreTake(s_ctrl_done, pdMS_TO_TICKS(2000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    return s_ctrl->status == USB_TRANSFER_STATUS_COMPLETED ? ESP_OK : ESP_FAIL;
}

static esp_err_t set_interface(uint8_t iface, uint8_t alt) { return ctrl(0x01, 0x0B, alt, iface, NULL, 0); }

static esp_err_t set_rate(uint32_t hz)
{
    uint8_t d[3] = { hz & 0xFF, (hz >> 8) & 0xFF, (hz >> 16) & 0xFF };
    return ctrl(0x22, 0x01, 0x0100, s_mic.ep_in, d, 3);       /* SET_CUR SAMPLING_FREQ_CONTROL, to the endpoint */
}

/* ------------------------------------------------------------ the stream */
static int32_t sample_at(const uint8_t *b, int sub)
{
    switch (sub) {
    case 2: return (int32_t)(int16_t)(b[0] | (b[1] << 8)) << 16;
    case 3: return (int32_t)(((uint32_t)b[0] << 8) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 24));
    case 4: return (int32_t)(b[0] | (b[1] << 8) | (b[2] << 16) | ((uint32_t)b[3] << 24));
    default: return 0;
    }
}

static void take(const uint8_t *d, int bytes)
{
    int fb = s_mic.channels * s_mic.subframe;
    int frames = bytes / fb;
    uint64_t w = s_wpos;
    for (int i = 0; i < frames; i++) {
        int32_t v = sample_at(d + i * fb, s_mic.subframe);
        float f = (float)v * (1.0f / 2147483648.0f);
        s_ring[w % s_ring_len] = f;
        w++;
        float a = fabsf(f);
        if (a >= 0.9999f) s_clipped++;
        if (a > s_blk_peak) s_blk_peak = a;
        s_blk_sq += (double)f * f;
        if (++s_blk_n >= s_blk_len) {
            float pk = s_blk_peak > 1e-6f ? 20.0f * log10f(s_blk_peak) : -120.0f;
            double ms = s_blk_sq / s_blk_n;
            s_peak_db = pk;
            s_rms_db = ms > 1e-12 ? (float)(10.0 * log10(ms)) : -120.0f;
            if (pk > s_hold_db) s_hold_db = pk;
            s_blk_peak = 0; s_blk_sq = 0; s_blk_n = 0;
        }
    }
    portENTER_CRITICAL(&s_mux);
    s_wpos = w;
    portEXIT_CRITICAL(&s_mux);
}

static void in_cb(usb_transfer_t *t)
{
    int off = 0;
    for (int i = 0; i < t->num_isoc_packets; i++) {
        usb_isoc_packet_desc_t *pd = &t->isoc_packet_desc[i];
        if (pd->status == USB_TRANSFER_STATUS_COMPLETED) {
            if (pd->actual_num_bytes > 0) take(t->data_buffer + off, pd->actual_num_bytes);
            s_packets++;
        } else {
            s_errors++;
        }
        off += pd->num_bytes;
    }
    bool dead = t->status == USB_TRANSFER_STATUS_NO_DEVICE || t->status == USB_TRANSFER_STATUS_CANCELED;
    if (s_running && !dead && usb_host_transfer_submit(t) == ESP_OK) return;
    __atomic_sub_fetch(&s_inflight, 1, __ATOMIC_SEQ_CST);
}

static void free_xfers(void)
{
    for (int i = 0; i < XFERS; i++) if (s_x[i]) { usb_host_transfer_free(s_x[i]); s_x[i] = NULL; }
}

static void wait_drained(void)
{
    for (int i = 0; i < 100 && __atomic_load_n(&s_inflight, __ATOMIC_SEQ_CST) > 0; i++) vTaskDelay(pdMS_TO_TICKS(10));
}

static void stream_stop(bool present)
{
    if (!s_running && s_inflight == 0) return;
    s_running = false;
    wait_drained();
    if (present) set_interface(s_mic.iface, 0);
    ESP_LOGI(TAG, "stopped listening (%lu packets, %lu errors)", (unsigned long)s_packets, (unsigned long)s_errors);
}

static esp_err_t stream_start(void)
{
    if (!s_claimed) {
        esp_err_t e = usb_host_interface_claim(s_client, s_dev, s_mic.iface, s_mic.alt);
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "couldn't claim the mic's interface (%s)", esp_err_to_name(e));
            return e;
        }
        s_claimed = true;
    }
    if (set_interface(s_mic.iface, s_mic.alt) != ESP_OK) {
        ESP_LOGW(TAG, "the mic refused its recording setting %u", s_mic.alt);
        return ESP_FAIL;
    }
    if (s_mic.rate_settable && set_rate(s_mic.rate) != ESP_OK)
        ESP_LOGW(TAG, "the mic didn't take %lu Hz (carrying on)", (unsigned long)s_mic.rate);

    s_blk_len = s_mic.rate / 10;
    s_blk_peak = 0; s_blk_sq = 0; s_blk_n = 0;
    s_peak_db = s_rms_db = s_hold_db = -120.0f;
    s_clipped = s_packets = s_errors = 0;
    s_running = true;
    for (int i = 0; i < XFERS; i++) {
        usb_transfer_t *t = s_x[i];
        t->num_bytes = PKTS * s_mic.mps;
        for (int k = 0; k < PKTS; k++) t->isoc_packet_desc[k].num_bytes = s_mic.mps;
        if (usb_host_transfer_submit(t) == ESP_OK) __atomic_add_fetch(&s_inflight, 1, __ATOMIC_SEQ_CST);
    }
    if (s_inflight == 0) {
        s_running = false;
        set_interface(s_mic.iface, 0);
        ESP_LOGW(TAG, "couldn't start the mic's transfers");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "listening: %lu Hz, %u-bit, %u channel(s), %u-byte packets",
             (unsigned long)s_mic.rate, s_mic.bits, s_mic.channels, s_mic.mps);
    return ESP_OK;
}

/* ------------------------------------------------------------ plugging in and out */
static void product_name(usb_device_handle_t d, char *out, size_t n)
{
    usb_device_info_t info;
    out[0] = 0;
    if (usb_host_device_info(d, &info) != ESP_OK || !info.str_desc_product) return;
    int k = (info.str_desc_product->bLength - 2) / 2, o = 0;
    for (int i = 0; i < k && o < (int)n - 1; i++) {
        uint16_t ch = info.str_desc_product->wData[i];
        out[o++] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : '?';
    }
    out[o] = 0;
}

static void mic_open(uint8_t addr)
{
    if (s_dev) return;                                         /* one mic at a time */
    usb_device_handle_t d;
    if (usb_host_device_open(s_client, addr, &d) != ESP_OK) return;
    const usb_config_desc_t *cd;
    if (usb_host_get_active_config_descriptor(d, &cd) != ESP_OK || !usb_mic_is_input_only(cd)) {
        usb_host_device_close(s_client, d);                    /* a DAC, a drive or a hub: not ours */
        return;
    }
    char prod[48];
    product_name(d, prod, sizeof prod);
    mic_info_t m;
    if (!parse_uac1_in(cd, &m)) {
        snprintf(s_problem, sizeof s_problem, "'%.40s' isn't a USB Audio Class 1 microphone", prod[0] ? prod : "A recording device");
        ESP_LOGW(TAG, "%s", s_problem);
        usb_host_device_close(s_client, d);
        return;
    }
    s_dev = d;
    s_mic = m;
    for (int i = 0; i < XFERS; i++) {
        if (usb_host_transfer_alloc(PKTS * m.mps, PKTS, &s_x[i]) != ESP_OK) {
            free_xfers();
            usb_host_device_close(s_client, d);
            s_dev = NULL;
            snprintf(s_problem, sizeof s_problem, "Out of USB memory for the microphone");
            return;
        }
        s_x[i]->device_handle = d;
        s_x[i]->bEndpointAddress = m.ep_in;
        s_x[i]->callback = in_cb;
    }
    strlcpy(s_name, prod[0] ? prod : "USB microphone", sizeof s_name);
    s_problem[0] = 0;
    ESP_LOGI(TAG, "microphone: %s (interface %u alt %u, IN 0x%02X, %u bytes, %lu Hz%s, %u-bit in %u bytes, %u ch)",
             s_name, m.iface, m.alt, m.ep_in, m.mps, (unsigned long)m.rate, m.rate_settable ? " settable" : "",
             m.bits, m.subframe, m.channels);
}

static void mic_gone(void)
{
    if (!s_dev) return;
    s_running = false;
    wait_drained();
    if (s_claimed) { usb_host_interface_release(s_client, s_dev, s_mic.iface); s_claimed = false; }
    free_xfers();
    usb_host_device_close(s_client, s_dev);
    s_dev = NULL;
    s_listen_until_us = 0;
    ESP_LOGI(TAG, "microphone unplugged");
}

/* ------------------------------------------------------------ tasks */
static void client_event_cb(const usb_host_client_event_msg_t *msg, void *arg)
{
    (void)arg;
    ev_t e = { 0 };
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) { e.kind = EV_NEW_DEV; e.addr = msg->new_dev.address; }
    else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE && msg->dev_gone.dev_hdl == s_dev) { s_running = false; e.kind = EV_GONE; }
    else return;
    xQueueSend(s_ev_q, &e, 0);
}

static void client_task(void *arg)
{
    TaskHandle_t mic = (TaskHandle_t)arg;
    usb_host_client_config_t cc = {
        .is_synchronous = false,
        .max_num_event_msg = 8,
        .async = { .client_event_callback = client_event_cb, .callback_arg = NULL },
    };
    ESP_ERROR_CHECK(usb_host_client_register(&cc, &s_client));
    ESP_ERROR_CHECK(usb_host_transfer_alloc(64, 0, &s_ctrl));
    xTaskNotifyGive(mic);
    uint8_t addrs[8];                                          /* anything plugged in before we registered */
    int n = 0;
    if (usb_host_device_addr_list_fill(sizeof addrs, addrs, &n) == ESP_OK) {
        for (int i = 0; i < n; i++) { ev_t e = { .kind = EV_NEW_DEV, .addr = addrs[i] }; xQueueSend(s_ev_q, &e, 0); }
    }
    for (;;) usb_host_client_handle_events(s_client, portMAX_DELAY);
}

static void mic_task(void *arg)
{
    (void)arg;
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    for (;;) {
        ev_t e;
        if (xQueueReceive(s_ev_q, &e, pdMS_TO_TICKS(200)) == pdTRUE) {
            if (e.kind == EV_NEW_DEV) mic_open(e.addr);
            else if (e.kind == EV_GONE) mic_gone();
        }
        bool want = s_dev && esp_timer_get_time() < s_listen_until_us;
        if (want && !s_running) {
            if (stream_start() != ESP_OK) s_listen_until_us = 0;
        } else if (!want && s_running && s_dev) {
            stream_stop(true);
        }
    }
}

/* ------------------------------------------------------------ public */
esp_err_t usb_mic_start(void)
{
    s_ring_len = 96000 * RING_SECS;                            /* enough at any rate we accept */
    s_ring = heap_caps_calloc(s_ring_len, sizeof(float), MALLOC_CAP_SPIRAM);
    s_ev_q = xQueueCreate(8, sizeof(ev_t));
    s_ctrl_done = xSemaphoreCreateBinary();
    if (!s_ring || !s_ev_q || !s_ctrl_done) return ESP_ERR_NO_MEM;
    TaskHandle_t mic;
    xTaskCreate(mic_task, "usb_mic", 4096, NULL, 5, &mic);
    xTaskCreate(client_task, "mic_client", 4096, mic, 10, NULL);
    return ESP_OK;
}

void usb_mic_listen(int seconds)
{
    s_listen_until_us = seconds > 0 ? esp_timer_get_time() + (int64_t)seconds * 1000000 : 0;
}

void usb_mic_get_status(mic_status_t *o)
{
    memset(o, 0, sizeof(*o));
    strlcpy(o->problem, s_problem, sizeof o->problem);
    o->present = s_dev != NULL;
    if (!o->present) return;
    o->listening = s_running;
    strlcpy(o->name, s_name, sizeof o->name);
    o->rate = s_mic.rate;
    o->bits = s_mic.bits;
    o->channels = s_mic.channels;
    o->peak_db = s_running ? s_peak_db : -120.0f;
    o->rms_db = s_running ? s_rms_db : -120.0f;
    o->peak_hold_db = s_hold_db;
    o->clipped = s_clipped;
    o->packets = s_packets;
    o->errors = s_errors;
}

uint64_t usb_mic_write_pos(void)
{
    portENTER_CRITICAL(&s_mux);
    uint64_t w = s_wpos;
    portEXIT_CRITICAL(&s_mux);
    return w;
}

int usb_mic_read(uint64_t *pos, float *dst, int max)
{
    uint64_t w = usb_mic_write_pos();
    if (w - *pos > s_ring_len) *pos = w - s_ring_len;           /* fell behind: the oldest still kept */
    int n = 0;
    while (*pos < w && n < max) dst[n++] = s_ring[(*pos)++ % s_ring_len];
    return n;
}
