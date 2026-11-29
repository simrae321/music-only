# Third-party software

Music Only is Copyright 2026 S. Rae and licensed under the Apache License 2.0 (see `LICENSE`
and `NOTICE`). It builds on the work of others, each under its own licence. Those licences allow this
use, and they ask that the credits below stay with the code.

## Included in this repository (`main/`)

| What | Files | Author | Licence |
|---|---|---|---|
| dr_flac: FLAC decoder | `dr_flac.h` | David Reid, github.com/mackron/dr_libs | Public domain or MIT-0 (your choice). See the end of the file. |
| stb_image: image loader | `stb_image.h` | Sean Barrett, github.com/nothings/stb | Public domain or MIT (your choice). See the end of the file. |
| LodePNG: PNG decoder | `lodepng.h`, `lodepng_code.inc` | Lode Vandevenne, github.com/lvandeve/lodepng | zlib licence. See the top of `lodepng.h`. |
| Tiny JPEG Encoder | `tiny_jpeg.h` | Sergio Gonzalez, github.com/serge-rgb/TinyJPEG | Public domain. See the file. |
| Barlow typeface | `fonts/barlow-*.woff2`, and the data in `webui_fonts.h` | The Barlow Project Authors, github.com/jpt/barlow | SIL Open Font Licence 1.1 (`fonts/OFL-Barlow.txt`) |
| Doto typeface | `fonts/doto-*.woff2`, and the data in `webui_fonts.h` | The Doto Project Authors, github.com/oliverlalan/Doto | SIL Open Font Licence 1.1 (`fonts/OFL-Doto.txt`) |

`main/storage.c` adapts the SD card mounting from Espressif's board support package (Apache 2.0,
Copyright 2024 Espressif Systems), as its header says.

## Downloaded by the build (`managed_components/`, not in this repository)

| Component | Author | Licence |
|---|---|---|
| ESP-IDF (the framework itself) | Espressif Systems | Apache 2.0 |
| `espressif/usb_host_msc`, `espressif/mdns`, `espressif/esp_hosted`, `espressif/esp_wifi_remote` | Espressif Systems | Apache 2.0 |
| `espressif/esp_audio_codec` (AAC, MP3 and other decoders) | Espressif Systems | **Espressif Modified MIT**: may be used *only* with Espressif chips. Taking this player to other hardware would mean replacing these decoders. |

Each component's own `LICENSE` file is in `managed_components/` after a build.

## Services the player talks to
- **MusicBrainz** (album details) and the **Cover Art Archive** (covers). MusicBrainz asks each
  application to identify itself with a contact address: enter one on the player's web page
  (Settings → Player setup → Album covers), or set `MUSICBRAINZ_CONTACT` in `main/config.h`.
- Internet radio stations and music servers are the user's own choice and aren't part of the software.
