/* SPDX-License-Identifier: Apache-2.0 */
#include "dsp_dynamics.h"

#include <math.h>
#include <string.h>

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

/* exp(-1/(t*fs)): time to fall to 1/e. */
static float time_coef(float fs, float ms) {
    if (fs <= 0.0f || ms <= 0.0f) return 1.0f;
    const float n = ms * 0.001f * fs;
    if (n < 0.5f) return 1.0f;
    return 1.0f - expf(-1.0f / n);
}

void adsp_env_set(adsp_env_t *e, float fs, float attack_ms, float release_ms) {
    e->attack = time_coef(fs, attack_ms);
    e->release = time_coef(fs, release_ms);
    e->env = 0.0f;
}

void adsp_env_reset(adsp_env_t *e) { e->env = 0.0f; }

float adsp_comp_gain_db(float level_db, float threshold_db, float ratio,
                        float knee_db) {
    if (ratio < 1.0f) ratio = 1.0f;
    const float half = knee_db > 0.0f ? knee_db * 0.5f : 0.0f;
    const float over = level_db - threshold_db;
    const float slope = 1.0f - 1.0f / ratio;
    if (over <= -half) return 0.0f;
    if (over >= half || knee_db <= 0.0f) return -slope * over;
    /* soft knee: quadratic interpolation over +-knee/2 */
    const float t = over + half;
    return -slope * t * t / (2.0f * knee_db);
}

void adsp_limiter_reset(adsp_limiter_t *lim) {
    if (!lim) return;
    memset(lim->buf_l, 0, sizeof(lim->buf_l));
    memset(lim->buf_r, 0, sizeof(lim->buf_r));
    lim->pos = 0;
    lim->gain = 1.0f;
    lim->gr_db = 0.0f;
}

void adsp_limiter_process(adsp_limiter_t *lim, float *interleaved, int frames) {
    if (!lim || !interleaved || frames <= 0) return;
    float worst = 1.0f;
    int pos = lim->pos;
    const int delay = lim->delay;
    for (int i = 0; i < frames; ++i) {
        const float l = interleaved[i * 2];
        const float r = interleaved[i * 2 + 1];
        const float peak = fabsf(l) > fabsf(r) ? fabsf(l) : fabsf(r);

        /* Gain needed for the sample that is about to leave the delay line.
         * The gain moves down instantly and recovers with the release. */
        float target = 1.0f;
        if (peak > lim->ceiling) target = lim->ceiling / peak;
        if (target < lim->gain) {
            lim->gain = target;
        } else {
            lim->gain += (target - lim->gain) * lim->release;
            if (lim->gain > 1.0f) lim->gain = 1.0f;
        }
        if (lim->gain < worst) worst = lim->gain;

        lim->buf_l[pos] = l;
        lim->buf_r[pos] = r;
        int read = pos - delay;
        if (read < 0) read += ADSP_LIM_MAX_DELAY;
        float outl = lim->buf_l[read] * lim->gain;
        float outr = lim->buf_r[read] * lim->gain;
        /* Safety clamp: the ceiling can never be exceeded. */
        const float c = lim->ceiling;
        outl = clampf(outl, -c, c);
        outr = clampf(outr, -c, c);
        interleaved[i * 2] = outl;
        interleaved[i * 2 + 1] = outr;
        if (++pos >= ADSP_LIM_MAX_DELAY) pos = 0;
    }
    lim->pos = pos;
    lim->gr_db = worst > 0.0f ? 20.0f * log10f(worst) : -60.0f;
}
