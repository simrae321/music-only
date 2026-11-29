/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/* Wi-Fi (through the board's ESP32-C6), and on the POE-ETH board the network cable.
 * The Wi-Fi network comes from Settings (saved in the board's memory); config.h is only
 * the fallback for a board that has never been set up.
 * With the cable in (and an address from the router) the board is on the network by cable and
 * the Wi-Fi is switched off; unplugged, the Wi-Fi comes back on and joins its network again. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    NET_NO_NETWORK,        /* nothing saved and nothing in config.h */
    NET_CONNECTING,
    NET_UP,
    NET_FAILED,            /* last attempt failed; still retrying */
} net_state_t;

typedef struct {
    net_state_t state;
    char ssid[33];
    char ip[16];           /* "" until connected */
    int rssi;              /* dBm, 0 if not connected */
    const char *problem;   /* short reason after a failure, else NULL */
    bool from_settings;    /* false = using config.h */
    bool setup_on;         /* the board's own setup network is open */
    int setup_clients;     /* phones / computers on it */
    bool has_eth;          /* the board has a network socket */
    bool cable;            /* a cable is plugged in (the link is up) */
    bool wired;            /* on the network by cable: state NET_UP, ip is the cable's, Wi-Fi off */
    int eth_mbps;          /* 10 or 100, with the cable in */
    bool eth_full;         /* full duplex */
} net_info_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secure;
} net_ap_t;

void net_start(void);                    /* connects in the background and keeps reconnecting */
bool net_is_up(void);                    /* has an IP address (Wi-Fi or cable) */
void net_get_info(net_info_t *out);

/* Blocking (2-4 s): don't call from the LVGL task. Strongest first, one entry
 * per network name. Returns the count, or -1 if the scan failed (or the Wi-Fi is off
 * for the cable). */
int net_scan(net_ap_t *out, int cap);

/* Save a network and switch to it; pass "" for an open network. Blocks ~0.3 s:
 * call from a worker task, not the LVGL task. Same for net_forget(). */
void net_set_network(const char *ssid, const char *pass);

/* Forget the saved network and go back to config.h (if it has one). */
void net_forget(void);

/* ---- for the web page, which is cut off while the board changes network.
 * Both return at once; the work happens ~1 s later on the link-check task, so the
 * page's answer gets out first. */

/* Join ssid, but keep it only if it connects within ~30 s: otherwise go back to the
 * network in use now. False if a try is already under way, or the Wi-Fi is off for the cable. */
bool net_try_network(const char *ssid, const char *pass);
/* net_forget(), a second from now. */
void net_forget_later(void);

typedef enum { NET_TRY_NONE, NET_TRY_TRYING, NET_TRY_JOINED, NET_TRY_WENT_BACK } net_try_state_t;
typedef struct {
    net_try_state_t state;
    char ssid[33];         /* the network tried */
    char back_to[33];      /* the one it went back to (NET_TRY_WENT_BACK) */
    const char *problem;   /* why it didn't join, or NULL */
} net_try_t;
void net_last_try(net_try_t *out);

/* config.h's network ("" if it still has the placeholder): where net_forget() goes. */
const char *net_fallback_ssid(void);

/* Secure (https) downloads take a lot of internal RAM while they connect, so
 * only one runs at a time: wrap each one in these. */
void net_https_begin(void);
void net_https_end(void);

/* ---- the setup network: the board's own Wi-Fi, opened when it has no network to be on (none set
 * up, or the one set up hasn't answered for 2 minutes). A phone joins it and gets the page, whose
 * Settings choose the real network. Closes once the board is on a network. Its name: "<the player's
 * name> setup", or before it has one config.h's SETUP_AP_SSID, else "Music Only setup". Password:
 * config.h's SETUP_AP_PASS if it defines one, else "musiconly". */
bool net_setup_on(void);
const char *net_setup_ssid(void);
const char *net_setup_pass(void);
const char *net_setup_address(void);     /* "192.168.4.1" */

/* The player's name has changed (name.h): the router sees the new one at the next address. The
 * setup network takes it the next time it opens. */
void net_name_changed(void);
