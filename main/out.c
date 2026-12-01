/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/* The audio output: USB or I2S (out.h). Step 51. */
#include "out.h"

volatile uint8_t g_out_raw;
#include "i2s_out.h"
#include "tone2.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "out";

static volatile out_kind_t s_kind = OUT_USB;
static SemaphoreHandle_t s_lock;
static ua_change_fn s_on_change;
static volatile int64_t s_save_at_us;
/* the stream now running, so a switch can move it */
static uint32_t s_cur_hz;
static ua_pull_fn s_cur_pull;
static void *s_cur_ctx;

void out_init(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open("media", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, "out", &v) != ESP_OK) v = 0;
        nvs_close(h);
    }
    s_kind = v == 1 ? OUT_I2S : OUT_USB;
    s_lock = xSemaphoreCreateRecursiveMutex();
}

esp_err_t out_start(ua_log_fn log, ua_change_fn on_change)
{
    s_on_change = on_change;
    esp_err_t e = usb_audio_start(log, on_change);
    if (i2s_out_init() != ESP_OK) ESP_LOGE(TAG, "I2S output couldn't start");
    else if (s_kind == OUT_I2S) i2s_out_enable(true);
    tone2_start();                                /* the Tone2's volume, over its serial port (step 52) */
    tone2_active(s_kind == OUT_I2S);
    ESP_LOGI(TAG, "audio goes to the %s", s_kind == OUT_I2S ? "I2S DAC on the header" : "USB DAC");
    return e;
}

out_kind_t out_kind(void) { return s_kind; }

#define LOCK()   xSemaphoreTakeRecursive(s_lock, portMAX_DELAY)
#define UNLOCK() xSemaphoreGiveRecursive(s_lock)

bool out_rate_supported(uint32_t hz)
{
    return s_kind == OUT_I2S ? i2s_out_rate_supported(hz) : usb_audio_rate_supported(hz);
}

esp_err_t out_stream_start(uint32_t hz, ua_pull_fn pull, void *ctx)
{
    LOCK();
    esp_err_t e = s_kind == OUT_I2S ? i2s_out_stream_start(hz, pull, ctx) : usb_audio_stream_start(hz, pull, ctx);
    if (e == ESP_OK) { s_cur_hz = hz; s_cur_pull = pull; s_cur_ctx = ctx; }
    else s_cur_pull = NULL;
    UNLOCK();
    return e;
}

void out_stream_stop(void)
{
    LOCK();
    if (s_kind == OUT_I2S) i2s_out_stream_stop(); else usb_audio_stream_stop();
    s_cur_pull = NULL;
    UNLOCK();
}

void out_select(out_kind_t k)
{
    if (k != OUT_USB && k != OUT_I2S) return;
    LOCK();
    if (k == s_kind) { UNLOCK(); return; }
    ua_pull_fn pull = s_cur_pull;
    if (pull) { if (s_kind == OUT_I2S) i2s_out_stream_stop(); else usb_audio_stream_stop(); }
    s_kind = k;
    i2s_out_enable(k == OUT_I2S);                 /* the I2S clocks and the Tone2's detect line */
    tone2_active(k == OUT_I2S);
    ESP_LOGI(TAG, "audio now goes to the %s", k == OUT_I2S ? "I2S DAC on the header" : "USB DAC");
    if (pull) {                                   /* carry on where it was, on the other DAC */
        esp_err_t e = out_rate_supported(s_cur_hz) ? out_stream_start(s_cur_hz, pull, s_cur_ctx) : ESP_ERR_NOT_SUPPORTED;
        if (e != ESP_OK) { s_cur_pull = NULL; ESP_LOGW(TAG, "couldn't carry on at %lu Hz on this DAC", (unsigned long)s_cur_hz); }
    }
    UNLOCK();
    s_save_at_us = esp_timer_get_time() + 1000000;
    if (s_on_change) s_on_change();
}

void out_save_if_due(void)
{
    int64_t at = s_save_at_us;
    if (!at || esp_timer_get_time() < at) return;
    s_save_at_us = 0;
    nvs_handle_t h;
    if (nvs_open("media", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "out", s_kind == OUT_I2S ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

int out_vol_steps(void)
{
    return s_kind == OUT_I2S && tone2_linked() ? TONE2_STEPS : 0;
}

void out_set_volume(int32_t db256, bool mute)
{
    if (out_vol_steps()) { i2s_out_set_volume(db256, mute); return; }   /* in Tone2 steps: for it alone */
    usb_audio_set_volume(db256, mute);
    i2s_out_set_volume(db256, mute);
}

void out_get_status(ua_status_t *st)
{
    if (s_kind == OUT_I2S) i2s_out_get_status(st); else usb_audio_get_status(st);
}

void out_get_usb_status(ua_status_t *st) { usb_audio_get_status(st); }

void out_set_tap(ua_tap_fn fn, void *ctx)
{
    usb_audio_set_tap(fn, ctx);
    i2s_out_set_tap(fn, ctx);
}
