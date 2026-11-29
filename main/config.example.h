/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Your own settings. Copy this file to main/config.h and fill it in before building.
 * main/config.h is listed in .gitignore, so your details never end up in the repository.
 */
#pragma once

/* The Wi-Fi network to join at first start. Settings on the web page can choose another later,
 * and with a network cable plugged in Wi-Fi isn't used at all. To start with the setup network
 * instead (and choose a network from a phone), leave the placeholders as they are. */
#define WIFI_SSID     "YOUR_NETWORK_NAME"
#define WIFI_PASS     "YOUR_PASSWORD"

/* Optional: the player's own setup network, opened when it can't join one. Its name defaults to
 * "<player name> setup", and its password to "musiconly" (8-63 characters, or "" for none). */
/* #define SETUP_AP_SSID   "Music Only setup" */
/* #define SETUP_AP_PASS   "musiconly" */

/* Optional: a contact for MusicBrainz, which asks every application that looks up album details to
 * say how its user can be reached (an email or web address). It can also be set, or changed, on the
 * web page: Settings > Player setup > Album covers. The one set there wins. */
/* #define MUSICBRAINZ_CONTACT "you@example.com" */
