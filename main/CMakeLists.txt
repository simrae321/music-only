# Music Only: for the Waveshare ESP32-P4-WIFI6-POE-ETH (no screen). app.c is the core, the web page is the way in.
idf_component_register(
    SRCS "app.c" "player.c" "art.c" "art_scale.c" "art_png.c" "net.c" "radio.c"
         "ogg_flac.c" "usb_core.c" "usb_audio.c" "usb_mic.c" "measure.c" "storage.c" "flac_meta.c" "dr_flac_impl.c"
         "lodepng_impl.c" "dec.c" "meta.c" "mp4.c" "stations.c" "segments.c"
         "upnp.c" "upnp_xml.c" "netfile.c" "nf_core.c" "playlist.c" "tree.c" "songs.c"
         "coverart.c" "art_jpeg.c" "art_jenc.c" "webui.c" "board_mark.c" "name.c" "verify.c" "albums.c" "health.c" "eq.c" "out.c" "i2s_out.c" "tone2.c" "norm.c" "xfeed.c" "plays.c"
    INCLUDE_DIRS "."
)

if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/config.h")
    message(FATAL_ERROR "main/config.h is missing: copy main/config.example.h to main/config.h and fill it in.")
endif()

# The firmware file to install from the web page: build/music-only.bin, a copy of the <project>.bin
# that ESP-IDF makes. (The player checks the project name, "music_only", before accepting an update.)
if(NOT CMAKE_BUILD_EARLY_EXPANSION AND NOT BOOTLOADER_BUILD)
    idf_build_get_property(build_dir BUILD_DIR)
    set(player_bin "music-only.bin")
    add_custom_target(player_bin ALL
        COMMAND ${CMAKE_COMMAND} -E copy "${build_dir}/${CMAKE_PROJECT_NAME}.bin" "${build_dir}/${player_bin}"
        COMMENT "Firmware file: ${player_bin}"
        VERBATIM)
    add_dependencies(player_bin app)
endif()
