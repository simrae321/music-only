/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "tree.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdbool.h>
#include <dirent.h>
#include "esp_heap_caps.h"
#include "dec.h"

#define MAX_DEPTH 4
#define MAX_NAMES 1000           /* entries read from one folder */

typedef struct { char name[TREE_PATH_LEN]; bool dir; } ent_t;

static int cmp(const void *a, const void *b)
{
    const ent_t *x = a, *y = b;
    if (x->dir != y->dir) return x->dir ? 1 : -1;            /* tracks first, then the folders */
    return strcasecmp(x->name, y->name);
}

static int walk(const char *dir, int depth, char (*paths)[TREE_PATH_LEN], int n, int cap)
{
    DIR *d = opendir(dir);
    if (!d) return n;
    ent_t *e = heap_caps_malloc(sizeof(ent_t) * MAX_NAMES, MALLOC_CAP_SPIRAM);
    if (!e) { closedir(d); return n; }
    int ne = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && ne < MAX_NAMES) {
        const char *nm = de->d_name;
        if (nm[0] == '.' || !strcasecmp(nm, "System Volume Information")) continue;
        bool isdir = de->d_type == DT_DIR;
        if (isdir ? depth >= MAX_DEPTH : fmt_from_name(nm) == FMT_UNKNOWN) continue;
        if (strlen(nm) >= TREE_PATH_LEN) continue;
        strlcpy(e[ne].name, nm, TREE_PATH_LEN);
        e[ne].dir = isdir;
        ne++;
    }
    closedir(d);
    qsort(e, (size_t)ne, sizeof(ent_t), cmp);
    char *full = heap_caps_malloc(TREE_PATH_LEN * 2, MALLOC_CAP_SPIRAM);
    for (int i = 0; full && i < ne && n < cap; i++) {
        int len = snprintf(full, TREE_PATH_LEN * 2, "%s/%s", dir, e[i].name);
        if (e[i].dir) {
            if (len < TREE_PATH_LEN * 2) n = walk(full, depth + 1, paths, n, cap);
        } else if (len < TREE_PATH_LEN) {
            memcpy(paths[n++], full, (size_t)len + 1);
        }
    }
    free(full);
    free(e);
    return n;
}

int tree_collect(const char *dir, char (*paths)[TREE_PATH_LEN], int cap)
{
    return walk(dir, 0, paths, 0, cap);
}
