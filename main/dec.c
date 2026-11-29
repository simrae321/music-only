/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "dec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "dr_flac.h"
#include "mp4.h"
#include "esp_audio_dec_default.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"

static const char *TAG = "dec";

#define IN_CAP     (32 * 1024)      /* compressed bytes held for the parser */
#define PCM_START  (16 * 1024)      /* first output buffer; grows if a decoder asks */
#define MAX_ERRORS 200              /* consecutive bad frames before we give up */

/* ------------------------------------------------------------ format names */
audio_fmt_t fmt_from_name(const char *name)
{
    const char *dot = name ? strrchr(name, '.') : NULL;
    if (!dot) return FMT_UNKNOWN;
    static const struct { const char *ext; audio_fmt_t fmt; } k[] = {
        { ".flac", FMT_FLAC }, { ".mp3", FMT_MP3 }, { ".aac", FMT_AAC },
        { ".m4a", FMT_M4A },   { ".mp4", FMT_M4A }, { ".m4b", FMT_M4A }, { ".alac", FMT_M4A },
        { ".ogg", FMT_OGG },   { ".oga", FMT_OGG }, { ".opus", FMT_OGG },
        { ".wav", FMT_WAV },
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (strcasecmp(dot, k[i].ext) == 0) return k[i].fmt;
    }
    return FMT_UNKNOWN;
}

const char *fmt_label(audio_fmt_t f)
{
    switch (f) {
    case FMT_FLAC: return "FLAC";
    case FMT_MP3:  return "MP3";
    case FMT_AAC:  return "AAC";
    case FMT_M4A:  return "AAC";
    case FMT_OGG:  return "Ogg";
    case FMT_WAV:  return "WAV";
    default:       return "?";
    }
}

static bool has(const char *s, const char *word)        /* case-insensitive "contains" */
{
    size_t n = strlen(word);
    for (; *s; s++) if (strncasecmp(s, word, n) == 0) return true;
    return false;
}

audio_fmt_t fmt_from_mime(const char *mime)
{
    if (!mime) return FMT_UNKNOWN;
    if (has(mime, "mpeg") || has(mime, "mp3")) return FMT_MP3;
    if (has(mime, "aac") || has(mime, "aacp")) return FMT_AAC;
    if (has(mime, "mp4") || has(mime, "m4a")) return FMT_M4A;
    if (has(mime, "flac")) return FMT_FLAC;            /* may be Ogg FLAC: the caller sniffs */
    if (has(mime, "ogg") || has(mime, "opus")) return FMT_OGG;
    if (has(mime, "wav")) return FMT_WAV;
    return FMT_UNKNOWN;
}

/* ------------------------------------------------------------ state */
struct dec {
    audio_fmt_t fmt;

    /* FLAC (dr_flac) */
    drflac *fl;
    dec_read_fn fl_rd;              /* stream source for dec_open_flac_stream */
    void *fl_ctx;
    uint64_t fl_pos;

    /* everything else (esp_audio_codec) */
    esp_audio_simple_dec_handle_t h;
    FILE *file;
    dec_read_fn rd;
    void *ctx;
    uint8_t *in;
    uint32_t in_len, in_pos;
    bool src_end, flushed, ended;
    uint8_t *pcm;
    uint32_t pcm_cap, pcm_len, pcm_pos;
    int errors;

    /* MP4 files: our own demuxer hands the decoder one frame at a time */
    bool framed;
    mp4_t mp4;
    uint32_t in_cap;
    uint64_t skip_frames;           /* encoder delay to drop at the start (edit list) */

    uint32_t rate, kbps;
    uint8_t bits, channels, bps;    /* bps: bytes per sample in the decoder's output */

    /* seeking in files */
    esp_audio_simple_dec_cfg_t cfg; /* to start the decoder afresh after a jump */
    esp_aac_dec_cfg_t aac_cfg;
    uint32_t data_start, wav_block;
    uint64_t data_end, total_frames;
    uint8_t toc[100];               /* MP3 Xing seek table */
    bool have_toc;
};

static void *ps_malloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    return p ? p : malloc(n);
}

/* dr_flac's allocations in PSRAM too */
static void *fl_malloc(size_t sz, void *ud) { (void)ud; return ps_malloc(sz); }
static void *fl_realloc(void *p, size_t sz, void *ud)
{
    (void)ud;
    void *q = heap_caps_realloc(p, sz, MALLOC_CAP_SPIRAM);
    return q ? q : realloc(p, sz);
}
static void fl_free(void *p, void *ud) { (void)ud; free(p); }
static const drflac_allocation_callbacks k_alloc = { NULL, fl_malloc, fl_realloc, fl_free };

/* ------------------------------------------------------------ common */
uint32_t dec_rate(const dec_t *d) { return d->rate; }
uint8_t dec_bits(const dec_t *d) { return d->bits; }
uint8_t dec_channels(const dec_t *d) { return d->channels; }
uint32_t dec_kbps(const dec_t *d) { return d->kbps; }
bool dec_lossless(const dec_t *d) { return d->fmt == FMT_FLAC || d->fmt == FMT_WAV; }   /* ALAC: see meta */

void dec_close(dec_t *d)
{
    if (!d) return;
    if (d->fl) drflac_close(d->fl);
    if (d->h) esp_audio_simple_dec_close(d->h);
    if (d->framed) mp4_close(&d->mp4);
    if (d->file) fclose(d->file);
    free(d->in);
    free(d->pcm);
    free(d);
}

/* ------------------------------------------------------------ FLAC */
static dec_t *wrap(drflac *f)
{
    dec_t *d = calloc(1, sizeof(*d));
    if (!d) { drflac_close(f); return NULL; }
    d->fmt = FMT_FLAC;
    d->fl = f;
    d->rate = f->sampleRate;
    d->bits = (uint8_t)f->bitsPerSample;
    d->channels = (uint8_t)f->channels;
    return d;
}

dec_t *dec_wrap_flac(void *drflac_handle)
{
    return drflac_handle ? wrap((drflac *)drflac_handle) : NULL;
}

/* dr_flac takes a short read as the end of the stream, so fill the request. */
static size_t fl_read(void *ud, void *buf, size_t n)
{
    dec_t *d = ud;
    size_t total = 0;
    while (total < n) {
        size_t got = d->fl_rd(d->fl_ctx, (uint8_t *)buf + total, n - total);
        if (got == 0) break;
        total += got;
    }
    d->fl_pos += total;
    return total;
}

/* A stream can't seek back; dr_flac only ever skips forward. */
static drflac_bool32 fl_seek(void *ud, int offset, drflac_seek_origin origin)
{
    if (origin != DRFLAC_SEEK_CUR || offset < 0) return DRFLAC_FALSE;
    static uint8_t junk[1024];
    while (offset > 0) {
        size_t k = (size_t)offset < sizeof(junk) ? (size_t)offset : sizeof(junk);
        size_t got = fl_read(ud, junk, k);
        if (got == 0) return DRFLAC_FALSE;
        offset -= (int)got;
    }
    return DRFLAC_TRUE;
}

static drflac_bool32 fl_tell(void *ud, drflac_int64 *pos)
{
    *pos = (drflac_int64)((dec_t *)ud)->fl_pos;
    return DRFLAC_TRUE;
}

dec_t *dec_open_flac_stream(dec_read_fn rd, void *ctx)
{
    dec_t *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->fl_rd = rd;
    d->fl_ctx = ctx;
    drflac *f = drflac_open(fl_read, fl_seek, fl_tell, d, &k_alloc);   /* waits for the header */
    if (!f) { free(d); return NULL; }
    d->fmt = FMT_FLAC;
    d->fl = f;
    d->rate = f->sampleRate;
    d->bits = (uint8_t)f->bitsPerSample;
    d->channels = (uint8_t)f->channels;
    return d;
}

static int flac_read(dec_t *d, int32_t *dst, int frames)
{
    if (d->channels > 2) return 0;
    drflac_uint64 n = drflac_read_pcm_frames_s32(d->fl, (drflac_uint64)frames, (drflac_int32 *)dst);
    if (d->channels == 1) {                         /* mono: copy to both sides, back to front */
        for (int i = (int)n - 1; i >= 0; i--) { dst[2 * i + 1] = dst[i]; dst[2 * i] = dst[i]; }
    }
    return (int)n;
}

/* ------------------------------------------------------------ esp_audio_codec */
static void register_codecs(void)
{
    static bool done;
    if (done) return;
    esp_audio_dec_register_default();
    esp_audio_simple_dec_register_default();
    done = true;
}

static size_t src_read(dec_t *d, uint8_t *buf, size_t n)
{
    if (d->file) return fread(buf, 1, n, d->file);
    return d->rd ? d->rd(d->ctx, buf, n) : 0;
}

static void take_info(dec_t *d, uint32_t decoded)
{
    esp_audio_simple_dec_info_t info = {0};
    if (esp_audio_simple_dec_get_info(d->h, &info) != ESP_AUDIO_ERR_OK) return;
    d->rate = info.sample_rate;
    d->channels = info.channel ? info.channel : 2;
    d->bits = info.bits_per_sample ? info.bits_per_sample : 16;
    d->kbps = info.bitrate / 1000;
    d->bps = d->bits <= 8 ? 1 : d->bits <= 16 ? 2 : d->bits <= 24 ? 3 : 4;
    /* 24-bit audio may come in 4-byte containers: go by what divides evenly */
    if (d->bps == 3 && decoded % (3u * d->channels) != 0 && decoded % (4u * d->channels) == 0) d->bps = 4;
    ESP_LOGI(TAG, "decoding: %u Hz, %u-bit, %u ch, %u kbps", (unsigned)d->rate, d->bits, d->channels,
             (unsigned)d->kbps);
}

/* MP4: decode the next frame(s) until there's PCM. */
static bool refill_framed(dec_t *d)
{
    while (!d->ended) {
        uint64_t off;
        uint32_t size;
        if (!mp4_next(&d->mp4, &off, &size)) { d->ended = true; return false; }
        if (size == 0) continue;
        if (size > d->in_cap) {
            uint8_t *nb = ps_malloc(size);
            if (!nb) { d->ended = true; return false; }
            free(d->in);
            d->in = nb;
            d->in_cap = size;
        }
        if (fseek(d->file, (long)off, SEEK_SET) != 0 || fread(d->in, 1, size, d->file) != size) {
            d->ended = true;
            return false;
        }
        for (;;) {
            esp_audio_simple_dec_raw_t raw = { .buffer = d->in, .len = size };
            esp_audio_simple_dec_out_t out = { .buffer = d->pcm, .len = d->pcm_cap };
            esp_audio_err_t e = esp_audio_simple_dec_process(d->h, &raw, &out);
            if (e == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                uint8_t *nb = ps_malloc(out.needed_size);
                if (!nb) { d->ended = true; return false; }
                free(d->pcm);
                d->pcm = nb;
                d->pcm_cap = out.needed_size;
                continue;
            }
            if (e != ESP_AUDIO_ERR_OK) {
                if (++d->errors > MAX_ERRORS) {
                    ESP_LOGW(TAG, "too many bad frames (last error %d) - giving up", (int)e);
                    d->ended = true;
                    return false;
                }
                break;                              /* skip this frame */
            }
            if (!out.decoded_size) break;
            if (!d->rate) {
                take_info(d, out.decoded_size);
                if (d->mp4.timescale && d->mp4.priming)
                    d->skip_frames = (uint64_t)d->mp4.priming * d->rate / d->mp4.timescale;
            }
            d->errors = 0;
            d->pcm_len = out.decoded_size;
            d->pcm_pos = 0;
            uint32_t fb = (uint32_t)d->bps * d->channels;
            if (d->skip_frames && fb) {             /* drop the encoder's start-up delay */
                uint64_t have = d->pcm_len / fb;
                uint64_t drop = d->skip_frames < have ? d->skip_frames : have;
                d->pcm_pos = (uint32_t)(drop * fb);
                d->skip_frames -= drop;
                if (d->pcm_pos >= d->pcm_len) break;
            }
            return true;
        }
    }
    return false;
}

/* Decode until there is PCM waiting in d->pcm. False at the end. */
static bool refill(dec_t *d)
{
    if (d->framed) return refill_framed(d);
    bool need_more = false;
    while (!d->ended) {
        uint32_t left = d->in_len - d->in_pos;
        if (!d->src_end && (need_more || left < IN_CAP / 2)) {
            if (d->in_pos) {                        /* keep unconsumed bytes, at the front */
                memmove(d->in, d->in + d->in_pos, left);
                d->in_len = left;
                d->in_pos = 0;
            }
            if (d->in_len < IN_CAP) {
                size_t got = src_read(d, d->in + d->in_len, IN_CAP - d->in_len);
                if (got == 0) d->src_end = true;
                else d->in_len += (uint32_t)got;
            } else if (need_more) {                 /* full and still no progress: drop some and resync */
                d->in_pos = IN_CAP / 2;
                if (++d->errors > MAX_ERRORS) { d->ended = true; return false; }
                need_more = false;
                continue;
            }
            need_more = false;
            left = d->in_len - d->in_pos;
        }
        if (left == 0 && d->src_end) {
            if (d->flushed) { d->ended = true; return false; }
            d->flushed = true;                      /* one last call so a parser can flush */
        }

        esp_audio_simple_dec_raw_t raw = {
            .buffer = d->in + d->in_pos,
            .len = left,
            .eos = d->src_end,
        };
        esp_audio_simple_dec_out_t out = { .buffer = d->pcm, .len = d->pcm_cap };
        esp_audio_err_t e = esp_audio_simple_dec_process(d->h, &raw, &out);
        if (e == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            uint8_t *nb = ps_malloc(out.needed_size);
            if (!nb) { d->ended = true; return false; }
            free(d->pcm);
            d->pcm = nb;
            d->pcm_cap = out.needed_size;
            continue;
        }
        if (raw.consumed > left) raw.consumed = left;
        d->in_pos += raw.consumed;
        if (e != ESP_AUDIO_ERR_OK) {
            if (++d->errors > MAX_ERRORS) {
                ESP_LOGW(TAG, "too many bad frames (last error %d) - giving up", (int)e);
                d->ended = true;
                return false;
            }
            if (raw.consumed == 0) {                /* skip a little and let the parser find the next frame */
                uint32_t skip = left < 256 ? left : 256;
                d->in_pos += skip;
                if (skip == 0) need_more = true;
            }
            continue;
        }
        if (out.decoded_size) {
            if (!d->rate) take_info(d, out.decoded_size);
            d->errors = 0;
            d->pcm_len = out.decoded_size;
            d->pcm_pos = 0;
            return true;
        }
        if (raw.consumed == 0) {
            if (d->src_end && d->flushed) { d->ended = true; return false; }
            need_more = true;
        }
    }
    return false;
}

static int esp_read(dec_t *d, int32_t *dst, int frames)
{
    int done = 0;
    while (done < frames) {
        if (d->pcm_pos >= d->pcm_len && !refill(d)) break;
        const uint32_t fb = (uint32_t)d->bps * d->channels;     /* bytes per frame */
        uint32_t avail = (d->pcm_len - d->pcm_pos) / fb;
        if (avail == 0) { d->pcm_pos = d->pcm_len; continue; }
        uint32_t n = (uint32_t)(frames - done) < avail ? (uint32_t)(frames - done) : avail;
        const uint8_t *p = d->pcm + d->pcm_pos;
        for (uint32_t i = 0; i < n; i++) {
            int32_t s[2];
            for (int c = 0; c < 2; c++) {
                int src = c < d->channels ? c : 0;  /* mono: same sample both sides */
                const uint8_t *q = p + src * d->bps;
                switch (d->bps) {
                case 1:  s[c] = (int32_t)((uint32_t)(q[0] ^ 0x80) << 24); break;     /* 8-bit WAV is unsigned */
                case 2:  s[c] = (int32_t)(((uint32_t)q[1] << 24) | ((uint32_t)q[0] << 16)); break;
                case 3:  s[c] = (int32_t)(((uint32_t)q[2] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[0] << 8)); break;
                default: s[c] = (int32_t)(((uint32_t)q[3] << 24) | ((uint32_t)q[2] << 16) | ((uint32_t)q[1] << 8) | q[0]); break;
                }
            }
            dst[2 * (done + i)] = s[0];
            dst[2 * (done + i) + 1] = s[1];
            p += fb;
        }
        d->pcm_pos += n * fb;
        done += (int)n;
    }
    return done;
}

static esp_audio_simple_dec_type_t esp_type(audio_fmt_t f)
{
    switch (f) {
    case FMT_MP3: return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    case FMT_AAC: return ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
    case FMT_M4A: return ESP_AUDIO_SIMPLE_DEC_TYPE_M4A;
    case FMT_OGG: return ESP_AUDIO_SIMPLE_DEC_TYPE_OGG;
    case FMT_WAV: return ESP_AUDIO_SIMPLE_DEC_TYPE_WAV;
    default:      return ESP_AUDIO_SIMPLE_DEC_TYPE_NONE;
    }
}

static dec_t *esp_open(audio_fmt_t fmt, FILE *file, dec_read_fn rd, void *ctx, const char **why)
{
    static const char *dummy;
    if (!why) why = &dummy;
    register_codecs();
    dec_t *d = calloc(1, sizeof(*d));
    if (!d) { *why = "out of memory"; if (file) fclose(file); return NULL; }
    d->fmt = fmt;
    d->file = file;
    d->rd = rd;
    d->ctx = ctx;
    d->in = ps_malloc(IN_CAP);
    d->pcm = ps_malloc(PCM_START);
    d->pcm_cap = PCM_START;
    if (!d->in || !d->pcm) { *why = "out of memory"; dec_close(d); return NULL; }

    /* AAC-Plus (HE-AAC v1/v2) on, for radio and iTunes files alike */
    esp_aac_dec_cfg_t aac = ESP_AAC_DEC_CONFIG_DEFAULT();
    aac.aac_plus_enable = true;
    esp_alac_dec_cfg_t alac = ESP_ALAC_DEC_CONFIG_DEFAULT();
    esp_audio_simple_dec_cfg_t cfg = { .dec_type = esp_type(fmt) };
    if (fmt == FMT_AAC) { cfg.dec_cfg = &aac; cfg.cfg_size = sizeof(aac); }
    if (fmt == FMT_M4A) {
        /* Our demuxer reads the sample tables (works with 'moov' at either end
         * and with hi-res ALAC); the decoder just gets frames. */
        if (!file || !mp4_open(&d->mp4, file, why)) { dec_close(d); return NULL; }
        d->framed = true;
        d->in_cap = IN_CAP;
        cfg.use_frame_dec = true;
        if (d->mp4.codec == MP4_ALAC) {
            cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_ALAC;
            alac.codec_spec_info = d->mp4.cookie;
            alac.spec_info_len = d->mp4.cookie_len;
            cfg.dec_cfg = &alac;
            cfg.cfg_size = sizeof(alac);
        } else {
            cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
            aac.no_adts_header = true;
            aac.sample_rate = (int32_t)d->mp4.rate;
            aac.channel = (uint8_t)d->mp4.channels;
            aac.bits_per_sample = 16;
            cfg.dec_cfg = &aac;
            cfg.cfg_size = sizeof(aac);
        }
    }
    d->aac_cfg = aac;                                 /* kept for a fresh start after a jump */
    d->cfg = cfg;
    if (cfg.dec_cfg == &aac) d->cfg.dec_cfg = &d->aac_cfg;
    if (cfg.dec_type == ESP_AUDIO_SIMPLE_DEC_TYPE_NONE ||
        esp_audio_simple_dec_open(&cfg, &d->h) != ESP_AUDIO_ERR_OK) {
        *why = "this format can't be decoded";
        dec_close(d);
        return NULL;
    }
    if (!refill(d) || !d->rate) {                   /* first frame: now we know the rate */
        *why = "no playable audio found";
        dec_close(d);
        return NULL;
    }
    return d;
}

/* ------------------------------------------------------------ public opens */
dec_t *dec_open_file(const char *path, audio_fmt_t fmt, uint32_t skip_bytes, const char **why)
{
    static const char *dummy;
    if (!why) why = &dummy;
    if (fmt == FMT_FLAC) {
        drflac *f = drflac_open_file(path, &k_alloc);
        if (!f) { *why = "not a readable FLAC file"; return NULL; }
        return wrap(f);
    }
    FILE *file = fopen(path, "rb");
    if (!file) { *why = "could not open the file"; return NULL; }
    if (skip_bytes) fseek(file, (long)skip_bytes, SEEK_SET);
    return esp_open(fmt, file, NULL, NULL, why);
}

dec_t *dec_open_stream(audio_fmt_t fmt, dec_read_fn rd, void *ctx, const char **why)
{
    if (fmt == FMT_FLAC) {
        if (why) *why = "use dec_open_flac_stream";
        return NULL;
    }
    return esp_open(fmt, NULL, rd, ctx, why);
}

/* ------------------------------------------------------------ seeking */
void dec_set_layout(dec_t *d, uint32_t data_start, uint64_t total_frames, uint32_t wav_block)
{
    if (!d) return;
    d->data_start = data_start;
    d->total_frames = total_frames;
    d->wav_block = wav_block;
    if (!d->file) return;
    long here = ftell(d->file);
    if (fseek(d->file, 0, SEEK_END) == 0) d->data_end = (uint64_t)ftell(d->file);
    if (d->fmt == FMT_MP3 && d->data_end > data_start + 200) {    /* Xing / Info table of contents */
        uint8_t fr[200];
        if (fseek(d->file, (long)data_start, SEEK_SET) == 0 && fread(fr, 1, sizeof(fr), d->file) == sizeof(fr)) {
            for (int i = 4; i + 8 + 100 <= (int)sizeof(fr); i++) {
                if (memcmp(fr + i, "Xing", 4) && memcmp(fr + i, "Info", 4)) continue;
                uint32_t flags = ((uint32_t)fr[i + 4] << 24) | (fr[i + 5] << 16) | (fr[i + 6] << 8) | fr[i + 7];
                int p = i + 8;
                if (flags & 1) p += 4;                          /* frames */
                if (flags & 2) p += 4;                          /* bytes */
                if ((flags & 4) && p + 100 <= (int)sizeof(fr)) { memcpy(d->toc, fr + p, 100); d->have_toc = true; }
                break;
            }
        }
    }
    fseek(d->file, here, SEEK_SET);
}

/* Throw away what's buffered and start the decoder afresh (MP3 / ADTS frames resync). */
static bool restart(dec_t *d, bool new_decoder)
{
    d->in_len = d->in_pos = 0;
    d->pcm_len = d->pcm_pos = 0;
    d->src_end = d->flushed = d->ended = false;
    d->errors = 0;
    if (!new_decoder) return true;
    esp_audio_simple_dec_close(d->h);
    d->h = NULL;
    uint32_t rate = d->rate;
    if (esp_audio_simple_dec_open(&d->cfg, &d->h) != ESP_AUDIO_ERR_OK) { d->ended = true; return false; }
    d->rate = 0;                                                /* take_info() runs again on the next frame */
    bool ok = refill(d);
    if (!d->rate) d->rate = rate;
    return ok;
}

bool dec_seek(dec_t *d, uint64_t frame)
{
    if (!d) return false;
    if (d->fl) {                                                /* FLAC files: dr_flac seeks itself */
        if (d->fl_rd) return false;                             /* a stream can't go back */
        return drflac_seek_to_pcm_frame(d->fl, frame) == DRFLAC_TRUE;
    }
    if (!d->file) return false;
    if (d->framed) {                                            /* M4A: by packet */
        mp4_t *m = &d->mp4;
        if (!m->nsamples || !m->timescale || !m->duration || !d->rate) return false;
        uint64_t units = frame * m->timescale / d->rate + (uint64_t)(m->priming > 0 ? m->priming : 0);
        uint64_t upp = m->delta ? m->delta : m->duration / m->nsamples;   /* media units per packet */
        if (!upp) return false;
        uint64_t pk = units / upp;
        if (pk > 0) pk--;                                       /* one packet early: AAC needs the overlap */
        if (pk >= m->nsamples) return false;
        if (!mp4_seek(m, (uint32_t)pk)) return false;
        restart(d, false);
        d->skip_frames = (units - pk * upp) * d->rate / m->timescale;
        return true;
    }
    if (d->fmt == FMT_WAV) {
        if (!d->wav_block || !d->data_start) return false;
        uint64_t off = d->data_start + frame * d->wav_block;
        if (d->data_end && off >= d->data_end) return false;
        if (fseek(d->file, (long)off, SEEK_SET) != 0) return false;
        return restart(d, false);
    }
    if (d->fmt == FMT_MP3 || d->fmt == FMT_AAC) {
        if (d->data_end <= d->data_start) return false;
        if (!d->total_frames && d->kbps && d->rate)             /* raw AAC: no length in the file */
            d->total_frames = (d->data_end - d->data_start) * 8 / d->kbps * d->rate / 1000;
        if (!d->total_frames) return false;
        if (frame >= d->total_frames) return false;
        uint64_t span = d->data_end - d->data_start;
        uint64_t off;
        if (d->have_toc) {                                      /* VBR: Xing's 100-point table */
            double pc = (double)frame * 100.0 / (double)d->total_frames;
            int a = (int)pc;
            if (a > 99) a = 99;
            double fa = d->toc[a], fb = a < 99 ? d->toc[a + 1] : 256.0;
            double x = fa + (fb - fa) * (pc - a);
            off = d->data_start + (uint64_t)(x / 256.0 * (double)span);
        } else {                                                /* constant bitrate: in proportion */
            off = d->data_start + span * frame / d->total_frames;
        }
        if (fseek(d->file, (long)off, SEEK_SET) != 0) return false;
        return restart(d, true);
    }
    return false;                                               /* Ogg: not yet */
}

int dec_read(dec_t *d, int32_t *dst, int frames)
{
    if (!d || frames <= 0) return 0;
    return d->fl ? flac_read(d, dst, frames) : esp_read(d, dst, frames);
}
