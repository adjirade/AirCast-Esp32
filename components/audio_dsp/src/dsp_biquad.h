/* SPDX-License-Identifier: Apache-2.0 */
/* Biquad helpers: RBJ Cookbook coefficient design + smoothed coefficients +
 * the processing kernel from esp-dsp (dsps_biquad_sf32_ansi for interleaved
 * stereo, dsps_biquad_f32_ansi for mono).
 *
 * Coefficients are stored normalised (a0 == 1) as {b0, b1, b2, a1, a2},
 * the order esp-dsp expects. Each filter keeps its own delay line, so
 * smoothing the coefficients between blocks never clicks.
 */

#pragma once

#include <stdbool.h>

/* Number of stereo biquads in the chain (see audio_dsp.c). */
#define ADSP_FILTER_COUNT 31

typedef struct {
    float coef[5];    /* running coefficients */
    float target[5];  /* published, reached by adsp_bq_smooth() */
    float w[4];       /* esp-dsp delay line: 2 per channel */
} adsp_bq_t;

/* --- coefficient design (RBJ Cookbook), f0/fs in Hz, gain in dB --- */
void adsp_bq_identity(float out[5]);
void adsp_bq_lpf(float fs, float f0, float q, float out[5]);
void adsp_bq_hpf(float fs, float f0, float q, float out[5]);
void adsp_bq_peak(float fs, float f0, float q, float gain_db, float out[5]);
void adsp_bq_lowshelf(float fs, float f0, float q, float gain_db, float out[5]);
void adsp_bq_highshelf(float fs, float f0, float q, float gain_db, float out[5]);
void adsp_bq_allpass(float fs, float f0, float q, float out[5]);
void adsp_bq_bpf(float fs, float f0, float q, float out[5]);

/* --- state --- */
void adsp_bq_init(adsp_bq_t *bq);
void adsp_bq_clear(adsp_bq_t *bq);                       /* delay line only */
void adsp_bq_set_target(adsp_bq_t *bq, const float c[5]); /* smooth towards */
void adsp_bq_snap(adsp_bq_t *bq);                         /* jump to target */
void adsp_bq_smooth(adsp_bq_t *bq, float alpha);          /* 0..1 per block */

/* --- processing (in place) --- */
void adsp_bq_stereo(adsp_bq_t *bq, float *interleaved, int frames);
void adsp_bq_mono(adsp_bq_t *bq, float *buf, int frames);

/* True when the filter is a pass-through (no work to do). */
bool adsp_bq_is_identity(const float c[5]);
