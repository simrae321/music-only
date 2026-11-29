# Music Only

A hi-fi music player for the ESP32-P4, built around bit-perfect playback. It plays music from a
microSD card, a USB drive, DLNA/UPnP music servers or internet radio. The sound goes out through a
USB DAC, or over I²S to a DAC such as the Khadas Tone2. Everything is controlled from a web page on
any phone, tablet or computer on the same network: there's no screen and no app to install.

<img width="1528" height="913" alt="msedge_pahO2uuMgF" src="https://github.com/user-attachments/assets/536d9521-8e69-41bb-a723-1b8c109c8124" />
<img width="1912" height="914" alt="msedge_kWfYq7k8fp" src="https://github.com/user-attachments/assets/8355950b-f51a-4e40-9dac-f1e3b075d129" />


## Features

- **Formats:**
  - FLAC (bit-perfect, up to 24-bit/192 kHz);
  - ALAC, AAC and MP3, including in MP4/M4A files;
  - Ogg FLAC.

  Gapless playback throughout.
- **Bit-perfect check:** an MD5 check at the DAC proves the music arrives untouched, and the page
  says why when it isn't (volume, room correction, crossfeed, normalisation).
- **Sources:**
  - microSD card and USB drive, with uploads from the browser;
  - UPnP/DLNA music servers;
  - internet radio, including Radio Paradise lossless (FLAC) and BBC streams. Songs heard on the
    radio can be kept in a list.
- **Sound:**
  - room correction: up to 16 parametric filters per channel, importing Room EQ Wizard and Equalizer
    APO filter files. An automatic preamp means it never clips, and there are 8 memories;
  - ReplayGain level normalisation;
  - headphone crossfeed;
  - the DAC's own hardware volume where it has one.
- **Library:**
  - playlists and favourites;
  - "play all" from a folder;
  - an album cover browser, with covers fetched from the Cover Art Archive when a folder has none;
  - a most-played chart;
  - "Play on" when an album ends.
- **The player:**
  - Ethernet or Wi-Fi;
  - a setup network with a captive portal for first start;
  - firmware updates from the web page, with automatic rollback;
  - a name of your choice on the network (`http://<name>.local/`).


## Hardware
- **Board:** Waveshare **ESP32-P4-WIFI6-POE-ETH**. It has an ESP32-P4 with 32 MB PSRAM, an ESP32-C6
  for Wi-Fi, 100 Mbit Ethernet, a microSD slot and a high-speed USB-A port. (PoE itself isn't needed.)
- **DAC, one of:**
  - **a USB Audio Class 2 DAC** on the USB-A port. Tested: Khadas Tone 1, Topping E30 II,
    Focusrite Scarlett 2i2, HiBy FC3.
  - **an I²S DAC** on the 40-pin header. Developed with the **Khadas Tone2 Maker Kit**, whose
    volume and digital filter are also controlled over its serial link:

    | Signal | P4 GPIO | Board header pin | Tone2 header pin |
    |---|---|---|---|
    | I²S bit clock | 20 | 14 | 29 |
    | I²S word clock | 21 | 12 | 32 |
    | I²S data | 22 | 11 | 31 |
    | I²S master clock | 23 | 8 | 30 |
    | I²S detect (high = I²S) | 33 | 30 | 35 |
    | UART TX (to the Tone2) | 4 | 17 | 16 |
    | UART RX (from the Tone2) | 5 | 15 | 15 |
    | Ground | — | 10 | 34 |

    Choose **GPIO I²S** as the Tone2's input with its knob. It remembers this. Keep the wires short
    (under 15 cm). The Tone2 keeps its own USB-C power.

    **Check every pin against your own boards' documentation before connecting anything.**

## Building
1. **Install ESP-IDF v5.5** (developed with v5.5.5), for example with the ESP-IDF extension for VS Code.
2. **Your settings:** copy `main/config.example.h` to `main/config.h`, then fill in your Wi-Fi network.
   `config.h` is ignored by git.
3. **Build and flash:** open the folder in VS Code and use **Build**, **Flash** and **Monitor**, or from
   a terminal:

       idf.py build
       idf.py -p <port> flash monitor

   The first build downloads Espressif's components into `managed_components/`. The board's
   configuration is in `sdkconfig`.
4. **Open the player:** browse to `http://music-only.local/`, or to the address shown on the monitor.
   Under **Settings → Player setup → Album covers**, enter an email or web address for MusicBrainz.
   It asks every application that looks up album covers for a way to reach its owner.

**Updates after that** don't need a cable. Bump `version.txt`, build, then on the player's web page use
**Settings → Player setup… → Install an update…** and choose `build/music-only.bin`.

**After editing the web page** (`main/webui_page.html`), run `python main/make_webui_page.py` to
regenerate `main/webui_page.h`.

## Status
A personal project, shared as it is. It's in daily use on the hardware above, but no support is
promised, and other boards or DACs may need changes.

## Licence
Copyright 2026 S. Rae.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use these files except in
compliance with the License. You may obtain a copy of the License in `LICENSE`, or at
<http://www.apache.org/licenses/LICENSE-2.0>.

Unless required by applicable law or agreed to in writing, software distributed under the License is
distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
implied. See the License for the specific language governing permissions and limitations under the
License.

Music Only includes and builds on software by others, under their own licences: see `NOTICE` and
`THIRD-PARTY.md`. Note that Espressif's audio decoders (`esp_audio_codec`) may be used only on
Espressif chips.

## Acknowledgements
Developed with the assistance of Claude (Anthropic).
Khadas Technology: Special thanks goes out to the technical team at Khadas who helped enormously when it came to interfacing
with their brilliant "Maker" version of their Tone2 DAC, making native volume adjustment, filter switching and muting possible.
