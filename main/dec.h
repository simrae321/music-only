/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * One decoder interface for the player, whatever the format.
 *
 *   FLAC          dr_flac (bit-perfect, as before)
 *   MP3, AAC,     Espressif's esp_audio_codec "simple decoder", which finds the
 *   M4A (AAC or   frames itself (MP3 / ADTS AAC / MP4 / Ogg / WAV containers)
 *   ALAC), Ogg
 *   (Vorbis/Opus),
 *   WAV
 *
 * Output is always stereo, 32-bit, left-justified (a 16-bit sample is << 16),
 * which is what the ring buffer and the DAC driver expect.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    FMT_UNKNOWN = 0,
    FMT_FLAC,
    FMT_MP3,
    FMT_AAC,           /* raw ADTS AAC (internet radio, .aac files) */
    FMT_M4A,           /* MP4 container: AAC or ALAC */
    FMT_OGG,           /* Ogg container: Vorbis, Opus (FLAC-in-Ogg radio has its own path) */
    FMT_WAV,
} audio_fmt_t;

/* From a file name's extension; FMT_UNKNOWN if we can't play it. */
audio_fmt_t fmt_from_name(const char *name);

/* "FLAC", "MP3", "AAC", "Ogg", "WAV" */
const char *fmt_label(audio_fmt_t fmt);

/* From an HTTP Content-Type such as "audio/mpeg"; FMT_UNKNOWN if unrecognised. */
audio_fmt_t fmt_from_mime(const char *mime);

/* Bytes from a source; 0 means the end (or a stop request). */
typedef size_t (*dec_read_fn)(void *ctx, void *buf, size_t n);

typedef struct dec dec_t;

/* Open a file. For FMT_MP3, skip_bytes jumps over an ID3v2 tag (can be 0).
 * Decodes the first frame straight away so the sample rate is known. */
dec_t *dec_open_file(const char *path, audio_fmt_t fmt, uint32_t skip_bytes, const char **why);

/* Open a byte stream (radio). Not FMT_FLAC: FLAC streams use dec_wrap_flac. */
dec_t *dec_open_stream(audio_fmt_t fmt, dec_read_fn rd, void *ctx, const char **why);

/* Take over an already-open dr_flac decoder (a drflac *). */
dec_t *dec_wrap_flac(void *drflac_handle);

/* Open a FLAC byte stream through dr_flac (plain FLAC radio stations). */
dec_t *dec_open_flac_stream(dec_read_fn rd, void *ctx);

uint32_t dec_rate(const dec_t *d);
uint8_t dec_bits(const dec_t *d);          /* source bit depth */
uint8_t dec_channels(const dec_t *d);      /* source channels (output is always stereo) */
uint32_t dec_kbps(const dec_t *d);         /* 0 if unknown */
bool dec_lossless(const dec_t *d);

/* What seeking needs to know about a file that the decoder doesn't: where the
 * audio starts (after tags / the WAV header), how long it is in frames, and
 * for WAV the bytes per frame. FLAC and M4A don't need it. */
void dec_set_layout(dec_t *d, uint32_t data_start, uint64_t total_frames, uint32_t wav_block);

/* Jump to PCM frame `frame` (at dec_rate). Exact for FLAC, WAV and M4A; for MP3
 * and AAC files it goes by the Xing table or the bitrate, so it's close.
 * False if this source can't seek (streams, Ogg). */
bool dec_seek(dec_t *d, uint64_t frame);

/* Up to `frames` stereo frames into dst (2 * frames int32). 0 = the end. */
int dec_read(dec_t *d, int32_t *dst, int frames);

void dec_close(dec_t *d);
