/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "upnp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "net.h"

static const char *TAG = "upnp";

#define MAX_RESP      (2 * 1024 * 1024)  /* largest answer we accept */
#define PAGE          100                /* entries asked for per Browse */
#define MAX_LOCATIONS 16
#define SEARCH_MS     3000

/* ------------------------------------------------------------ HTTP */
typedef struct { char *buf; size_t len, cap; bool overflow; } acc_t;

static esp_err_t acc_cb(esp_http_client_event_t *e)
{
    acc_t *a = e->user_data;
    if (e->event_id != HTTP_EVENT_ON_DATA || !a || e->data_len <= 0) return ESP_OK;
    size_t need = a->len + (size_t)e->data_len + 1;
    if (need > a->cap) {
        size_t nc = a->cap ? a->cap : 16384;
        while (nc < need) nc *= 2;
        if (nc > MAX_RESP) { a->overflow = true; return ESP_OK; }
        char *nb = heap_caps_realloc(a->buf, nc, MALLOC_CAP_SPIRAM);
        if (!nb) { a->overflow = true; return ESP_OK; }
        a->buf = nb;
        a->cap = nc;
    }
    memcpy(a->buf + a->len, e->data, (size_t)e->data_len);
    a->len += (size_t)e->data_len;
    a->buf[a->len] = 0;
    return ESP_OK;
}

/* GET (body NULL) or SOAP POST. Returns the HTTP status, -1 if no answer. */
static int http_req(const char *url, const char *soap_action, const char *body, acc_t *a)
{
    a->len = 0;
    a->overflow = false;
    esp_http_client_config_t cfg = {
        .url = url,
        .method = body ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = 8000,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .user_agent = "ESP32-P4/1.0 UPnP/1.1 MusicOnly/1.0",
        .event_handler = acc_cb,
        .user_data = a,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -1;
    if (body) {
        esp_http_client_set_header(c, "Content-Type", "text/xml; charset=\"utf-8\"");
        esp_http_client_set_header(c, "SOAPACTION", soap_action);
        esp_http_client_set_post_field(c, body, (int)strlen(body));
    }
    esp_err_t e = esp_http_client_perform(c);
    int code = (e == ESP_OK) ? esp_http_client_get_status_code(c) : -1;
    if (e != ESP_OK) ESP_LOGW(TAG, "%s: %s", url, esp_err_to_name(e));
    esp_http_client_cleanup(c);
    if (a->overflow) { ESP_LOGW(TAG, "%s: answer too large", url); return -1; }
    return code;
}

/* ------------------------------------------------------------ discovery */
static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static int by_name(const void *a, const void *b)
{
    return strcasecmp(((const upnp_server_t *)a)->name, ((const upnp_server_t *)b)->name);
}

int upnp_discover(upnp_server_t *out, int cap)
{
    if (!net_is_up()) return -1;
    char (*loc)[UPNP_URL_LEN] = heap_caps_calloc(MAX_LOCATIONS, UPNP_URL_LEN, MALLOC_CAP_SPIRAM);
    char *pkt = heap_caps_malloc(1600, MALLOC_CAP_SPIRAM);
    if (!loc || !pkt) { free(loc); free(pkt); return 0; }
    int nloc = 0;

    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s < 0) { free(loc); free(pkt); return 0; }
    struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = 0, .sin_addr.s_addr = htonl(INADDR_ANY) };
    bind(s, (struct sockaddr *)&me, sizeof(me));
    net_info_t ni;
    net_get_info(&ni);
    struct in_addr ifa;
    if (inet_aton(ni.ip, &ifa)) setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, &ifa, sizeof(ifa));
    uint8_t ttl = 4;
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    struct sockaddr_in grp = { .sin_family = AF_INET, .sin_port = htons(1900) };
    inet_aton("239.255.255.250", &grp.sin_addr);

    /* ask twice (UDP can be lost), for both the device and the service */
    static const char *const st[] = { "urn:schemas-upnp-org:device:MediaServer:1",
                                      "urn:schemas-upnp-org:service:ContentDirectory:1" };
    int64_t t0 = now_ms(), next_send = t0;
    int sends = 0;
    while (now_ms() - t0 < SEARCH_MS) {
        if (sends < 2 && now_ms() >= next_send) {
            for (int i = 0; i < 2; i++) {
                int n = ssdp_msearch(pkt, 1600, st[i], 2);
                sendto(s, pkt, n, 0, (struct sockaddr *)&grp, sizeof(grp));
            }
            sends++;
            next_send = now_ms() + 1000;
        }
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(s, &rf);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 200 * 1000 };
        if (select(s + 1, &rf, NULL, NULL, &tv) <= 0) continue;
        int n = recv(s, pkt, 1599, 0);
        if (n <= 0) continue;
        pkt[n] = 0;
        char where[UPNP_URL_LEN], usn[128];
        if (!ssdp_parse(pkt, (size_t)n, where, sizeof(where), usn, sizeof(usn))) continue;
        bool seen = false;
        for (int i = 0; i < nloc && !seen; i++) seen = !strcmp(loc[i], where);
        if (!seen && nloc < MAX_LOCATIONS) strlcpy(loc[nloc++], where, UPNP_URL_LEN);
    }
    close(s);
    free(pkt);
    ESP_LOGI(TAG, "%d server address(es) answered", nloc);

    /* describe each one */
    int found = 0;
    acc_t a = { 0 };
    for (int i = 0; i < nloc && found < cap; i++) {
        int code = http_req(loc[i], NULL, NULL, &a);
        if (code != 200 || !a.len) { ESP_LOGW(TAG, "%s: HTTP %d", loc[i], code); continue; }
        upnp_server_t sv;
        if (!upnp_parse_device(a.buf, a.len, loc[i], &sv)) { ESP_LOGW(TAG, "%s: no ContentDirectory", loc[i]); continue; }
        bool dup = false;
        for (int k = 0; k < found && !dup; k++) dup = sv.udn[0] && !strcmp(out[k].udn, sv.udn);
        if (dup) continue;
        out[found++] = sv;
        ESP_LOGI(TAG, "server: %s (%s)", sv.name, sv.control);
    }
    free(a.buf);
    free(loc);
    qsort(out, (size_t)found, sizeof(upnp_server_t), by_name);
    return found;
}

/* ------------------------------------------------------------ browsing */
/* MiniDLNA and others show Pictures / Video at the top even for a music-only
 * library: not much use on a music player. */
static bool not_music(const upnp_item_t *it)
{
    static const char *const skip[] = { "Video", "Videos", "Pictures", "Photos", "Images" };
    if (!it->container) return false;
    for (size_t i = 0; i < sizeof(skip) / sizeof(skip[0]); i++) if (!strcasecmp(it->title, skip[i])) return true;
    return false;
}

bool upnp_browse(const upnp_server_t *s, const char *object_id, upnp_item_t *items, int cap,
                 int *got, uint32_t *total, const char **why)
{
    *got = 0;
    *total = 0;
    *why = NULL;
    char action[160];
    snprintf(action, sizeof(action), "\"%s#Browse\"", s->service_type);
    char *body = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM);
    if (!body) { *why = "Not enough memory"; return false; }
    acc_t a = { 0 };
    uint32_t start = 0;
    bool ok = true;
    while (*got < cap) {
        uint32_t want = (uint32_t)(cap - *got) < PAGE ? (uint32_t)(cap - *got) : PAGE;
        upnp_browse_body(body, 2048, s->service_type, object_id, start, want);
        int code = http_req(s->control, action, body, &a);
        if (code != 200) {
            *why = code < 0 ? "The server didn't answer" : "The server refused to list this folder";
            ESP_LOGW(TAG, "Browse %s: HTTP %d", object_id, code);
            ok = false;
            break;
        }
        uint32_t returned = 0, tm = 0;
        if (!upnp_parse_browse(a.buf, a.len, items, cap, got, &returned, &tm)) {
            *why = "The server's answer wasn't understood";
            ok = false;
            break;
        }
        if (tm) *total = tm;
        start += returned;
        if (returned == 0 || returned < want || (tm && start >= tm)) break;
    }
    free(a.buf);
    free(body);
    if (!ok && *got > 0) ok = true;                  /* show what we have */
    if (ok && strcmp(object_id, "0") == 0) {        /* tidy the top level */
        int k = 0;
        for (int i = 0; i < *got; i++) if (!not_music(&items[i])) { if (k != i) items[k] = items[i]; k++; }
        *got = k;
    }
    return ok;
}
