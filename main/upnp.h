/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * UPnP / DLNA control point: finds the music servers on the network (a NAS,
 * MiniDLNA, Plex, Jellyfin, Asset, Windows Media Player...) and lists their
 * folders and tracks. The tracks themselves are then played through
 * netfile.c like files.
 *
 * All calls block on the network: use them from a worker task (the browser
 * task), never the LVGL task.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "upnp_xml.h"

#define UPNP_MAX_SERVERS 8

/* Ask the network for media servers (takes about 3 s). Returns how many were
 * found and described, sorted by name; -1 without Wi-Fi. */
int upnp_discover(upnp_server_t *out, int cap);

/* A folder's contents, in the server's order (up to cap entries, fetched in
 * pages). *total is the folder's full size if the server says. Photos and
 * videos are left out. False with a short reason in *why if it failed. */
bool upnp_browse(const upnp_server_t *s, const char *object_id, upnp_item_t *items, int cap,
                 int *got, uint32_t *total, const char **why);
