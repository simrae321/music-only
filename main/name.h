/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * The player's name, chosen in Settings on its web page: the page's title, and the names it goes
 * by on the network - "Lounge" is http://lounge.local/, "lounge" in the router's list, and
 * "Lounge setup" for its setup network. So two players on one network can be told apart.
 * Until one is chosen it's "Music Only", at the board's own network name (menuconfig:
 * Music Only > Network name: music-only).
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define NAME_MAX_LEN   32                  /* bytes of UTF-8 */
#define NAME_HOST_LEN  32                  /* the network name: a-z, 0-9 and '-' (DHCP allows 32) */
#define NAME_DEFAULT   "Music Only"

/* The name ("Lounge", or the default) - out holds at least NAME_MAX_LEN + 1. */
void name_get(char *out, size_t cap);

/* The network name it asks for ("lounge") - out holds at least NAME_HOST_LEN + 1. On the
 * network it may end up "lounge-2", if another player already has the name (see webui.c). */
void name_host(char *out, size_t cap);

/* A name was chosen in Settings (not the default). */
bool name_chosen(void);

/* Choose a name: spaces trimmed, "" goes back to the default. Saved in the board's memory.
 * ESP_ERR_INVALID_ARG if it's too long or has control characters. Doesn't tell the network:
 * the caller does (net_name_changed, and mDNS in webui.c). */
esp_err_t name_set(const char *name);

/* The network name a name gives: "Café Nord 2" -> "cafe-nord-2"; the board's default if nothing
 * is left (a name in another alphabet). */
void name_to_host(const char *name, char *out, size_t cap);
