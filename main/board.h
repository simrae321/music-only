/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * The board this firmware runs on: the Waveshare ESP32-P4-WIFI6-POE-ETH, no screen, the web page is
 * the way in. An earlier version ran on the 7" touchscreen board (ESP32-P4-WIFI6-Touch-LCD-7B): its
 * board id is still known here so web updates can refuse its firmware.
 *
 * The ESP32-C6 (Wi-Fi) is on SDIO, the SD card on the other SD slot, and the DAC on the USB-A
 * high-speed port.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "sdkconfig.h"

#if CONFIG_MEDIA_BOARD_POE_ETH
#define BOARD_HAS_SCREEN  0
#if CONFIG_ETH_USE_ESP32_EMAC
#define BOARD_HAS_ETH     1          /* IP101 over RMII (net.c); Wi-Fi is off while the cable is in */
#else
#define BOARD_HAS_ETH     0          /* menuconfig has the internal Ethernet turned off */
#endif
#define BOARD_ID          "poe-eth"
#define BOARD_TITLE       "ESP32-P4-WIFI6-POE-ETH"
#else
#define BOARD_HAS_SCREEN  1
#define BOARD_HAS_ETH     0
#define BOARD_ID          "lcd-7b"
#define BOARD_TITLE       "ESP32-P4-WIFI6-Touch-LCD-7B"
#endif

/* The player's name on the network: http://<name>.local/ (menuconfig: Music Only). */
#ifdef CONFIG_MEDIA_HOSTNAME
#define BOARD_HOSTNAME CONFIG_MEDIA_HOSTNAME
#else
#define BOARD_HOSTNAME "music-only"
#endif

/* This firmware's board ("lcd-7b" or "poe-eth"), from the mark it carries. */
const char *board_id(void);

/* Looks for a board mark in a firmware image as it arrives (any piece size). Feed it
 * every piece in order; board_mark_found() then gives the board the image is for, or NULL
 * if it has no mark (built before boards were marked: the 7" touchscreen). */
typedef struct { char tail[32]; int tail_len; char found[24]; } board_mark_scan_t;
void board_mark_scan(board_mark_scan_t *s, const void *data, size_t len);
const char *board_mark_found(const board_mark_scan_t *s);
