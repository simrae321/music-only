/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "usb_core.h"
#include "esp_log.h"
#include "esp_intr_alloc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "usb/usb_host.h"

static const char *TAG = "usb_core";
static esp_err_t s_install_err;

static void usb_lib_task(void *arg)
{
    TaskHandle_t waiter = (TaskHandle_t)arg;

    /* The controller's packet memory (4-byte "lines") is shared between
     * received data, bulk/control output and periodic (audio) output. The
     * default split leaves only 512 bytes for periodic output, but the
     * E30 II's audio endpoint needs up to 776 bytes per packet.
     *   periodic out 200 lines = 800 bytes   (one 776-byte audio packet)
     *   bulk out     128 lines = 512 bytes   (one 512-byte USB drive packet)
     *   receive      256 lines = 1016 bytes usable (DAC feedback, drive reads)
     * A 1024-line total is rejected on the P4; 584 is accepted. */
    usb_host_config_t cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
        .fifo_settings_custom = {
            .nptx_fifo_lines = 128,
            .ptx_fifo_lines = 200,
            .rx_fifo_lines = 256,
        },
    };
    s_install_err = usb_host_install(&cfg);
    if (s_install_err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_install failed: %s", esp_err_to_name(s_install_err));
        xTaskNotifyGive(waiter);
        vTaskDelete(NULL);
    }
    ESP_LOGI(TAG, "USB host running (FIFO rx 256, bulk out 128, periodic out 200 lines)");
    xTaskNotifyGive(waiter);

    for (;;) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) usb_host_device_free_all();
    }
}

esp_err_t usb_core_start(void)
{
    xTaskCreate(usb_lib_task, "usb_lib", 4096, xTaskGetCurrentTaskHandle(), 24, NULL);   /* feeds ua_client: the top too (was 11) */
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return s_install_err;
}
