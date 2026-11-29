/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Track details for any format we play: FLAC (flac_meta.c), MP3 (ID3v2 /
 * ID3v1 tags, Xing/VBRI headers), M4A (MP4 atoms: AAC or ALAC), and a
 * file-name fallback for the rest (Ogg, WAV, raw AAC).
 */
#pragma once
#include "flac_meta.h"

/* Returns false (with *why) only if the file can't be opened or a FLAC file
 * is damaged. For other formats a file without tags still returns true, with
 * the title left empty and whatever format details could be found. */
bool meta_read(const char *path, flac_meta_t *m, const char **why);
