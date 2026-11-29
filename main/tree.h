/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Every track under a folder, for "play all" on an artist (Artist/Album/tracks,
 * or Album/Disc 1/tracks): the folder's own tracks first (A-Z), then each
 * sub-folder in turn (A-Z), up to four levels down.
 */
#pragma once
#include <stddef.h>

#define TREE_PATH_LEN 256        /* the player's limit for a whole path */

/* Whole paths into paths[0..cap-1]; returns how many (longer paths are skipped). */
int tree_collect(const char *dir, char (*paths)[TREE_PATH_LEN], int cap);
