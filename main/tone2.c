/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/* The Khadas Tone2's own volume over its serial port (tone2.h). Step 52. */
#include "tone2.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "tone2";

#define T2_UART       UART_NUM_1
#define ASK_EVERY_US  2000000                     /* ask for the volume every 2 s */
#define LINK_LOST_US  6000000                     /* no answer for 6 s: not linked */

static volatile bool s_active;
static volatile int s_step;                       /* as the Tone2 last said */
static volatile int64_t s_heard_us;               /* when */
static volatile bool s_muted;
static volatile int s_restore = 9;                /* unmute goes back to this */
static volatile int64_t s_ask_at_us;              /* ask again then (soon after a change) */
static bool s_was_linked;
static volatile int s_filter;                     /* the DAC's filter, as the Tone2 last said (0: not known) */
static volatile int64_t s_filter_ask_us;          /* ask which filter then */
#define FILTER_ASK_US 10000000                    /* every 10 s (and soon after a change) */

static void send_cmd(uint8_t cmd, int xx)
{
    const uint8_t f[4] = { 0x4B, cmd, (uint8_t)xx, 0x73 };
    uart_write_bytes(T2_UART, f, sizeof(f));
}
static void send(int xx) { send_cmd(0x31, xx); }  /* the volume */

bool tone2_filter_valid(int f) { return f >= 1 && f <= 8 && f != 6; }
int tone2_filter(void) { return tone2_linked() ? s_filter : 0; }

bool tone2_set_filter(int f)
{
    if (!tone2_filter_valid(f) || !tone2_linked()) return false;
    send_cmd(0x35, f);
    ESP_LOGI(TAG, "DAC filter %d", f);
    s_filter_ask_us = esp_timer_get_time() + 200000;      /* and check what it took */
    return true;
}

bool tone2_linked(void)
{
    int64_t h = s_heard_us;
    return s_active && h && esp_timer_get_time() - h < LINK_LOST_US;
}

int tone2_step(void) { return tone2_linked() ? s_step : 0; }
bool tone2_muted(void) { return s_muted; }
int tone2_restore_step(void) { return s_restore; }

void tone2_set(int step, bool mute)
{
    if (step < 1) step = 1;
    if (step > TONE2_STEPS) step = TONE2_STEPS;
    if (mute) {
        if (!s_muted && s_step > 1) s_restore = s_step;   /* as Khadas suggest: keep it, then 01 */
        else if (!s_muted) s_restore = step;
        s_muted = true;
        send(0x01);
        ESP_LOGI(TAG, "mute (back to step %d after)", s_restore);
    } else {
        s_muted = false;
        s_restore = step;
        send(step);
        ESP_LOGI(TAG, "volume step %d of %d", step, TONE2_STEPS);
    }
    s_ask_at_us = esp_timer_get_time() + 200000;          /* and check what it took */
}

void tone2_active(bool on)
{
    s_active = on;
    if (on) s_ask_at_us = 0;                               /* ask straight away */
    else s_heard_us = 0;
}

static void t2_task(void *arg)
{
    (void)arg;
    uint8_t buf[32];
    int have = 0;
    for (;;) {
        if (!s_active) {
            if (s_was_linked) { s_was_linked = false; ESP_LOGI(TAG, "not asking (the USB DAC is chosen)"); }
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }
        int64_t now = esp_timer_get_time();
        if (now >= s_ask_at_us) {
            send(0x00);                                    /* "what's the volume?" */
            s_ask_at_us = now + ASK_EVERY_US;
        } else if (tone2_linked() && now >= s_filter_ask_us) {
            send_cmd(0x35, 0x00);                          /* "which filter?" */
            s_filter_ask_us = now + (s_filter ? FILTER_ASK_US : ASK_EVERY_US);
        }
        int n = uart_read_bytes(T2_UART, buf + have, sizeof(buf) - have, pdMS_TO_TICKS(100));
        if (n > 0) have += n;
        /* frames: 4B 31 XX 73 (volume), 4B 35 XX 73 (filter); skip anything else */
        int i = 0;
        while (have - i >= 4) {
            if (buf[i] == 0x4B && buf[i + 1] == 0x35 && buf[i + 3] == 0x73) {
                int xx = buf[i + 2];
                if (tone2_filter_valid(xx)) {
                    if (xx != s_filter) ESP_LOGI(TAG, "the DAC's filter: %d", xx);
                    s_filter = xx;
                }
                i += 4;
            } else if (buf[i] == 0x4B && buf[i + 1] == 0x31 && buf[i + 3] == 0x73) {
                int xx = buf[i + 2];
                if (xx >= 1 && xx <= TONE2_STEPS) {
                    if (!tone2_linked()) ESP_LOGI(TAG, "the Tone2 answers: volume step %d of %d", xx, TONE2_STEPS);
                    else if (xx != s_step) ESP_LOGI(TAG, "volume now step %d", xx);
                    s_step = xx;
                    s_heard_us = esp_timer_get_time();
                    s_was_linked = true;
                    if (s_muted && xx != 1) s_muted = false;   /* turned up on the Tone2 itself */
                }
                i += 4;
            } else {
                i++;
            }
        }
        if (i > 0) { memmove(buf, buf + i, (size_t)(have - i)); have -= i; }
        if (s_was_linked && !tone2_linked()) {
            s_was_linked = false;
            s_filter = 0;                                  /* ask again when it's back */
            s_filter_ask_us = 0;
            ESP_LOGW(TAG, "the Tone2 stopped answering: the player's own volume takes over");
        }
    }
}

void tone2_start(void)
{
    const uart_config_t c = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t e = uart_driver_install(T2_UART, 256, 0, 0, NULL, 0);
    if (e == ESP_OK) e = uart_param_config(T2_UART, &c);
    if (e == ESP_OK) e = uart_set_pin(T2_UART, TONE2_PIN_TX, TONE2_PIN_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (e != ESP_OK) { ESP_LOGE(TAG, "serial port failed (%s)", esp_err_to_name(e)); return; }
    xTaskCreate(t2_task, "tone2", 3072, NULL, 3, NULL);
    ESP_LOGI(TAG, "serial link on GPIO%d (to Tone2 pin 16) and GPIO%d (from pin 15), 115200 8N1",
             TONE2_PIN_TX, TONE2_PIN_RX);
}
