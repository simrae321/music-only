/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Music sources: the microSD card and a USB drive.
 * Both appear as ordinary folders (FAT32), so the rest of the player just
 * uses opendir / fopen on storage_root(src).
 */
#pragma once
#include <stdbool.h>

typedef enum { SRC_SD = 0, SRC_USB, SRC_COUNT } source_t;

typedef void (*storage_cb_t)(source_t src, bool mounted);   /* called from the storage task */
typedef void (*storage_log_fn)(const char *fmt, ...);

/* Call after usb_core_start(). Mounts the card straight away and the USB
 * drive whenever one is plugged in. */
void storage_start(storage_cb_t cb, storage_log_fn log);

bool storage_mounted(source_t src);
const char *storage_root(source_t src);      /* "/sdcard" or "/usb" */
const char *storage_name(source_t src);      /* "SD card" or "USB drive" */

/* Try mounting the microSD card again (after inserting one). Returns at once. */
void storage_retry_sd(void);
