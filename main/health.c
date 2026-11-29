/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * A health line on the monitor once a minute (health.h), to find what changes over a long run:
 *
 *   health: up 34 min | internal 128 KB free (largest block 88 KB, lowest ever 120 KB) | DMA 90 KB (largest 64 KB)
 *           | PSRAM 11.2 MB free | buffer 9.1 s, dropouts 0 (USB 0)
 *
 * With HEALTH_CPU 1 it also lists each task's share of a core and any stack running short:
 *
 *   health: CPU last minute: player 12%, usb_audio 6%, lvgl 30%, ... idle 41% + 55%
 *   health: low stacks: shelf 380 bytes free          (only when a task has under 512 bytes left)
 *
 * That's off normally: listing the tasks (uxTaskGetSystemState) pauses task switching on its core
 * while it measures every task's stack, most of them in PSRAM. When that lands on the core where
 * the USB interrupt wakes the audio task, the audio task waits, packets are missed and you hear a
 * click (step 42d). It's only done when the screen seems stuck, to say what the screen task is doing.
 */
#include "health.h"
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "player.h"
#include "usb_audio.h"
#include "out.h"                   /* USB or I2S (step 51) */

static const char *TAG = "health";
#define PERIOD_S   60
#define MAX_TASKS  48
#define SHOW_TASKS 10                            /* the busiest, by name */
#ifndef HEALTH_CPU
#define HEALTH_CPU 0                             /* 1: a CPU line every minute (can cause clicks) */
#endif

typedef struct { TaskHandle_t h; uint32_t rt; } prev_t;

static volatile uint32_t s_beats;
void health_ui_beat(void) { s_beats++; }

static void health_task(void *arg)
{
    (void)arg;
    TaskStatus_t *ts = heap_caps_malloc(sizeof(TaskStatus_t) * MAX_TASKS, MALLOC_CAP_SPIRAM);
    prev_t *prev = heap_caps_calloc(MAX_TASKS, sizeof(prev_t), MALLOC_CAP_SPIRAM);
    int nprev = 0;
    int64_t last_us = esp_timer_get_time();
    char *line = heap_caps_malloc(600, MALLOC_CAP_SPIRAM);
    EXT_RAM_BSS_ATTR static pl_state_t st;
    if (!ts || !prev || !line) { ESP_LOGE(TAG, "no memory"); vTaskDelete(NULL); }
    uint32_t last_beats = 0;
    int stuck_min = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(PERIOD_S * 1000));
        int64_t now = esp_timer_get_time();
        uint32_t wall = (uint32_t)(now - last_us);
        last_us = now;

        /* memory */
        player_get_state(&st);
        ua_status_t ua;
        out_get_status(&ua);
        ESP_LOGI(TAG, "up %lu min | internal %u KB free (largest block %u KB, lowest ever %u KB) | DMA %u KB (largest %u KB) "
                      "| PSRAM %.1f MB free | buffer %.1f s, dropouts %lu (USB %lu)",
                 (unsigned long)(now / 60000000),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_DMA) / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_DMA) / 1024),
                 heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1048576.0,   /* not its largest block: see art_png.c */
                 st.buffered_ms / 1000.0, (unsigned long)ua.drops, (unsigned long)ua.usb_glitches);

        /* the screen: still drawing? (a frozen screen with the music still playing) */
        uint32_t beats = s_beats;
        bool stuck = beats == last_beats && beats;
        stuck_min = stuck ? stuck_min + 1 : 0;
        last_beats = beats;
        if (!HEALTH_CPU && !stuck) { nprev = 0; continue; }

        /* the processor: each task's time since the last look */
        uint32_t total = 0;
        bool measured = nprev > 0;                                     /* a reading a minute ago to compare with */
        int n = (int)uxTaskGetSystemState(ts, MAX_TASKS, &total);
        uint32_t used[MAX_TASKS];
        for (int i = 0; i < n; i++) {
            uint32_t before = 0;
            bool known = false;
            for (int j = 0; j < nprev; j++) if (prev[j].h == ts[i].xHandle) { before = prev[j].rt; known = true; break; }
            used[i] = known ? ts[i].ulRunTimeCounter - before : 0;   /* wraps every 71 min: the difference doesn't */
        }
        nprev = n;
        for (int i = 0; i < n; i++) { prev[i].h = ts[i].xHandle; prev[i].rt = ts[i].ulRunTimeCounter; }
        if (wall == 0) continue;
        int o = snprintf(line, 600, "CPU last minute (%% of a core):");
        bool shown[MAX_TASKS] = { 0 };
        uint32_t idle_pct[2] = { 0, 0 };
        for (int i = 0; i < n; i++) {
            if (!strncmp(ts[i].pcTaskName, "IDLE", 4)) {
                int c = ts[i].pcTaskName[4] == '1' ? 1 : 0;
                idle_pct[c] = (uint32_t)((uint64_t)used[i] * 100 / wall);
                shown[i] = true;
            }
        }
        for (int k = 0; k < SHOW_TASKS; k++) {                       /* the busiest first */
            int best = -1;
            for (int i = 0; i < n; i++) if (!shown[i] && (best < 0 || used[i] > used[best])) best = i;
            if (best < 0) break;
            shown[best] = true;
            uint32_t pct10 = (uint32_t)((uint64_t)used[best] * 1000 / wall);
            if (pct10 < 5) break;                                      /* under 0.5%: the rest are quiet */
            o += snprintf(line + o, 600 - (size_t)o, " %s %lu.%lu%%,", ts[best].pcTaskName,
                          (unsigned long)(pct10 / 10), (unsigned long)(pct10 % 10));
            if (o >= 560) break;
        }
        snprintf(line + o, 600 - (size_t)o, " idle %lu%% + %lu%% | %d tasks",
                 (unsigned long)idle_pct[0], (unsigned long)idle_pct[1], n);
        if (HEALTH_CPU) ESP_LOGI(TAG, "%s", line);

        if (stuck) {
            for (int i = 0; i < n; i++) if (!strcmp(ts[i].pcTaskName, "lvgl")) {
                static const char *const st_name[] = { "running", "ready", "blocked", "suspended", "deleted", "invalid" };
                uint32_t pct = (uint32_t)((uint64_t)used[i] * 100 / wall);
                if (!measured) {                                       /* the first stuck minute: nothing to compare yet */
                    ESP_LOGE(TAG, "the screen has been stuck for %d min: its task is %s (its CPU use follows in a minute)",
                             stuck_min, ts[i].eCurrentState <= eInvalid ? st_name[ts[i].eCurrentState] : "?");
                    continue;
                }
                ESP_LOGE(TAG, "the screen has been stuck for %d min: its task is %s, using %lu%% of a core "
                              "(near 100%%: stuck in a loop, e.g. LVGL out of memory; near 0%%: waiting on something)",
                         stuck_min, ts[i].eCurrentState <= eInvalid ? st_name[ts[i].eCurrentState] : "?", (unsigned long)pct);
            }
        }

        /* stacks running short */
        o = 0;
        for (int i = 0; i < n; i++) {
            uint32_t free_b = ts[i].usStackHighWaterMark * sizeof(StackType_t);
            if (free_b < 512 && o < 540)
                o += snprintf(line + o, 600 - (size_t)o, "%s%s %lu bytes", o ? ", " : "", ts[i].pcTaskName, (unsigned long)free_b);
        }
        if (o) ESP_LOGW(TAG, "low stacks: %s", line);
    }
}

void health_start(void)
{
    if (xTaskCreateWithCaps(health_task, "health", 6144, NULL, 1, NULL, MALLOC_CAP_SPIRAM) != pdPASS)
        ESP_LOGE(TAG, "couldn't start");
}
