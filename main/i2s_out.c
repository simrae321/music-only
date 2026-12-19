/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * I2S output to a DAC on the header (i2s_out.h). Step 51.
 *
 * One task owns the I2S channel. While the output is on it never stops writing: music when a stream
 * is running, silence otherwise, so the DAC keeps its clocks and locks once. A write blocks until the
 * DMA has room, which paces the task at exactly the sample rate.
 */
#include "i2s_out.h"
#include "out.h"                  /* g_out_raw */
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "eq.h"
#include "xfeed.h"
#include "tone2.h"

static const char *TAG = "i2s_out";

#define BLOCK_FRAMES 480                          /* frames per write (10 ms at 48 kHz) */
#define DMA_BUFS     8                            /* DMA buffers of BLOCK_FRAMES each: ~87 ms at 44.1 kHz (step 53: was
                                                     4 x 240 = 20 ms, too little for the busy first seconds of a stream) */
#define TASK_PRIO    24                           /* the top: above ESP-Hosted (23) too, whose tasks run flat out in a
                                                      radio stream's opening burst (was 19) */

static i2s_chan_handle_t s_tx;
static TaskHandle_t s_task;
static SemaphoreHandle_t s_api;                   /* one stream start/stop/enable at a time */
static int32_t s_buf[BLOCK_FRAMES * 2];           /* internal RAM (it's copied into DMA buffers) */

static volatile bool s_want_on, s_hw_on;
static volatile uint32_t s_want_rate = 44100, s_hw_rate;   /* the clocks: asked for / running */
static volatile uint32_t s_rate;                  /* streaming at (0 = silence) */
static ua_pull_fn volatile s_pull;
static void *volatile s_pull_ctx;
static volatile int s_in_pull;                    /* the task is inside the pull function (or the tap) */
static volatile int32_t s_gain_q30 = 1 << 30;
static volatile bool s_unity = true;
static int32_t s_vol;                             /* 1/256 dB */
static bool s_mute;
static ua_tap_fn s_tap;
static void *s_tap_ctx;
static volatile uint32_t s_drops, s_short;
static volatile uint32_t s_late;                  /* the hardware ran out: a DMA buffer of silence (step 53) */
static volatile int64_t s_last_late_us;
static uint32_t s_late_logged;

/* The I2S hardware finished a buffer and found no new one queued: it played silence (a click). Counted
 * only while music streams; the out task logs it. */
static bool IRAM_ATTR on_late(i2s_chan_handle_t h, i2s_event_data_t *ev, void *ctx)
{
    (void)h; (void)ev; (void)ctx;
    if (s_rate) { s_late++; s_last_late_us = esp_timer_get_time(); }
    return false;
}
static volatile int64_t s_last_drop_us, s_since_us, s_stream_t0_us;
static bool s_in_short;

static const uint32_t k_rates[] = { 32000, 44100, 48000, 88200, 96000, 176400, 192000 };
#define NRATES (sizeof(k_rates) / sizeof(k_rates[0]))

bool i2s_out_rate_supported(uint32_t hz)
{
    for (unsigned i = 0; i < NRATES; i++) if (k_rates[i] == hz) return true;
    return false;
}

static i2s_std_clk_config_t clk_for(uint32_t hz)
{
    i2s_std_clk_config_t c = I2S_STD_CLK_DEFAULT_CONFIG(hz);
    c.clk_src = I2S_CLK_SRC_APLL;                 /* exact 44.1 kHz family as well as 48 kHz */
    c.mclk_multiple = hz > 96000 ? I2S_MCLK_MULTIPLE_128 : I2S_MCLK_MULTIPLE_256;   /* MCLK at most 24.6 MHz */
    return c;
}

static void detect(bool i2s) { gpio_set_level(I2S_PIN_DET, i2s ? 1 : 0); }

static bool hw_open(uint32_t hz)
{
    if (!s_tx) {
        i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
        cc.dma_desc_num = DMA_BUFS;
        cc.dma_frame_num = BLOCK_FRAMES;
        cc.auto_clear = true;                     /* silence, not old samples, if the task is ever late */
        if (i2s_new_channel(&cc, &s_tx, NULL) != ESP_OK) { ESP_LOGE(TAG, "no I2S channel free"); s_tx = NULL; return false; }
        i2s_std_config_t sc = {
            .clk_cfg = clk_for(hz),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg = {
                .mclk = I2S_PIN_MCLK, .bclk = I2S_PIN_BCLK, .ws = I2S_PIN_LRCK,
                .dout = I2S_PIN_DOUT, .din = I2S_GPIO_UNUSED,
                .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
            },
        };
        esp_err_t e = i2s_channel_init_std_mode(s_tx, &sc);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "I2S set-up failed (%s)", esp_err_to_name(e));
            i2s_del_channel(s_tx);
            s_tx = NULL;
            return false;
        }
    } else {
        i2s_std_clk_config_t c = clk_for(hz);
        esp_err_t e = i2s_channel_reconfig_std_clock(s_tx, &c);
        if (e != ESP_OK) { ESP_LOGE(TAG, "can't set %lu Hz (%s)", (unsigned long)hz, esp_err_to_name(e)); return false; }
    }
    static bool cb_done;
    if (!cb_done) {                               /* before the first enable, as the driver requires */
        i2s_event_callbacks_t cbs = { .on_send_q_ovf = on_late };
        cb_done = i2s_channel_register_event_callback(s_tx, &cbs, NULL) == ESP_OK;
    }
    if (i2s_channel_enable(s_tx) != ESP_OK) return false;
    s_hw_rate = hz;
    return true;
}

static void hw_close(void)
{
    if (s_tx && s_hw_rate) i2s_channel_disable(s_tx);
    s_hw_rate = 0;
}

static void out_task(void *arg)
{
    (void)arg;
    for (;;) {
        /* on / off, and the rate */
        if (s_want_on != s_hw_on || (s_want_on && s_want_rate != s_hw_rate)) {
            if (s_hw_on || s_hw_rate) hw_close();
            if (s_want_on) {
                bool ok = hw_open(s_want_rate);
                if (ok && !s_hw_on) {
                    detect(true);
                    ESP_LOGI(TAG, "I2S output on (BCLK %d, LRCK %d, DATA %d, MCLK %d; detect %d high)",
                             I2S_PIN_BCLK, I2S_PIN_LRCK, I2S_PIN_DOUT, I2S_PIN_MCLK, I2S_PIN_DET);
                }
                if (ok) ESP_LOGI(TAG, "clocks at %lu Hz (MCLK %lu Hz)", (unsigned long)s_hw_rate,
                                 (unsigned long)(s_hw_rate * (s_hw_rate > 96000 ? 128 : 256)));
                s_hw_on = ok;
                if (!ok) { s_want_on = false; detect(false); }
            } else {
                detect(false);
                s_hw_on = false;
                ESP_LOGI(TAG, "I2S output off");
            }
        }
        if (!s_hw_on) { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200)); continue; }

        /* a block: music, or silence */
        int n = BLOCK_FRAMES, got = 0;
        __atomic_store_n(&s_in_pull, 1, __ATOMIC_SEQ_CST);
        ua_pull_fn pull = s_pull;
        if (pull && s_rate == s_hw_rate) {
            got = pull(s_buf, n, s_pull_ctx);
            if (got < 0) got = 0;
            if (got < n) {
                memset(&s_buf[got * 2], 0, (size_t)(n - got) * 2 * sizeof(int32_t));
                s_short += (uint32_t)(n - got);
                if (!s_in_short) {                /* ran dry (the player sends deliberate silence as samples) */
                    s_drops++;
                    s_last_drop_us = esp_timer_get_time();
                }
                s_in_short = true;
            } else {
                s_in_short = false;
            }
            unsigned changed = 0;
            if (!(g_out_raw & OUT_RAW_XFEED) && got > 0 && xfeed_process(s_buf, got, s_hw_rate)) changed |= UA_CHANGED_XFEED;   /* crossfeed */
            if (!(g_out_raw & OUT_RAW_EQ) && got > 0 && eq_process(s_buf, got, s_hw_rate)) changed |= UA_CHANGED_EQ;   /* room correction */
            if (!s_unity && !tone2_linked()) {    /* digital volume, unless the Tone2's own is in use (step 52) */
                const int64_t g = s_gain_q30;
                for (int k = 0; k < 2 * got; k++) s_buf[k] = (int32_t)(((int64_t)s_buf[k] * g) >> 30);
                changed |= UA_CHANGED_VOLUME;
            }
            if (s_tap && !g_out_raw) s_tap(s_buf, got, changed, 32, s_tap_ctx);   /* what's about to be sent */
        } else {
            memset(s_buf, 0, sizeof(s_buf));
            s_in_short = false;
        }
        __atomic_store_n(&s_in_pull, 0, __ATOMIC_SEQ_CST);
        size_t w = 0;
        i2s_channel_write(s_tx, s_buf, (size_t)n * 2 * sizeof(int32_t), &w, 200);
        uint32_t late = s_late;
        if (late != s_late_logged) {              /* the output wasn't fed in time: say so (at most once a second) */
            static int64_t said_us;
            int64_t now = esp_timer_get_time();
            if (now - said_us > 1000000) {
                ESP_LOGW(TAG, "output ran short %lu time(s) (a click: this task was held up), %lu in all",
                         (unsigned long)(late - s_late_logged), (unsigned long)late);
                s_late_logged = late;
                said_us = now;
            }
        }
    }
}

esp_err_t i2s_out_init(void)
{
    gpio_config_t g = { .pin_bit_mask = 1ULL << I2S_PIN_DET, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&g);
    detect(false);
    s_api = xSemaphoreCreateMutex();
    if (!s_api) return ESP_ERR_NO_MEM;
    /* internal-RAM stack: it calls the player's pull, the bit-perfect check and room correction */
    if (xTaskCreate(out_task, "i2s_out", 6144, NULL, TASK_PRIO, &s_task) != pdPASS) return ESP_ERR_NO_MEM;
    return ESP_OK;
}

static void wait_for(volatile bool *flag, bool want)
{
    for (int i = 0; i < 200 && *flag != want; i++) vTaskDelay(pdMS_TO_TICKS(5));
}

void i2s_out_enable(bool on)
{
    if (!s_api) return;
    xSemaphoreTake(s_api, portMAX_DELAY);
    if (on && !s_want_on) { s_since_us = esp_timer_get_time(); s_drops = 0; s_short = 0; s_late = s_late_logged = 0; }
    if (!on) { s_pull = NULL; s_rate = 0; }
    s_want_on = on;
    xTaskNotifyGive(s_task);
    wait_for(&s_hw_on, on);
    xSemaphoreGive(s_api);
}

bool i2s_out_enabled(void) { return s_hw_on; }

static void pull_quiet(void)                      /* no pull in progress, and none to come */
{
    s_pull = NULL;
    for (int i = 0; i < 400 && __atomic_load_n(&s_in_pull, __ATOMIC_SEQ_CST); i++) vTaskDelay(1);
}

esp_err_t i2s_out_stream_start(uint32_t hz, ua_pull_fn pull, void *ctx)
{
    if (!i2s_out_rate_supported(hz) || !s_api) return ESP_ERR_NOT_SUPPORTED;
    xSemaphoreTake(s_api, portMAX_DELAY);
    if (!s_hw_on) { xSemaphoreGive(s_api); return ESP_ERR_INVALID_STATE; }
    pull_quiet();
    s_rate = 0;
    if (s_hw_rate != hz) {
        s_want_rate = hz;
        xTaskNotifyGive(s_task);
        for (int i = 0; i < 200 && s_hw_rate != hz; i++) vTaskDelay(pdMS_TO_TICKS(5));
        if (s_hw_rate != hz) { xSemaphoreGive(s_api); return ESP_FAIL; }
    }
    s_pull_ctx = ctx;
    s_in_short = false;
    s_stream_t0_us = esp_timer_get_time();
    s_rate = hz;
    s_pull = pull;
    xSemaphoreGive(s_api);
    return ESP_OK;
}

void i2s_out_stream_stop(void)
{
    if (!s_api) return;
    xSemaphoreTake(s_api, portMAX_DELAY);
    pull_quiet();
    s_rate = 0;
    s_stream_t0_us = 0;
    xSemaphoreGive(s_api);
}

void i2s_out_set_volume(int32_t db256, bool mute)
{
    if (tone2_linked()) {                         /* the Tone2's own volume: db256 counts its steps, 0 = the top */
        int step = TONE2_STEPS + (int)((db256 - 128) / 256);
        if (db256 >= 0) step = TONE2_STEPS;
        tone2_set(step, mute);
        return;
    }
    if (db256 > 0) db256 = 0;
    if (db256 < -80 * 256) db256 = -80 * 256;
    s_vol = db256;
    s_mute = mute;
    if (mute) { s_gain_q30 = 0; s_unity = false; return; }
    if (db256 == 0) { s_unity = true; s_gain_q30 = 1 << 30; return; }
    double g = pow(10.0, (double)db256 / 256.0 / 20.0);
    s_gain_q30 = (int32_t)(g * (double)(1 << 30));
    s_unity = false;
}

void i2s_out_set_tap(ua_tap_fn fn, void *ctx)
{
    s_tap_ctx = ctx;
    s_tap = fn;
}

void i2s_out_get_status(ua_status_t *o)
{
    memset(o, 0, sizeof(*o));
    o->present = s_hw_on;
    strlcpy(o->name, "I2S DAC (header)", sizeof(o->name));
    o->bits = 32;
    o->rate = s_rate;
    o->dac_hz = s_rate;                           /* the P4 makes the clocks: exactly the rate */
    o->short_frames = s_short;
    o->usb_glitches = s_late;                     /* (the I2S equivalent: the output kept waiting) */
    o->vol_hw = false;
    o->vol_min = -80 * 256;
    o->vol_max = 0;
    o->vol_res = 256;
    o->vol = s_vol;
    o->mute = s_mute;
    if (tone2_linked()) {                         /* the Tone2's own volume, in steps: -32 .. 0 = step 1 .. 33 */
        strlcpy(o->name, "Khadas Tone2 (I2S)", sizeof(o->name));
        o->vol_hw = true;
        o->vol_min = -(TONE2_STEPS - 1) * 256;
        o->vol = ((tone2_muted() ? tone2_restore_step() : tone2_step()) - TONE2_STEPS) * 256;
        o->mute = tone2_muted();
    }
    o->drops = s_drops;
    o->last_glitch_us = s_last_late_us > s_last_drop_us ? s_last_late_us : s_last_drop_us;
    o->since_us = s_since_us;
    o->stream_us = s_stream_t0_us;
    o->nrates = NRATES;
    for (unsigned i = 0; i < NRATES; i++) o->rate_min[i] = o->rate_max[i] = k_rates[i];
}
