/* SPDX-License-Identifier: Apache-2.0 */
/* audio_dsp: the custom signal chain.
 *
 * Real-time contract of dsp_chunk()/audio_dsp_process(): no malloc, no logging,
 * no flash access, no blocking lock, no double precision.
 *
 * Parameters arrive from the web task as a fully designed coefficient set
 * (see publish()). The audio task copies it under a seqlock and only ramps
 * coefficients and gains towards it, so a slider move never clicks.
 */

#include "audio_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "dsp_biquad.h"
#include "dsp_dynamics.h"
#include "dsps_fft2r.h"
#include "dsps_fir.h"
#include "dsps_wind_hann.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#define TAG "audio_dsp"

#define DSP_CHUNK 256
#define SMOOTH_MS 30.0f
#define LIM_LOOKAHEAD_MS 1.5f
#define AMB_DELAY_MS 12.0f
#define AMB_DELAY_MAX 2400 /* > 12 ms at 96 kHz */
#define SILENCE_HOLD_S 10
#define FADE_OUT_MS 200.0f
#define FADE_IN_MS 20.0f
#define AGC_GATE_DB -50.0f
#define AGC_ATTACK_MS 150.0f
#define AGC_RELEASE_MS 1500.0f
#define PI_F 3.14159265358979f
#define NVS_NAMESPACE "adsp"
#define NVS_KEY "params"
#define NVS_MAGIC 0xA05D7701u
#define NVS_VERSION 6
#define XTC_RING 128 /* > 0.5 ms at 192 kHz */
#define FIR_TAPS AUDIO_DSP_FIR_TAPS
#define FIR_DELAY_LEN (AUDIO_DSP_FIR_TAPS + 4)
#define FIR_MAGIC 0xF1A5C0DEu
#define FIR_PATH "/spiffs/fir.bin"
#define RTA_SIZE AUDIO_DSP_RTA_SIZE
#define RTA_MASK (RTA_SIZE - 1u)
#define RTA_BANDS AUDIO_DSP_RTA_BANDS
#define RTA_PERIOD_MS 30 /* 3 ticks at 100 Hz: ~33 FPS analyzer */

/* ---- filters (one biquad each; LR4 / Butterworth 4th order = two) ---- */
enum {
    F_VB_HP1, F_VB_HP2, F_VB_LP1, F_VB_LP2, /* virtual bass band 45..95 Hz */
    F_VB2_HP, F_VB2_LP,                    /* harmonic band 90..250 Hz */
    F_SUB1, F_SUB2,                        /* subsonic HPF LR4 */
    F_TS_LP1, F_TS_LP2,                    /* transient low band LR4 */
    F_DYN_SHELF,                           /* dynamic bass low shelf */
    F_EXC1, F_EXC2,                        /* exciter HPFs */
    F_SUB_HP, F_SUB_LP, F_SUB_OUT,         /* sub-harmonic synth band + smoothing */
    F_SIDE_HP, F_SIDE_SHELF,               /* side high-pass + air shelf */
    F_AMB_HP, F_AMB_AP1, F_AMB_AP2,        /* ambience */
    F_AP0, F_AP1,                          /* phase alignment all-pass */
    F_XTC_HP,                              /* crosstalk cancellation high-pass */
    F_DRC_LP1, F_DRC_LP2,                  /* DRC low/mid crossover LP2 */
    F_DRC_LP3, F_DRC_LP4,                  /* DRC mid/high crossover LP2 */
    F_VOC_HP, F_VOC_LP,                    /* vocal remover band edges */
    F_DEESS_BP,                            /* de-esser sidechain band-pass */
    F_COUNT
};
_Static_assert(F_COUNT == ADSP_FILTER_COUNT, "enlarge ADSP_FILTER_COUNT");

/* block enables, published with the coefficients */
enum {
    BIT_ENABLED = 1u << 0,
    BIT_DC = 1u << 1,
    BIT_VB = 1u << 2,
    BIT_TRANSIENT = 1u << 3,
    BIT_DYNBASS = 1u << 5,
    BIT_WARMTH = 1u << 6,
    BIT_EXCITER = 1u << 7,
    BIT_AMB = 1u << 8,
    BIT_DRC = 1u << 9,
    BIT_LIMITER = 1u << 10,
    BIT_MUTE = 1u << 11,
    BIT_XTC = 1u << 14,
    BIT_AP = 1u << 15,
    BIT_SUB = 1u << 17,
    BIT_AGC = 1u << 18,
    BIT_FIR = 1u << 19,
    BIT_VOC = 1u << 20,
    BIT_DEESS = 1u << 21,
    BIT_SOFTCLIP = 1u << 22,
    BIT_SUBSONIC = 1u << 23,
};

/* Everything the audio task needs, designed for one sample rate. */
typedef struct {
    float f[F_COUNT][5];
    float preamp_gain;
    float vb_mix, vb_drive, vb_bias;
    float ts_amount_db;
    float warmth;
    float exc_mix;
    float width;
    float amb_mix;
    float dyn_bass_max_db;
    float sub_mix, sub_env_coef;
    float xtc_gain;
    int xtc_delay;
    float drc_low_thr, drc_low_ratio, drc_low_knee, drc_low_atk_ms, drc_low_rel_ms;
    float drc_mid_thr, drc_mid_ratio, drc_mid_knee, drc_mid_atk_ms, drc_mid_rel_ms;
    float drc_high_thr, drc_high_ratio, drc_high_knee, drc_high_atk_ms, drc_high_rel_ms;
    float lim_ceiling, lim_release, soft_mute_lin;
    float agc_target_db, agc_boost_db, agc_cut_db;
    float dyn_bass_freq;
    float voc_amount, voc_comp;
    float deess_thr, deess_ratio, deess_atk_ms, deess_rel_ms;
    float softclip_thr, softclip_span, softclip_scale;
    int lim_delay;
    uint32_t flags;
    uint8_t stereo_mode;
    uint32_t gen;
} adsp_rt_t;

/* ---- shared state ---- */
static adsp_rt_t s_coefs;            /* published under s_seq (seqlock) */
static volatile uint32_t s_seq;
static SemaphoreHandle_t s_pub_lock; /* writer side only */
static audio_dsp_params_t s_params;
static volatile int s_fs = 44100;
static volatile int32_t s_vol_q15 = 32768;
static volatile int s_fs_dirty = 1;   /* publish on the next process call */
static volatile bool s_fs_ready;      /* derived state matches s_fs */
static volatile bool s_running;
static volatile int64_t s_last_block_us; /* last processed block, esp_timer time */

/* NVS debounce */
static esp_timer_handle_t s_save_timer;

/* ---- audio-task state (single owner: the playout task) ---- */
static adsp_rt_t s_rt;
static bool s_rt_valid;
static uint32_t s_rt_gen;
static adsp_bq_t s_bq[F_COUNT];
static adsp_limiter_t s_lim;
static adsp_env_t s_ts_fast, s_ts_slow;
static float s_sm_pre, s_sm_vbmix, s_sm_exc, s_sm_width, s_sm_warmth, s_sm_amb;
static float s_dyn_bass_db;
static float s_xtc_l[XTC_RING], s_xtc_r[XTC_RING];
static int s_xtc_pos;
static float s_sub_env, s_sub_pol;
static bool s_sub_armed;
static float s_drc_low_gain = 1.0f, s_drc_mid_gain = 1.0f, s_drc_high_gain = 1.0f;
static float s_agc_gain_db, s_agc_lin = 1.0f;
static float s_sm_voc;
static float s_deess_gain = 1.0f;
static float s_dc_r;

/* ---- BS.1770 loudness meter (K-weighting, 100 ms bins) ---- */
static float s_lufs_b[2][3], s_lufs_a[2][2];
static float s_lufs_z1[2][2], s_lufs_z2[2][2];
static float s_lufs_acc;
static uint32_t s_lufs_frames;
static float s_lufs_bins[30];
static int s_lufs_pos, s_lufs_count, s_lufs_fs;

/* ---- short FIR convolution, shared with the web task under a spinlock ---- */
static portMUX_TYPE s_fir_mux = portMUX_INITIALIZER_UNLOCKED;
static float s_fir_coef_l[FIR_TAPS] __attribute__((aligned(16)));
static float s_fir_coef_r[FIR_TAPS] __attribute__((aligned(16)));
static float s_fir_delay_l[FIR_DELAY_LEN] __attribute__((aligned(16)));
static float s_fir_delay_r[FIR_DELAY_LEN] __attribute__((aligned(16)));
static float s_fir_in_l[DSP_CHUNK] __attribute__((aligned(16)));
static float s_fir_in_r[DSP_CHUNK] __attribute__((aligned(16)));
static float s_fir_out_l[DSP_CHUNK] __attribute__((aligned(16)));
static float s_fir_out_r[DSP_CHUNK] __attribute__((aligned(16)));
static fir_f32_t s_fir_l;
static fir_f32_t s_fir_r;
static volatile size_t s_fir_taps;
static bool s_spiffs_ready;

/* ---- real-time FFT analyzer ---- */
static float s_rta_pre_ring[RTA_SIZE];
static float s_rta_post_ring[RTA_SIZE];
static volatile uint32_t s_rta_wr;
static volatile bool s_rta_client;
static volatile uint8_t s_rta_pre[RTA_BANDS];
static volatile uint8_t s_rta_post[RTA_BANDS];
static TaskHandle_t s_rta_task;

static void rta_task(void *arg);
static void fir_init_state(void);
static void fir_load(void);
static void fir_save(void);
static float s_dc_in[2][2];   /* x1, y1 per channel */
static float s_dc_warm[2][2];

/* scratch buffers, internal SRAM, never allocated at run time */
static float s_mono[DSP_CHUNK];
static float s_mid[DSP_CHUNK];
static float s_low[DSP_CHUNK * 2];
static float s_scratch[DSP_CHUNK * 2];
static float s_amb[AMB_DELAY_MAX];
static int s_amb_pos;
static int s_amb_delay = 529;

/* meters */
static audio_dsp_stats_t s_stats;
static float s_fade = 1.0f;
static uint32_t s_silence_frames;

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float db_to_lin(float db) { return powf(10.0f, db * 0.05f); }

static inline float lin_to_db(float lin) {
    return lin > 1e-6f ? 20.0f * log10f(lin) : -120.0f;
}

/* Padé [7/4] approximation of tanh. libm tanhf() called per sample in the
 * virtual-bass, exciter and soft-clip stages was a large part of the block
 * CPU time; this keeps the same shape at a fraction of the cost. */
static inline float fast_tanhf(float x) {
    if (x > 5.0f) return 1.0f;
    if (x < -5.0f) return -1.0f;
    const float x2 = x * x;
    return x * (135135.0f + x2 * (17325.0f + x2 * (378.0f + x2))) /
           (135135.0f + x2 * (62370.0f + x2 * (3150.0f + 28.0f * x2)));
}

/* ======================= presets and defaults ======================= */

static const char *const k_preset_names[AUDIO_DSP_PRESETS] = {
    "Flat", "Horeg Punch", "Immersive", "Vocal", "Night"};

const char *audio_dsp_preset_name(int preset) {
    if (preset < 0 || preset >= AUDIO_DSP_PRESETS) return "?";
    return k_preset_names[preset];
}

const char *audio_dsp_version(void) { return "1.3.0"; }

static void common_defaults(audio_dsp_params_t *p) {
    memset(p, 0, sizeof(*p));
    p->enabled = true;
    p->mute = false;
    p->master_gain_db = 0.0f;
    p->preamp_db = -6.0f;
    p->dc_blocker = true;

    p->vb_enabled = true;
    p->vb_mix_db = -9.0f;
    p->vb_freq_low_hz = 45.0f;
    p->vb_freq_high_hz = 95.0f;
    p->vb_drive = 2.5f;
    p->vb_bias = 0.3f;

    p->subsonic_enabled = true;
    p->subsonic_hz = 95.0f;
    p->subsonic_slope_db = 24;

    p->transient_enabled = true;
    p->transient_amount_db = 1.9f;
    p->transient_crossover_hz = 160.0f;

    p->dyn_bass_enabled = true;
    p->dyn_bass_max_db = 4.0f;
    p->dyn_bass_freq_hz = 120.0f;

    p->sub_enabled = false;
    p->sub_mix_db = -9.0f;
    p->sub_freq_low_hz = 80.0f;
    p->sub_freq_high_hz = 130.0f;

    p->warmth_enabled = true;
    p->warmth_amount = 0.05f;
    p->exciter_enabled = true;
    p->exciter_mix = 0.15f;
    p->exciter_hz = 4500.0f;

    p->stereo_mode = AUDIO_DSP_STEREO;
    p->width = 1.4f;
    p->ambience_enabled = false;
    p->ambience_mix = 0.08f;

    p->xtc_enabled = false;
    p->xtc_delay_us = 150.0f;
    p->xtc_gain = 0.35f;
    p->xtc_hp_hz = 250.0f;

    p->allpass_enabled = false;
    p->allpass_freq_hz[0] = 300.0f;
    p->allpass_freq_hz[1] = 1200.0f;
    p->allpass_q[0] = 1.0f;
    p->allpass_q[1] = 1.0f;

    p->drc_enabled = true;
    p->drc_crossover_hz = 180.0f;
    p->drc_crossover_high_hz = 1800.0f;
    p->drc_low = (audio_dsp_comp_t){-14.0f, 4.0f, 10.0f, 100.0f, 6.0f};
    p->drc_mid = (audio_dsp_comp_t){-13.0f, 2.5f, 6.0f, 120.0f, 6.0f};
    p->drc_high = (audio_dsp_comp_t){-12.0f, 2.0f, 5.0f, 150.0f, 6.0f};

    p->agc_enabled = false;
    p->agc_target_db = -18.0f;
    p->agc_max_boost_db = 6.0f;
    p->agc_max_cut_db = 6.0f;

    p->limiter_enabled = true;
    p->limiter_ceiling_db = -1.0f;
    p->limiter_release_ms = 60.0f;
    p->soft_mute_db = -60.0f;

    p->vocal_rem_enabled = false;
    p->vocal_rem_amount = 0.8f;
    p->vocal_rem_low_hz = 200.0f;
    p->vocal_rem_high_hz = 4500.0f;

    p->deesser_enabled = false;
    p->deesser_freq_hz = 6500.0f;
    p->deesser_threshold_db = -18.0f;
    p->deesser_ratio = 4.0f;

    p->softclip_enabled = false;
    p->softclip_threshold_db = -1.5f;
    p->softclip_knee = 0.5f;

    p->fir_enabled = false;
}

void audio_dsp_default_params(audio_dsp_params_t *out) {
    if (!out) return;
    common_defaults(out);
}

esp_err_t audio_dsp_preset_params(int preset, audio_dsp_params_t *out) {
    if (!out || preset < 0 || preset >= AUDIO_DSP_PRESETS) return ESP_ERR_INVALID_ARG;
    common_defaults(out);
    switch (preset) {
        case AUDIO_DSP_PRESET_FLAT:
            out->vb_enabled = false;
            out->transient_enabled = false;
            out->drc_enabled = false;
            out->warmth_enabled = false;
            out->exciter_enabled = false;
            out->ambience_enabled = false;
            out->dyn_bass_enabled = false;
            out->sub_enabled = false;
            out->xtc_enabled = false;
            out->allpass_enabled = false;
            out->agc_enabled = false;
            out->vocal_rem_enabled = false;
            out->deesser_enabled = false;
            out->softclip_enabled = false;
            out->fir_enabled = false;
            out->width = 1.0f;
            break;
        case AUDIO_DSP_PRESET_HOREG_PUNCH:
            out->vb_mix_db = -7.0f;
            out->width = 1.3f;
            out->exciter_mix = 0.10f;
            break;
        case AUDIO_DSP_PRESET_IMMERSIVE:
            out->vb_mix_db = -9.0f;
            out->width = 1.6f;
            out->ambience_enabled = true;
            out->ambience_mix = 0.08f;
            out->exciter_mix = 0.15f;
            break;
        case AUDIO_DSP_PRESET_VOCAL:
            out->subsonic_hz = 110.0f;
            out->vb_mix_db = -12.0f;
            out->transient_enabled = false;
            out->width = 1.2f;
            out->exciter_mix = 0.10f;
            break;
        case AUDIO_DSP_PRESET_NIGHT:
            out->subsonic_hz = 110.0f;
            out->vb_mix_db = -12.0f;
            out->transient_enabled = false;
            out->width = 1.2f;
            out->exciter_mix = 0.05f;
            out->drc_low.threshold_db -= 6.0f;
            out->drc_mid.threshold_db -= 6.0f;
            out->drc_high.threshold_db -= 6.0f;
            break;
        default:
            break;
    }
    return ESP_OK;
}

/* ======================= parameter publishing ======================= */

/* Design every filter for the current sample rate and publish the set. Called
 * from the web task or from the stream setup path, never per block. */
static void publish_locked(void) {
    adsp_rt_t *c = &s_coefs;
    const audio_dsp_params_t *p = &s_params;
    const float fs = (float)s_fs;
    const uint32_t prev_gen = c->gen; /* memset clears it: keep the counter */
    memset(c, 0, sizeof(*c));

    c->flags = 0;
    if (p->enabled) c->flags |= BIT_ENABLED;
    if (p->mute) c->flags |= BIT_MUTE;
    if (p->dc_blocker) c->flags |= BIT_DC;

    c->preamp_gain = db_to_lin(clampf(p->preamp_db, -24.0f, 12.0f) +
                               clampf(p->master_gain_db, -60.0f, 6.0f));

    /* 2. virtual bass: 45..95 Hz band, harmonics, 90..250 Hz band */
    if (p->vb_enabled) {
        c->flags |= BIT_VB;
        const float lo = clampf(p->vb_freq_low_hz, 20.0f, 200.0f);
        const float hi = clampf(p->vb_freq_high_hz, lo * 1.2f, 400.0f);
        adsp_bq_hpf(fs, lo, 0.5412f, c->f[F_VB_HP1]);
        adsp_bq_hpf(fs, lo, 1.3066f, c->f[F_VB_HP2]);
        adsp_bq_lpf(fs, hi, 0.5412f, c->f[F_VB_LP1]);
        adsp_bq_lpf(fs, hi, 1.3066f, c->f[F_VB_LP2]);
        adsp_bq_hpf(fs, lo * 2.0f, 0.7071f, c->f[F_VB2_HP]);
        adsp_bq_lpf(fs, hi * 2.6f, 0.7071f, c->f[F_VB2_LP]);
        c->vb_mix = db_to_lin(clampf(p->vb_mix_db, -40.0f, -3.0f));
        c->vb_drive = clampf(p->vb_drive, 1.0f, 8.0f);
        c->vb_bias = clampf(p->vb_bias, 0.0f, 1.5f);
    } else {
        for (int i = F_VB_HP1; i <= F_VB2_LP; ++i) adsp_bq_identity(c->f[i]);
    }

    /* 3. subsonic protection: 2nd order or 4th order Butterworth */
    if (p->subsonic_enabled) {
        c->flags |= BIT_SUBSONIC;
        const float sub = clampf(p->subsonic_hz, 20.0f, 150.0f);
        if (p->subsonic_slope_db == 12) {
            adsp_bq_hpf(fs, sub, 0.7071f, c->f[F_SUB1]);
            adsp_bq_identity(c->f[F_SUB2]);
        } else {
            adsp_bq_hpf(fs, sub, 0.5412f, c->f[F_SUB1]);
            adsp_bq_hpf(fs, sub, 1.3066f, c->f[F_SUB2]);
        }
    } else {
        adsp_bq_identity(c->f[F_SUB1]);
        adsp_bq_identity(c->f[F_SUB2]);
    }

    /* 4. transient shaper: LR4 split at 160 Hz */
    if (p->transient_enabled) {
        c->flags |= BIT_TRANSIENT;
        const float xo = clampf(p->transient_crossover_hz, 60.0f, 400.0f);
        adsp_bq_lpf(fs, xo, 0.7071f, c->f[F_TS_LP1]);
        adsp_bq_lpf(fs, xo, 0.7071f, c->f[F_TS_LP2]);
        c->ts_amount_db = clampf(p->transient_amount_db, 0.0f, 4.0f);
    } else {
        adsp_bq_identity(c->f[F_TS_LP1]);
        adsp_bq_identity(c->f[F_TS_LP2]);
    }

    /* 5. dynamic bass (gain follows the AirPlay volume, clamped in the task) */
    c->dyn_bass_max_db = clampf(p->dyn_bass_max_db, 0.0f, 6.0f);
    c->dyn_bass_freq = clampf(p->dyn_bass_freq_hz, 40.0f, 250.0f);
    if (p->dyn_bass_enabled && c->dyn_bass_max_db > 0.05f) {
        c->flags |= BIT_DYNBASS;
        adsp_bq_lowshelf(fs, c->dyn_bass_freq, 0.7071f, 0.0f, c->f[F_DYN_SHELF]);
    } else {
        adsp_bq_identity(c->f[F_DYN_SHELF]);
    }

    /* 7. warmth + exciter */
    if (p->warmth_enabled && p->warmth_amount > 0.0005f) {
        c->flags |= BIT_WARMTH;
        c->warmth = clampf(p->warmth_amount, 0.0f, 0.3f);
    }
    if (p->exciter_enabled && p->exciter_mix > 0.0005f) {
        c->flags |= BIT_EXCITER;
        const float hz = clampf(p->exciter_hz, 2000.0f, 12000.0f);
        adsp_bq_hpf(fs, hz, 0.7071f, c->f[F_EXC1]);
        adsp_bq_hpf(fs, hz, 0.7071f, c->f[F_EXC2]);
        c->exc_mix = clampf(p->exciter_mix, 0.0f, 0.5f);
    } else {
        adsp_bq_identity(c->f[F_EXC1]);
        adsp_bq_identity(c->f[F_EXC2]);
    }

    /* 7b. sub-harmonic synthesizer: octave divider of the bass band */
    if (p->sub_enabled && p->sub_mix_db > -40.0f) {
        c->flags |= BIT_SUB;
        const float lo = clampf(p->sub_freq_low_hz, 30.0f, 150.0f);
        const float hi = clampf(p->sub_freq_high_hz, lo * 1.2f, 300.0f);
        adsp_bq_hpf(fs, lo, 0.7071f, c->f[F_SUB_HP]);
        adsp_bq_lpf(fs, hi, 0.7071f, c->f[F_SUB_LP]);
        adsp_bq_lpf(fs, 140.0f, 0.7071f, c->f[F_SUB_OUT]);
        c->sub_mix = db_to_lin(clampf(p->sub_mix_db, -40.0f, -3.0f));
        c->sub_env_coef = 1.0f - expf(-1.0f / (0.03f * fs));
    } else {
        adsp_bq_identity(c->f[F_SUB_HP]);
        adsp_bq_identity(c->f[F_SUB_LP]);
        adsp_bq_identity(c->f[F_SUB_OUT]);
    }

    /* 8. stereo width + ambience */
    c->stereo_mode = (uint8_t)p->stereo_mode;
    c->width = clampf(p->width, 0.0f, 2.0f);
    adsp_bq_hpf(fs, 300.0f, 0.7071f, c->f[F_SIDE_HP]);
    adsp_bq_highshelf(fs, 5000.0f, 0.7071f, 2.0f, c->f[F_SIDE_SHELF]);
    if (p->ambience_enabled && p->ambience_mix > 0.0005f &&
        p->stereo_mode == AUDIO_DSP_STEREO) {
        c->flags |= BIT_AMB;
        c->amb_mix = clampf(p->ambience_mix, 0.0f, 0.4f);
        adsp_bq_hpf(fs, 500.0f, 0.7071f, c->f[F_AMB_HP]);
        adsp_bq_allpass(fs, 900.0f, 0.7071f, c->f[F_AMB_AP1]);
        adsp_bq_allpass(fs, 1700.0f, 0.7071f, c->f[F_AMB_AP2]);
    } else {
        adsp_bq_identity(c->f[F_AMB_HP]);
        adsp_bq_identity(c->f[F_AMB_AP1]);
        adsp_bq_identity(c->f[F_AMB_AP2]);
    }

    /* 8b. all-pass phase alignment, 2 bands */
    if (p->allpass_enabled) {
        bool ap_any = false;
        for (int i = 0; i < AUDIO_DSP_ALLPASS_BANDS; ++i) {
            const float f0 = clampf(p->allpass_freq_hz[i], 30.0f, 10000.0f);
            const float q = clampf(p->allpass_q[i], 0.2f, 5.0f);
            adsp_bq_allpass(fs, f0, q, c->f[F_AP0 + i]);
            ap_any = true;
        }
        if (ap_any) c->flags |= BIT_AP;
    } else {
        adsp_bq_identity(c->f[F_AP0]);
        adsp_bq_identity(c->f[F_AP1]);
    }

    /* 8c. crosstalk cancellation: inverted, delayed cross feed */
    if (p->xtc_enabled && p->xtc_gain > 0.001f) {
        c->flags |= BIT_XTC;
        adsp_bq_hpf(fs, clampf(p->xtc_hp_hz, 80.0f, 3000.0f), 0.7071f, c->f[F_XTC_HP]);
        c->xtc_gain = clampf(p->xtc_gain, 0.0f, 1.0f);
        int d = (int)(clampf(p->xtc_delay_us, 20.0f, 500.0f) * 0.001f * fs + 0.5f);
        if (d < 1) d = 1;
        if (d >= XTC_RING) d = XTC_RING - 1;
        c->xtc_delay = d;
    } else {
        adsp_bq_identity(c->f[F_XTC_HP]);
    }

    /* 9. DRC: 3-band split (low/mid at 180 Hz, mid/high at 1800 Hz) */
    if (p->drc_enabled) {
        c->flags |= BIT_DRC;
        const float xo_lo = clampf(p->drc_crossover_hz, 60.0f, 600.0f);
        const float xo_hi = clampf(p->drc_crossover_high_hz, xo_lo + 100.0f, 8000.0f);
        adsp_bq_lpf(fs, xo_lo, 0.7071f, c->f[F_DRC_LP1]);
        adsp_bq_lpf(fs, xo_lo, 0.7071f, c->f[F_DRC_LP2]);
        adsp_bq_lpf(fs, xo_hi, 0.7071f, c->f[F_DRC_LP3]);
        adsp_bq_lpf(fs, xo_hi, 0.7071f, c->f[F_DRC_LP4]);
        c->drc_low_thr = clampf(p->drc_low.threshold_db, -60.0f, 0.0f);
        c->drc_low_ratio = clampf(p->drc_low.ratio, 1.0f, 20.0f);
        c->drc_low_knee = clampf(p->drc_low.knee_db, 0.0f, 24.0f);
        c->drc_low_atk_ms = clampf(p->drc_low.attack_ms, 0.1f, 500.0f);
        c->drc_low_rel_ms = clampf(p->drc_low.release_ms, 1.0f, 2000.0f);
        c->drc_mid_thr = clampf(p->drc_mid.threshold_db, -60.0f, 0.0f);
        c->drc_mid_ratio = clampf(p->drc_mid.ratio, 1.0f, 20.0f);
        c->drc_mid_knee = clampf(p->drc_mid.knee_db, 0.0f, 24.0f);
        c->drc_mid_atk_ms = clampf(p->drc_mid.attack_ms, 0.1f, 500.0f);
        c->drc_mid_rel_ms = clampf(p->drc_mid.release_ms, 1.0f, 2000.0f);
        c->drc_high_thr = clampf(p->drc_high.threshold_db, -60.0f, 0.0f);
        c->drc_high_ratio = clampf(p->drc_high.ratio, 1.0f, 20.0f);
        c->drc_high_knee = clampf(p->drc_high.knee_db, 0.0f, 24.0f);
        c->drc_high_atk_ms = clampf(p->drc_high.attack_ms, 0.1f, 500.0f);
        c->drc_high_rel_ms = clampf(p->drc_high.release_ms, 1.0f, 2000.0f);
    } else {
        adsp_bq_identity(c->f[F_DRC_LP1]);
        adsp_bq_identity(c->f[F_DRC_LP2]);
        adsp_bq_identity(c->f[F_DRC_LP3]);
        adsp_bq_identity(c->f[F_DRC_LP4]);
    }

    /* 9c. auto level: slow RMS leveler */
    if (p->agc_enabled) {
        c->flags |= BIT_AGC;
        c->agc_target_db = clampf(p->agc_target_db, -36.0f, -6.0f);
        c->agc_boost_db = clampf(p->agc_max_boost_db, 0.0f, 12.0f);
        c->agc_cut_db = clampf(p->agc_max_cut_db, 0.0f, 12.0f);
    }

    /* 11. vocal remover: band-pass sidechain on mid, cut that band */
    if (p->vocal_rem_enabled && p->vocal_rem_amount > 0.001f) {
        c->flags |= BIT_VOC;
        const float lo = clampf(p->vocal_rem_low_hz, 120.0f, 350.0f);
        const float hi = clampf(p->vocal_rem_high_hz, 3000.0f, 8000.0f);
        adsp_bq_hpf(fs, lo, 0.7071f, c->f[F_VOC_HP]);
        adsp_bq_lpf(fs, hi, 0.7071f, c->f[F_VOC_LP]);
        c->voc_amount = clampf(p->vocal_rem_amount, 0.0f, 1.0f);
        c->voc_comp = 1.2589f; /* +2 dB automatic makeup */
    } else {
        adsp_bq_identity(c->f[F_VOC_HP]);
        adsp_bq_identity(c->f[F_VOC_LP]);
    }

    /* 12. de-esser sidechain band-pass */
    if (p->deesser_enabled && p->deesser_ratio > 1.01f) {
        c->flags |= BIT_DEESS;
        adsp_bq_bpf(fs, clampf(p->deesser_freq_hz, 4500.0f, 9000.0f), 2.0f,
                    c->f[F_DEESS_BP]);
        c->deess_thr = clampf(p->deesser_threshold_db, -30.0f, 0.0f);
        c->deess_ratio = clampf(p->deesser_ratio, 1.0f, 8.0f);
        c->deess_atk_ms = 2.0f;
        c->deess_rel_ms = 40.0f;
    } else {
        adsp_bq_identity(c->f[F_DEESS_BP]);
    }

    /* 13. soft clipper: tanh knee below full scale */
    if (p->softclip_enabled) {
        c->flags |= BIT_SOFTCLIP;
        const float thr_db = clampf(p->softclip_threshold_db, -6.0f, 0.0f);
        const float thr = db_to_lin(thr_db);
        const float span = 1.0f - thr;
        const float knee = clampf(p->softclip_knee, 0.0f, 1.0f);
        c->softclip_thr = thr;
        c->softclip_span = span > 1e-4f ? span : 0.0f;
        c->softclip_scale = 0.15f + 0.85f * knee;
    }

    /* 14. short FIR convolution */
    if (p->fir_enabled && s_fir_taps > 0) c->flags |= BIT_FIR;

    /* 10. limiter */
    if (p->limiter_enabled) c->flags |= BIT_LIMITER;
    const float ceiling_db = clampf(p->limiter_ceiling_db, -12.0f, 0.0f);
    c->lim_ceiling = db_to_lin(ceiling_db);
    c->lim_release = 1.0f - expf(-1.0f / (clampf(p->limiter_release_ms, 5.0f, 1000.0f) *
                                         0.001f * fs));
    int delay = (int)(LIM_LOOKAHEAD_MS * 0.001f * fs + 0.5f);
    if (delay < 1) delay = 1;
    if (delay > ADSP_LIM_MAX_DELAY) delay = ADSP_LIM_MAX_DELAY;
    c->lim_delay = delay;
    c->soft_mute_lin = db_to_lin(clampf(p->soft_mute_db, -90.0f, -30.0f));

    c->gen = prev_gen + 1;
}

static void publish_marked(void) {
    __atomic_add_fetch(&s_seq, 1u, __ATOMIC_RELAXED); /* odd: writing */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    publish_locked();
    __atomic_add_fetch(&s_seq, 1u, __ATOMIC_RELEASE); /* even: stable */
}

/* From a normal task (web, boot). */
static void publish(void) {
    if (!s_pub_lock) return;
    xSemaphoreTake(s_pub_lock, portMAX_DELAY);
    publish_marked();
    xSemaphoreGive(s_pub_lock);
}

/* From the audio task: never block. If the web task holds the lock, the
 * publish is retried on the next block (filters ramp, nothing clicks). */
static bool publish_try(void) {
    if (!s_pub_lock) return false;
    if (xSemaphoreTake(s_pub_lock, 0) != pdTRUE) return false;
    publish_marked();
    xSemaphoreGive(s_pub_lock);
    return true;
}

/* ======================= NVS ======================= */

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    audio_dsp_params_t params;
} nvs_blob_t;

static void save_cb(void *arg) {
    (void)arg;
    static nvs_blob_t blob;
    /* Copy under the publisher lock: the web task may be writing s_params. */
    if (!s_pub_lock) return;
    xSemaphoreTake(s_pub_lock, portMAX_DELAY);
    const audio_dsp_params_t p = s_params;
    xSemaphoreGive(s_pub_lock);
    blob.magic = NVS_MAGIC;
    blob.version = NVS_VERSION;
    blob.size = (uint16_t)sizeof(audio_dsp_params_t);
    blob.params = p;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_blob(h, NVS_KEY, &blob, sizeof(blob)) == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
}

static void schedule_save(void) {
    if (!s_save_timer) return;
    esp_timer_stop(s_save_timer);
    esp_timer_start_once(s_save_timer, 1500 * 1000);
}

static void load_saved(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;
    static nvs_blob_t blob;
    size_t len = sizeof(blob);
    const esp_err_t err = nvs_get_blob(h, NVS_KEY, &blob, &len);
    nvs_close(h);
    if (err != ESP_OK || blob.magic != NVS_MAGIC) return;
    if (blob.version == NVS_VERSION && blob.size == sizeof(audio_dsp_params_t) &&
        len == sizeof(blob)) {
        s_params = blob.params;
        return;
    }
    /* Migrate the saved v5 (2-band DRC) blob: its payload is the prefix of the
     * new struct, so copy it over defaults and keep defaults for the new fields. */
    if (blob.version == 5 && len > offsetof(nvs_blob_t, params) && len <= sizeof(blob)) {
        const size_t payload = len - offsetof(nvs_blob_t, params);
        if (payload <= sizeof(audio_dsp_params_t)) {
            audio_dsp_params_t tmp, def;
            common_defaults(&def);
            tmp = def;
            memcpy(&tmp, &blob.params, payload);
            tmp.drc_crossover_high_hz = def.drc_crossover_high_hz;
            tmp.drc_mid = def.drc_mid;
            s_params = tmp;
            ESP_LOGI(TAG, "Migrated DSP settings from NVS v5");
        }
    }
}

/* ======================= lifecycle ======================= */

static void reset_state_internal(void) {
    for (int i = 0; i < F_COUNT; ++i) adsp_bq_clear(&s_bq[i]);
    adsp_limiter_reset(&s_lim);
    adsp_env_reset(&s_ts_fast);
    adsp_env_reset(&s_ts_slow);
    memset(s_dc_in, 0, sizeof(s_dc_in));
    memset(s_dc_warm, 0, sizeof(s_dc_warm));
    memset(s_amb, 0, sizeof(s_amb));
    s_amb_pos = 0;
    s_fade = 1.0f;
    s_silence_frames = 0;
    s_dyn_bass_db = 0.0f;
    memset(s_xtc_l, 0, sizeof(s_xtc_l));
    memset(s_xtc_r, 0, sizeof(s_xtc_r));
    s_xtc_pos = 0;
    s_sub_env = 0.0f;
    s_sub_pol = 1.0f;
    s_sub_armed = false;
    s_drc_low_gain = 1.0f;
    s_drc_mid_gain = 1.0f;
    s_drc_high_gain = 1.0f;
    s_agc_gain_db = 0.0f;
    s_agc_lin = 1.0f;
    s_sm_voc = s_rt_valid ? s_rt.voc_amount : 0.0f;
    s_deess_gain = 1.0f;
    memset(s_lufs_z1, 0, sizeof(s_lufs_z1));
    memset(s_lufs_z2, 0, sizeof(s_lufs_z2));
    memset(s_lufs_bins, 0, sizeof(s_lufs_bins));
    s_lufs_acc = 0.0f;
    s_lufs_frames = 0;
    s_lufs_pos = 0;
    s_lufs_count = 0;
    s_stats.lufs_momentary = -120.0f;
    s_stats.lufs_short = -120.0f;
    fir_init_state();
}

static void lufs_design(float fs) {
    if (s_lufs_fs == (int)fs) return;
    s_lufs_fs = (int)fs;
    const float pi = 3.14159265358979323846f;
    /* Stage 1: high-shelf pre-filter (ITU-R BS.1770-4). */
    {
        const float f0 = 1681.974450955533f, G = 3.999843853973347f, Q = 0.7071752369554196f;
        const float K = tanf(pi * f0 / fs), Vh = powf(10.0f, G / 20.0f), Vb = sqrtf(Vh);
        const float a0 = 1.0f + K / Q + K * K;
        s_lufs_b[0][0] = (Vh + Vb * K / Q + K * K) / a0;
        s_lufs_b[0][1] = 2.0f * (K * K - Vh) / a0;
        s_lufs_b[0][2] = (Vh - Vb * K / Q + K * K) / a0;
        s_lufs_a[0][0] = 2.0f * (K * K - 1.0f) / a0;
        s_lufs_a[0][1] = (1.0f - K / Q + K * K) / a0;
    }
    /* Stage 2: RLB high-pass. */
    {
        const float f0 = 38.13547087602444f, Q = 0.5003270373238773f;
        const float K = tanf(pi * f0 / fs);
        const float a0 = 1.0f + K / Q + K * K;
        s_lufs_b[1][0] = 1.0f / a0;
        s_lufs_b[1][1] = -2.0f / a0;
        s_lufs_b[1][2] = 1.0f / a0;
        s_lufs_a[1][0] = 2.0f * (K * K - 1.0f) / a0;
        s_lufs_a[1][1] = (1.0f - K / Q + K * K) / a0;
    }
    memset(s_lufs_z1, 0, sizeof(s_lufs_z1));
    memset(s_lufs_z2, 0, sizeof(s_lufs_z2));
}

static void lufs_process(const float *pcm, size_t frames, float fs) {
    if (!pcm || frames == 0) return;
    lufs_design(fs);
    const uint32_t bin_frames = (uint32_t)(fs * 0.1f);
    for (size_t i = 0; i < frames; ++i) {
        float y[2];
        for (int ch = 0; ch < 2; ++ch) {
            const float x = ch ? pcm[i * 2 + 1] : pcm[i * 2];
            float v = s_lufs_b[0][0] * x + s_lufs_z1[0][ch];
            s_lufs_z1[0][ch] = s_lufs_b[0][1] * x - s_lufs_a[0][0] * v + s_lufs_z2[0][ch];
            s_lufs_z2[0][ch] = s_lufs_b[0][2] * x - s_lufs_a[0][1] * v;
            float w = s_lufs_b[1][0] * v + s_lufs_z1[1][ch];
            s_lufs_z1[1][ch] = s_lufs_b[1][1] * v - s_lufs_a[1][0] * w + s_lufs_z2[1][ch];
            s_lufs_z2[1][ch] = s_lufs_b[1][2] * v - s_lufs_a[1][1] * w;
            y[ch] = w;
        }
        s_lufs_acc += y[0] * y[0] + y[1] * y[1];
        if (++s_lufs_frames >= bin_frames) {
            const float e = s_lufs_acc / (float)s_lufs_frames;
            s_lufs_bins[s_lufs_pos] = e;
            s_lufs_pos = (s_lufs_pos + 1) % 30;
            if (s_lufs_count < 30) s_lufs_count++;
            s_lufs_acc = 0.0f;
            s_lufs_frames = 0;
            float m = 0.0f, sh = 0.0f;
            const int nm = s_lufs_count < 4 ? s_lufs_count : 4;
            const int ns = s_lufs_count;
            for (int k = 0; k < nm; ++k) m += s_lufs_bins[(s_lufs_pos - 1 - k + 30) % 30];
            for (int k = 0; k < ns; ++k) sh += s_lufs_bins[(s_lufs_pos - 1 - k + 30) % 30];
            m /= (float)nm;
            sh /= (float)ns;
            s_stats.lufs_momentary = m > 1e-12f ? -0.691f + 10.0f * log10f(m) : -120.0f;
            s_stats.lufs_short = sh > 1e-12f ? -0.691f + 10.0f * log10f(sh) : -120.0f;
        }
    }
}

static void fir_init_state_locked(void) {
    memset(s_fir_delay_l, 0, sizeof(s_fir_delay_l));
    memset(s_fir_delay_r, 0, sizeof(s_fir_delay_r));
    dsps_fir_init_f32(&s_fir_l, s_fir_coef_l, s_fir_delay_l, FIR_TAPS);
    dsps_fir_init_f32(&s_fir_r, s_fir_coef_r, s_fir_delay_r, FIR_TAPS);
}

static void fir_init_state(void) {
    taskENTER_CRITICAL(&s_fir_mux);
    fir_init_state_locked();
    taskEXIT_CRITICAL(&s_fir_mux);
}

esp_err_t audio_dsp_init(void) {
    if (!s_pub_lock) s_pub_lock = xSemaphoreCreateMutex();
    if (!s_pub_lock) return ESP_ERR_NO_MEM;

    /* Default FIR: identity impulse, no correction. */
    memset(s_fir_coef_l, 0, sizeof(s_fir_coef_l));
    memset(s_fir_coef_r, 0, sizeof(s_fir_coef_r));
    s_fir_coef_l[0] = 1.0f;
    s_fir_coef_r[0] = 1.0f;
    s_fir_taps = 0;
    fir_init_state();

    const esp_vfs_spiffs_conf_t spiffs_conf = {
        .base_path = "/spiffs",
        .partition_label = "storage",
        .max_files = 3,
        .format_if_mount_failed = true,
    };
    s_spiffs_ready = esp_vfs_spiffs_register(&spiffs_conf) == ESP_OK;
    if (!s_spiffs_ready) ESP_LOGW(TAG, "SPIFFS unavailable; FIR will not persist");
    fir_load();

    audio_dsp_default_params(&s_params);
    load_saved();

    if (!s_save_timer) {
        const esp_timer_create_args_t args = {
            .callback = save_cb, .arg = NULL, .name = "adsp_save"};
        if (esp_timer_create(&args, &s_save_timer) != ESP_OK) s_save_timer = NULL;
    }

    for (int i = 0; i < F_COUNT; ++i) adsp_bq_init(&s_bq[i]);
    /* Derive the DC blocker, envelopes and ambience delay for the default
     * rate. Without this the coefficients would stay at zero until the first
     * stream arrives with a different sample rate. */
    audio_dsp_prepare(s_fs);
    s_fs_dirty = 1;
    publish();
    memset(&s_stats, 0, sizeof(s_stats));

    if (!s_rta_task) {
        xTaskCreatePinnedToCore(rta_task, "dsp_rta", 6144, NULL, 1,
                                &s_rta_task, 0);
    }
    ESP_LOGI(TAG, "audio DSP ready (fs=%d, preset default Horeg Punch)", s_fs);
    return ESP_OK;
}

void audio_dsp_prepare(int sample_rate) {
    if (sample_rate < 8000 || sample_rate > 192000) return;
    if (sample_rate == s_fs && s_fs_ready) return;
    s_fs = sample_rate;
    s_fs_ready = true;
    const float fs = (float)sample_rate;
    s_dc_r = expf(-2.0f * PI_F * 5.0f / fs);
    adsp_env_set(&s_ts_fast, fs, 1.0f, 50.0f);
    adsp_env_set(&s_ts_slow, fs, 20.0f, 200.0f);
    s_amb_delay = (int)(AMB_DELAY_MS * 0.001f * fs + 0.5f);
    if (s_amb_delay >= AMB_DELAY_MAX) s_amb_delay = AMB_DELAY_MAX - 1;
    adsp_limiter_reset(&s_lim);
    if (!publish_try()) s_fs_dirty = 1; /* audio task: retry next block */
}

void audio_dsp_reset_state(void) { reset_state_internal(); }

/* ======================= parameter API ======================= */

esp_err_t audio_dsp_get_params(audio_dsp_params_t *out) {
    if (!out) return ESP_ERR_INVALID_ARG;
    if (s_pub_lock) {
        xSemaphoreTake(s_pub_lock, portMAX_DELAY);
        *out = s_params;
        xSemaphoreGive(s_pub_lock);
    } else {
        *out = s_params;
    }
    return ESP_OK;
}

static bool validate(const audio_dsp_params_t *p) {
    if (p->stereo_mode != AUDIO_DSP_STEREO && p->stereo_mode != AUDIO_DSP_MONO) return false;
    if (p->sub_mix_db < -40.0f || p->sub_mix_db > -3.0f) return false;
    if (p->sub_freq_low_hz < 30.0f || p->sub_freq_low_hz > 150.0f) return false;
    if (p->sub_freq_high_hz < 60.0f || p->sub_freq_high_hz > 300.0f) return false;
    if (p->xtc_delay_us < 20.0f || p->xtc_delay_us > 500.0f) return false;
    if (p->xtc_gain < 0.0f || p->xtc_gain > 1.0f) return false;
    if (p->xtc_hp_hz < 80.0f || p->xtc_hp_hz > 3000.0f) return false;
    for (int i = 0; i < AUDIO_DSP_ALLPASS_BANDS; ++i) {
        if (p->allpass_freq_hz[i] < 30.0f || p->allpass_freq_hz[i] > 10000.0f) return false;
        if (p->allpass_q[i] < 0.2f || p->allpass_q[i] > 5.0f) return false;
    }
    if (p->agc_target_db < -36.0f || p->agc_target_db > -6.0f) return false;
    if (p->agc_max_boost_db < 0.0f || p->agc_max_boost_db > 12.0f) return false;
    if (p->agc_max_cut_db < 0.0f || p->agc_max_cut_db > 12.0f) return false;
    if (p->width < 0.0f || p->width > 2.0f) return false;
    if (p->exciter_mix < 0.0f || p->exciter_mix > 0.5f) return false;
    if (p->subsonic_hz < 20.0f || p->subsonic_hz > 150.0f) return false;
    if (p->subsonic_slope_db != 12 && p->subsonic_slope_db != 24) return false;
    if (p->transient_crossover_hz < 60.0f || p->transient_crossover_hz > 400.0f) return false;
    if (p->dyn_bass_freq_hz < 40.0f || p->dyn_bass_freq_hz > 250.0f) return false;
    if (p->limiter_ceiling_db < -12.0f || p->limiter_ceiling_db > 0.0f) return false;
    if (p->vocal_rem_amount < 0.0f || p->vocal_rem_amount > 1.0f) return false;
    if (p->vocal_rem_low_hz < 120.0f || p->vocal_rem_low_hz > 350.0f) return false;
    if (p->vocal_rem_high_hz < 3000.0f || p->vocal_rem_high_hz > 8000.0f) return false;
    if (p->deesser_freq_hz < 4500.0f || p->deesser_freq_hz > 9000.0f) return false;
    if (p->deesser_threshold_db < -30.0f || p->deesser_threshold_db > 0.0f) return false;
    if (p->deesser_ratio < 1.0f || p->deesser_ratio > 8.0f) return false;
    if (p->softclip_threshold_db < -6.0f || p->softclip_threshold_db > 0.0f) return false;
    if (p->softclip_knee < 0.0f || p->softclip_knee > 1.0f) return false;
    if (p->drc_crossover_hz < 60.0f || p->drc_crossover_hz > 600.0f) return false;
    if (p->drc_crossover_high_hz < 700.0f || p->drc_crossover_high_hz > 8000.0f) return false;
    if (p->drc_crossover_high_hz < p->drc_crossover_hz + 100.0f) return false;
    const audio_dsp_comp_t *dcs[3] = {&p->drc_low, &p->drc_mid, &p->drc_high};
    for (int i = 0; i < 3; ++i) {
        if (dcs[i]->threshold_db < -40.0f || dcs[i]->threshold_db > 0.0f) return false;
        if (dcs[i]->ratio < 1.0f || dcs[i]->ratio > 10.0f) return false;
        if (dcs[i]->attack_ms < 1.0f || dcs[i]->attack_ms > 100.0f) return false;
        if (dcs[i]->release_ms < 20.0f || dcs[i]->release_ms > 500.0f) return false;
        if (dcs[i]->knee_db < 0.0f || dcs[i]->knee_db > 24.0f) return false;
    }
    if (p->limiter_release_ms < 5.0f || p->limiter_release_ms > 1000.0f) return false;
    if (p->soft_mute_db < -90.0f || p->soft_mute_db > -30.0f) return false;
    return true;
}

esp_err_t audio_dsp_set_params(const audio_dsp_params_t *in) {
    if (!in || !validate(in)) return ESP_ERR_INVALID_ARG;
    /* Hold the publisher lock while s_params changes and is published, so a
     * concurrent audio-task publish or the NVS save never sees a torn set. */
    if (s_pub_lock) {
        xSemaphoreTake(s_pub_lock, portMAX_DELAY);
        s_params = *in;
        publish_marked();
        xSemaphoreGive(s_pub_lock);
    } else {
        s_params = *in;
        publish_marked();
    }
    schedule_save();
    return ESP_OK;
}

esp_err_t audio_dsp_apply_preset(int preset) {
    audio_dsp_params_t p;
    const esp_err_t err = audio_dsp_preset_params(preset, &p);
    if (err != ESP_OK) return err;
    return audio_dsp_set_params(&p);
}

void audio_dsp_set_volume(int32_t q15) {
    if (q15 < 0) q15 = 0;
    if (q15 > 32768) q15 = 32768;
    s_vol_q15 = q15;
}

void audio_dsp_set_running(bool running) { s_running = running; }

void audio_dsp_get_stats(audio_dsp_stats_t *out) {
    if (!out) return;
    *out = s_stats;
    /* A stream that just stopped keeps the meters alive for half a second. */
    const int64_t last = s_last_block_us;
    out->running = s_running ||
                   (last > 0 && esp_timer_get_time() - last < 500000);
}

/* ======================= real-time processing ======================= */

/* Copy the published set when it changed. A torn read is detected and
 * retried on the next block: the previous set stays active. */
static void rt_sync(void) {
    if (s_fs_dirty) {
        /* Non-blocking: the audio task must never wait for the web task. */
        if (publish_try()) s_fs_dirty = 0;
    }
    const uint32_t g = __atomic_load_n(&s_coefs.gen, __ATOMIC_ACQUIRE);
    if (g == s_rt_gen && s_rt_valid) return;
    static adsp_rt_t stage;
    uint32_t s1 = __atomic_load_n(&s_seq, __ATOMIC_ACQUIRE);
    if (s1 & 1u) return;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    memcpy(&stage, &s_coefs, sizeof(stage));
    uint32_t s2 = __atomic_load_n(&s_seq, __ATOMIC_ACQUIRE);
    if (s1 != s2 || (s2 & 1u)) return;

    const bool first = !s_rt_valid;
    s_rt = stage;
    s_rt_valid = true;
    s_rt_gen = s_rt.gen;

    for (int i = 0; i < F_COUNT; ++i) {
        adsp_bq_set_target(&s_bq[i], s_rt.f[i]);
        if (first) adsp_bq_snap(&s_bq[i]);
    }
    if (first) {
        s_sm_pre = s_rt.preamp_gain;
        s_sm_vbmix = s_rt.vb_mix;
        s_sm_exc = s_rt.exc_mix;
        s_sm_width = s_rt.width;
        s_sm_warmth = s_rt.warmth;
        s_sm_amb = s_rt.amb_mix;
        s_sm_voc = s_rt.voc_amount;
    }
    s_lim.delay = s_rt.lim_delay;
    s_lim.release = s_rt.lim_release;
    s_lim.ceiling = s_rt.lim_ceiling;
    if (s_lim.gain > 1.0f) s_lim.gain = 1.0f;
}

static void smooth_scalars(float a) {
    s_sm_pre += (s_rt.preamp_gain - s_sm_pre) * a;
    s_sm_vbmix += (s_rt.vb_mix - s_sm_vbmix) * a;
    s_sm_exc += (s_rt.exc_mix - s_sm_exc) * a;
    s_sm_width += (s_rt.width - s_sm_width) * a;
    s_sm_warmth += (s_rt.warmth - s_sm_warmth) * a;
    s_sm_amb += (s_rt.amb_mix - s_sm_amb) * a;
    s_sm_voc += (s_rt.voc_amount - s_sm_voc) * a;
}

/* DC blocker y = x - x1 + R*y1 */
static inline float dc_block(float *st, float x) {
    const float y = x - st[0] + s_dc_r * st[1];
    st[0] = x;
    st[1] = y;
    return y;
}

/* Dynamic bass shelf gain for the current playback volume: the boost rises
 * as the volume falls, up to dyn_bass_max_db. */
static void update_dyn_bass(float fs, int frames) {
    const adsp_rt_t *c = &s_rt;
    const int32_t q = s_vol_q15;
    const float vol_db = q <= 0 ? -96.0f : 20.0f * log10f((float)q / 32768.0f);
    const float loss_db = clampf(-vol_db, 0.0f, 30.0f);

    if (!(c->flags & BIT_DYNBASS)) s_dyn_bass_db = -1e9f;
    if (c->flags & BIT_DYNBASS) {
        const float want = loss_db * (c->dyn_bass_max_db / 30.0f);
        if (fabsf(want - s_dyn_bass_db) > 0.15f) {
            float coef[5];
            adsp_bq_lowshelf(fs, c->dyn_bass_freq > 1.0f ? c->dyn_bass_freq : 120.0f,
                             0.7071f, want, coef);
            adsp_bq_set_target(&s_bq[F_DYN_SHELF], coef);
            s_dyn_bass_db = want;
        }
    }
    (void)frames;
}

static void chain(float *io, int n, float fs) {
    const adsp_rt_t *c = &s_rt;

    /* 1. preamp + master gain, DC blocker */
    const float g = s_sm_pre;
    for (int i = 0; i < n; ++i) {
        float l = io[i * 2] * g;
        float r = io[i * 2 + 1] * g;
        if (c->flags & BIT_DC) {
            l = dc_block(s_dc_in[0], l);
            r = dc_block(s_dc_in[1], r);
        }
        io[i * 2] = l;
        io[i * 2 + 1] = r;
    }

    /* 11. vocal remover: attenuate only the vocal band of the mid signal;
     * the side signal and the rest of the mid pass unchanged. */
    if ((c->flags & BIT_VOC) && s_sm_voc > 0.0005f) {
        for (int i = 0; i < n; ++i) {
            const float l = io[i * 2];
            const float r = io[i * 2 + 1];
            const float m = 0.5f * (l + r);
            s_mid[i] = m;
            s_scratch[i] = m;
            s_mono[i] = 0.5f * (l - r);
        }
        adsp_bq_mono(&s_bq[F_VOC_HP], s_mid, n);
        adsp_bq_mono(&s_bq[F_VOC_LP], s_mid, n);
        const float cut = s_sm_voc;
        const float comp = c->voc_comp;
        for (int i = 0; i < n; ++i) {
            const float m2 = (s_scratch[i] - cut * s_mid[i]) * comp;
            const float s = s_mono[i];
            io[i * 2] = m2 + s;
            io[i * 2 + 1] = m2 - s;
        }
    }

    /* 14. short FIR convolution (after the 24-band EQ, before the bass
     * stage). The spinlock only covers the short 256-tap block. */
    if ((c->flags & BIT_FIR) && s_fir_taps > 0) {
        taskENTER_CRITICAL(&s_fir_mux);
        for (int i = 0; i < n; ++i) {
            s_fir_in_l[i] = io[i * 2];
            s_fir_in_r[i] = io[i * 2 + 1];
        }
        dsps_fir_f32(&s_fir_l, s_fir_in_l, s_fir_out_l, n);
        dsps_fir_f32(&s_fir_r, s_fir_in_r, s_fir_out_r, n);
        for (int i = 0; i < n; ++i) {
            io[i * 2] = s_fir_out_l[i];
            io[i * 2 + 1] = s_fir_out_r[i];
        }
        taskEXIT_CRITICAL(&s_fir_mux);
    }

    /* 2. virtual bass (sidechain taken before the subsonic protection) */
    if (c->flags & BIT_VB) {
        for (int i = 0; i < n; ++i) s_mono[i] = 0.5f * (io[i * 2] + io[i * 2 + 1]);
        adsp_bq_mono(&s_bq[F_VB_HP1], s_mono, n);
        adsp_bq_mono(&s_bq[F_VB_HP2], s_mono, n);
        adsp_bq_mono(&s_bq[F_VB_LP1], s_mono, n);
        adsp_bq_mono(&s_bq[F_VB_LP2], s_mono, n);
        const float k = c->vb_drive;
        const float bias_tanh = fast_tanhf(k * c->vb_bias);
        for (int i = 0; i < n; ++i) {
            s_mono[i] = fast_tanhf(k * (s_mono[i] + c->vb_bias)) - bias_tanh;
        }
        adsp_bq_mono(&s_bq[F_VB2_HP], s_mono, n);
        adsp_bq_mono(&s_bq[F_VB2_LP], s_mono, n);
        const float mix = s_sm_vbmix;
        for (int i = 0; i < n; ++i) {
            const float v = mix * s_mono[i];
            io[i * 2] += v;
            io[i * 2 + 1] += v;
        }
    }

    /* 3. subsonic protection, LR4, never bypassed */
    adsp_bq_stereo(&s_bq[F_SUB1], io, n);
    adsp_bq_stereo(&s_bq[F_SUB2], io, n);

    /* 4. transient shaper on the low band only */
    if (c->flags & BIT_TRANSIENT) {
        memcpy(s_low, io, (size_t)n * 2u * sizeof(float));
        adsp_bq_stereo(&s_bq[F_TS_LP1], s_low, n);
        adsp_bq_stereo(&s_bq[F_TS_LP2], s_low, n);
        float fast = 0.0f, slow = 0.0f;
        for (int i = 0; i < n; ++i) {
            const float al = fabsf(s_low[i * 2]);
            const float ar = fabsf(s_low[i * 2 + 1]);
            const float pk = al > ar ? al : ar;
            fast = adsp_env_step(&s_ts_fast, pk);
            slow = adsp_env_step(&s_ts_slow, pk);
        }
        const float d = lin_to_db(fast) - lin_to_db(slow);
        const float up = clampf(d / 6.0f, 0.0f, 1.0f);
        const float down = clampf(-d / 6.0f, 0.0f, 1.0f);
        const float gain = db_to_lin(c->ts_amount_db * (up - down));
        /* interleaved stereo: two floats per frame */
        for (int i = 0; i < n * 2; ++i) {
            const float low = s_low[i] * gain;
            io[i] = (io[i] - s_low[i]) + low;
        }
    }

    /* 6. dynamic bass */
    update_dyn_bass(fs, n);
    adsp_bq_stereo(&s_bq[F_DYN_SHELF], io, n);

    /* 7. warmth then exciter */
    const float warm = s_sm_warmth;
    if (c->flags & BIT_WARMTH) {
        for (int i = 0; i < n; ++i) {
            float l = io[i * 2];
            float r = io[i * 2 + 1];
            l = l + warm * l * l;
            r = r + warm * r * r;
            io[i * 2] = dc_block(s_dc_warm[0], l);
            io[i * 2 + 1] = dc_block(s_dc_warm[1], r);
        }
    }
    if (c->flags & BIT_EXCITER) {
        memcpy(s_scratch, io, (size_t)n * 2u * sizeof(float));
        adsp_bq_stereo(&s_bq[F_EXC1], s_scratch, n);
        for (int i = 0; i < n * 2; ++i) s_scratch[i] = fast_tanhf(2.0f * s_scratch[i]);
        adsp_bq_stereo(&s_bq[F_EXC2], s_scratch, n);
        const float mix = s_sm_exc;
        for (int i = 0; i < n * 2; ++i) io[i] += mix * s_scratch[i];
    }

    /* 7b. sub-harmonic synthesizer: take the bass band, divide its frequency
     * by two (one flip per rising zero crossing) and mix the octave below. */
    if (c->flags & BIT_SUB) {
        for (int i = 0; i < n; ++i) s_mono[i] = 0.5f * (io[i * 2] + io[i * 2 + 1]);
        adsp_bq_mono(&s_bq[F_SUB_HP], s_mono, n);
        adsp_bq_mono(&s_bq[F_SUB_LP], s_mono, n);
        const float env_c = c->sub_env_coef;
        for (int i = 0; i < n; ++i) {
            const float x = s_mono[i];
            const float ax = fabsf(x);
            s_sub_env += (ax - s_sub_env) * env_c;
            if (x < -0.004f) s_sub_armed = true;
            else if (s_sub_armed && x > 0.004f) {
                s_sub_pol = -s_sub_pol; /* one octave down */
                s_sub_armed = false;
            }
            s_mono[i] = s_sub_pol * s_sub_env * 0.8f;
        }
        adsp_bq_mono(&s_bq[F_SUB_OUT], s_mono, n);
        const float mix = c->sub_mix;
        for (int i = 0; i < n; ++i) {
            const float v = mix * s_mono[i];
            io[i * 2] += v;
            io[i * 2 + 1] += v;
        }
    }

    /* 8. stereo width, ambience, mono */
    if (c->stereo_mode == AUDIO_DSP_MONO) {
        for (int i = 0; i < n; ++i) {
            const float m = 0.5f * (io[i * 2] + io[i * 2 + 1]);
            io[i * 2] = m;
            io[i * 2 + 1] = m;
        }
    } else {
        for (int i = 0; i < n; ++i) {
            s_mid[i] = 0.5f * (io[i * 2] + io[i * 2 + 1]);
            s_mono[i] = 0.5f * (io[i * 2] - io[i * 2 + 1]);
        }
        adsp_bq_mono(&s_bq[F_SIDE_HP], s_mono, n);
        adsp_bq_mono(&s_bq[F_SIDE_SHELF], s_mono, n);
        const float width = s_sm_width;
        for (int i = 0; i < n; ++i) s_mono[i] *= width;

        if (c->flags & BIT_AMB) {
            adsp_bq_mono(&s_bq[F_AMB_HP], s_mid, n);
            const int d = s_amb_delay;
            for (int i = 0; i < n; ++i) {
                s_amb[s_amb_pos] = s_mid[i];
                int read = s_amb_pos - d;
                if (read < 0) read += AMB_DELAY_MAX;
                float a = s_amb[read];
                if (++s_amb_pos >= AMB_DELAY_MAX) s_amb_pos = 0;
                s_scratch[i] = a;
            }
            adsp_bq_mono(&s_bq[F_AMB_AP1], s_scratch, n);
            adsp_bq_mono(&s_bq[F_AMB_AP2], s_scratch, n);
            const float mix = s_sm_amb;
            for (int i = 0; i < n; ++i) s_mono[i] += mix * s_scratch[i];
        }
        for (int i = 0; i < n; ++i) {
            const float m = s_mid[i];
            const float s = s_mono[i];
            io[i * 2] = m + s;
            io[i * 2 + 1] = m - s;
        }
    }

    /* 8b. all-pass phase alignment */
    if (c->flags & BIT_AP) {
        adsp_bq_stereo(&s_bq[F_AP0], io, n);
        adsp_bq_stereo(&s_bq[F_AP1], io, n);
    }

    /* 8c. crosstalk cancellation: each channel sends an inverted, delayed,
     * high-passed copy into the other one. */
    if (c->flags & BIT_XTC) {
        memcpy(s_scratch, io, (size_t)n * 2u * sizeof(float));
        adsp_bq_stereo(&s_bq[F_XTC_HP], s_scratch, n);
        const float g = c->xtc_gain;
        const int d = c->xtc_delay;
        int pos = s_xtc_pos;
        for (int i = 0; i < n; ++i) {
            const float il = s_scratch[i * 2];
            const float ir = s_scratch[i * 2 + 1];
            s_xtc_l[pos] = il;
            s_xtc_r[pos] = ir;
            int r = pos - d;
            if (r < 0) r += XTC_RING;
            const float cl = s_xtc_r[r];
            const float cr = s_xtc_l[r];
            io[i * 2] -= g * cl;
            io[i * 2 + 1] -= g * cr;
            if (++pos >= XTC_RING) pos = 0;
        }
        s_xtc_pos = pos;
    }

    /* 12. dynamic de-esser: sidechain band-pass, stereo-linked gain reduction */
    if ((c->flags & BIT_DEESS) && c->deess_ratio > 1.01f) {
        for (int i = 0; i < n; ++i) s_mono[i] = 0.5f * (io[i * 2] + io[i * 2 + 1]);
        adsp_bq_mono(&s_bq[F_DEESS_BP], s_mono, n);
        float pk = 0.0f;
        for (int i = 0; i < n; ++i) {
            const float a = fabsf(s_mono[i]);
            if (a > pk) pk = a;
        }
        const float want_db = adsp_comp_gain_db(lin_to_db(pk), c->deess_thr,
                                                c->deess_ratio, 6.0f);
        const float want = db_to_lin(want_db);
        const float block_ms = (float)n * 1000.0f / fs;
        const float tau = want < s_deess_gain ? c->deess_atk_ms : c->deess_rel_ms;
        const float a = 1.0f - expf(-block_ms / tau);
        const float start = s_deess_gain;
        s_deess_gain += (want - start) * a;
        const float step = (s_deess_gain - start) / (float)n;
        for (int i = 0; i < n; ++i) {
            const float g = start + step * (float)(i + 1);
            io[i * 2] *= g;
            io[i * 2 + 1] *= g;
        }
        s_stats.deesser_gr_db = lin_to_db(s_deess_gain);
    } else {
        s_deess_gain = 1.0f;
        s_stats.deesser_gr_db = 0.0f;
    }

    /* 9. three-band DRC: low < xo_lo < mid < xo_hi < high. Complementary
     * split (LP4 subtracted from the remainder) keeps the bands summable. */
    if (c->flags & BIT_DRC) {
        memcpy(s_low, io, (size_t)n * 2u * sizeof(float));
        adsp_bq_stereo(&s_bq[F_DRC_LP1], s_low, n);
        adsp_bq_stereo(&s_bq[F_DRC_LP2], s_low, n);
        for (int i = 0; i < n * 2; ++i) io[i] -= s_low[i];

        memcpy(s_scratch, io, (size_t)n * 2u * sizeof(float));
        adsp_bq_stereo(&s_bq[F_DRC_LP3], s_scratch, n);
        adsp_bq_stereo(&s_bq[F_DRC_LP4], s_scratch, n);
        for (int i = 0; i < n * 2; ++i) io[i] -= s_scratch[i];

        float pk_low = 0.0f, pk_mid = 0.0f, pk_high = 0.0f;
        for (int i = 0; i < n; ++i) {
            const float al = fabsf(s_low[i * 2]);
            const float ar = fabsf(s_low[i * 2 + 1]);
            const float pl = al > ar ? al : ar;
            if (pl > pk_low) pk_low = pl;
            const float ml = fabsf(s_scratch[i * 2]);
            const float mr = fabsf(s_scratch[i * 2 + 1]);
            const float pm = ml > mr ? ml : mr;
            if (pm > pk_mid) pk_mid = pm;
            const float hl = fabsf(io[i * 2]);
            const float hr = fabsf(io[i * 2 + 1]);
            const float ph = hl > hr ? hl : hr;
            if (ph > pk_high) pk_high = ph;
        }
        const float block_ms = (float)n * 1000.0f / fs;
        const float want[3] = {
            adsp_comp_gain_db(lin_to_db(pk_low), c->drc_low_thr, c->drc_low_ratio, c->drc_low_knee),
            adsp_comp_gain_db(lin_to_db(pk_mid), c->drc_mid_thr, c->drc_mid_ratio, c->drc_mid_knee),
            adsp_comp_gain_db(lin_to_db(pk_high), c->drc_high_thr, c->drc_high_ratio, c->drc_high_knee),
        };
        float *gains[3] = {&s_drc_low_gain, &s_drc_mid_gain, &s_drc_high_gain};
        const float atk[3] = {c->drc_low_atk_ms, c->drc_mid_atk_ms, c->drc_high_atk_ms};
        const float rel[3] = {c->drc_low_rel_ms, c->drc_mid_rel_ms, c->drc_high_rel_ms};
        float gr_min = 0.0f;
        for (int b = 0; b < 3; ++b) {
            const float cur_db = lin_to_db(*gains[b]);
            if (cur_db < gr_min) gr_min = cur_db;
            const float a = clampf(want[b] < cur_db ? block_ms / atk[b] : block_ms / rel[b], 0.0f, 1.0f);
            *gains[b] = db_to_lin(cur_db + (want[b] - cur_db) * a);
        }
        s_stats.drc_gr_db = gr_min;

        for (int i = 0; i < n * 2; ++i) {
            io[i] = s_low[i] * s_drc_low_gain + s_scratch[i] * s_drc_mid_gain +
                    io[i] * s_drc_high_gain;
        }
    } else {
        s_stats.drc_gr_db = 0.0f;
    }

    /* 9c. auto level: slow RMS leveler. The gain moves in dB and is ramped
     * across the block, so a level change never clicks. Below the gate the
     * gain holds, so silence and noise floor are not boosted. */
    if (c->flags & BIT_AGC) {
        float sum = 0.0f;
        for (int i = 0; i < n * 2; ++i) sum += io[i] * io[i];
        const float rms = sqrtf(sum / (float)(n * 2));
        const float level_db = lin_to_db(rms);
        if (level_db > AGC_GATE_DB) {
            float want = c->agc_target_db - level_db;
            if (want > c->agc_boost_db) want = c->agc_boost_db;
            if (want < -c->agc_cut_db) want = -c->agc_cut_db;
            const float block_ms = (float)n * 1000.0f / fs;
            const float tau = want < s_agc_gain_db ? AGC_ATTACK_MS : AGC_RELEASE_MS;
            const float a = 1.0f - expf(-block_ms / tau);
            s_agc_gain_db += (want - s_agc_gain_db) * a;
        }
        const float target_lin = db_to_lin(s_agc_gain_db);
        const float start_lin = s_agc_lin;
        const float step = (target_lin - start_lin) / (float)n;
        for (int i = 0; i < n; ++i) {
            const float g = start_lin + step * (float)(i + 1);
            io[i * 2] *= g;
            io[i * 2 + 1] *= g;
        }
        s_agc_lin = target_lin;
        s_stats.agc_gain_db = s_agc_gain_db;
    } else {
        s_agc_gain_db = 0.0f;
        s_agc_lin = 1.0f;
        s_stats.agc_gain_db = 0.0f;
    }

    /* 13. soft clipper: round the peaks just before the hard-limiter */
    if((c->flags & BIT_SOFTCLIP) && c->softclip_span > 1e-4f) {
        const float thr = c->softclip_thr;
        const float span = c->softclip_span;
        const float denom = span * (c->softclip_scale > 0.01f ? c->softclip_scale : 0.15f);
        for (int i = 0; i < n * 2; ++i) {
            const float x = io[i];
            const float ax = fabsf(x);
            if (ax > thr) {
                const float y = thr + span * fast_tanhf((ax - thr) / denom);
                io[i] = x < 0.0f ? -y : y;
            }
        }
    }

    /* 10. limiter (or a plain safety clamp when it is bypassed) */
    if (c->flags & BIT_LIMITER) {
        adsp_limiter_process(&s_lim, io, n);
        s_stats.limiter_gr_db = s_lim.gr_db;
    } else {
        const float cc = c->lim_ceiling;
        for (int i = 0; i < n * 2; ++i) {
            if (io[i] > cc) io[i] = cc;
            else if (io[i] < -cc) io[i] = -cc;
        }
        s_stats.limiter_gr_db = 0.0f;
    }

    /* soft mute: digital silence for 10 s fades out, signal fades back in */
    float peak = 0.0f;
    for (int i = 0; i < n * 2; ++i) {
        const float v = fabsf(io[i]);
        if (v > peak) peak = v;
    }
    const uint32_t hold = (uint32_t)((float)fs * SILENCE_HOLD_S);
    if (peak < c->soft_mute_lin) {
        if (s_silence_frames < hold) s_silence_frames += (uint32_t)n;
    } else {
        s_silence_frames = 0;
    }
    const float target = s_silence_frames >= hold ? 0.0f : 1.0f;
    const float ms = target < s_fade ? FADE_OUT_MS : FADE_IN_MS;
    const float step = (float)n / (ms * 0.001f * fs);
    if (s_fade < target) {
        s_fade += step;
        if (s_fade > target) s_fade = target;
    } else if (s_fade > target) {
        s_fade -= step;
        if (s_fade < target) s_fade = target;
    }
    if (s_fade < 0.999f) {
        for (int i = 0; i < n * 2; ++i) io[i] *= s_fade;
    }
}

void audio_dsp_process(float *pcm, size_t frames, int channels, int sample_rate) {
    if (!pcm || frames == 0 || channels != 2) return;
    const int64_t t0 = esp_timer_get_time();
    s_last_block_us = t0;

    /* Design for the stream rate even while bypassed, so enabling the chain
     * later starts with the right coefficient set. */
    const float fs = sample_rate > 0 ? (float)sample_rate : 44100.0f;
    if ((int)fs != s_fs) audio_dsp_prepare((int)fs);

    /* in level before the chain (also used by the bypassed/muted paths) */
    float in_peak = 0.0f, in_peak_l = 0.0f, in_peak_r = 0.0f;
    for (size_t i = 0; i < frames; ++i) {
        const float al = fabsf(pcm[i * 2]);
        const float ar = fabsf(pcm[i * 2 + 1]);
        if (al > in_peak_l) in_peak_l = al;
        if (ar > in_peak_r) in_peak_r = ar;
        if (al > in_peak) in_peak = al;
        if (ar > in_peak) in_peak = ar;
    }
    const float inv = 1.0f / (float)frames;
    s_stats.in_db = lin_to_db(in_peak);
    s_stats.in_l_db = lin_to_db(in_peak_l);
    s_stats.in_r_db = lin_to_db(in_peak_r);

    rt_sync();
    if (!s_rt_valid || !(s_rt.flags & BIT_ENABLED)) {
        /* Chain bypassed: signal is untouched, keep the meters and RTA live. */
        if (s_rta_client) {
            uint32_t w = s_rta_wr;
            for (size_t i = 0; i < frames; ++i) {
                const float m = 0.5f * (pcm[i * 2] + pcm[i * 2 + 1]);
                s_rta_pre_ring[(w + (uint32_t)i) & RTA_MASK] = m;
                s_rta_post_ring[(w + (uint32_t)i) & RTA_MASK] = m;
            }
            s_rta_wr = (w + (uint32_t)frames) & RTA_MASK;
        }
        float sum_l = 0.0f, sum_r = 0.0f;
        for (size_t i = 0; i < frames; ++i) {
            sum_l += pcm[i * 2] * pcm[i * 2];
            sum_r += pcm[i * 2 + 1] * pcm[i * 2 + 1];
        }
        s_stats.out_db = s_stats.in_db;
        s_stats.rms_l_db = lin_to_db(sqrtf(sum_l * inv));
        s_stats.rms_r_db = lin_to_db(sqrtf(sum_r * inv));
        lufs_process(pcm, frames, fs);
        s_stats.block_ms = (float)frames * 1000.0f / fs;
        s_stats.cpu_us = (float)(esp_timer_get_time() - t0);
        s_stats.cpu_pct = s_stats.block_ms > 0.0f
                              ? s_stats.cpu_us * 100.0f / (s_stats.block_ms * 1000.0f)
                              : 0.0f;
        s_stats.running = s_running;
        s_stats.agc_gain_db = 0.0f;
        s_stats.limiter_gr_db = 0.0f;
        s_stats.drc_gr_db = 0.0f;
        s_stats.deesser_gr_db = 0.0f;
        return;
    }
    if (s_rt.flags & BIT_MUTE) {
        if (s_rta_client) {
            uint32_t w = s_rta_wr;
            for (size_t i = 0; i < frames; ++i) {
                s_rta_pre_ring[(w + (uint32_t)i) & RTA_MASK] =
                    0.5f * (pcm[i * 2] + pcm[i * 2 + 1]);
                s_rta_post_ring[(w + (uint32_t)i) & RTA_MASK] = 0.0f;
            }
            s_rta_wr = (w + (uint32_t)frames) & RTA_MASK;
        }
        memset(pcm, 0, frames * 2u * sizeof(float));
        lufs_process(pcm, frames, fs);
        s_stats.out_db = -120.0f;
        s_stats.rms_l_db = s_stats.rms_r_db = -120.0f;
        s_stats.block_ms = (float)frames * 1000.0f / fs;
        s_stats.cpu_us = (float)(esp_timer_get_time() - t0);
        s_stats.cpu_pct = s_stats.block_ms > 0.0f
                              ? s_stats.cpu_us * 100.0f / (s_stats.block_ms * 1000.0f)
                              : 0.0f;
        s_stats.running = s_running;
        s_stats.agc_gain_db = 0.0f;
        return;
    }

    size_t done = 0;
    const bool rta_on = s_rta_client;
    uint32_t rta_w = s_rta_wr;
    while (done < frames) {
        int n = (int)(frames - done);
        if (n > DSP_CHUNK) n = DSP_CHUNK;
        float *chunk = pcm + done * 2u;
        const float a = clampf(((float)n * 1000.0f / fs) / SMOOTH_MS, 0.0f, 1.0f);
        for (int i = 0; i < F_COUNT; ++i) adsp_bq_smooth(&s_bq[i], a);
        smooth_scalars(a);
        if (rta_on) {
            for (int i = 0; i < n; ++i) {
                s_rta_pre_ring[(rta_w + (uint32_t)i) & RTA_MASK] =
                    0.5f * (chunk[i * 2] + chunk[i * 2 + 1]);
            }
        }
        chain(chunk, n, fs);
        if (rta_on) {
            for (int i = 0; i < n; ++i) {
                s_rta_post_ring[(rta_w + (uint32_t)i) & RTA_MASK] =
                    0.5f * (chunk[i * 2] + chunk[i * 2 + 1]);
            }
            rta_w = (rta_w + (uint32_t)n) & RTA_MASK;
        }
        done += (size_t)n;
    }
    if (rta_on) s_rta_wr = rta_w;

    /* output meters */
    float out_peak = 0.0f;
    float sum_l = 0.0f, sum_r = 0.0f;
    for (size_t i = 0; i < frames; ++i) {
        const float l = pcm[i * 2], r = pcm[i * 2 + 1];
        const float al = fabsf(l), ar = fabsf(r);
        if (al > out_peak) out_peak = al;
        if (ar > out_peak) out_peak = ar;
        sum_l += l * l;
        sum_r += r * r;
    }
    s_stats.out_db = lin_to_db(out_peak);
    s_stats.rms_l_db = lin_to_db(sqrtf(sum_l * inv));
    s_stats.rms_r_db = lin_to_db(sqrtf(sum_r * inv));
    lufs_process(pcm, frames, fs);
    s_stats.block_ms = (float)frames * 1000.0f / fs;
    s_stats.cpu_us = (float)(esp_timer_get_time() - t0);
    s_stats.cpu_pct = s_stats.block_ms > 0.0f
                          ? s_stats.cpu_us * 100.0f / (s_stats.block_ms * 1000.0f)
                          : 0.0f;
    s_stats.running = s_running;
}

/* ======================= short FIR engine ======================= */

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t taps;
    float left[FIR_TAPS];
    float right[FIR_TAPS];
} fir_blob_t;

static void fir_load(void) {
    if (!s_spiffs_ready) return;
    FILE *f = fopen(FIR_PATH, "rb");
    if (!f) return;
    static fir_blob_t blob;
    const size_t got = fread(&blob, 1, sizeof(blob), f);
    fclose(f);
    if (got != sizeof(blob) || blob.magic != FIR_MAGIC ||
        blob.version != 1u || blob.taps == 0 || blob.taps > FIR_TAPS)
        return;
    taskENTER_CRITICAL(&s_fir_mux);
    for (size_t i = 0; i < FIR_TAPS; ++i) {
        s_fir_coef_l[i] = i < blob.taps ? blob.left[i] : 0.0f;
        s_fir_coef_r[i] = i < blob.taps ? blob.right[i] : 0.0f;
    }
    s_fir_taps = blob.taps;
    fir_init_state_locked();
    taskEXIT_CRITICAL(&s_fir_mux);
}

static void fir_save(void) {
    if (!s_spiffs_ready) return;
    static fir_blob_t blob;
    blob.magic = FIR_MAGIC;
    blob.version = 1u;
    blob.taps = (uint16_t)s_fir_taps;
    taskENTER_CRITICAL(&s_fir_mux);
    memcpy(blob.left, s_fir_coef_l, sizeof(blob.left));
    memcpy(blob.right, s_fir_coef_r, sizeof(blob.right));
    taskEXIT_CRITICAL(&s_fir_mux);
    FILE *f = fopen(FIR_PATH, "wb");
    if (!f) return;
    fwrite(&blob, 1, sizeof(blob), f);
    fclose(f);
}

esp_err_t audio_dsp_set_fir(const float *left, const float *right, size_t taps) {
    if (!left || taps == 0 || taps > FIR_TAPS) return ESP_ERR_INVALID_ARG;
    if (!right) right = left;
    for (size_t i = 0; i < taps; ++i) {
        if (!isfinite(left[i]) || !isfinite(right[i])) return ESP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_fir_mux);
    for (size_t i = 0; i < FIR_TAPS; ++i) {
        s_fir_coef_l[i] = i < taps ? left[i] : 0.0f;
        s_fir_coef_r[i] = i < taps ? right[i] : 0.0f;
    }
    s_fir_taps = taps;
    fir_init_state_locked();
    taskEXIT_CRITICAL(&s_fir_mux);
    fir_save();
    return ESP_OK;
}

esp_err_t audio_dsp_reset_fir(void) {
    taskENTER_CRITICAL(&s_fir_mux);
    memset(s_fir_coef_l, 0, sizeof(s_fir_coef_l));
    memset(s_fir_coef_r, 0, sizeof(s_fir_coef_r));
    s_fir_coef_l[0] = 1.0f;
    s_fir_coef_r[0] = 1.0f;
    s_fir_taps = 0;
    fir_init_state_locked();
    taskEXIT_CRITICAL(&s_fir_mux);
    fir_save();
    return ESP_OK;
}

size_t audio_dsp_fir_taps(void) { return s_fir_taps; }

esp_err_t audio_dsp_get_fir(float *left, float *right, size_t *taps,
                            size_t cap) {
    if (taps) *taps = s_fir_taps;
    if (!left || !right || cap < FIR_TAPS) return ESP_ERR_INVALID_SIZE;
    taskENTER_CRITICAL(&s_fir_mux);
    memcpy(left, s_fir_coef_l, FIR_TAPS * sizeof(float));
    memcpy(right, s_fir_coef_r, FIR_TAPS * sizeof(float));
    taskEXIT_CRITICAL(&s_fir_mux);
    return ESP_OK;
}

/* ======================= real-time FFT analyzer ======================= */

void audio_dsp_rta_set_client(bool connected) {
    s_rta_client = connected;
    if (s_rta_task && connected) xTaskNotifyGive(s_rta_task);
}

/* Band bin edges depend only on the sample rate. Computing 2*RTA_BANDS
 * powf() calls every frame was pure overhead on the analyzer task. */
static int s_rta_edges_fs;
static uint16_t s_rta_k0[RTA_BANDS], s_rta_k1[RTA_BANDS];

static void rta_prepare_edges(int fs) {
    if (fs == s_rta_edges_fs) return;
    const int nyq_bin = RTA_SIZE / 2;
    for (int b = 0; b < RTA_BANDS; ++b) {
        const float f0 = 20.0f * powf(1000.0f, (float)b / (float)RTA_BANDS);
        const float f1 = 20.0f * powf(1000.0f, (float)(b + 1) / (float)RTA_BANDS);
        int k0 = (int)(f0 * (float)RTA_SIZE / (float)fs + 0.5f);
        int k1 = (int)(f1 * (float)RTA_SIZE / (float)fs + 0.5f);
        if (k0 < 1) k0 = 1;
        if (k0 >= nyq_bin) k0 = nyq_bin - 1;
        if (k1 <= k0) k1 = k0 + 1;
        if (k1 > nyq_bin) k1 = nyq_bin;
        s_rta_k0[b] = (uint16_t)k0;
        s_rta_k1[b] = (uint16_t)k1;
    }
    s_rta_edges_fs = fs;
}

static void rta_compute_bands(const float *ring, int fs, float *buf,
                              const float *win, uint8_t *out) {
    const uint32_t wr = s_rta_wr;
    rta_prepare_edges(fs);
    for (int i = 0; i < RTA_SIZE; ++i) {
        const float x = ring[(wr - (uint32_t)RTA_SIZE + (uint32_t)i) & RTA_MASK];
        buf[i * 2] = x * win[i];
        buf[i * 2 + 1] = 0.0f;
    }
    dsps_fft2r_fc32(buf, RTA_SIZE);
    dsps_bit_rev_fc32(buf, RTA_SIZE);
    for (int b = 0; b < RTA_BANDS; ++b) {
        const int k0 = (int)s_rta_k0[b];
        const int k1 = (int)s_rta_k1[b];
        float sum = 0.0f;
        for (int k = k0; k < k1; ++k) {
            const float re = buf[k * 2], im = buf[k * 2 + 1];
            sum += re * re + im * im;
        }
        /* Mean power in the band: a peak bin makes the high bands flicker. */
        const float mean = sum / (float)(k1 - k0);
        const float db = 10.0f * log10f(mean * 4.0f /
                                        ((float)RTA_SIZE * (float)RTA_SIZE) + 1e-12f);
        int v = (int)((db + 90.0f) * 100.0f / 90.0f + 0.5f);
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        out[b] = (uint8_t)v;
    }
}

static void rta_task(void *arg) {
    (void)arg;
    float *buf = heap_caps_malloc(2 * RTA_SIZE * sizeof(float),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    float *win = heap_caps_malloc(RTA_SIZE * sizeof(float),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf || !win) {
        ESP_LOGW(TAG, "RTA buffer allocation failed");
        free(buf); free(win);
        vTaskDelete(NULL);
        return;
    }
    if (dsps_fft2r_init_fc32(NULL, RTA_SIZE) != ESP_OK) {
        ESP_LOGW(TAG, "RTA FFT init failed");
        free(buf); free(win);
        vTaskDelete(NULL);
        return;
    }
    dsps_wind_hann_f32(win, RTA_SIZE);
    TickType_t last_wake = xTaskGetTickCount();
    for (;;) {
        if (!s_rta_client) {
            vTaskDelay(pdMS_TO_TICKS(100));
            last_wake = xTaskGetTickCount();
            continue;
        }
        const int fs = s_fs > 0 ? s_fs : 44100;
        uint8_t pre[RTA_BANDS], post[RTA_BANDS];
        rta_compute_bands(s_rta_pre_ring, fs, buf, win, pre);
        rta_compute_bands(s_rta_post_ring, fs, buf, win, post);
        for (int i = 0; i < RTA_BANDS; ++i) {
            s_rta_pre[i] = pre[i];
            s_rta_post[i] = post[i];
        }
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(RTA_PERIOD_MS));
    }
}

size_t audio_dsp_rta_json(char *buf, size_t cap) {
    if (!buf || cap < 64) return 0;
    int n = snprintf(buf, cap, "{\"pre\":[");
    for (int i = 0; i < RTA_BANDS && (size_t)n + 8 < cap; ++i) {
        n += snprintf(buf + n, cap - (size_t)n, i ? ",%u" : "%u",
                      (unsigned)s_rta_pre[i]);
    }
    if ((size_t)n + 16 < cap) n += snprintf(buf + n, cap - (size_t)n, "],\"post\":[");
    for (int i = 0; i < RTA_BANDS && (size_t)n + 8 < cap; ++i) {
        n += snprintf(buf + n, cap - (size_t)n, i ? ",%u" : "%u",
                      (unsigned)s_rta_post[i]);
    }
    if ((size_t)n + 4 < cap) n += snprintf(buf + n, cap - (size_t)n, "]}\n");
    return (size_t)n < cap ? (size_t)n : cap - 1;
}
