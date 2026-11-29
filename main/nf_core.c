/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "nf_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NF_URL_LEN   400
#define NF_BLOCK     (64 * 1024)
#define NF_SKIP_MAX  (256 * 1024)        /* read on rather than reconnect for jumps up to this */
#define NF_FAR       (2 * 1024 * 1024)   /* server without Range support: give up on jumps past this */
#define NF_RETRIES   3

struct nf_file {
    const nf_transport_t *t;
    char url[NF_URL_LEN];
    int64_t size;                        /* -1 = unknown */
    uint64_t pos;                        /* where the next read starts */
    void *conn;                          /* open GET, delivering from conn_pos */
    uint64_t conn_pos;
    bool no_range;                       /* the server ignores Range */
    uint8_t *blk;                        /* the bytes [blk_off, blk_off + blk_len) */
    uint64_t blk_off;
    size_t blk_len;
};

static void *(*s_alloc)(size_t) = malloc;
static void (*s_free)(void *) = free;
static void (*s_pause)(int) = NULL;

void nf_set_alloc(void *(*alloc)(size_t), void (*release)(void *)) { s_alloc = alloc; s_free = release; }
void nf_set_pause(void (*pause_ms)(int)) { s_pause = pause_ms; }

static void drop_conn(nf_file_t *f)
{
    if (f->conn) f->t->close(f->conn);
    f->conn = NULL;
}

/* Open the connection at `from`. False if it can't. */
static bool connect_at(nf_file_t *f, uint64_t from)
{
    drop_conn(f);
    int64_t total = -1;
    uint64_t start = 0;
    void *c = f->t->open(f->t->tctx, f->url, from, &total, &start);
    if (!c) return false;
    if (total >= 0) f->size = total;
    if (start != from) {
        f->no_range = true;
        if (start > from || from - start > NF_FAR) { f->t->close(c); return false; }
    }
    f->conn = c;
    f->conn_pos = start;
    return true;
}

/* Read exactly n bytes from the connection unless it ends. Returns bytes, -1 on error. */
static long conn_read_full(nf_file_t *f, uint8_t *dst, size_t n)
{
    size_t got = 0;
    while (got < n) {
        int r = f->t->read(f->conn, dst + got, n - got);
        if (r < 0) return got ? (long)got : -1;
        if (r == 0) break;
        got += (size_t)r;
    }
    f->conn_pos += got;
    return (long)got;
}

/* Fill the block with the bytes at f->pos. False at the end of the file (or on failure). */
static bool fill(nf_file_t *f)
{
    for (int attempt = 0; attempt < NF_RETRIES; attempt++) {
        if (attempt && s_pause) s_pause(300 * attempt);
        bool ok = true;
        bool read_on = f->conn && f->pos >= f->conn_pos &&
                       f->pos - f->conn_pos <= (f->no_range ? NF_FAR : NF_SKIP_MAX);
        if (!read_on && !connect_at(f, f->pos)) {
            if (f->no_range) return false;                               /* too far for a server that can't jump */
            continue;
        }
        while (f->conn_pos < f->pos) {                                   /* skip forward */
            size_t k = (size_t)(f->pos - f->conn_pos);
            if (k > NF_BLOCK) k = NF_BLOCK;
            long r = conn_read_full(f, f->blk, k);
            if (r <= 0) { ok = false; break; }
        }
        f->blk_len = 0;
        if (!ok) { drop_conn(f); continue; }
        f->blk_off = f->conn_pos;
        size_t want = NF_BLOCK;
        if (f->size >= 0 && (uint64_t)f->size - f->conn_pos < want) want = (size_t)((uint64_t)f->size - f->conn_pos);
        if (want == 0) return false;                                     /* at the end */
        long r = conn_read_full(f, f->blk, want);
        if (r > 0) {
            f->blk_len = (size_t)r;
            if ((size_t)r < want) drop_conn(f);                          /* ended early: reconnect next time */
            return true;
        }
        drop_conn(f);
        if (r == 0 && f->size < 0) return false;                         /* unknown size: a clean end is the end */
    }
    return false;
}

nf_file_t *nf_open(const nf_transport_t *t, const char *url)
{
    if (strlen(url) >= NF_URL_LEN) return NULL;
    nf_file_t *f = s_alloc(sizeof(*f));
    if (!f) return NULL;
    memset(f, 0, sizeof(*f));
    f->t = t;
    f->size = -1;
    strcpy(f->url, url);
    f->blk = s_alloc(NF_BLOCK);
    if (!f->blk || !connect_at(f, 0)) {
        if (f->blk) s_free(f->blk);
        s_free(f);
        return NULL;
    }
    return f;
}

ssize_t nf_read(nf_file_t *f, void *dst, size_t n)
{
    uint8_t *d = dst;
    size_t done = 0;
    while (done < n) {
        if (f->size >= 0 && f->pos >= (uint64_t)f->size) break;
        if (f->blk_len && f->pos >= f->blk_off && f->pos < f->blk_off + f->blk_len) {
            size_t at = (size_t)(f->pos - f->blk_off);
            size_t k = f->blk_len - at;
            if (k > n - done) k = n - done;
            memcpy(d + done, f->blk + at, k);
            done += k;
            f->pos += k;
            continue;
        }
        if (!fill(f)) break;
    }
    return (ssize_t)done;
}

int64_t nf_seek(nf_file_t *f, int64_t off, int whence)
{
    int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (int64_t)f->pos : f->size;
    if (whence == SEEK_END && f->size < 0) return -1;
    int64_t p = base + off;
    if (p < 0) return -1;
    f->pos = (uint64_t)p;                                                /* the next read fetches it */
    return p;
}

int64_t nf_size(const nf_file_t *f) { return f->size; }

void nf_close(nf_file_t *f)
{
    if (!f) return;
    drop_conn(f);
    s_free(f->blk);
    s_free(f);
}
