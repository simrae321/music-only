/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-FileContributor: the SD card mounting is adapted from Espressif's board support package,
 *                        SPDX-FileCopyrightText: 2024 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#include "storage.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "usb/msc_host.h"
#include "usb/msc_host_vfs.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"

/* The microSD slot (step 56: our own mount; until now the Waveshare board package's bsp_sdcard_mount(),
 * which also brought in the whole screen/LVGL stack). Same set-up as that: SDMMC slot 0 (its own IO MUX
 * pins: CLK 43, CMD 44, D0-D3 39-42), 4-bit, high speed, powered by the P4's on-chip LDO channel 4. */
#define SD_MOUNT_POINT  "/sdcard"
#define SD_LDO_CHANNEL  4
#define USB_MOUNT_POINT "/usb"

static const char *TAG = "storage";

static storage_cb_t s_cb;
static storage_log_fn s_log_cb;
static volatile bool s_mounted[SRC_COUNT];

static msc_host_device_handle_t s_msc_dev;
static msc_host_vfs_handle_t s_msc_vfs;

typedef enum { ST_SD_MOUNT, ST_USB_CONNECTED, ST_USB_GONE } st_kind_t;
typedef struct { st_kind_t kind; uint8_t addr; msc_host_device_handle_t handle; } st_ev_t;
static QueueHandle_t s_q;

static void st_log(const char *fmt, ...)
{
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (s_log_cb) s_log_cb("%s", line);
    else ESP_LOGI(TAG, "%s", line);
}

static void set_mounted(source_t src, bool m)
{
    s_mounted[src] = m;
    if (s_cb) s_cb(src, m);
}

/* ------------------------------------------------------------ microSD */
static sdmmc_card_t *s_sd_card;
/* The SD driver's bounce buffer, made once. FATFS's buffers sit in PSRAM, not lined up for DMA, so each read
 * went through a buffer the driver allocated from internal DMA memory; with the radio on that runs out
 * ("allocate_dma_buf: not enough mem") and reads fail. The P4's SD controller can DMA to cache-line-aligned PSRAM. */
#define SD_BOUNCE_BYTES (32 * 1024)
static void *s_sd_bounce;
static sd_pwr_ctrl_handle_t s_sd_pwr;

static esp_err_t sd_card_mount(void)
{
    const esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,         /* NEVER: it's the user's music */
        .max_files = 5,
        .allocation_unit_size = 64 * 1024,
    };
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    if (!s_sd_pwr) {                               /* the card's supply, once */
        sd_pwr_ctrl_ldo_config_t ldo = { .ldo_chan_id = SD_LDO_CHANNEL };
        esp_err_t e = sd_pwr_ctrl_new_on_chip_ldo(&ldo, &s_sd_pwr);
        if (e != ESP_OK) { ESP_LOGE(TAG, "SD card power (LDO %d) failed: %s", SD_LDO_CHANNEL, esp_err_to_name(e)); return e; }
    }
    host.pwr_ctrl_handle = s_sd_pwr;
    const sdmmc_slot_config_t slot = {           /* as the board package had it: slot 0 uses its IO MUX pins */
        .cd = SDMMC_SLOT_NO_CD,
        .wp = SDMMC_SLOT_NO_WP,
        .width = 4,
        .flags = 0,
    };
    esp_err_t e = esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &host, &slot, &mount_config, &s_sd_card);
    if (e == ESP_OK) {
        if (!s_sd_bounce) s_sd_bounce = heap_caps_aligned_calloc(128, 1, SD_BOUNCE_BYTES, MALLOC_CAP_SPIRAM);
        if (s_sd_bounce && s_sd_card) s_sd_card->host.dma_aligned_buffer = s_sd_bounce;   /* (a new card copy each mount) */
    }
    return e;
}

static void sd_mount(void)
{
    if (s_mounted[SRC_SD]) return;
    esp_err_t e = sd_card_mount();
    if (e == ESP_OK) {
        st_log("SD card ready");
        set_mounted(SRC_SD, true);
    } else {
        ESP_LOGW(TAG, "SD card mount failed: %s", esp_err_to_name(e));
        st_log("No readable SD card (it must be FAT32)");
        set_mounted(SRC_SD, false);
    }
}

/* ------------------------------------------------------------ USB drive */
static void msc_event_cb(const msc_host_event_t *ev, void *arg)
{
    (void)arg;
    st_ev_t e = {0};
    if (ev->event == MSC_DEVICE_CONNECTED) {
        e.kind = ST_USB_CONNECTED;
        e.addr = ev->device.address;
    } else if (ev->event == MSC_DEVICE_DISCONNECTED) {
        e.kind = ST_USB_GONE;
        e.handle = ev->device.handle;
    } else {
        return;
    }
    xQueueSend(s_q, &e, 0);
}

static void usb_connected(uint8_t addr)
{
    if (s_msc_dev) {
        st_log("Only one USB drive at a time - ignoring the new one");
        return;
    }
    esp_err_t e = msc_host_install_device(addr, &s_msc_dev);
    if (e != ESP_OK) {
        st_log("USB drive not usable (%s)", esp_err_to_name(e));
        s_msc_dev = NULL;
        return;
    }
    msc_host_device_info_t info;
    if (msc_host_get_device_info(s_msc_dev, &info) == ESP_OK) {
        uint64_t mb = (uint64_t)info.sector_count * info.sector_size / (1024 * 1024);
        ESP_LOGI(TAG, "USB drive %04X:%04X, %llu MB", info.idVendor, info.idProduct, (unsigned long long)mb);
    }
    const esp_vfs_fat_mount_config_t mc = {
        .format_if_mount_failed = false,             /* never wipe someone's music */
        .max_files = 4,
        .allocation_unit_size = 16 * 1024,
    };
    e = msc_host_vfs_register(s_msc_dev, USB_MOUNT_POINT, &mc, &s_msc_vfs);
    if (e != ESP_OK) {
        st_log("Could not read the USB drive - it must be FAT32 (%s)", esp_err_to_name(e));
        msc_host_uninstall_device(s_msc_dev);
        s_msc_dev = NULL;
        s_msc_vfs = NULL;
        return;
    }
    st_log("USB drive ready");
    set_mounted(SRC_USB, true);
}

static void usb_gone(msc_host_device_handle_t h)
{
    if (!s_msc_dev || h != s_msc_dev) return;
    if (s_msc_vfs) msc_host_vfs_unregister(s_msc_vfs);
    msc_host_uninstall_device(s_msc_dev);
    s_msc_vfs = NULL;
    s_msc_dev = NULL;
    st_log("USB drive removed");
    set_mounted(SRC_USB, false);
}

/* ------------------------------------------------------------ task */
static void storage_task(void *arg)
{
    (void)arg;
    sd_mount();

    const msc_host_driver_config_t mcfg = {
        .create_backround_task = true,              /* (sic) - the driver's own spelling */
        .task_priority = 5,
        .stack_size = 4096,
        .core_id = tskNO_AFFINITY,
        .callback = msc_event_cb,
        .callback_arg = NULL,
    };
    esp_err_t e = msc_host_install(&mcfg);
    if (e != ESP_OK) st_log("USB drive support failed to start (%s)", esp_err_to_name(e));

    for (;;) {
        st_ev_t ev;
        xQueueReceive(s_q, &ev, portMAX_DELAY);
        switch (ev.kind) {
        case ST_SD_MOUNT:      sd_mount(); break;
        case ST_USB_CONNECTED: usb_connected(ev.addr); break;
        case ST_USB_GONE:      usb_gone(ev.handle); break;
        }
    }
}

/* ------------------------------------------------------------ public */
void storage_start(storage_cb_t cb, storage_log_fn log)
{
    s_cb = cb;
    s_log_cb = log;
    s_q = xQueueCreate(8, sizeof(st_ev_t));
    xTaskCreate(storage_task, "storage", 8192, NULL, 4, NULL);   /* also updates the tabs */
}

bool storage_mounted(source_t src) { return src < SRC_COUNT && s_mounted[src]; }

const char *storage_root(source_t src)
{
    return src == SRC_SD ? SD_MOUNT_POINT : USB_MOUNT_POINT;
}

const char *storage_name(source_t src)
{
    return src == SRC_SD ? "SD card" : "USB drive";
}

void storage_retry_sd(void)
{
    st_ev_t e = { .kind = ST_SD_MOUNT };
    if (s_q) xQueueSend(s_q, &e, 0);
}
