# audio_dsp: the custom DSP chain (virtual bass, subsonic protection, transient
# shaper, parametric EQ, warmth/exciter, stereo width, 2-band DRC, limiter).
# Runs entirely in the playout task; no allocation, no logging, no flash
# access inside audio_dsp_process().
idf_component_register(
    SRCS "src/audio_dsp.c" "src/dsp_biquad.c" "src/dsp_dynamics.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES espressif__esp-dsp
    PRIV_REQUIRES esp_timer nvs_flash heap spiffs
)
