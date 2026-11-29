/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * A file on a web server, read like a local file: read and seek turn into
 * HTTP range requests. Reads go through a 64 KB block, and a forward jump of
 * up to 256 KB just reads on along the open connection, so the decoder's
 * sequential reads and the tag readers' small hops cost few requests.
 *
 * The HTTP side is supplied by the caller (esp_http_client on the board,
 * plain sockets in the PC tests), so this part is pure C.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct {
    /* Start a GET at byte `from`. *total = whole file size (-1 if unknown),
     * *start = where the body really begins (0 if the server ignored Range). */
    void *(*open)(void *tctx, const char *url, uint64_t from, int64_t *total, uint64_t *start);
    /* Up to n bytes: > 0 read, 0 = end of the body, < 0 = error. */
    int (*read)(void *conn, void *buf, size_t n);
    void (*close)(void *conn);
    void *tctx;
} nf_transport_t;

typedef struct nf_file nf_file_t;

/* Connects straight away (so the size is known). NULL if it can't. */
nf_file_t *nf_open(const nf_transport_t *t, const char *url);
ssize_t nf_read(nf_file_t *f, void *dst, size_t n);
int64_t nf_seek(nf_file_t *f, int64_t off, int whence);   /* SEEK_SET / SEEK_CUR / SEEK_END */
int64_t nf_size(const nf_file_t *f);                       /* -1 if unknown */
void nf_close(nf_file_t *f);

/* Memory for the file objects and blocks (the board puts them in PSRAM). */
void nf_set_alloc(void *(*alloc)(size_t), void (*release)(void *));
/* Called between retries after a dropped connection (the board sleeps). */
void nf_set_pause(void (*pause_ms)(int ms));
