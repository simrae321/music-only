/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * The web remote: a page for phones and computers at http://music-only.local/
 * (or the board's IP address), and a Volumio-compatible API on the same
 * server, so a Volumio remote control works by pointing it at this board.
 * The name follows the player's name, chosen in Settings (name.h); until then it's the one in
 * menuconfig: Music Only > Network name.
 *
 *   GET  /                          the remote control page
 *   GET  /api/v1/getState           what's playing (status, title, artist, album,
 *                                   albumart, seek ms, duration s, volume, ...)
 *   GET  /api/v1/commands/?cmd=...  play pause toggle stop prev next
 *                                   seek&position=<s>  volume&volume=<0-100|plus|minus|mute|unmute>
 *                                   random&value=<true|false>  repeat&value=<true|false>
 *                                   repeatSingle&value=<true|false>
 *                                   (ours: volume&db=<dB>, fav = heart the track playing,
 *                                   sleep[&value=<minutes>])
 *   GET  /api/v1/stations           your stations' folders;  POST: add or remove a station in stations.txt
 *   GET  /api/v1/browse?uri=...     folders and tracks; no uri = the sources
 *        (POST {"uri":...} too, for paths too long for an address)
 *   POST /api/v1/replaceAndPlay     {"item":{"uri":...}} (optionally "list" and "index")
 *   POST /api/v1/addToQueue         {"uri":...} (ours: "next":true = play next)
 *   GET  /albumart                  the cover on screen, as a baseline JPEG
 *   GET  /api/v1/ping               "pong"
 *
 *   Settings (the page's gear key). The POSTs need an X-Requested-With header, so only
 *   this board's own page can use them:
 *   GET  /api/v1/network            Wi-Fi: state, network, address, signal, the last web join,
 *                                   "setup" while the board's own setup network is open
 *   POST /api/v1/network            {"action":"scan"} -> the networks around
 *                                   {"action":"join","ssid":...,"pass":...}: kept if it connects
 *                                   within 30 s, else back to the network in use before
 *                                   {"action":"forget"}: back to config.h's network
 *   GET  /api/v1/dac                the DAC: name, rate, its clock, dropouts since it was plugged in
 *   GET  /api/v1/firmware           the version running, the one before, whether updates can be done
 *   POST /api/v1/firmware           the .bin file (build/<project>.bin) as the body: installed
 *                                   into the other slot, then a restart
 *   POST /api/v1/firmware/previous  restart into the version before
 *   POST /api/v1/reboot             restart
 *
 *   While the setup network is open, any address the server doesn't know (a phone's "am I
 *   online?" checks) is redirected to the page, so the phone opens it by itself.
 *
 * The uris are the real paths ("/sdcard/Music/Album/01.flac"), "radio",
 * "radio/UK/BBC", "radio://<n>" for a station, "playlists" and
 * "playlists/<name>[/<entry>]".
 *
 * The server runs at a low priority with its stack in PSRAM; audio comes first.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

/* Start the server (once, after net_start). mDNS name from name.h when the
 * espressif/mdns component is in the project. */
void webui_start(void);

/* Built with mDNS (so http://music-only.local/ works)? */
bool webui_has_mdns(void);

/* Where it is on the network: "lounge.local" (or "lounge-2.local" if another player has the
 * name); "" without mDNS. */
void webui_host(char *out, size_t cap);

/* Rename the player (name.h) and tell the network: the router at the next address, mDNS now.
 * ESP_ERR_INVALID_ARG: too long, or control characters. Not from the LVGL task (it waits on NVS). */
esp_err_t webui_rename(const char *name);

/* Play an album from the album index (albums.h: a card folder, or "upnp/<server>/<folder>"), as the
 * page's double-tap does. Any task: the work is done on the web server's task, so it doesn't wait for
 * the network. False if it couldn't be asked; problems are shown through webui_host_notice. */
bool webui_play_album(const char *uri);

/* ---- provided by the application (main.c); called from the web server's task */

typedef enum { WEBUI_LIST_NONE, WEBUI_LIST_FOLDER, WEBUI_LIST_PLAYLIST, WEBUI_LIST_RADIO,
               WEBUI_LIST_TREE   /* every track under a folder (an artist) */ } webui_list_t;

/* A list just started playing from the web (for resuming after power-on). */
void webui_host_started(webui_list_t kind, const char *list);

/* Play playlist `name` from entry idx. False if the card isn't there. */
bool webui_host_play_playlist(const char *name, int idx);

/* Play the most played tracks, in that order, from entry idx (step 59). */
bool webui_host_play_most(int idx);

/* The track playing: 1 in Favourites, 0 not, -1 can't be (radio, nothing playing). */
int webui_host_fav_state(void);
/* The heart: the track playing in or out of Favourites. False if it can't be. */
bool webui_host_fav_toggle(void);

typedef struct {
    int32_t db256, lo, hi, step;         /* volume and its range, 1/256 dB */
    bool mute, hw, present;              /* hw: the DAC's own control; present: a DAC is connected */
    int steps;                           /* not 0: the volume counts the DAC's own steps (the Tone2's 33), not dB */
} webui_volume_t;
void webui_host_get_volume(webui_volume_t *v);
void webui_host_set_volume(int32_t db256, bool mute);

/* The DAC, for the page: what it is, what it's doing, and how it's been going. */
typedef struct {
    bool present, streaming, vol_hw;
    char name[48];
    uint32_t rate;                       /* streaming at (Hz), 0 = not streaming */
    uint8_t bits;
    double clock_hz;                     /* the rate the DAC's own clock runs at (from its feedback) */
    uint32_t drops;                      /* since it was plugged in: the music ran dry (arrived late) */
    uint32_t usb_glitches;               /*   ... a USB packet failed, or the DAC was kept waiting */
    int32_t last_glitch_s;               /* seconds since the last of either, -1 = none */
    int32_t since_s;                     /* seconds since it was plugged in */
    uint8_t nrates;                      /* the rates it plays (fixed rates have min == max) */
    uint32_t rate_min[16], rate_max[16];
    uint8_t output;                      /* where the music goes (step 51): 0 = a USB DAC, 1 = the I2S DAC on the header */
    bool usb_present;                    /* a USB DAC is plugged in (whichever is chosen) */
    char usb_name[48];
} webui_dac_t;
void webui_host_get_dac(webui_dac_t *d);
void webui_host_set_output(int output);  /* 0 USB, 1 I2S */

void webui_host_set_shuffle(bool on);
void webui_host_set_repeat(int mode);    /* pl_repeat_t */

/* Sleep timer: minutes from now (0 = off), or -1 for the next of off/15/30/45/60/90. */
void webui_host_sleep(int minutes);
int webui_host_sleep_left(void);         /* minutes left, 0 = off */

/* A line on the screen's status line (the web page is installing firmware). */
void webui_host_notice(const char *text);
/* The board restarts in 2 s (new firmware, or asked from the page): stop the music. */
void webui_host_restarting(void);
