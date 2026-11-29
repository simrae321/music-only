/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * UPnP / DLNA media servers: the text side.
 *
 * Reading SSDP discovery answers, a server's device description, and the
 * ContentDirectory "Browse" answers (DIDL-Lite) that list its folders and
 * tracks; and writing the Browse request. Servers are forgiving about what
 * they send (unescaped '&', odd namespace prefixes, CDATA), so the parsing is
 * deliberately lenient.
 *
 * Pure C with no ESP-IDF calls, so it can be tested on a PC.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UPNP_URL_LEN  400
#define UPNP_ID_LEN   128

/* A media server on the network */
typedef struct {
    char name[64];                  /* friendlyName: "Synology DS220", "MiniDLNA" */
    char udn[72];                   /* uuid:..., tells servers apart */
    char location[UPNP_URL_LEN];    /* its device description */
    char control[UPNP_URL_LEN];     /* ContentDirectory control address (absolute) */
    char service_type[80];          /* "urn:schemas-upnp-org:service:ContentDirectory:1" */
} upnp_server_t;

/* A folder or a track */
typedef struct {
    char id[UPNP_ID_LEN];           /* object id, for browsing into a folder */
    char title[128];
    char artist[96];
    char album[96];
    char url[UPNP_URL_LEN];         /* the chosen resource ("" for folders) */
    char art[256];                  /* upnp:albumArtURI, "" if none */
    char mime[40];                  /* of the chosen resource: "audio/x-flac" */
    uint32_t size;                  /* bytes, 0 if unknown (capped at 4 GB) */
    uint32_t dur_s;
    uint32_t rate;                  /* Hz, 0 if not given */
    uint8_t bits, channels;
    uint16_t track;                 /* originalTrackNumber */
    uint32_t children;              /* folders: childCount, 0 if not given */
    bool container;
    bool playable;                  /* a track in a format we decode */
} upnp_item_t;

/* An SSDP answer or announcement: its LOCATION and USN headers. False if it
 * doesn't look like a media server's (ST/NT naming MediaServer or ContentDirectory). */
bool ssdp_parse(const char *msg, size_t n, char *location, size_t lcap, char *usn, size_t ucap);

/* The M-SEARCH request for media servers. */
int ssdp_msearch(char *out, size_t cap, const char *st, int mx);

/* Device description -> name and ContentDirectory control address.
 * False if the device has no ContentDirectory. */
bool upnp_parse_device(const char *xml, size_t n, const char *location, upnp_server_t *s);

/* The SOAP body for Browse (BrowseDirectChildren). Returns its length. */
int upnp_browse_body(char *out, size_t cap, const char *service_type, const char *object_id,
                     uint32_t start, uint32_t count);

/* A Browse answer. The buffer is modified (unescaped in place).
 * Appends to items (up to cap, *got counts them). *returned and *total are
 * the server's NumberReturned / TotalMatches (total may be 0 if unknown).
 * Items that aren't audio (photos, videos) are left out but still counted
 * in *returned. False if it isn't a Browse answer (e.g. a SOAP fault). */
bool upnp_parse_browse(char *resp, size_t n, upnp_item_t *items, int cap, int *got,
                       uint32_t *returned, uint32_t *total);

/* File extension that matches the item's format, for the decoder: ".flac",
 * ".mp3", ".m4a", ".aac", ".wav", ".ogg"; "" if none we play. */
const char *upnp_ext(const char *mime, const char *url);

/* Entities (&amp; &lt; &#233; ...) decoded in place; returns the new length. */
size_t xml_unescape(char *s, size_t n);
