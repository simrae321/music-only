/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * Room measurement: see measure.h.
 *
 * The sweep is Farina's exponential sine sweep, 15 Hz to 22 kHz in 2^17 samples (2.7 s at 48 kHz),
 * faded in over 50 ms and out over 10 ms. One speaker at a time; the other is silent.
 * Recording: from 0.3 s before the sweep until 1.2 s after it ends (the room's tail and the
 * output's latency), at most MEAS_N samples.
 * Deconvolution: H = Y.conj(X) / (|X|^2 + e), e = 1e-6 of the largest |X|^2, zero outside
 * 18 Hz .. 21 kHz; the impulse response h = IFFT(H); its peak is the sound's arrival.
 */
#include "measure.h"
#include "usb_mic.h"
#include "out.h"
#include "player.h"
#include <string.h>
#include <math.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "measure";

#define RATE        48000
#define SWEEP_N     131072                   /* 2^17: 2.73 s */
#define MEAS_N      262144                   /* 2^18: the FFT, 5.46 s of recording */
#define F1          15.0
#define F2          22000.0
#define PRE_MS      300                      /* recording before the sweep */
#define TAIL_MS     1200                     /* after it */
#define WIN_PRE     48                       /* the window: 1 ms before the peak */
#define WIN_LEN     24000                    /* to 500 ms after */
#define SPEC_N      32768                    /* the response's FFT */

#define NVS_NS      "media"
#define NVS_KEY_CAL "mcal"

/* ------------------------------------------------------------ state */
static SemaphoreHandle_t s_lock;
static meas_t *s_res;                         /* MEAS_MAX, PSRAM, oldest first */
static int s_nres;
static uint16_t s_next_id = 1;
static volatile meas_state_t s_state;
static char s_msg[96];
static volatile int s_progress;

static int s_req_ch, s_req_level;
static bool s_req_eq;

/* the sweep being played (the pull runs in the output's own task or USB callback) */
static float *s_sweep;
static volatile uint32_t s_play_pos;
static volatile int s_play_ch;
static volatile uint32_t s_play_len;         /* sweep + tail, frames */

typedef struct { char name[MEAS_CAL_NAME]; int16_t db100[MEAS_POINTS]; } cal_blob_t;
static cal_blob_t *s_cal;                     /* PSRAM; name "" = none */

static void set_msg(meas_state_t st, int pct, const char *m)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state = st;
    s_progress = pct;
    strlcpy(s_msg, m, sizeof s_msg);
    xSemaphoreGive(s_lock);
}

/* ------------------------------------------------------------ FFT (in place, complex, radix 2) */
typedef struct { float re, im; } cpx;

static void fft(cpx *a, int n, bool inverse)
{
    for (int i = 1, j = 0; i < n; i++) {             /* bit reversal */
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) { cpx t = a[i]; a[i] = a[j]; a[j] = t; }
    }
    for (int len = 2; len <= n; len <<= 1) {
        double ang = (inverse ? 2.0 : -2.0) * M_PI / len;
        double wr0 = cos(ang), wi0 = sin(ang);
        int half = len >> 1;
        double wr = 1.0, wi = 0.0;
        for (int k = 0; k < half; k++) {             /* twiddles by recurrence, in double */
            float fr = (float)wr, fi = (float)wi;
            for (int i = k; i < n; i += len) {
                cpx *u = &a[i], *v = &a[i + half];
                float tr = v->re * fr - v->im * fi, ti = v->re * fi + v->im * fr;
                v->re = u->re - tr; v->im = u->im - ti;
                u->re += tr; u->im += ti;
            }
            double t = wr * wr0 - wi * wi0;
            wi = wr * wi0 + wi * wr0;
            wr = t;
            if ((k & 63) == 63) {                    /* keep it exact over long runs */
                double a2 = ang * (k + 1);
                wr = cos(a2); wi = sin(a2);
            }
        }
        vTaskDelay(1);                               /* let others run */
    }
    if (inverse) { float s = 1.0f / n; for (int i = 0; i < n; i++) { a[i].re *= s; a[i].im *= s; } }
}

/* ------------------------------------------------------------ the sweep */
static void make_sweep(float amp)
{
    const double T = (double)SWEEP_N / RATE, L = T / log(F2 / F1);
    const int fin = RATE / 20, fout = RATE / 100;
    for (int i = 0; i < SWEEP_N; i++) {
        double t = (double)i / RATE;
        double v = sin(2.0 * M_PI * F1 * L * (exp(t / L) - 1.0));
        if (i < fin) v *= 0.5 - 0.5 * cos(M_PI * i / fin);
        if (i > SWEEP_N - fout) v *= 0.5 - 0.5 * cos(M_PI * (SWEEP_N - i) / fout);
        s_sweep[i] = (float)(v * amp);
    }
}

static int sweep_pull(int32_t *dst, int frames, void *ctx)
{
    (void)ctx;
    uint32_t p = s_play_pos;
    const int ch = s_play_ch;
    for (int f = 0; f < frames; f++, p++) {
        float v = p < SWEEP_N ? s_sweep[p] : 0.0f;
        int32_t s = (int32_t)(v * 2147483647.0f);
        dst[2 * f] = ch == 0 ? s : 0;
        dst[2 * f + 1] = ch == 1 ? s : 0;
    }
    s_play_pos = p;
    return frames;                                   /* silence after the sweep, never "short" */
}

/* ------------------------------------------------------------ analysis */
static float db_of(double p) { return p > 1e-30 ? (float)(10.0 * log10(p)) : -300.0f; }

/* The response on the 1/48-octave grid from a power spectrum of SPEC_N bins. */
static void to_grid(const float *pw, int16_t *out)
{
    const double bin = (double)RATE / SPEC_N;
    for (int k = 0; k < MEAS_POINTS; k++) {
        double f = 20.0 * pow(2.0, k / 48.0);
        double lo = f * pow(2.0, -1.0 / 96), hi = f * pow(2.0, 1.0 / 96);
        int a = (int)ceil(lo / bin), b = (int)floor(hi / bin);
        double p;
        if (b >= a) {                                /* bins in the band: their mean */
            double s = 0; int n = 0;
            for (int i = a; i <= b && i < SPEC_N / 2; i++) { s += pw[i]; n++; }
            p = n ? s / n : 0;
        } else {                                     /* narrower than a bin: between the two nearest */
            double x = f / bin;
            int i = (int)x; double fr = x - i;
            if (i + 1 >= SPEC_N / 2) i = SPEC_N / 2 - 2;
            p = pw[i] * (1 - fr) + pw[i + 1] * fr;
        }
        float d = db_of(p);
        if (d < -300) d = -300;
        out[k] = (int16_t)lrintf(fmaxf(-320.0f, fminf(320.0f, d)) * 100.0f);
    }
}

/* Deconvolves rec (n samples) by the sweep. Fills m->db100, delay. False if out of memory. */
static bool analyse(const float *rec, int n, meas_t *m)
{
    cpx *Y = heap_caps_calloc(MEAS_N, sizeof(cpx), MALLOC_CAP_SPIRAM);
    cpx *X = heap_caps_calloc(MEAS_N, sizeof(cpx), MALLOC_CAP_SPIRAM);
    float *pw = heap_caps_malloc(SPEC_N / 2 * sizeof(float), MALLOC_CAP_SPIRAM);
    if (!Y || !X || !pw) { heap_caps_free(Y); heap_caps_free(X); heap_caps_free(pw); return false; }
    for (int i = 0; i < n && i < MEAS_N; i++) Y[i].re = rec[i];
    for (int i = 0; i < SWEEP_N; i++) X[i].re = s_sweep[i];
    fft(Y, MEAS_N, false);
    fft(X, MEAS_N, false);
    float xmax = 0;
    for (int i = 0; i < MEAS_N; i++) { float p = X[i].re * X[i].re + X[i].im * X[i].im; if (p > xmax) xmax = p; }
    const float eps = xmax * 1e-6f;
    const double bin = (double)RATE / MEAS_N;
    for (int i = 0; i < MEAS_N; i++) {
        int k = i <= MEAS_N / 2 ? i : MEAS_N - i;    /* the frequency of this bin */
        double f = k * bin;
        if (f < 18.0 || f > 21000.0) { Y[i].re = Y[i].im = 0; continue; }
        float xr = X[i].re, xi = X[i].im, d = xr * xr + xi * xi + eps;
        float yr = Y[i].re, yi = Y[i].im;
        Y[i].re = (yr * xr + yi * xi) / d;
        Y[i].im = (yi * xr - yr * xi) / d;
    }
    heap_caps_free(X);
    fft(Y, MEAS_N, true);                            /* Y is now the impulse response (real part) */
    s_progress += 10;

    int peak = 0; float pv = 0;
    for (int i = 0; i < MEAS_N - SWEEP_N / 2; i++) { float a = fabsf(Y[i].re); if (a > pv) { pv = a; peak = i; } }
    m->delay_ms = (float)(peak - (int)(PRE_MS * RATE / 1000)) * 1000.0f / RATE;

    /* the window, from 1 ms before the peak: flat, then a half-Hann over its last 20% */
    cpx *S = heap_caps_calloc(SPEC_N, sizeof(cpx), MALLOC_CAP_SPIRAM);
    if (!S) { heap_caps_free(Y); heap_caps_free(pw); return false; }
    const int start = peak - WIN_PRE, fade = WIN_LEN / 5;
    for (int i = 0; i < WIN_LEN && i < SPEC_N; i++) {
        int j = start + i;
        if (j < 0) j += MEAS_N;                      /* (wraps: the IR is circular) */
        float w = 1.0f;
        if (i < WIN_PRE) w = 0.5f - 0.5f * cosf((float)M_PI * i / WIN_PRE);
        if (i > WIN_LEN - fade) w = 0.5f + 0.5f * cosf((float)M_PI * (i - (WIN_LEN - fade)) / fade);
        S[i].re = Y[j % MEAS_N].re * w;
    }
    heap_caps_free(Y);
    fft(S, SPEC_N, false);
    for (int i = 0; i < SPEC_N / 2; i++) pw[i] = S[i].re * S[i].re + S[i].im * S[i].im;
    heap_caps_free(S);
    to_grid(pw, m->db100);
    heap_caps_free(pw);
    return true;
}

/* ------------------------------------------------------------ one speaker */
static bool stop_player(char *why, int cap)
{
    pl_state_t st;
    player_get_state(&st);
    if (st.status == PL_STOPPED) return true;
    player_stop();
    for (int i = 0; i < 60; i++) {                   /* 3 s */
        vTaskDelay(pdMS_TO_TICKS(50));
        player_get_state(&st);
        if (st.status == PL_STOPPED) { vTaskDelay(pdMS_TO_TICKS(200)); return true; }
    }
    snprintf(why, cap, "The music wouldn't stop");
    return false;
}

static bool mic_ready(void)
{
    usb_mic_listen(30);
    for (int i = 0; i < 40; i++) {                   /* 2 s */
        mic_status_t m;
        usb_mic_get_status(&m);
        if (m.listening && m.packets > 50) return true;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return false;
}

static bool measure_one(int ch, int level_db, float *rec, int pct0, int pct1, char *why, int cap)
{
    const char *side = ch == 0 ? "left" : "right";
    char m[96];
    snprintf(m, sizeof m, "Sweeping the %s speaker…", side);
    set_msg(MS_BUSY, pct0, m);

    if (!mic_ready()) { snprintf(why, cap, "The microphone isn't sending sound"); return false; }
    uint64_t pos = usb_mic_write_pos();
    vTaskDelay(pdMS_TO_TICKS(PRE_MS));

    s_play_pos = 0;
    s_play_ch = ch;
    s_play_len = SWEEP_N + TAIL_MS * RATE / 1000;
    g_out_raw = OUT_RAW_XFEED | (s_req_eq ? 0 : OUT_RAW_EQ);
    esp_err_t e = out_stream_start(RATE, sweep_pull, NULL);
    if (e != ESP_OK) {
        g_out_raw = 0;
        snprintf(why, cap, "The DAC wouldn't start at 48 kHz");
        return false;
    }
    int64_t t0 = esp_timer_get_time();
    while (s_play_pos < s_play_len) {
        vTaskDelay(pdMS_TO_TICKS(50));
        int64_t el = esp_timer_get_time() - t0;
        s_progress = pct0 + (int)((pct1 - pct0) * 0.6 * fminf(1.0f, (float)s_play_pos / s_play_len));
        if (el > 15000000) {                         /* the pull stopped being called: something took the output */
            out_stream_stop();
            g_out_raw = 0;
            snprintf(why, cap, "The sweep was interrupted (did the music start?)");
            return false;
        }
    }
    out_stream_stop();
    g_out_raw = 0;

    int n = usb_mic_read(&pos, rec, MEAS_N);
    mic_status_t ms;
    usb_mic_get_status(&ms);
    if (n < (int)(SWEEP_N + PRE_MS * RATE / 1000)) {
        snprintf(why, cap, "The recording was too short (%d samples)", n);
        return false;
    }
    if (ms.rate != RATE) { snprintf(why, cap, "The microphone records at %lu Hz; 48 kHz is needed", (unsigned long)ms.rate); return false; }

    meas_t *r = heap_caps_calloc(1, sizeof(meas_t), MALLOC_CAP_SPIRAM);
    if (!r) { snprintf(why, cap, "Out of memory"); return false; }
    /* the room before the sweep, and the loudest the mic heard */
    double nsq = 0; int nn = PRE_MS * RATE / 1000 * 2 / 3;
    for (int i = 0; i < nn; i++) nsq += (double)rec[i] * rec[i];
    float pk = 0; uint32_t clip = 0;
    for (int i = 0; i < n; i++) { float a = fabsf(rec[i]); if (a > pk) pk = a; if (a >= 0.9999f) clip++; }
    r->noise_db = db_of(nsq / nn);
    r->peak_db = pk > 0 ? 20.0f * log10f(pk) : -120.0f;
    r->clipped = clip;
    r->ch = (uint8_t)ch;
    r->level_db = (int8_t)level_db;
    r->with_eq = s_req_eq;
    r->when = (uint32_t)(esp_timer_get_time() / 1000000);
    if (r->peak_db - r->noise_db < 12.0f) {
        heap_caps_free(r);
        snprintf(why, cap, "The microphone hardly heard the %s sweep (peak %.0f dBFS, room %.0f dBFS): turn the volume up", side, pk > 0 ? 20 * log10f(pk) : -120, db_of(nsq / nn));
        return false;
    }

    snprintf(m, sizeof m, "Working out the %s speaker's response…", side);
    set_msg(MS_BUSY, pct0 + (pct1 - pct0) * 6 / 10, m);
    if (!analyse(rec, n, r)) { heap_caps_free(r); snprintf(why, cap, "Out of memory for the analysis"); return false; }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    r->id = s_next_id++;
    if (s_nres == MEAS_MAX) { memmove(&s_res[0], &s_res[1], sizeof(meas_t) * (MEAS_MAX - 1)); s_nres--; }
    s_res[s_nres++] = *r;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "%s: peak %.1f dBFS, room %.1f dBFS, %lu clipped, sound after %.1f ms",
             side, r->peak_db, r->noise_db, (unsigned long)r->clipped, r->delay_ms);
    heap_caps_free(r);
    return true;
}

static void measure_task(void *arg)
{
    (void)arg;
    char why[96] = "";
    bool ok = false;
    float *rec = heap_caps_malloc(MEAS_N * sizeof(float), MALLOC_CAP_SPIRAM);
    s_sweep = heap_caps_malloc(SWEEP_N * sizeof(float), MALLOC_CAP_SPIRAM);
    if (!rec || !s_sweep) {
        snprintf(why, sizeof why, "Out of memory for the measurement");
    } else if (stop_player(why, sizeof why)) {
        make_sweep(powf(10.0f, s_req_level / 20.0f));
        ok = true;
        if (s_req_ch == 0 || s_req_ch == 2) ok = measure_one(0, s_req_level, rec, 0, s_req_ch == 2 ? 50 : 100, why, sizeof why);
        if (ok && s_req_ch == 2) vTaskDelay(pdMS_TO_TICKS(500));
        if (ok && (s_req_ch == 1 || s_req_ch == 2)) ok = measure_one(1, s_req_level, rec, s_req_ch == 2 ? 50 : 0, 100, why, sizeof why);
    }
    usb_mic_listen(0);
    heap_caps_free(rec);
    heap_caps_free(s_sweep);
    s_sweep = NULL;
    if (ok) set_msg(MS_DONE, 100, s_req_ch == 2 ? "Both speakers measured" : "Measured");
    else { set_msg(MS_FAILED, 0, why); ESP_LOGW(TAG, "%s", why); }
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------ public */
void measure_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_res = heap_caps_calloc(MEAS_MAX, sizeof(meas_t), MALLOC_CAP_SPIRAM);
    s_cal = heap_caps_calloc(1, sizeof(cal_blob_t), MALLOC_CAP_SPIRAM);
    nvs_handle_t h;
    if (s_cal && nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t l = sizeof(cal_blob_t);
        if (nvs_get_blob(h, NVS_KEY_CAL, s_cal, &l) != ESP_OK || l != sizeof(cal_blob_t)) memset(s_cal, 0, sizeof *s_cal);
        s_cal->name[MEAS_CAL_NAME - 1] = 0;
        nvs_close(h);
    }
}

bool measure_start(int ch, int level_db, bool with_eq, char *why, int cap)
{
    if (!s_lock || !s_res) { snprintf(why, cap, "Out of memory"); return false; }
    if (s_state == MS_BUSY) { snprintf(why, cap, "A measurement is already running"); return false; }
    mic_status_t m;
    usb_mic_get_status(&m);
    if (!m.present) { snprintf(why, cap, "Plug in a USB measurement microphone first"); return false; }
    if (m.rate != RATE) { snprintf(why, cap, "The microphone records at %lu Hz; 48 kHz is needed", (unsigned long)m.rate); return false; }
    if (!out_rate_supported(RATE)) { snprintf(why, cap, "The DAC doesn't play 48 kHz"); return false; }
    if (ch < 0 || ch > 2) ch = 2;
    if (level_db < -40) level_db = -40;
    if (level_db > -6) level_db = -6;
    s_req_ch = ch;
    s_req_level = level_db;
    s_req_eq = with_eq;
    set_msg(MS_BUSY, 0, "Stopping the music…");
    /* priority 1: below the web server (2), so the page keeps getting answers during the sums */
    if (xTaskCreate(measure_task, "measure", 6144, NULL, 1, NULL) != pdPASS) {
        set_msg(MS_FAILED, 0, "Couldn't start");
        snprintf(why, cap, "Out of memory");
        return false;
    }
    return true;
}

void measure_status(meas_status_t *o)
{
    if (!s_lock) { memset(o, 0, sizeof *o); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    o->state = s_state;
    o->progress = s_progress;
    strlcpy(o->msg, s_msg, sizeof o->msg);
    xSemaphoreGive(s_lock);
}

int measure_count(void) { return s_nres; }

bool measure_get(int i, meas_t *out)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = i >= 0 && i < s_nres;
    if (ok) *out = s_res[i];
    xSemaphoreGive(s_lock);
    return ok;
}

bool measure_delete(uint16_t id)
{
    if (!s_lock) return false;
    bool found = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < s_nres; i++) {
        if (s_res[i].id != id) continue;
        memmove(&s_res[i], &s_res[i + 1], sizeof(meas_t) * (s_nres - i - 1));
        s_nres--;
        found = true;
        break;
    }
    xSemaphoreGive(s_lock);
    return found;
}

void measure_clear(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_nres = 0;
    xSemaphoreGive(s_lock);
}

bool measure_cal(char *name, int cap, int16_t *db100)
{
    if (!s_cal || !s_cal->name[0]) { if (name) name[0] = 0; return false; }
    if (name) strlcpy(name, s_cal->name, cap);
    if (db100) memcpy(db100, s_cal->db100, sizeof s_cal->db100);
    return true;
}

bool measure_set_cal(const char *name, const int16_t *db100)
{
    if (!s_cal) return false;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t e;
    if (!name || !name[0] || !db100) {
        memset(s_cal, 0, sizeof *s_cal);
        e = nvs_erase_key(h, NVS_KEY_CAL);
        if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    } else {
        strlcpy(s_cal->name, name, sizeof s_cal->name);
        memcpy(s_cal->db100, db100, sizeof s_cal->db100);
        e = nvs_set_blob(h, NVS_KEY_CAL, s_cal, sizeof *s_cal);
    }
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK;
}
