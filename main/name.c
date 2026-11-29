/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/* The player's name: see name.h. */
#include "name.h"
#include "board.h"
#include <string.h>
#include <stdint.h>
#include "nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "name";
#define NVS_NS  "media"
#define NVS_KEY "name"

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_name[NAME_MAX_LEN + 1];             /* "" = the default */
static char s_host[NAME_HOST_LEN + 1];
static bool s_loaded;

/* U+00C0..U+00FF (Latin-1 letters with accents) as plain letters; '-' for x and the division sign */
static const char k_latin1[64 + 1] = "aaaaaaaceeeeiiiidnooooo-ouuuuytsaaaaaaaceeeeiiiidnooooo-ouuuuyty";

void name_to_host(const char *name, char *out, size_t cap)
{
    size_t n = 0, lim = cap - 1 < NAME_HOST_LEN ? cap - 1 : NAME_HOST_LEN;
    bool dash = true;                              /* no '-' at the start */
    const uint8_t *p = (const uint8_t *)(name ? name : "");
    while (*p && n < lim) {
        char c = 0;
        if (*p < 0x80) {
            uint8_t a = *p++;
            if (a >= 'A' && a <= 'Z') c = (char)(a - 'A' + 'a');
            else if ((a >= 'a' && a <= 'z') || (a >= '0' && a <= '9')) c = (char)a;
        } else if (*p == 0xC3 && (p[1] & 0xC0) == 0x80) {    /* U+00C0 + the low 6 bits */
            c = k_latin1[p[1] & 0x3F];
            if (c == '-') c = 0;
            p += 2;
        } else {                                   /* another letter or sign: a break */
            p++;
            while ((*p & 0xC0) == 0x80) p++;
        }
        if (c) {
            out[n++] = c;
            dash = false;
        } else if (!dash) {
            out[n++] = '-';
            dash = true;
        }
    }
    while (n && out[n - 1] == '-') n--;            /* none at the end */
    out[n] = 0;
    if (!n) strlcpy(out, BOARD_HOSTNAME, cap);
}

static void load(void)
{
    if (s_loaded) return;
    char v[NAME_MAX_LEN + 1] = "";
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t l = sizeof(v);
        if (nvs_get_str(h, NVS_KEY, v, &l) != ESP_OK) v[0] = 0;
        nvs_close(h);
    }
    char host[NAME_HOST_LEN + 1];
    name_to_host(v, host, sizeof(host));
    portENTER_CRITICAL(&s_mux);
    memcpy(s_name, v, sizeof(s_name));
    memcpy(s_host, host, sizeof(s_host));
    s_loaded = true;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "%s (%s.local)", v[0] ? v : NAME_DEFAULT, host);
}

void name_get(char *out, size_t cap)
{
    load();
    portENTER_CRITICAL(&s_mux);
    strlcpy(out, s_name[0] ? s_name : NAME_DEFAULT, cap);
    portEXIT_CRITICAL(&s_mux);
}

void name_host(char *out, size_t cap)
{
    load();
    portENTER_CRITICAL(&s_mux);
    strlcpy(out, s_host, cap);
    portEXIT_CRITICAL(&s_mux);
}

bool name_chosen(void)
{
    load();
    return s_name[0] != 0;
}

esp_err_t name_set(const char *name)
{
    load();
    if (!name) name = "";
    while (*name == ' ') name++;                   /* trim */
    size_t n = strlen(name);
    while (n && name[n - 1] == ' ') n--;
    if (n > NAME_MAX_LEN) return ESP_ERR_INVALID_ARG;
    for (size_t i = 0; i < n; i++)
        if ((uint8_t)name[i] < 0x20 || name[i] == 0x7F) return ESP_ERR_INVALID_ARG;
    char v[NAME_MAX_LEN + 1];
    memcpy(v, name, n);
    v[n] = 0;
    if (!strcmp(v, NAME_DEFAULT)) v[0] = 0;        /* the default by name is the default */

    nvs_handle_t h;
    esp_err_t e = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (e == ESP_OK) {
        e = v[0] ? nvs_set_str(h, NVS_KEY, v) : nvs_erase_key(h, NVS_KEY);
        if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
        if (e == ESP_OK) e = nvs_commit(h);
        nvs_close(h);
    }
    if (e != ESP_OK) return e;
    char host[NAME_HOST_LEN + 1];
    name_to_host(v, host, sizeof(host));
    portENTER_CRITICAL(&s_mux);
    memcpy(s_name, v, sizeof(s_name));
    memcpy(s_host, host, sizeof(s_host));
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "now %s (%s.local)", v[0] ? v : NAME_DEFAULT, host);
    return ESP_OK;
}
