/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "netfile.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_vfs.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "nf_core.h"
#include "segments.h"            /* url_resolve */

static const char *TAG = "netfile";

#define NF_SLOTS   1024          /* tracks with a /net path (oldest reused first) */
#define NF_FDS     6             /* files open at once */

/* ------------------------------------------------------------ track table */
static netfile_track_t *s_tracks;        /* PSRAM */
static int s_next;
static SemaphoreHandle_t s_lock;

bool netfile_add(const upnp_item_t *it, char *path, size_t cap)
{
    const char *ext = upnp_ext(it->mime, it->url);
    if (!s_tracks || !ext[0] || !it->url[0]) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int slot = -1;
    for (int i = 0; i < NF_SLOTS; i++) {
        if (s_tracks[i].url[0] && strcmp(s_tracks[i].url, it->url) == 0) { slot = i; break; }
    }
    if (slot < 0) { slot = s_next; s_next = (s_next + 1) % NF_SLOTS; }
    netfile_track_t *t = &s_tracks[slot];
    strlcpy(t->url, it->url, sizeof(t->url));
    strlcpy(t->art, it->art, sizeof(t->art));
    strlcpy(t->title, it->title, sizeof(t->title));
    strlcpy(t->artist, it->artist, sizeof(t->artist));
    strlcpy(t->album, it->album, sizeof(t->album));
    t->size = it->size;
    t->dur_s = it->dur_s;
    xSemaphoreGive(s_lock);
    snprintf(path, cap, NETFILE_ROOT "/%d%s", slot, ext);
    return true;
}

/* "/12.flac" (the part after /net) -> 12, or -1 */
static int slot_of(const char *rel)
{
    if (!rel || rel[0] != '/' || rel[1] < '0' || rel[1] > '9') return -1;
    char *end;
    long v = strtol(rel + 1, &end, 10);
    if (*end != '.' || v < 0 || v >= NF_SLOTS) return -1;
    return (int)v;
}

bool netfile_lookup(const char *path, netfile_track_t *out)
{
    if (!s_tracks || !netfile_is(path)) return false;
    int slot = slot_of(path + strlen(NETFILE_ROOT));
    if (slot < 0) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_tracks[slot];
    xSemaphoreGive(s_lock);
    return out->url[0] != 0;
}

/* ------------------------------------------------------------ HTTP for nf_core */
typedef struct {
    esp_http_client_handle_t c;
    char range[96];
    char location[UPNP_URL_LEN];
} conn_t;

static esp_err_t hdr_cb(esp_http_client_event_t *e)
{
    conn_t *k = e->user_data;
    if (e->event_id != HTTP_EVENT_ON_HEADER || !k || !e->header_key || !e->header_value) return ESP_OK;
    if (!strcasecmp(e->header_key, "Content-Range")) strlcpy(k->range, e->header_value, sizeof(k->range));
    else if (!strcasecmp(e->header_key, "Location")) strlcpy(k->location, e->header_value, sizeof(k->location));
    return ESP_OK;
}

static void *t_open(void *tctx, const char *url, uint64_t from, int64_t *total, uint64_t *start)
{
    (void)tctx;
    conn_t *k = heap_caps_calloc(1, sizeof(conn_t), MALLOC_CAP_SPIRAM);
    char *cur = heap_caps_malloc(UPNP_URL_LEN * 2, MALLOC_CAP_SPIRAM);
    if (!k || !cur) { free(k); free(cur); return NULL; }
    char *next = cur + UPNP_URL_LEN;
    strlcpy(cur, url, UPNP_URL_LEN);
    for (int hop = 0; hop < 4; hop++) {
        k->range[0] = k->location[0] = 0;
        esp_http_client_config_t cfg = {
            .url = cur,
            .timeout_ms = 6000,
            .buffer_size = 4096,
            .buffer_size_tx = 1024,
            .user_agent = "ESP32-P4 media player",
            .event_handler = hdr_cb,
            .user_data = k,
            .disable_auto_redirect = true,
            .crt_bundle_attach = esp_crt_bundle_attach,
        };
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        if (!c) break;
        char rng[40];
        snprintf(rng, sizeof(rng), "bytes=%llu-", (unsigned long long)from);
        esp_http_client_set_header(c, "Range", rng);
        esp_err_t oe = esp_http_client_open(c, 0);
        if (oe != ESP_OK) {
            ESP_LOGW(TAG, "can't reach %s (%s)", cur, esp_err_to_name(oe));
            esp_http_client_cleanup(c);
            break;
        }
        int64_t len = esp_http_client_fetch_headers(c);
        int code = esp_http_client_get_status_code(c);
        if (code == 206 || code == 200) {
            *start = 0;
            *total = -1;
            if (code == 206) {
                const char *b = strchr(k->range, ' ');               /* "bytes 100-999/1000" */
                unsigned long long a = 0, z = 0;
                if (b && sscanf(b + 1, "%llu-%llu", &a, &z) == 2) *start = a;
                const char *sl = strchr(k->range, '/');
                if (sl && sl[1] != '*') *total = (int64_t)strtoll(sl + 1, NULL, 10);
            } else if (len >= 0) {
                *total = len;
            }
            k->c = c;
            free(cur);
            return k;
        }
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        if ((code == 301 || code == 302 || code == 303 || code == 307 || code == 308) && k->location[0]) {
            url_resolve(cur, k->location, next, UPNP_URL_LEN);
            strlcpy(cur, next, UPNP_URL_LEN);
            continue;
        }
        ESP_LOGW(TAG, "%s answered HTTP %d", cur, code);
        break;
    }
    free(cur);
    free(k);
    return NULL;
}

static int t_read(void *conn, void *buf, size_t n)
{
    conn_t *k = conn;
    if (n > 0x7FFFFFFF) n = 0x7FFFFFFF;
    int r = esp_http_client_read(k->c, buf, (int)n);
    if (r < 0) return -1;
    return r;
}

static void t_close(void *conn)
{
    conn_t *k = conn;
    esp_http_client_close(k->c);
    esp_http_client_cleanup(k->c);
    free(k);
}

static const nf_transport_t k_transport = { t_open, t_read, t_close, NULL };

/* ------------------------------------------------------------ the /net file system */
static nf_file_t *s_fd[NF_FDS];
static bool s_fd_used[NF_FDS];

static int vfs_open(const char *path, int flags, int mode)
{
    (void)mode;
    if ((flags & O_ACCMODE) != O_RDONLY) { errno = EROFS; return -1; }
    int slot = slot_of(path);
    if (slot < 0) { errno = ENOENT; return -1; }
    char *u = heap_caps_malloc(UPNP_URL_LEN, MALLOC_CAP_SPIRAM);
    if (!u) { errno = ENOMEM; return -1; }
    int fd = -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(u, s_tracks[slot].url, UPNP_URL_LEN);
    for (int i = 0; i < NF_FDS; i++) if (!s_fd_used[i]) { s_fd_used[i] = true; fd = i; break; }
    xSemaphoreGive(s_lock);
    if (fd < 0 || !u[0]) {
        free(u);
        if (fd >= 0) { xSemaphoreTake(s_lock, portMAX_DELAY); s_fd_used[fd] = false; xSemaphoreGive(s_lock); }
        errno = fd < 0 ? ENFILE : ENOENT;
        return -1;
    }
    nf_file_t *f = nf_open(&k_transport, u);                   /* network: outside the lock */
    free(u);
    if (!f) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_fd_used[fd] = false;
        xSemaphoreGive(s_lock);
        errno = EIO;
        return -1;
    }
    s_fd[fd] = f;
    return fd;
}

static ssize_t vfs_read(int fd, void *dst, size_t n)
{
    if (fd < 0 || fd >= NF_FDS || !s_fd[fd]) { errno = EBADF; return -1; }
    return nf_read(s_fd[fd], dst, n);
}

static off_t vfs_lseek(int fd, off_t off, int whence)
{
    if (fd < 0 || fd >= NF_FDS || !s_fd[fd]) { errno = EBADF; return -1; }
    int64_t r = nf_seek(s_fd[fd], off, whence);
    if (r < 0) { errno = EINVAL; return -1; }
    return (off_t)r;
}

static int vfs_fstat(int fd, struct stat *st)
{
    if (fd < 0 || fd >= NF_FDS || !s_fd[fd]) { errno = EBADF; return -1; }
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0444;
    int64_t sz = nf_size(s_fd[fd]);
    st->st_size = sz > 0 ? (off_t)sz : 0;
    st->st_blksize = 4096;                                     /* stdio's buffer: in PSRAM, not internal RAM */
    return 0;
}

#ifdef CONFIG_VFS_SUPPORT_DIR
static int vfs_stat(const char *path, struct stat *st)
{
    int slot = slot_of(path);
    if (slot < 0 || !s_tracks[slot].url[0]) { errno = ENOENT; return -1; }
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0444;
    st->st_size = s_tracks[slot].size;
    st->st_blksize = 4096;
    return 0;
}
#endif

static int vfs_close(int fd)
{
    if (fd < 0 || fd >= NF_FDS || !s_fd[fd]) { errno = EBADF; return -1; }
    nf_close(s_fd[fd]);
    s_fd[fd] = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_fd_used[fd] = false;
    xSemaphoreGive(s_lock);
    return 0;
}

static void *psram_alloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }
static void pause_ms(int ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }

void netfile_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_tracks = heap_caps_calloc(NF_SLOTS, sizeof(netfile_track_t), MALLOC_CAP_SPIRAM);
    if (!s_lock || !s_tracks) { ESP_LOGE(TAG, "not enough memory"); return; }
    nf_set_alloc(psram_alloc, free);
    nf_set_pause(pause_ms);
    static const esp_vfs_t vfs = {
        .flags = ESP_VFS_FLAG_DEFAULT,
        .open = vfs_open,
        .read = vfs_read,
        .lseek = vfs_lseek,
        .fstat = vfs_fstat,
        .close = vfs_close,
#ifdef CONFIG_VFS_SUPPORT_DIR
        .stat = vfs_stat,
#endif
    };
    esp_err_t e = esp_vfs_register(NETFILE_ROOT, &vfs, NULL);
    if (e != ESP_OK) ESP_LOGE(TAG, "can't mount %s (%s)", NETFILE_ROOT, esp_err_to_name(e));
}
