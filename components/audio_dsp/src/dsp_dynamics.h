/* SPDX-License-Identifier: Apache-2.0 */
/* Envelopes, the stereo-linked lookahead limiter and the static compressor
 * curve of the 2-band DRC. All float, all in place, no allocation. */

#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    float attack;   /* per-sample coefficient (0..1) */
    float release;
    float env;      /* linear peak follower */
} adsp_env_t;

void adsp_env_set(adsp_env_t *e, float fs, float attack_ms, float release_ms);
void adsp_env_reset(adsp_env_t *e);
/* Feed one peak sample, returns the updated envelope (attack when rising). */
static inline float adsp_env_step(adsp_env_t *e, float peak) {
    const float c = peak > e->env ? e->attack : e->release;
    e->env += (peak - e->env) * c;
    return e->env;
}

/* Static soft-knee compressor curve: gain in dB for a level in dBFS. */
float adsp_comp_gain_db(float level_db, float threshold_db, float ratio,
                        float knee_db);

/* Stereo-linked lookahead limiter. */
#define ADSP_LIM_MAX_DELAY 512 /* >= 1.5 ms at 96 kHz */

typedef struct {
    float buf_l[ADSP_LIM_MAX_DELAY];
    float buf_r[ADSP_LIM_MAX_DELAY];
    int delay;        /* lookahead in samples */
    int pos;
    float gain;       /* applied gain */
    float release;    /* per-sample coefficient */
    float ceiling;    /* linear */
    float gr_db;      /* worst gain reduction of the last block, <= 0 */
} adsp_limiter_t;

void adsp_limiter_reset(adsp_limiter_t *lim);
/* Limits interleaved stereo in place and reports the block gain reduction. */
void adsp_limiter_process(adsp_limiter_t *lim, float *interleaved, int frames);
