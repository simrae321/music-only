/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * USB host start-up shared by every USB user (the DAC driver and the USB drive).
 */
#pragma once
#include "esp_err.h"

/* Installs the USB host library on the high-speed port with a packet-memory
 * split that fits the DAC's 776-byte audio packets, and starts the task that
 * services it. Blocks until the host is installed. Call once, before
 * usb_audio_start() and storage_start(). */
esp_err_t usb_core_start(void);
