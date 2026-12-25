/* SPDX-License-Identifier: Apache-2.0 */
#include "dsp_biquad.h"

#include <math.h>
#include <string.h>

#include "dsps_biquad.h"

/* ESP_DSP micro-prints are not used here: the chain must stay quiet. */

#define ADSP_PI 3.14159265358979f
#define ADSP_IDENTITY_EPS 1e-6f

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

/* Normalise by a0 and store {b0, b1, b2, a1, a2}. */
static void store(float out[5], float b0, float b1, float b2,
                  float a0, float a1, float a2) {
    if (fabsf(a0) < 1e-12f) {
        adsp_bq_identity(out);
        return;
    }
    const float inv = 1.0f / a0;
    out[0] = b0 * inv;
    out[1] = b1 * inv;
    out[2] = b2 * inv;
    out[3] = a1 * inv;
    out[4] = a2 * inv;
}

void adsp_bq_identity(float out[5]) {
    out[0] = 1.0f;
    out[1] = 0.0f;
    out[2] = 0.0f;
    out[3] = 0.0f;
    out[4] = 0.0f;
}

bool adsp_bq_is_identity(const float c[5]) {
    return fabsf(c[0] - 1.0f) < ADSP_IDENTITY_EPS &&
           fabsf(c[1]) < ADSP_IDENTITY_EPS &&
           fabsf(c[2]) < ADSP_IDENTITY_EPS &&
           fabsf(c[3]) < ADSP_IDENTITY_EPS &&
           fabsf(c[4]) < ADSP_IDENTITY_EPS;
}

void adsp_bq_lpf(float fs, float f0, float q, float out[5]) {
    f0 = clampf(f0, 10.0f, 0.45f * fs);
    q = clampf(q, 0.05f, 20.0f);
    const float w0 = 2.0f * ADSP_PI * f0 / fs;
    const float c = cosf(w0);
    const float alpha = sinf(w0) / (2.0f * q);
    store(out, (1.0f - c) * 0.5f, 1.0f - c, (1.0f - c) * 0.5f,
          1.0f + alpha, -2.0f * c, 1.0f - alpha);
}

void adsp_bq_hpf(float fs, float f0, float q, float out[5]) {
    f0 = clampf(f0, 10.0f, 0.45f * fs);
    q = clampf(q, 0.05f, 20.0f);
    const float w0 = 2.0f * ADSP_PI * f0 / fs;
    const float c = cosf(w0);
    const float alpha = sinf(w0) / (2.0f * q);
    store(out, (1.0f + c) * 0.5f, -(1.0f + c), (1.0f + c) * 0.5f,
          1.0f + alpha, -2.0f * c, 1.0f - alpha);
}

void adsp_bq_peak(float fs, float f0, float q, float gain_db, float out[5]) {
    f0 = clampf(f0, 10.0f, 0.45f * fs);
    q = clampf(q, 0.05f, 20.0f);
    const float w0 = 2.0f * ADSP_PI * f0 / fs;
    const float c = cosf(w0);
    const float alpha = sinf(w0) / (2.0f * q);
    const float a = powf(10.0f, gain_db / 40.0f);
    store(out, 1.0f + alpha * a, -2.0f * c, 1.0f - alpha * a,
          1.0f + alpha / a, -2.0f * c, 1.0f - alpha / a);
}

void adsp_bq_lowshelf(float fs, float f0, float q, float gain_db, float out[5]) {
    f0 = clampf(f0, 10.0f, 0.45f * fs);
    q = clampf(q, 0.05f, 20.0f);
    const float w0 = 2.0f * ADSP_PI * f0 / fs;
    const float c = cosf(w0);
    const float alpha = sinf(w0) / (2.0f * q);
    const float a = powf(10.0f, gain_db / 40.0f);
    const float k = 2.0f * sqrtf(a) * alpha;
    store(out,
          a * ((a + 1.0f) - (a - 1.0f) * c + k),
          2.0f * a * ((a - 1.0f) - (a + 1.0f) * c),
          a * ((a + 1.0f) - (a - 1.0f) * c - k),
          (a + 1.0f) + (a - 1.0f) * c + k,
          -2.0f * ((a - 1.0f) + (a + 1.0f) * c),
          (a + 1.0f) + (a - 1.0f) * c - k);
}

void adsp_bq_highshelf(float fs, float f0, float q, float gain_db, float out[5]) {
    f0 = clampf(f0, 10.0f, 0.45f * fs);
    q = clampf(q, 0.05f, 20.0f);
    const float w0 = 2.0f * ADSP_PI * f0 / fs;
    const float c = cosf(w0);
    const float alpha = sinf(w0) / (2.0f * q);
    const float a = powf(10.0f, gain_db / 40.0f);
    const float k = 2.0f * sqrtf(a) * alpha;
    store(out,
          a * ((a + 1.0f) + (a - 1.0f) * c + k),
          -2.0f * a * ((a - 1.0f) + (a + 1.0f) * c),
          a * ((a + 1.0f) + (a - 1.0f) * c - k),
          (a + 1.0f) - (a - 1.0f) * c + k,
          2.0f * ((a - 1.0f) - (a + 1.0f) * c),
          (a + 1.0f) - (a - 1.0f) * c - k);
}

void adsp_bq_allpass(float fs, float f0, float q, float out[5]) {
    f0 = clampf(f0, 10.0f, 0.45f * fs);
    q = clampf(q, 0.05f, 20.0f);
    const float w0 = 2.0f * ADSP_PI * f0 / fs;
    const float c = cosf(w0);
    const float alpha = sinf(w0) / (2.0f * q);
    store(out, 1.0f - alpha, -2.0f * c, 1.0f + alpha,
          1.0f + alpha, -2.0f * c, 1.0f - alpha);
}

void adsp_bq_bpf(float fs, float f0, float q, float out[5]) {
    f0 = clampf(f0, 10.0f, 0.45f * fs);
    q = clampf(q, 0.05f, 20.0f);
    const float w0 = 2.0f * ADSP_PI * f0 / fs;
    const float c = cosf(w0);
    const float alpha = sinf(w0) / (2.0f * q);
    store(out, alpha, 0.0f, -alpha, 1.0f + alpha, -2.0f * c,
          1.0f - alpha);
}

/* --- state --- */

void adsp_bq_init(adsp_bq_t *bq) {
    adsp_bq_identity(bq->coef);
    adsp_bq_identity(bq->target);
    memset(bq->w, 0, sizeof(bq->w));
}

void adsp_bq_clear(adsp_bq_t *bq) { memset(bq->w, 0, sizeof(bq->w)); }

void adsp_bq_set_target(adsp_bq_t *bq, const float c[5]) {
    memcpy(bq->target, c, sizeof(bq->target));
}

void adsp_bq_snap(adsp_bq_t *bq) { memcpy(bq->coef, bq->target, sizeof(bq->coef)); }

void adsp_bq_smooth(adsp_bq_t *bq, float alpha) {
    for (int i = 0; i < 5; ++i) {
        const float d = bq->target[i] - bq->coef[i];
        if (fabsf(d) < 1e-7f) {
            bq->coef[i] = bq->target[i];
        } else {
            bq->coef[i] += d * alpha;
        }
    }
}

/* --- processing --- */

void adsp_bq_stereo(adsp_bq_t *bq, float *interleaved, int frames) {
    if (frames <= 0 || adsp_bq_is_identity(bq->coef)) return;
    const float b0 = bq->coef[0], b1 = bq->coef[1], b2 = bq->coef[2];
    const float a1 = bq->coef[3], a2 = bq->coef[4];
    float w0 = bq->w[0], w1 = bq->w[1], w2 = bq->w[2], w3 = bq->w[3];
    float *p = interleaved;
    for (int i = 0; i < frames; ++i) {
        const float xl = p[0];
        const float dl = xl - a1 * w0 - a2 * w1;
        p[0] = b0 * dl + b1 * w0 + b2 * w1;
        w1 = w0;
        w0 = dl;
        const float xr = p[1];
        const float dr = xr - a1 * w2 - a2 * w3;
        p[1] = b0 * dr + b1 * w2 + b2 * w3;
        w3 = w2;
        w2 = dr;
        p += 2;
    }
    bq->w[0] = w0; bq->w[1] = w1; bq->w[2] = w2; bq->w[3] = w3;
}

void adsp_bq_mono(adsp_bq_t *bq, float *buf, int frames) {
    if (frames <= 0 || adsp_bq_is_identity(bq->coef)) return;
    const float b0 = bq->coef[0], b1 = bq->coef[1], b2 = bq->coef[2];
    const float a1 = bq->coef[3], a2 = bq->coef[4];
    float w0 = bq->w[0], w1 = bq->w[1];
    float *p = buf;
    for (int i = 0; i < frames; ++i) {
        const float x = p[i];
        const float d = x - a1 * w0 - a2 * w1;
        p[i] = b0 * d + b1 * w0 + b2 * w1;
        w1 = w0;
        w0 = d;
    }
    bq->w[0] = w0; bq->w[1] = w1;
}
