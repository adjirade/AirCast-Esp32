/* SPDX-License-Identifier: Apache-2.0 */
/* audio_dsp: the custom signal chain of this speaker.
 *
 * Speaker EQ, wiring, crossover and ISO 226 loudness run in audio_eq /
 * audio_loudness before this chain. See STRUCTURE.md.
 *
 * Signal flow (all float32, stereo interleaved in place):
 *
 *   preamp (-6 dB) -> DC blocker
 *   -> virtual bass (sidechain, before the subsonic protection)
 *   -> subsonic HPF LR4 95 Hz          (cannot be bypassed)
 *   -> transient shaper (< 160 Hz)
 *   -> dynamic bass (low shelf, follows the playback volume)
 *   -> warmth -> exciter
 *   -> sub-harmonic synthesizer (octave divider 80..130 Hz)
 *   -> stereo width / ambience / mono
 *   -> all-pass phase alignment, 2 bands
 *   -> crosstalk cancellation (inverted delayed cross feed)
 *   -> 2-band DRC (crossover LR4 180 Hz)
 *   -> auto level (slow RMS leveler with noise gate)
 *   -> limiter, 1.5 ms lookahead, ceiling -1 dBFS
 *   -> soft mute (digital silence detector)
 *
 * Every block has an on/off flag except the subsonic protection and the
 * limiter's hard clamp, which keep the driver safe.
 *
 * Real-time rules honoured here: no malloc, no logging, no flash access and
 * no blocking lock inside audio_dsp_process(). Parameters are published with a
 * seqlock and smoothed over ~30 ms so a slider never clicks.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_DSP_ALLPASS_BANDS 2
#define AUDIO_DSP_MAX_FRAMES 512
#define AUDIO_DSP_PRESETS 5
#define AUDIO_DSP_FIR_TAPS 256
#define AUDIO_DSP_RTA_BANDS 96
#define AUDIO_DSP_RTA_SIZE 1024

typedef enum {
    AUDIO_DSP_PRESET_FLAT = 0,
    AUDIO_DSP_PRESET_HOREG_PUNCH = 1,
    AUDIO_DSP_PRESET_IMMERSIVE = 2,
    AUDIO_DSP_PRESET_VOCAL = 3,
    AUDIO_DSP_PRESET_NIGHT = 4,
} audio_dsp_preset_t;

typedef enum {
    AUDIO_DSP_STEREO = 0,
    AUDIO_DSP_MONO = 1,
} audio_dsp_stereo_mode_t;

typedef struct {
    float threshold_db;
    float ratio;      /* 4.0 = 4:1 */
    float attack_ms;
    float release_ms;
    float knee_db;
} audio_dsp_comp_t;

/* One struct for every tunable. Sent and received whole over HTTP. */
typedef struct {
    /* master */
    bool enabled;          /* whole DSP chain; false = straight through */
    bool mute;
    float master_gain_db;  /* -60 .. +6 */

    /* 1. input */
    float preamp_db;       /* -12 .. +6, default -6 */
    bool dc_blocker;

    /* 2. virtual bass */
    bool vb_enabled;
    float vb_mix_db;       /* -30 .. -3, default -9 */
    float vb_freq_low_hz;  /* 45 */
    float vb_freq_high_hz; /* 95 */
    float vb_drive;        /* tanh k, 2.5 */
    float vb_bias;         /* tanh b, 0.3 */

    /* 3. subsonic protection */
    bool subsonic_enabled;      /* default true */
    float subsonic_hz;          /* 20 .. 150, default 95 */
    uint8_t subsonic_slope_db;  /* 12 or 24 (default 24, 4th order Butterworth) */

    /* 4. transient shaper */
    bool transient_enabled;
    float transient_amount_db;    /* 0 .. 4 */
    float transient_crossover_hz; /* 160 */

    /* 6. dynamic bass */
    bool dyn_bass_enabled;
    float dyn_bass_max_db;    /* 0 .. 6 */
    float dyn_bass_freq_hz;   /* 40 .. 250, default 120 */

    /* 7. warmth + exciter */
    bool warmth_enabled;
    float warmth_amount;     /* 0 .. 0.3, default 0.05 */
    bool exciter_enabled;
    float exciter_mix;       /* 0 .. 0.5, default 0.15 */
    float exciter_hz;        /* 4500 */

    /* 7b. sub-harmonic synthesizer (octave divider of the bass band) */
    bool sub_enabled;
    float sub_mix_db;        /* -40 .. -3, default -9 */
    float sub_freq_low_hz;   /* 40 .. 120, default 80 */
    float sub_freq_high_hz;  /* 80 .. 200, default 130 */

    /* 8. stereo */
    audio_dsp_stereo_mode_t stereo_mode;
    float width;             /* 1.0 .. 1.8, default 1.4 */
    bool ambience_enabled;
    float ambience_mix;      /* 0 .. 0.3, default 0.08 */

    /* 8b. crosstalk cancellation (near field, inverted delayed cross feed) */
    bool xtc_enabled;
    float xtc_delay_us;      /* 50 .. 500, default 150 */
    float xtc_gain;          /* 0 .. 1, default 0.35 */
    float xtc_hp_hz;         /* 100 .. 2000, default 250 */

    /* 8c. all-pass phase alignment, 2 bands */
    bool allpass_enabled;
    float allpass_freq_hz[AUDIO_DSP_ALLPASS_BANDS]; /* 30 .. 10000 */
    float allpass_q[AUDIO_DSP_ALLPASS_BANDS];       /* 0.2 .. 5 */

    /* 9. DRC */
    bool drc_enabled;
    float drc_crossover_hz;  /* 180 */
    audio_dsp_comp_t drc_low;
    audio_dsp_comp_t drc_high;

    /* 9c. auto level: slow RMS leveler, holds below -50 dBFS */
    bool agc_enabled;
    float agc_target_db;     /* -36 .. -6, default -18 dBFS RMS */
    float agc_max_boost_db;  /* 0 .. 12, default 6 */
    float agc_max_cut_db;    /* 0 .. 12, default 6 */

    /* 10. limiter */
    bool limiter_enabled;
    float limiter_ceiling_db; /* -6 .. 0, default -1 */
    float limiter_release_ms; /* 60 */
    float soft_mute_db;       /* -60 */

    /* 11. vocal remover / karaoke (frequency-selective mid cancellation) */
    bool vocal_rem_enabled;
    float vocal_rem_amount;   /* 0 .. 1, default 0.8 */
    float vocal_rem_low_hz;   /* 120 .. 350, default 200 */
    float vocal_rem_high_hz;  /* 3000 .. 8000, default 4500 */

    /* 12. dynamic de-esser */
    bool deesser_enabled;
    float deesser_freq_hz;       /* 4500 .. 9000, default 6500 */
    float deesser_threshold_db;  /* -30 .. 0, default -18 */
    float deesser_ratio;         /* 1 .. 8, default 4 */

    /* 13. soft clipper */
    bool softclip_enabled;
    float softclip_threshold_db; /* -6 .. 0, default -1.5 */
    float softclip_knee;         /* 0 .. 1, default 0.5 */

    /* 14. short FIR convolution (coefficients stored separately) */
    bool fir_enabled;

    /* 15. 3-band DRC extension (appended to keep the NVS v5 prefix layout) */
    float drc_crossover_high_hz; /* mid/high crossover, 700 .. 8000 */
    audio_dsp_comp_t drc_mid;
} audio_dsp_params_t;

/* Live measurement for the web page (cheap snapshot, web task only). */
typedef struct {
    bool running;          /* a stream is being processed */
    float block_ms;        /* nominal duration of the last block */
    float cpu_us;          /* DSP time spent on it */
    float cpu_pct;         /* cpu_us / block_us, 0..100 */
    float in_db;           /* peak in */
    float in_l_db;         /* peak in, left */
    float in_r_db;         /* peak in, right */
    float out_db;          /* peak out */
    float rms_l_db;
    float rms_r_db;
    float limiter_gr_db;   /* gain reduction of the limiter (<= 0) */
    float drc_gr_db;       /* gain reduction of the DRC (<= 0) */
    float agc_gain_db;     /* auto-level gain (negative = cut, positive = boost) */
    float deesser_gr_db;   /* gain reduction of the de-esser (<= 0) */
    float lufs_momentary;  /* K-weighted momentary loudness (400 ms), LUFS */
    float lufs_short;      /* K-weighted short-term loudness (3 s), LUFS */
} audio_dsp_stats_t;

/* Fill *out with the defaults (Horeg Punch preset). */
void audio_dsp_default_params(audio_dsp_params_t *out);
/* Fill *out with a preset; returns ESP_ERR_INVALID_ARG for an unknown index. */
esp_err_t audio_dsp_preset_params(int preset, audio_dsp_params_t *out);
const char *audio_dsp_preset_name(int preset);

/* Initialize the chain, load the saved settings from NVS. Call at boot. */
esp_err_t audio_dsp_init(void);

/* Prepare the filters for a new sample rate (call on stream setup). */
void audio_dsp_prepare(int sample_rate);

/* Reset the filter memory without touching the parameters (stream stop). */
void audio_dsp_reset_state(void);

/* Process interleaved stereo float PCM in place. */
void audio_dsp_process(float *pcm, size_t frames, int channels, int sample_rate);

/* Parameter access. set_* validates, applies smoothly and schedules the
 * debounced NVS write. */
esp_err_t audio_dsp_get_params(audio_dsp_params_t *out);
esp_err_t audio_dsp_set_params(const audio_dsp_params_t *in);
esp_err_t audio_dsp_apply_preset(int preset);

void audio_dsp_get_stats(audio_dsp_stats_t *out);
/* True when a stream is active (used to decay the meters in the UI). */
void audio_dsp_set_running(bool running);
/* AirPlay volume as Q15 (0..32768); drives the dynamic bass. */
void audio_dsp_set_volume(int32_t q15);

/* Short FIR convolution engine. Coefficients are saved in SPIFFS.
 * taps: 1..AUDIO_DSP_FIR_TAPS. Pass NULL for right to use the same impulse
 * for both channels. An invalid length returns ESP_ERR_INVALID_ARG. */
esp_err_t audio_dsp_set_fir(const float *left, const float *right, size_t taps);
esp_err_t audio_dsp_reset_fir(void);
/* Copy the current impulse response. taps may be NULL. */
esp_err_t audio_dsp_get_fir(float *left, float *right, size_t *taps,
                            size_t cap);
size_t audio_dsp_fir_taps(void);

/* Real-time FFT analyzer. The low-priority task runs on core 0 while a
 * WebSocket client is connected. audio_dsp_rta_json() formats the latest
 * 64 log-spaced bands as JSON for the browser. */
void audio_dsp_rta_set_client(bool connected);
size_t audio_dsp_rta_json(char *buf, size_t cap);

const char *audio_dsp_version(void);

#ifdef __cplusplus
}
#endif
