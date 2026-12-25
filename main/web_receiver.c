/* This receiver's own pages and APIs: EQ, loudness, output latency, output
 * mute, and play/pause and volume of the current AirPlay sender. */
#include "web_server_internal.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "airplay_log.h"
#include "audio_eq.h"
#include "audio_loudness.h"
#include "audio_receiver.h"
#include "audio_dsp.h"
#include "rtsp_remote.h"
#include "rtsp_server.h"
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "settings.h"
#include "device_reset.h"
#include "snapcast_client.h"

static const char *TAG = "web_receiver";

extern const uint8_t web_eq_js_start[] asm("_binary_web_eq_js_start");
extern const uint8_t web_eq_js_end[] asm("_binary_web_eq_js_end");
extern const uint8_t web_dsp_start[] asm("_binary_web_dsp_html_start");
extern const uint8_t web_dsp_end[] asm("_binary_web_dsp_html_end");

/* /eq is now part of /dsp. Keep old bookmarks working. */
static esp_err_t eq_page_handler(httpd_req_t *req) {
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "/dsp#speaker");
  httpd_resp_send(req, NULL, 0);
  return ESP_OK;
}

static esp_err_t eq_js_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "application/javascript; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  const size_t len = (size_t)(web_eq_js_end - web_eq_js_start);
  for (size_t off = 0; off < len;) {
    const size_t n = len - off < 1024 ? len - off : 1024;
    if (httpd_resp_send_chunk(req, (const char *)web_eq_js_start + off,
                              (ssize_t)n) != ESP_OK) {
      return ESP_FAIL;
    }
    off += n;
  }
  return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t dsp_page_handler(httpd_req_t *req) {
  return web_serve_page(req, web_dsp_start, web_dsp_end);
}

/* ---- Output latency (manual value + optional wired measurement) ---- */
#ifndef CONFIG_AIRPLAY_OUTPUT_LATENCY_US
#define CONFIG_AIRPLAY_OUTPUT_LATENCY_US 0
#endif
static void add_latency_state(cJSON *r) {
  cJSON_AddNumberToObject(r, "latency_us", audio_receiver_get_output_latency_us());
  cJSON_AddNumberToObject(r, "default_us", CONFIG_AIRPLAY_OUTPUT_LATENCY_US);
#if CONFIG_AIRPLAY_LATENCY_CAL
  cJSON_AddBoolToObject(r, "measure_available", true);
  cJSON_AddNumberToObject(r, "measure_gpio", CONFIG_AIRPLAY_LATENCY_CAL_GPIO);
#else
  cJSON_AddBoolToObject(r, "measure_available", false);
#endif
}
static esp_err_t latency_get_handler(httpd_req_t *req) {
  cJSON *r = cJSON_CreateObject();
  cJSON_AddBoolToObject(r, "success", true);
  add_latency_state(r);
  web_send_json(req, r);
  return ESP_OK;
}
static esp_err_t latency_post_handler(httpd_req_t *req) {
  if (!web_admin_ok(req)) return ESP_OK;
  char b[128];
  if (web_recv_json(req, b, sizeof(b)) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
    return ESP_FAIL;
  }
  cJSON *j = cJSON_Parse(b);
  cJSON *r = cJSON_CreateObject();
  esp_err_t e = ESP_ERR_INVALID_ARG;
  cJSON *reset = j ? cJSON_GetObjectItem(j, "reset") : NULL;
  cJSON *v = j ? cJSON_GetObjectItem(j, "latency_us") : NULL;
  if (reset && cJSON_IsTrue(reset)) {
    e = settings_clear_output_latency();
    if (e == ESP_OK)
      e = audio_receiver_set_output_latency_us(CONFIG_AIRPLAY_OUTPUT_LATENCY_US, false);
  } else if (v && cJSON_IsNumber(v)) {
    e = audio_receiver_set_output_latency_us((int32_t)v->valuedouble, true);
  }
  cJSON_AddBoolToObject(r, "success", e == ESP_OK);
  if (e != ESP_OK)
    cJSON_AddStringToObject(r, "error", e == ESP_ERR_INVALID_ARG
                                            ? "value out of range (-100000..150000 us)"
                                            : esp_err_to_name(e));
  add_latency_state(r);
  if (j) cJSON_Delete(j);
  web_send_json(req, r);
  return ESP_OK;
}
/* Loudness compensation: settings plus the live state (the page polls it
 * while open and draws the curve from the filter parameters given here). */
static void add_loudness_state(cJSON *r) {
  audio_loudness_status_t st;
  audio_loudness_get_status(&st);
  cJSON_AddBoolToObject(r, "enabled", st.enabled);
  cJSON_AddNumberToObject(r, "reference_db", st.reference_db);
  cJSON_AddNumberToObject(r, "reference_max_db", AUDIO_LOUDNESS_REF_MAX_DB);
  if (st.output_silent) cJSON_AddNullToObject(r, "output_db");
  else cJSON_AddNumberToObject(r, "output_db", roundf(st.output_db * 10.0f) / 10.0f);
  cJSON_AddNumberToObject(r, "correction_db", roundf(st.correction_db * 100.0f) / 100.0f);
  cJSON_AddNumberToObject(r, "sample_rate", AUDIO_LOUDNESS_SAMPLE_RATE);
  cJSON *lo = cJSON_AddObjectToObject(r, "low");
  if (lo) {
    cJSON_AddNumberToObject(lo, "hz", AUDIO_LOUDNESS_LOW_HZ);
    cJSON_AddNumberToObject(lo, "slope", AUDIO_LOUDNESS_LOW_SLOPE);
    cJSON_AddNumberToObject(lo, "db_per_db", AUDIO_LOUDNESS_LOW_DB_PER_DB);
  }
  cJSON *hi = cJSON_AddObjectToObject(r, "high");
  if (hi) {
    cJSON_AddNumberToObject(hi, "hz", AUDIO_LOUDNESS_HIGH_HZ);
    cJSON_AddNumberToObject(hi, "slope", AUDIO_LOUDNESS_HIGH_SLOPE);
    cJSON_AddNumberToObject(hi, "db_per_db", AUDIO_LOUDNESS_HIGH_DB_PER_DB);
  }
}
static esp_err_t loudness_get_handler(httpd_req_t *req) {
  cJSON *r = cJSON_CreateObject();
  cJSON_AddBoolToObject(r, "success", true);
  add_loudness_state(r);
  web_send_json(req, r);
  return ESP_OK;
}
static esp_err_t loudness_post_handler(httpd_req_t *req) {
  char b[96];
  if (web_recv_json(req, b, sizeof(b)) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
    return ESP_FAIL;
  }
  cJSON *j = cJSON_Parse(b);
  cJSON *en = j ? cJSON_GetObjectItem(j, "enabled") : NULL;
  cJSON *ref = j ? cJSON_GetObjectItem(j, "reference_db") : NULL;
  esp_err_t e = ESP_ERR_INVALID_ARG;
  if (cJSON_IsBool(en) && cJSON_IsNumber(ref)) {
    e = audio_loudness_set(cJSON_IsTrue(en), (int32_t)lround(ref->valuedouble), true);
  }
  if (j) cJSON_Delete(j);
  cJSON *r = cJSON_CreateObject();
  cJSON_AddBoolToObject(r, "success", e == ESP_OK);
  if (e != ESP_OK)
    cJSON_AddStringToObject(r, "error", e == ESP_ERR_INVALID_ARG
                                            ? "reference out of range (0..20 dB)"
                                            : esp_err_to_name(e));
  add_loudness_state(r);
  web_send_json(req, r);
  return ESP_OK;
}
static esp_err_t latency_measure_handler(httpd_req_t *req) {
  if (!web_admin_ok(req)) return ESP_OK;
  /* optional body {"audible":false}; default: switch the amplifier on */
  bool audible = true;
  if (req->content_len > 0 && req->content_len < 64) {
    char b[64];
    if (web_recv_json(req, b, sizeof(b)) == ESP_OK) {
      cJSON *j = cJSON_Parse(b);
      cJSON *a = j ? cJSON_GetObjectItem(j, "audible") : NULL;
      if (a && cJSON_IsBool(a)) audible = cJSON_IsTrue(a);
      if (j) cJSON_Delete(j);
    }
  }
  /* Same lifecycle as the Wi-Fi scan: stop AirPlay, release the audio
   * memory, measure, restore. */
  bool restore = false;
  if (web_audio_pause(req, "Latency test", &restore) != ESP_OK) {
    return ESP_FAIL;
  }
  if (restore) web_log_memory("latency-test-released");
  latency_cal_result_t res;
  esp_err_t e = audio_receiver_measure_output_latency(&res, audible);
  if (restore && web_audio_resume(req, "Latency test") != ESP_OK) {
    return ESP_FAIL;
  }
  cJSON *r = cJSON_CreateObject();
  cJSON_AddBoolToObject(r, "success", e == ESP_OK && res.ok);
  if (e == ESP_OK && res.ok) {
    /* A successful measurement becomes the saved value. */
    esp_err_t se = audio_receiver_set_output_latency_us(res.latency_us, true);
    cJSON_AddBoolToObject(r, "saved", se == ESP_OK);
  }
  cJSON_AddNumberToObject(r, "measured_us", res.latency_us);
  cJSON_AddNumberToObject(r, "spread_us", res.spread_us);
  cJSON_AddNumberToObject(r, "valid_bursts", res.valid_bursts);
  cJSON_AddNumberToObject(r, "bursts_total", LATENCY_CAL_BURSTS);
  cJSON_AddNumberToObject(r, "correlation", res.corr);
  cJSON_AddNumberToObject(r, "amplitude", res.amplitude);
  cJSON_AddBoolToObject(r, "inverted", res.inverted);
  if (!(e == ESP_OK && res.ok))
    cJSON_AddStringToObject(r, "error", res.error ? res.error : esp_err_to_name(e));
  add_latency_state(r);
  web_send_json(req, r);
  return ESP_OK;
}

static void eq_output_to_json(const audio_eq_output_config_t *output,
                              cJSON *array) {
  for (uint8_t i = 0; i < output->filter_count; ++i) {
    const audio_eq_filter_config_t *f = &output->filters[i];
    cJSON *item = cJSON_CreateObject();
    cJSON_AddBoolToObject(item, "enabled", f->enabled != 0);
    cJSON_AddStringToObject(
        item, "type",
        audio_eq_filter_type_name((audio_eq_filter_type_t)f->type));
    cJSON_AddNumberToObject(item, "frequency_hz", f->frequency_hz);
    cJSON_AddNumberToObject(item, "gain_db", f->gain_db);
    cJSON_AddNumberToObject(item, "q", f->q);
    cJSON_AddItemToArray(array, item);
  }
}

static void eq_config_to_json(const audio_eq_config_t *cfg, cJSON *root) {
  cJSON_AddBoolToObject(root, "enabled", cfg->enabled != 0);
  cJSON_AddStringToObject(
      root, "channel_mode",
      audio_eq_channel_mode_name((audio_eq_channel_mode_t)cfg->channel_mode));
  cJSON_AddNumberToObject(root, "left_preamp_db", cfg->left_preamp_db);
  cJSON_AddNumberToObject(root, "right_preamp_db", cfg->right_preamp_db);
  cJSON_AddNumberToObject(root, "shared_preamp_db", cfg->shared_preamp_db);
  cJSON_AddBoolToObject(root, "legacy_output_eq", cfg->legacy_output_eq != 0U);
  cJSON *left = cJSON_AddArrayToObject(root, "left_filters");
  cJSON *right = cJSON_AddArrayToObject(root, "right_filters");
  eq_output_to_json(&cfg->left, left);
  eq_output_to_json(&cfg->right, right);
  eq_output_to_json(&cfg->shared, cJSON_AddArrayToObject(root, "shared_filters"));
  /* The amplifier outputs (used in bi-amp only, always reported). */
  cJSON_AddStringToObject(
      root, "output_mode",
      audio_eq_output_mode_name((audio_eq_output_mode_t)cfg->output_mode));
  cJSON_AddStringToObject(root, "tweeter_output",
                          cfg->tweeter_output ? "right" : "left");
  cJSON_AddNumberToObject(root, "crossover_hz", cfg->xover_hz);
  cJSON_AddNumberToObject(root, "crossover_slope_db", cfg->xover_slope_db);
  cJSON_AddBoolToObject(root, "left_invert", (cfg->invert_mask & 1U) != 0U);
  cJSON_AddBoolToObject(root, "right_invert", (cfg->invert_mask & 2U) != 0U);
  cJSON_AddNumberToObject(root, "left_delay_ms", cfg->left_delay_ms);
  cJSON_AddNumberToObject(root, "right_delay_ms", cfg->right_delay_ms);
}

static void output_mute_to_json(cJSON *root) {
  const uint32_t mask = audio_receiver_get_output_mute_mask();
  cJSON_AddBoolToObject(root, "left_muted", (mask & 1U) != 0U);
  cJSON_AddBoolToObject(root, "right_muted", (mask & 2U) != 0U);
}

static esp_err_t output_mute_post_handler(httpd_req_t *req) {
  char body[128];
  if (web_recv_json(req, body, sizeof(body)) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid mute body");
    return ESP_ERR_INVALID_ARG;
  }
  cJSON *root = cJSON_Parse(body);
  const cJSON *channel = cJSON_GetObjectItemCaseSensitive(root, "channel");
  const cJSON *muted = cJSON_GetObjectItemCaseSensitive(root, "muted");
  const bool valid = cJSON_IsObject(root) && cJSON_IsString(channel) &&
      cJSON_IsBool(muted) &&
      (strcmp(channel->valuestring, "left") == 0 ||
       strcmp(channel->valuestring, "right") == 0);
  if (!valid) {
    cJSON_Delete(root);
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid mute settings");
    return ESP_ERR_INVALID_ARG;
  }
  const uint32_t ch = strcmp(channel->valuestring, "left") == 0 ? 0U : 1U;
  const bool mute = cJSON_IsTrue(muted);
  cJSON_Delete(root);
  root = cJSON_CreateObject();
  if (!root) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    return ESP_ERR_NO_MEM;
  }
  audio_receiver_set_output_muted(ch, mute);
  cJSON_AddBoolToObject(root, "success", true);
  output_mute_to_json(root);
  web_send_json(req, root);
  return ESP_OK;
}

/* ---- Custom DSP chain (components/audio_dsp) ---- */

static int jnum(const cJSON *o, const char *k, float *out) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  if (!v) return -1;
  if (!cJSON_IsNumber(v)) return 1;
  *out = (float)v->valuedouble;
  return 0;
}

static int jbool(const cJSON *o, const char *k, bool *out) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  if (!v) return -1;
  if (!cJSON_IsBool(v)) return 1;
  *out = cJSON_IsTrue(v);
  return 0;
}

static void comp_to_json(cJSON *parent, const char *name,
                         const audio_dsp_comp_t *c) {
  cJSON *o = cJSON_AddObjectToObject(parent, name);
  if (!o) return;
  cJSON_AddNumberToObject(o, "threshold_db", c->threshold_db);
  cJSON_AddNumberToObject(o, "ratio", c->ratio);
  cJSON_AddNumberToObject(o, "attack_ms", c->attack_ms);
  cJSON_AddNumberToObject(o, "release_ms", c->release_ms);
  cJSON_AddNumberToObject(o, "knee_db", c->knee_db);
}

static void dsp_params_to_json(const audio_dsp_params_t *p, cJSON *r) {
  cJSON_AddBoolToObject(r, "enabled", p->enabled);
  cJSON_AddBoolToObject(r, "mute", p->mute);
  cJSON_AddNumberToObject(r, "master_gain_db", p->master_gain_db);

  cJSON_AddNumberToObject(r, "preamp_db", p->preamp_db);
  cJSON_AddBoolToObject(r, "dc_blocker", p->dc_blocker);

  cJSON_AddBoolToObject(r, "vb_enabled", p->vb_enabled);
  cJSON_AddNumberToObject(r, "vb_mix_db", p->vb_mix_db);
  cJSON_AddNumberToObject(r, "vb_freq_low_hz", p->vb_freq_low_hz);
  cJSON_AddNumberToObject(r, "vb_freq_high_hz", p->vb_freq_high_hz);
  cJSON_AddNumberToObject(r, "vb_drive", p->vb_drive);
  cJSON_AddNumberToObject(r, "vb_bias", p->vb_bias);

  cJSON_AddBoolToObject(r, "subsonic_enabled", p->subsonic_enabled);
  cJSON_AddNumberToObject(r, "subsonic_hz", p->subsonic_hz);
  cJSON_AddNumberToObject(r, "subsonic_slope_db", p->subsonic_slope_db);

  cJSON_AddBoolToObject(r, "transient_enabled", p->transient_enabled);
  cJSON_AddNumberToObject(r, "transient_amount_db", p->transient_amount_db);
  cJSON_AddNumberToObject(r, "transient_crossover_hz", p->transient_crossover_hz);

  cJSON_AddBoolToObject(r, "dyn_bass_enabled", p->dyn_bass_enabled);
  cJSON_AddNumberToObject(r, "dyn_bass_max_db", p->dyn_bass_max_db);
  cJSON_AddNumberToObject(r, "dyn_bass_freq_hz", p->dyn_bass_freq_hz);

  cJSON_AddBoolToObject(r, "warmth_enabled", p->warmth_enabled);
  cJSON_AddNumberToObject(r, "warmth_amount", p->warmth_amount);
  cJSON_AddBoolToObject(r, "exciter_enabled", p->exciter_enabled);
  cJSON_AddNumberToObject(r, "exciter_mix", p->exciter_mix);
  cJSON_AddNumberToObject(r, "exciter_hz", p->exciter_hz);

  cJSON_AddBoolToObject(r, "sub_enabled", p->sub_enabled);
  cJSON_AddNumberToObject(r, "sub_mix_db", p->sub_mix_db);
  cJSON_AddNumberToObject(r, "sub_freq_low_hz", p->sub_freq_low_hz);
  cJSON_AddNumberToObject(r, "sub_freq_high_hz", p->sub_freq_high_hz);

  cJSON_AddStringToObject(r, "stereo_mode",
                          p->stereo_mode == AUDIO_DSP_MONO ? "mono" : "stereo");
  cJSON_AddNumberToObject(r, "width", p->width);
  cJSON_AddBoolToObject(r, "ambience_enabled", p->ambience_enabled);
  cJSON_AddNumberToObject(r, "ambience_mix", p->ambience_mix);

  cJSON_AddBoolToObject(r, "xtc_enabled", p->xtc_enabled);
  cJSON_AddNumberToObject(r, "xtc_delay_us", p->xtc_delay_us);
  cJSON_AddNumberToObject(r, "xtc_gain", p->xtc_gain);
  cJSON_AddNumberToObject(r, "xtc_hp_hz", p->xtc_hp_hz);

  cJSON_AddBoolToObject(r, "allpass_enabled", p->allpass_enabled);
  cJSON *apf = cJSON_AddArrayToObject(r, "allpass_freq_hz");
  cJSON *apq = cJSON_AddArrayToObject(r, "allpass_q");
  for (int i = 0; apf && apq && i < AUDIO_DSP_ALLPASS_BANDS; ++i) {
    cJSON_AddItemToArray(apf, cJSON_CreateNumber(p->allpass_freq_hz[i]));
    cJSON_AddItemToArray(apq, cJSON_CreateNumber(p->allpass_q[i]));
  }

  cJSON_AddBoolToObject(r, "drc_enabled", p->drc_enabled);
  cJSON_AddNumberToObject(r, "drc_crossover_hz", p->drc_crossover_hz);
  cJSON_AddNumberToObject(r, "drc_crossover_high_hz", p->drc_crossover_high_hz);
  comp_to_json(r, "drc_low", &p->drc_low);
  comp_to_json(r, "drc_mid", &p->drc_mid);
  comp_to_json(r, "drc_high", &p->drc_high);

  cJSON_AddBoolToObject(r, "agc_enabled", p->agc_enabled);
  cJSON_AddNumberToObject(r, "agc_target_db", p->agc_target_db);
  cJSON_AddNumberToObject(r, "agc_max_boost_db", p->agc_max_boost_db);
  cJSON_AddNumberToObject(r, "agc_max_cut_db", p->agc_max_cut_db);

  cJSON_AddBoolToObject(r, "limiter_enabled", p->limiter_enabled);
  cJSON_AddNumberToObject(r, "limiter_ceiling_db", p->limiter_ceiling_db);
  cJSON_AddNumberToObject(r, "limiter_release_ms", p->limiter_release_ms);
  cJSON_AddNumberToObject(r, "soft_mute_db", p->soft_mute_db);

  cJSON_AddBoolToObject(r, "vocal_rem_enabled", p->vocal_rem_enabled);
  cJSON_AddNumberToObject(r, "vocal_rem_amount", p->vocal_rem_amount);
  cJSON_AddNumberToObject(r, "vocal_rem_low_hz", p->vocal_rem_low_hz);
  cJSON_AddNumberToObject(r, "vocal_rem_high_hz", p->vocal_rem_high_hz);

  cJSON_AddBoolToObject(r, "deesser_enabled", p->deesser_enabled);
  cJSON_AddNumberToObject(r, "deesser_freq_hz", p->deesser_freq_hz);
  cJSON_AddNumberToObject(r, "deesser_threshold_db", p->deesser_threshold_db);
  cJSON_AddNumberToObject(r, "deesser_ratio", p->deesser_ratio);

  cJSON_AddBoolToObject(r, "softclip_enabled", p->softclip_enabled);
  cJSON_AddNumberToObject(r, "softclip_threshold_db", p->softclip_threshold_db);
  cJSON_AddNumberToObject(r, "softclip_knee", p->softclip_knee);

  cJSON_AddBoolToObject(r, "fir_enabled", p->fir_enabled);
}

static bool comp_from_json(const cJSON *parent, const char *name,
                           audio_dsp_comp_t *c) {
  const cJSON *o = cJSON_GetObjectItemCaseSensitive(parent, name);
  if (!o) return true;
  if (!cJSON_IsObject(o)) return false;
  float v;
  if (jnum(o, "threshold_db", &v) == 0) c->threshold_db = v;
  if (jnum(o, "ratio", &v) == 0) c->ratio = v;
  if (jnum(o, "attack_ms", &v) == 0) c->attack_ms = v;
  if (jnum(o, "release_ms", &v) == 0) c->release_ms = v;
  if (jnum(o, "knee_db", &v) == 0) c->knee_db = v;
  return true;
}

/* Applies the fields present in *j on top of *p. Missing fields are left
 * alone so the page can send one control at a time. */
static bool dsp_params_from_json(cJSON *j, audio_dsp_params_t *p) {
  bool ok = true;
  float f = 0.0f;
  bool b = false;

#define NUM(k, field)                                   \
  do {                                                  \
    const int r = jnum(j, k, &f);                       \
    if (r == 1) ok = false;                             \
    else if (r == 0) p->field = f;                      \
  } while (0)
#define BOOL(k, field)                                  \
  do {                                                  \
    const int r = jbool(j, k, &b);                      \
    if (r == 1) ok = false;                             \
    else if (r == 0) p->field = b;                      \
  } while (0)

  BOOL("enabled", enabled);
  BOOL("mute", mute);
  NUM("master_gain_db", master_gain_db);
  NUM("preamp_db", preamp_db);
  BOOL("dc_blocker", dc_blocker);

  BOOL("vb_enabled", vb_enabled);
  NUM("vb_mix_db", vb_mix_db);
  NUM("vb_freq_low_hz", vb_freq_low_hz);
  NUM("vb_freq_high_hz", vb_freq_high_hz);
  NUM("vb_drive", vb_drive);
  NUM("vb_bias", vb_bias);

  BOOL("subsonic_enabled", subsonic_enabled);
  NUM("subsonic_hz", subsonic_hz);
  {
    const cJSON *slope = cJSON_GetObjectItemCaseSensitive(j, "subsonic_slope_db");
    if (slope) {
      if (cJSON_IsNumber(slope)) p->subsonic_slope_db = (uint8_t)slope->valuedouble;
      else if (cJSON_IsString(slope)) p->subsonic_slope_db = (uint8_t)atoi(slope->valuestring);
      else ok = false;
    }
  }

  BOOL("transient_enabled", transient_enabled);
  NUM("transient_amount_db", transient_amount_db);
  NUM("transient_crossover_hz", transient_crossover_hz);

  BOOL("dyn_bass_enabled", dyn_bass_enabled);
  NUM("dyn_bass_max_db", dyn_bass_max_db);
  NUM("dyn_bass_freq_hz", dyn_bass_freq_hz);

  BOOL("warmth_enabled", warmth_enabled);
  NUM("warmth_amount", warmth_amount);
  BOOL("exciter_enabled", exciter_enabled);
  NUM("exciter_mix", exciter_mix);
  NUM("exciter_hz", exciter_hz);

  BOOL("sub_enabled", sub_enabled);
  NUM("sub_mix_db", sub_mix_db);
  NUM("sub_freq_low_hz", sub_freq_low_hz);
  NUM("sub_freq_high_hz", sub_freq_high_hz);

  const cJSON *mode = cJSON_GetObjectItemCaseSensitive(j, "stereo_mode");
  if (mode) {
    if (cJSON_IsString(mode)) {
      if (strcmp(mode->valuestring, "mono") == 0) p->stereo_mode = AUDIO_DSP_MONO;
      else if (strcmp(mode->valuestring, "stereo") == 0) p->stereo_mode = AUDIO_DSP_STEREO;
      else ok = false;
    } else if (cJSON_IsNumber(mode)) {
      p->stereo_mode = mode->valuedouble == 0.0 ? AUDIO_DSP_STEREO : AUDIO_DSP_MONO;
    } else {
      ok = false;
    }
  }
  NUM("width", width);
  BOOL("ambience_enabled", ambience_enabled);
  NUM("ambience_mix", ambience_mix);

  BOOL("xtc_enabled", xtc_enabled);
  NUM("xtc_delay_us", xtc_delay_us);
  NUM("xtc_gain", xtc_gain);
  NUM("xtc_hp_hz", xtc_hp_hz);

  BOOL("allpass_enabled", allpass_enabled);
  const cJSON *apf = cJSON_GetObjectItemCaseSensitive(j, "allpass_freq_hz");
  if (apf) {
    if (!cJSON_IsArray(apf)) ok = false;
    else {
      int i = 0;
      const cJSON *v = NULL;
      cJSON_ArrayForEach(v, apf) {
        if (i >= AUDIO_DSP_ALLPASS_BANDS) break;
        if (!cJSON_IsNumber(v)) { ok = false; break; }
        p->allpass_freq_hz[i++] = (float)v->valuedouble;
      }
    }
  }
  const cJSON *apq = cJSON_GetObjectItemCaseSensitive(j, "allpass_q");
  if (apq) {
    if (!cJSON_IsArray(apq)) ok = false;
    else {
      int i = 0;
      const cJSON *v = NULL;
      cJSON_ArrayForEach(v, apq) {
        if (i >= AUDIO_DSP_ALLPASS_BANDS) break;
        if (!cJSON_IsNumber(v)) { ok = false; break; }
        p->allpass_q[i++] = (float)v->valuedouble;
      }
    }
  }

  BOOL("drc_enabled", drc_enabled);
  NUM("drc_crossover_hz", drc_crossover_hz);
  NUM("drc_crossover_high_hz", drc_crossover_high_hz);
  if (!comp_from_json(j, "drc_low", &p->drc_low)) ok = false;
  if (!comp_from_json(j, "drc_mid", &p->drc_mid)) ok = false;
  if (!comp_from_json(j, "drc_high", &p->drc_high)) ok = false;

  BOOL("agc_enabled", agc_enabled);
  NUM("agc_target_db", agc_target_db);
  NUM("agc_max_boost_db", agc_max_boost_db);
  NUM("agc_max_cut_db", agc_max_cut_db);

  BOOL("limiter_enabled", limiter_enabled);
  NUM("limiter_ceiling_db", limiter_ceiling_db);
  NUM("limiter_release_ms", limiter_release_ms);
  NUM("soft_mute_db", soft_mute_db);

  BOOL("vocal_rem_enabled", vocal_rem_enabled);
  NUM("vocal_rem_amount", vocal_rem_amount);
  NUM("vocal_rem_low_hz", vocal_rem_low_hz);
  NUM("vocal_rem_high_hz", vocal_rem_high_hz);

  BOOL("deesser_enabled", deesser_enabled);
  NUM("deesser_freq_hz", deesser_freq_hz);
  NUM("deesser_threshold_db", deesser_threshold_db);
  NUM("deesser_ratio", deesser_ratio);

  BOOL("softclip_enabled", softclip_enabled);
  NUM("softclip_threshold_db", softclip_threshold_db);
  NUM("softclip_knee", softclip_knee);

  BOOL("fir_enabled", fir_enabled);
#undef NUM
#undef BOOL
  return ok;
}

static esp_err_t dsp_get_handler(httpd_req_t *req) {
  audio_dsp_params_t p;
  audio_dsp_get_params(&p);
  cJSON *root = cJSON_CreateObject();
  if (!root) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  }
  cJSON_AddBoolToObject(root, "success", true);
  cJSON_AddStringToObject(root, "version", audio_dsp_version());
  cJSON *presets = cJSON_AddArrayToObject(root, "presets");
  for (int i = 0; presets && i < AUDIO_DSP_PRESETS; ++i) {
    cJSON_AddItemToArray(presets, cJSON_CreateString(audio_dsp_preset_name(i)));
  }
  dsp_params_to_json(&p, root);
  cJSON_AddNumberToObject(root, "fir_taps", (double)audio_dsp_fir_taps());
  web_send_json(req, root);
  return ESP_OK;
}

static esp_err_t dsp_post_handler(httpd_req_t *req) {
  if (req->content_len <= 0 || req->content_len > 8192) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid DSP body");
    return ESP_FAIL;
  }
  char *body = malloc((size_t)req->content_len + 1U);
  if (!body) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  }
  if (web_recv_json(req, body, (size_t)req->content_len + 1U) != ESP_OK) {
    free(body);
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid DSP body");
    return ESP_FAIL;
  }
  cJSON *root = cJSON_Parse(body);
  free(body);
  if (!cJSON_IsObject(root)) {
    if (root) cJSON_Delete(root);
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }
  audio_dsp_params_t p;
  audio_dsp_get_params(&p);
  const bool types_ok = dsp_params_from_json(root, &p);
  cJSON_Delete(root);
  if (!types_ok) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid DSP field");
    return ESP_FAIL;
  }
  const esp_err_t err = audio_dsp_set_params(&p);
  if (err != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "DSP value out of range");
    return ESP_FAIL;
  }
  cJSON *resp = cJSON_CreateObject();
  cJSON_AddBoolToObject(resp, "success", true);
  web_send_json(req, resp);
  return ESP_OK;
}

static esp_err_t dsp_preset_post_handler(httpd_req_t *req) {
  char body[128];
  if (web_recv_json(req, body, sizeof(body)) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
    return ESP_FAIL;
  }
  cJSON *root = cJSON_Parse(body);
  const cJSON *preset = cJSON_GetObjectItemCaseSensitive(root, "preset");
  const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
  int index = -1;
  if (cJSON_IsNumber(preset)) {
    index = (int)preset->valuedouble;
  } else if (cJSON_IsString(name)) {
    for (int i = 0; i < AUDIO_DSP_PRESETS; ++i) {
      if (strcasecmp(name->valuestring, audio_dsp_preset_name(i)) == 0) index = i;
    }
  }
  cJSON_Delete(root);
  if (index < 0 || index >= AUDIO_DSP_PRESETS ||
      audio_dsp_apply_preset(index) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unknown preset");
    return ESP_FAIL;
  }
  cJSON *resp = cJSON_CreateObject();
  cJSON_AddBoolToObject(resp, "success", true);
  cJSON_AddStringToObject(resp, "preset", audio_dsp_preset_name(index));
  web_send_json(req, resp);
  return ESP_OK;
}

static esp_err_t dsp_stats_get_handler(httpd_req_t *req) {
  audio_dsp_stats_t s;
  audio_dsp_get_stats(&s);
  cJSON *root = cJSON_CreateObject();
  if (!root) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  }
  cJSON_AddBoolToObject(root, "success", true);
  cJSON_AddBoolToObject(root, "running", s.running);
  cJSON_AddNumberToObject(root, "block_ms", s.block_ms);
  cJSON_AddNumberToObject(root, "cpu_us", s.cpu_us);
  cJSON_AddNumberToObject(root, "cpu_pct", s.cpu_pct);
  cJSON_AddNumberToObject(root, "in_db", s.in_db);
  cJSON_AddNumberToObject(root, "in_l_db", s.in_l_db);
  cJSON_AddNumberToObject(root, "in_r_db", s.in_r_db);
  cJSON_AddNumberToObject(root, "out_db", s.out_db);
  cJSON_AddNumberToObject(root, "rms_l_db", s.rms_l_db);
  cJSON_AddNumberToObject(root, "rms_r_db", s.rms_r_db);
  cJSON_AddNumberToObject(root, "limiter_gr_db", s.limiter_gr_db);
  cJSON_AddNumberToObject(root, "drc_gr_db", s.drc_gr_db);
  cJSON_AddNumberToObject(root, "agc_gain_db", s.agc_gain_db);
  cJSON_AddNumberToObject(root, "deesser_gr_db", s.deesser_gr_db);
  cJSON_AddNumberToObject(root, "lufs_momentary", roundf(s.lufs_momentary * 10.0f) / 10.0f);
  cJSON_AddNumberToObject(root, "lufs_short", roundf(s.lufs_short * 10.0f) / 10.0f);
  web_send_json(req, root);
  return ESP_OK;
}

/* ---- Full DSP text format: REW filters + # @key=value directives ---- */

static const char *ci_find(const char *hay, const char *needle) {
  if (!hay || !needle) return NULL;
  const size_t n = strlen(needle);
  for (; *hay; ++hay) {
    if (strncasecmp(hay, needle, n) == 0) return hay;
  }
  return NULL;
}

static bool text_bool(const char *s) {
  while (*s && isspace((unsigned char)*s)) ++s;
  return *s == '1' || *s == 't' || *s == 'T' || *s == 'y' || *s == 'Y' ||
         strncasecmp(s, "on", 2) == 0 || strncasecmp(s, "true", 4) == 0;
}

static bool parse_rew_filter_line(const char *line,
                                  audio_eq_filter_config_t *out) {
  const char *p = strchr(line, ':');
  if (!p) return false;
  ++p;
  while (isspace((unsigned char)*p)) ++p;
  bool on;
  if (strncasecmp(p, "ON", 2) == 0) { on = true; p += 2; }
  else if (strncasecmp(p, "OFF", 3) == 0) { on = false; p += 3; }
  else return false;
  while (isspace((unsigned char)*p)) ++p;
  char type[12] = {0};
  int ti = 0;
  while (*p && !isspace((unsigned char)*p) && ti < 11) type[ti++] = *p++;
  if (strcasecmp(type, "None") == 0) {
    memset(out, 0, sizeof(*out));
    out->enabled = 0;
    return true;
  }
  audio_eq_filter_type_t t;
  if (strcasecmp(type, "PK") == 0 || strcasecmp(type, "PEQ") == 0) t = AUDIO_EQ_FILTER_PK_REW;
  else if (strcasecmp(type, "LS") == 0 || strcasecmp(type, "LSC") == 0) t = AUDIO_EQ_FILTER_LS;
  else if (strcasecmp(type, "HS") == 0 || strcasecmp(type, "HSC") == 0) t = AUDIO_EQ_FILTER_HS;
  else if (strcasecmp(type, "LP") == 0 || strcasecmp(type, "LPQ") == 0) t = AUDIO_EQ_FILTER_LP;
  else if (strcasecmp(type, "HP") == 0 || strcasecmp(type, "HPQ") == 0) t = AUDIO_EQ_FILTER_HP;
  else if (strcasecmp(type, "BP") == 0) t = AUDIO_EQ_FILTER_BP;
  else if (strcasecmp(type, "NOTCH") == 0 || strcasecmp(type, "NO") == 0) t = AUDIO_EQ_FILTER_NOTCH;
  else return false;

  float f = 0.0f, g = 0.0f, q = 0.7071f;
  const char *m = ci_find(p, "Fc");
  if (!m) return false;
  m += 2;
  char *end = NULL;
  f = strtof(m, &end);
  if (end == m) return false;
  m = end;
  while (*m && isalpha((unsigned char)*m)) ++m;
  m = ci_find(m, "Gain");
  if (m) {
    m += 4;
    g = strtof(m, &end);
    if (end != m) m = end;
    while (*m && isalpha((unsigned char)*m)) ++m;
  }
  m = ci_find(m ? m : end, "Q");
  if (m) {
    m += 1;
    q = strtof(m, &end);
  }
  if (!(f >= 10.0f && f <= 20000.0f) || !(g >= -24.0f && g <= 24.0f) ||
      !(q >= 0.05f && q <= 50.0f)) return false;
  memset(out, 0, sizeof(*out));
  out->enabled = on ? 1U : 0U;
  out->type = (uint8_t)t;
  out->frequency_hz = f;
  out->gain_db = g;
  out->q = q;
  return true;
}

static const char *dsp_alias(const char *k) {
  if (strcmp(k, "master_gain") == 0) return "master_gain_db";
  if (strcmp(k, "preamp") == 0) return "preamp_db";
  if (strcmp(k, "trans_enabled") == 0) return "transient_enabled";
  if (strcmp(k, "trans_amount_db") == 0) return "transient_amount_db";
  if (strcmp(k, "trans_crossover_hz") == 0) return "transient_crossover_hz";
  if (strcmp(k, "subharm_enabled") == 0) return "sub_enabled";
  if (strcmp(k, "subharm_mix_db") == 0) return "sub_mix_db";
  if (strcmp(k, "subharm_freq_low_hz") == 0) return "sub_freq_low_hz";
  if (strcmp(k, "subharm_freq_high_hz") == 0) return "sub_freq_high_hz";
  if (strcmp(k, "autolevel_enabled") == 0) return "agc_enabled";
  if (strcmp(k, "autolevel_target_db") == 0) return "agc_target_db";
  if (strcmp(k, "autolevel_max_boost_db") == 0) return "agc_max_boost_db";
  if (strcmp(k, "autolevel_max_cut_db") == 0) return "agc_max_cut_db";
  if (strcmp(k, "fir_on") == 0) return "fir_enabled";
  return k;
}

static void add_directive_json(cJSON *j, const char *key, const char *val) {
  const char *k = dsp_alias(key);
  if (strcmp(k, "stereo_mode") == 0) {
    cJSON_AddStringToObject(j, k, val);
    return;
  }
  const size_t n = strlen(k);
  const bool is_bool = (n > 8 && strcmp(k + n - 8, "_enabled") == 0) ||
                       strcmp(k, "enabled") == 0 || strcmp(k, "mute") == 0 ||
                       strcmp(k, "dc_blocker") == 0 ||
                       strcmp(k, "fir_enabled") == 0;
  if (is_bool) {
    cJSON_AddBoolToObject(j, k, text_bool(val));
  } else {
    cJSON_AddNumberToObject(j, k, strtod(val, NULL));
  }
}

static esp_err_t dsp_import_post_handler(httpd_req_t *req) {
  if (req->content_len <= 0 || req->content_len > 32768) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid DSP text");
    return ESP_FAIL;
  }
  const size_t len = (size_t)req->content_len;
  char *body = malloc(len + 1U);
  if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  int received = 0;
  while (received < (int)len) {
    const int r = httpd_req_recv(req, (char *)body + received, len - (size_t)received);
    if (r <= 0) { free(body); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid DSP text"); return ESP_FAIL; }
    received += r;
  }
  body[len] = '\0';

  audio_dsp_params_t p;
  audio_dsp_get_params(&p);
  audio_eq_config_t cfg;
  audio_eq_get_active_config(&cfg);
  if (cfg.version != AUDIO_EQ_CONFIG_VERSION) audio_eq_default_config(&cfg);
  audio_loudness_status_t ls;
  audio_loudness_get_status(&ls);

  cJSON *j = cJSON_CreateObject();
  audio_eq_filter_config_t filters[AUDIO_EQ_MAX_FILTERS_PER_CHANNEL];
  int nf = 0;
  bool filters_seen = false, bad = false;
  bool eq_touched = false, eq_enabled_set = false;
  bool shared_preamp_set = false;
  bool loud_enabled = ls.enabled, loud_touched = false;
  int32_t loud_ref = ls.reference_db;

  char *save = NULL;
  for (char *line = strtok_r(body, "\r\n", &save); line && !bad;
       line = strtok_r(NULL, "\r\n", &save)) {
    while (isspace((unsigned char)*line)) ++line;
    if (!*line) continue;
    if (strncasecmp(line, "Filter", 6) == 0 && isspace((unsigned char)line[6])) {
      /* REW exports a header line "Filter Settings file" (no colon) and
       * similar text; those are not filter definitions and must be ignored,
       * not treated as a parse error. */
      if (!strchr(line, ':')) continue;
      audio_eq_filter_config_t f;
      if (!parse_rew_filter_line(line, &f)) { bad = true; break; }
      filters_seen = true;
      if (f.enabled) {
        if (nf >= (int)AUDIO_EQ_MAX_FILTERS_PER_CHANNEL) { bad = true; break; }
        filters[nf++] = f;
      }
      continue;
    }
    const char *p2 = line;
    if (*p2 == '#') { ++p2; while (isspace((unsigned char)*p2)) ++p2; }
    if (*p2 != '@') continue;
    ++p2;
    const char *eqs = strchr(p2, '=');
    if (!eqs) continue;
    char key[64];
    size_t kl = (size_t)(eqs - p2);
    if (kl >= sizeof(key)) continue;
    memcpy(key, p2, kl);
    key[kl] = '\0';
    while (kl > 0 && isspace((unsigned char)key[kl - 1])) key[--kl] = '\0';
    for (size_t i = 0; i < kl; ++i) key[i] = (char)tolower((unsigned char)key[i]);
    const char *val = eqs + 1;
    while (isspace((unsigned char)*val)) ++val;
    char vbuf[64];
    size_t vl = 0;
    while (*val && !isspace((unsigned char)*val) && vl < sizeof(vbuf) - 1) vbuf[vl++] = *val++;
    vbuf[vl] = '\0';

    if (strcmp(key, "eq_enabled") == 0) {
      cfg.enabled = text_bool(vbuf) ? 1U : 0U;
      eq_touched = true; eq_enabled_set = true;
    } else if (strcmp(key, "eq_channel_mode") == 0) {
      audio_eq_channel_mode_t m;
      if (!audio_eq_channel_mode_from_name(vbuf, &m)) bad = true;
      else { cfg.channel_mode = (uint8_t)m; eq_touched = true; }
    } else if (strcmp(key, "eq_preamp_l") == 0 || strcmp(key, "eq_preamp_r") == 0 ||
               strcmp(key, "eq_preamp_shared") == 0 || strcmp(key, "eq_preamp") == 0) {
      const float v = strtof(vbuf, NULL);
      if (strcmp(key, "eq_preamp_l") == 0) {
        cfg.left_preamp_db = v;
        if (!shared_preamp_set) cfg.shared_preamp_db = v;
      } else if (strcmp(key, "eq_preamp_r") == 0) cfg.right_preamp_db = v;
      else { cfg.shared_preamp_db = v; shared_preamp_set = true; }
      eq_touched = true;
    } else if (strcmp(key, "biamp_on") == 0 || strcmp(key, "biamp_enabled") == 0 ||
               strcmp(key, "biamp_output_mode") == 0) {
      if (strcmp(key, "biamp_output_mode") == 0) {
        audio_eq_output_mode_t m;
        if (!audio_eq_output_mode_from_name(vbuf, &m)) bad = true;
        else { cfg.output_mode = (uint8_t)m; eq_touched = true; }
      } else {
        cfg.output_mode = text_bool(vbuf) ? AUDIO_EQ_OUTPUT_BIAMP : AUDIO_EQ_OUTPUT_MONO;
        eq_touched = true;
      }
    } else if (strcmp(key, "biamp_tweeter") == 0) {
      if (strcasecmp(vbuf, "right") == 0) cfg.tweeter_output = 1U;
      else if (strcasecmp(vbuf, "left") == 0) cfg.tweeter_output = 0U;
      else bad = true;
      eq_touched = true;
    } else if (strcmp(key, "biamp_crossover_hz") == 0 || strcmp(key, "biamp_xover_hz") == 0) {
      cfg.xover_hz = strtof(vbuf, NULL); eq_touched = true;
    } else if (strcmp(key, "biamp_slope_db") == 0 || strcmp(key, "biamp_slope") == 0) {
      const int v = atoi(vbuf);
      if (v != 12 && v != 24 && v != 48) bad = true;
      else { cfg.xover_slope_db = (uint8_t)v; eq_touched = true; }
    } else if (strcmp(key, "biamp_left_delay_ms") == 0) {
      cfg.left_delay_ms = strtof(vbuf, NULL); eq_touched = true;
    } else if (strcmp(key, "biamp_right_delay_ms") == 0) {
      cfg.right_delay_ms = strtof(vbuf, NULL); eq_touched = true;
    } else if (strcmp(key, "biamp_left_invert") == 0) {
      if (text_bool(vbuf)) cfg.invert_mask |= 1U; else cfg.invert_mask &= (uint8_t)~1U;
      eq_touched = true;
    } else if (strcmp(key, "biamp_right_invert") == 0) {
      if (text_bool(vbuf)) cfg.invert_mask |= 2U; else cfg.invert_mask &= (uint8_t)~2U;
      eq_touched = true;
    } else if (strcmp(key, "loudness_enabled") == 0) {
      loud_enabled = text_bool(vbuf); loud_touched = true;
    } else if (strcmp(key, "loudness_reference_db") == 0 ||
               strcmp(key, "loudness_ref_db") == 0 ||
               strcmp(key, "loudness_reference") == 0) {
      loud_ref = (int32_t)lroundf(strtof(vbuf, NULL)); loud_touched = true;
    } else if (strcmp(key, "allpass_freq_hz") == 0 || strcmp(key, "allpass_q") == 0) {
      float a, b;
      if (sscanf(vbuf, "%f,%f", &a, &b) == 2) {
        if (strcmp(key, "allpass_freq_hz") == 0) {
          p.allpass_freq_hz[0] = a; p.allpass_freq_hz[1] = b;
        } else {
          p.allpass_q[0] = a; p.allpass_q[1] = b;
        }
      } else bad = true;
    } else if (strncmp(key, "drc_low_", 8) == 0 || strncmp(key, "drc_mid_", 8) == 0 ||
               strncmp(key, "drc_high_", 9) == 0) {
      const bool low = strncmp(key, "drc_low_", 8) == 0;
      const bool mid = strncmp(key, "drc_mid_", 8) == 0;
      const char *sub = mid ? key + 8 : (low ? key + 8 : key + 9);
      audio_dsp_comp_t *c = low ? &p.drc_low : (mid ? &p.drc_mid : &p.drc_high);
      const float v = strtof(vbuf, NULL);
      if (strcmp(sub, "threshold_db") == 0) c->threshold_db = v;
      else if (strcmp(sub, "ratio") == 0) c->ratio = v;
      else if (strcmp(sub, "attack_ms") == 0) c->attack_ms = v;
      else if (strcmp(sub, "release_ms") == 0) c->release_ms = v;
      else if (strcmp(sub, "knee_db") == 0) c->knee_db = v;
      else bad = true;
    } else if (key[0] != '\0') {
      add_directive_json(j, key, vbuf);
    }
  }
  free(body);

  if (!bad && loud_touched &&
      (loud_ref < 0 || loud_ref > AUDIO_LOUDNESS_REF_MAX_DB)) bad = true;
  if (!bad && filters_seen) {
    audio_eq_output_config_t *outs[3] = {&cfg.left, &cfg.right, &cfg.shared};
    for (int o = 0; o < 3; ++o) {
      memset(outs[o]->filters, 0, sizeof(outs[o]->filters));
      outs[o]->filter_count = (uint8_t)nf;
      for (int i = 0; i < nf; ++i) outs[o]->filters[i] = filters[i];
    }
    cfg.legacy_output_eq = 0U;
    eq_touched = true;
    if (!eq_enabled_set) cfg.enabled = 1U;
  }
  if (!bad && cJSON_GetArraySize(j) > 0 && !dsp_params_from_json(j, &p)) bad = true;
  if (bad) {
    cJSON_Delete(j);
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid DSP text or value out of range");
    return ESP_FAIL;
  }
  /* Validate the EQ part before touching the DSP chain, so a bad EQ value
   * never leaves the file half applied. */
  if (eq_touched && !audio_eq_validate_config(&cfg)) {
    cJSON_Delete(j);
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "EQ value out of range");
    return ESP_FAIL;
  }
  bool preview = false;
  char qbuf[40];
  if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
    char pv[10];
    if (httpd_query_key_value(qbuf, "preview", pv, sizeof(pv)) == ESP_OK &&
        (strcmp(pv, "1") == 0 || strcasecmp(pv, "true") == 0)) preview = true;
  }
  if (preview) {
    cJSON *resp = cJSON_CreateObject();
    if (!resp) { cJSON_Delete(j); return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory"); }
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddBoolToObject(resp, "preview", true);
    cJSON_AddNumberToObject(resp, "filters", nf);
    cJSON_AddBoolToObject(resp, "eq_change", eq_touched);
    cJSON_AddBoolToObject(resp, "loudness_change", loud_touched);
    cJSON *fl = cJSON_CreateArray();
    for (int i = 0; i < nf; ++i) {
      cJSON *fo = cJSON_CreateObject();
      cJSON_AddNumberToObject(fo, "index", i + 1);
      static const char *tnames[AUDIO_EQ_FILTER_COUNT] = {"PK", "LP", "HP", "BP", "NOTCH", "LS", "HS", "PK_REW"};
      const uint8_t ft = filters[i].type;
      cJSON_AddStringToObject(fo, "type", ft < AUDIO_EQ_FILTER_COUNT ? tnames[ft] : "PK");
      cJSON_AddNumberToObject(fo, "freq_hz", filters[i].frequency_hz);
      cJSON_AddNumberToObject(fo, "gain_db", filters[i].gain_db);
      cJSON_AddNumberToObject(fo, "q", filters[i].q);
      cJSON_AddItemToArray(fl, fo);
    }
    cJSON_AddItemToObject(resp, "filter_list", fl);
    cJSON *dl = cJSON_CreateArray();
    for (cJSON *it = j ? j->child : NULL; it; it = it->next) {
      if (!it->string) continue;
      cJSON *entry = cJSON_CreateObject();
      cJSON_AddStringToObject(entry, "key", it->string);
      if (cJSON_IsString(it)) cJSON_AddStringToObject(entry, "value", it->valuestring);
      else if (cJSON_IsBool(it)) cJSON_AddStringToObject(entry, "value", cJSON_IsTrue(it) ? "1" : "0");
      else cJSON_AddNumberToObject(entry, "value", it->valuedouble);
      cJSON_AddItemToArray(dl, entry);
    }
    cJSON_AddItemToObject(resp, "directive_list", dl);
    cJSON_Delete(j);
    web_send_json(req, resp);
    return ESP_OK;
  }
  cJSON_Delete(j);
  esp_err_t err = audio_dsp_set_params(&p);
  if (err != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "DSP value out of range");
    return ESP_FAIL;
  }
  if (eq_touched) {
    err = audio_eq_apply_config(&cfg);
    if (err == ESP_OK) err = audio_eq_save_config(&cfg);
    if (err != ESP_OK) {
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
      return ESP_FAIL;
    }
  }
  if (loud_touched) (void)audio_loudness_set(loud_enabled, loud_ref, true);

  cJSON *resp = cJSON_CreateObject();
  cJSON_AddBoolToObject(resp, "success", true);
  cJSON_AddNumberToObject(resp, "filters", nf);
  web_send_json(req, resp);
  return ESP_OK;
}

static size_t app(char *buf, size_t cap, size_t off, const char *fmt, ...) {
  if (off >= cap) return off;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf + off, cap - off, fmt, ap);
  va_end(ap);
  if (n < 0) return off;
  if ((size_t)n >= cap - off) return cap - 1;
  return off + (size_t)n;
}

static const char *rew_type_name(uint8_t t) {
  switch (t) {
    case AUDIO_EQ_FILTER_LS: return "LS";
    case AUDIO_EQ_FILTER_HS: return "HS";
    case AUDIO_EQ_FILTER_LP: return "LP";
    case AUDIO_EQ_FILTER_HP: return "HP";
    case AUDIO_EQ_FILTER_BP: return "BP";
    case AUDIO_EQ_FILTER_NOTCH: return "NOTCH";
    default: return "PK";
  }
}

static esp_err_t dsp_export_get_handler(httpd_req_t *req) {
  audio_dsp_params_t p;
  audio_dsp_get_params(&p);
  audio_eq_config_t cfg;
  audio_eq_get_active_config(&cfg);
  audio_loudness_status_t ls;
  audio_loudness_get_status(&ls);
  const size_t cap = 16384;
  char *buf = malloc(cap);
  if (!buf) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  size_t o = 0;
  o = app(buf, cap, o, "Filter Settings file\n\nRoom EQ V5.31\nEqualiser: Generic\n");

  const bool shared_eq = !cfg.legacy_output_eq &&
      (cfg.output_mode == AUDIO_EQ_OUTPUT_BIAMP ||
       cfg.channel_mode != AUDIO_EQ_CHANNEL_STEREO);
  const audio_eq_output_config_t *eq = shared_eq ? &cfg.shared : &cfg.left;
  int n = 0;
  for (uint8_t i = 0; i < eq->filter_count; ++i) {
    const audio_eq_filter_config_t *f = &eq->filters[i];
    if (!f->enabled) continue;
    ++n;
    o = app(buf, cap, o, "Filter %d: ON %s Fc %.2f Hz Gain %.2f dB Q %.3f\n",
            n, rew_type_name(f->type), (double)f->frequency_hz,
            (double)f->gain_db, (double)f->q);
  }
  o = app(buf, cap, o, "\n# @master_gain_db=%.2f\n# @preamp_db=%.2f\n# @dc_blocker=%d\n",
          (double)p.master_gain_db, (double)p.preamp_db, p.dc_blocker ? 1 : 0);
  o = app(buf, cap, o, "# @eq_enabled=%d\n# @eq_channel_mode=%s\n",
          cfg.enabled ? 1 : 0,
          audio_eq_channel_mode_name((audio_eq_channel_mode_t)cfg.channel_mode));
  o = app(buf, cap, o, "# @eq_preamp_l=%.2f\n# @eq_preamp_r=%.2f\n# @eq_preamp_shared=%.2f\n",
          (double)cfg.left_preamp_db, (double)cfg.right_preamp_db,
          (double)cfg.shared_preamp_db);
  o = app(buf, cap, o, "# @biamp_on=%d\n# @biamp_tweeter=%s\n# @biamp_crossover_hz=%.1f\n# @biamp_slope_db=%u\n",
          cfg.output_mode == AUDIO_EQ_OUTPUT_BIAMP ? 1 : 0,
          cfg.tweeter_output ? "right" : "left", (double)cfg.xover_hz,
          (unsigned)cfg.xover_slope_db);
  o = app(buf, cap, o, "# @biamp_left_delay_ms=%.3f\n# @biamp_right_delay_ms=%.3f\n# @biamp_left_invert=%d\n# @biamp_right_invert=%d\n",
          (double)cfg.left_delay_ms, (double)cfg.right_delay_ms,
          (cfg.invert_mask & 1U) ? 1 : 0, (cfg.invert_mask & 2U) ? 1 : 0);
  o = app(buf, cap, o, "# @vocal_rem_enabled=%d\n# @vocal_rem_amount=%.3f\n# @vocal_rem_low_hz=%.1f\n# @vocal_rem_high_hz=%.1f\n",
          p.vocal_rem_enabled ? 1 : 0, (double)p.vocal_rem_amount,
          (double)p.vocal_rem_low_hz, (double)p.vocal_rem_high_hz);
  o = app(buf, cap, o, "# @vb_enabled=%d\n# @vb_mix_db=%.2f\n# @vb_freq_low_hz=%.1f\n# @vb_freq_high_hz=%.1f\n# @vb_drive=%.2f\n# @vb_bias=%.2f\n",
          p.vb_enabled ? 1 : 0, (double)p.vb_mix_db, (double)p.vb_freq_low_hz,
          (double)p.vb_freq_high_hz, (double)p.vb_drive, (double)p.vb_bias);
  o = app(buf, cap, o, "# @subsonic_enabled=%d\n# @subsonic_hz=%.1f\n# @subsonic_slope_db=%u\n",
          p.subsonic_enabled ? 1 : 0, (double)p.subsonic_hz,
          (unsigned)p.subsonic_slope_db);
  o = app(buf, cap, o, "# @dyn_bass_enabled=%d\n# @dyn_bass_max_db=%.2f\n# @dyn_bass_freq_hz=%.1f\n",
          p.dyn_bass_enabled ? 1 : 0, (double)p.dyn_bass_max_db,
          (double)p.dyn_bass_freq_hz);
  o = app(buf, cap, o, "# @trans_enabled=%d\n# @trans_amount_db=%.2f\n# @trans_crossover_hz=%.1f\n",
          p.transient_enabled ? 1 : 0, (double)p.transient_amount_db,
          (double)p.transient_crossover_hz);
  o = app(buf, cap, o, "# @warmth_enabled=%d\n# @warmth_amount=%.4f\n# @exciter_enabled=%d\n# @exciter_mix=%.4f\n# @exciter_hz=%.1f\n",
          p.warmth_enabled ? 1 : 0, (double)p.warmth_amount,
          p.exciter_enabled ? 1 : 0, (double)p.exciter_mix, (double)p.exciter_hz);
  o = app(buf, cap, o, "# @subharm_enabled=%d\n# @subharm_mix_db=%.2f\n# @subharm_freq_low_hz=%.1f\n# @subharm_freq_high_hz=%.1f\n",
          p.sub_enabled ? 1 : 0, (double)p.sub_mix_db,
          (double)p.sub_freq_low_hz, (double)p.sub_freq_high_hz);
  o = app(buf, cap, o, "# @stereo_mode=%s\n# @width=%.3f\n# @ambience_enabled=%d\n# @ambience_mix=%.4f\n",
          p.stereo_mode == AUDIO_DSP_MONO ? "mono" : "stereo",
          (double)p.width, p.ambience_enabled ? 1 : 0, (double)p.ambience_mix);
  o = app(buf, cap, o, "# @xtc_enabled=%d\n# @xtc_delay_us=%.1f\n# @xtc_gain=%.3f\n# @xtc_hp_hz=%.1f\n",
          p.xtc_enabled ? 1 : 0, (double)p.xtc_delay_us, (double)p.xtc_gain,
          (double)p.xtc_hp_hz);
  o = app(buf, cap, o, "# @allpass_enabled=%d\n# @allpass_freq_hz=%.1f,%.1f\n# @allpass_q=%.2f,%.2f\n",
          p.allpass_enabled ? 1 : 0, (double)p.allpass_freq_hz[0],
          (double)p.allpass_freq_hz[1], (double)p.allpass_q[0], (double)p.allpass_q[1]);
  o = app(buf, cap, o, "# @drc_enabled=%d\n# @drc_crossover_hz=%.1f\n# @drc_crossover_high_hz=%.1f\n",
          p.drc_enabled ? 1 : 0, (double)p.drc_crossover_hz,
          (double)p.drc_crossover_high_hz);
  for (int k = 0; k < 3; ++k) {
    const audio_dsp_comp_t *c = k == 0 ? &p.drc_low : (k == 1 ? &p.drc_mid : &p.drc_high);
    const char *bn = k == 0 ? "low" : (k == 1 ? "mid" : "high");
    o = app(buf, cap, o, "# @drc_%s_threshold_db=%.2f\n# @drc_%s_ratio=%.2f\n# @drc_%s_attack_ms=%.2f\n# @drc_%s_release_ms=%.2f\n# @drc_%s_knee_db=%.2f\n",
            bn, (double)c->threshold_db, bn, (double)c->ratio,
            bn, (double)c->attack_ms, bn, (double)c->release_ms,
            bn, (double)c->knee_db);
  }
  o = app(buf, cap, o, "# @autolevel_enabled=%d\n# @autolevel_target_db=%.2f\n# @autolevel_max_boost_db=%.2f\n# @autolevel_max_cut_db=%.2f\n",
          p.agc_enabled ? 1 : 0, (double)p.agc_target_db,
          (double)p.agc_max_boost_db, (double)p.agc_max_cut_db);
  o = app(buf, cap, o, "# @deesser_enabled=%d\n# @deesser_freq_hz=%.1f\n# @deesser_threshold_db=%.2f\n# @deesser_ratio=%.2f\n",
          p.deesser_enabled ? 1 : 0, (double)p.deesser_freq_hz,
          (double)p.deesser_threshold_db, (double)p.deesser_ratio);
  o = app(buf, cap, o, "# @softclip_enabled=%d\n# @softclip_threshold_db=%.2f\n# @softclip_knee=%.3f\n",
          p.softclip_enabled ? 1 : 0, (double)p.softclip_threshold_db,
          (double)p.softclip_knee);
  o = app(buf, cap, o, "# @fir_on=%d\n", p.fir_enabled ? 1 : 0);
  o = app(buf, cap, o, "# @limiter_enabled=%d\n# @limiter_ceiling_db=%.2f\n# @limiter_release_ms=%.2f\n# @soft_mute_db=%.2f\n",
          p.limiter_enabled ? 1 : 0, (double)p.limiter_ceiling_db,
          (double)p.limiter_release_ms, (double)p.soft_mute_db);
  o = app(buf, cap, o, "# @loudness_enabled=%d\n# @loudness_reference_db=%d\n",
          ls.enabled ? 1 : 0, (int)ls.reference_db);
  buf[o] = '\0';
  httpd_resp_set_type(req, "text/plain; charset=utf-8");
  httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"dsp-settings.txt\"");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  const esp_err_t err = httpd_resp_sendstr(req, buf);
  free(buf);
  return err;
}

/* ---- Impulse response upload (WAV PCM/float or text floats) ---- */

static uint32_t rd_u32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static uint16_t rd_u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

static int wav_to_fir(const uint8_t *d, size_t n, float *l, float *r, size_t max) {
  if (n < 44 || memcmp(d, "RIFF", 4) != 0 || memcmp(d + 8, "WAVE", 4) != 0) return -1;
  size_t pos = 12;
  int fmt = -1, ch = 0, bits = 0;
  const uint8_t *data = NULL;
  size_t dlen = 0;
  while (pos + 8 <= n) {
    const uint32_t sz = rd_u32(d + pos + 4);
    const size_t body = pos + 8;
    if (memcmp(d + pos, "fmt ", 4) == 0 && sz >= 16 && body + 16 <= n) {
      fmt = (int)rd_u16(d + body);
      ch = (int)rd_u16(d + body + 2);
      bits = (int)rd_u16(d + body + 14);
    } else if (memcmp(d + pos, "data", 4) == 0) {
      data = d + body;
      dlen = sz;
      if (body + dlen > n) dlen = n - body;
      break;
    }
    const size_t step = 8 + (size_t)sz + (sz & 1U);
    if (step < 8) break;
    pos += step;
  }
  if (!data || ch < 1 || ch > 2) return -1;
  if (fmt == 1 && bits != 16 && bits != 24 && bits != 32) return -1;
  if (fmt == 3 && bits != 32) return -1;
  if (fmt != 1 && fmt != 3) return -1;
  const size_t bps = (size_t)bits / 8U;
  size_t frames = dlen / (bps * (size_t)ch);
  if (frames == 0) return -1;
  if (frames > max) frames = max;
  for (size_t i = 0; i < frames; ++i) {
    for (int c = 0; c < ch; ++c) {
      const uint8_t *sp = data + (i * (size_t)ch + (size_t)c) * bps;
      float v;
      if (fmt == 3) {
        memcpy(&v, sp, 4);
      } else if (bits == 16) {
        v = (float)(int16_t)rd_u16(sp) / 32768.0f;
      } else if (bits == 24) {
        int32_t x = (int32_t)((uint32_t)sp[0] | ((uint32_t)sp[1] << 8) | ((uint32_t)sp[2] << 16));
        if (x & 0x800000) x |= ~0xFFFFFF;
        v = (float)x / 8388608.0f;
      } else {
        int32_t x = (int32_t)rd_u32(sp);
        v = (float)x / 2147483648.0f;
      }
      if (ch == 1) { l[i] = v; r[i] = v; }
      else if (c == 0) l[i] = v;
      else r[i] = v;
    }
  }
  return (int)frames;
}

static int text_to_fir(const char *s, float *l, float *r, size_t max) {
  size_t n = 0;
  const char *p = s;
  while (*p && n < max) {
    while (*p && !strchr("+-.0123456789", *p)) ++p;
    if (!*p) break;
    char *end = NULL;
    const float v = strtof(p, &end);
    if (end == p) { ++p; continue; }
    l[n] = v; r[n] = v; ++n;
    p = end;
  }
  return (int)n;
}

static esp_err_t dsp_fir_post_handler(httpd_req_t *req) {
  if (req->content_len <= 0 || req->content_len > 131072) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid impulse response");
    return ESP_FAIL;
  }
  const size_t len = (size_t)req->content_len;
  uint8_t *body = malloc(len + 1U);
  if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  int received = 0;
  while (received < (int)len) {
    const int r = httpd_req_recv(req, (char *)body + received, len - (size_t)received);
    if (r <= 0) { free(body); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid impulse response"); return ESP_FAIL; }
    received += r;
  }
  body[len] = '\0';
  static float fir_l[AUDIO_DSP_FIR_TAPS];
  static float fir_r[AUDIO_DSP_FIR_TAPS];
  int taps;
  if (len >= 12 && memcmp(body, "RIFF", 4) == 0) taps = wav_to_fir(body, len, fir_l, fir_r, AUDIO_DSP_FIR_TAPS);
  else taps = text_to_fir((const char *)body, fir_l, fir_r, AUDIO_DSP_FIR_TAPS);
  free(body);
  if (taps <= 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unsupported impulse response (use 16/24/32-bit WAV or text)");
    return ESP_FAIL;
  }
  /* Normalise the peak to full scale so quiet impulse responses are usable.
   * The original peak is reported in the response for reference. */
  float peak = 0.0f;
  for (int i = 0; i < taps; ++i) {
    const float al = fabsf(fir_l[i]), ar = fabsf(fir_r[i]);
    if (al > peak) peak = al;
    if (ar > peak) peak = ar;
  }
  if (peak > 1e-6f) {
    const float inv = 1.0f / peak;
    for (int i = 0; i < taps; ++i) { fir_l[i] *= inv; fir_r[i] *= inv; }
  }
  esp_err_t err = audio_dsp_set_fir(fir_l, fir_r, (size_t)taps);
  if (err != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
    return ESP_FAIL;
  }
  audio_dsp_params_t p;
  audio_dsp_get_params(&p);
  p.fir_enabled = true;
  (void)audio_dsp_set_params(&p);
  cJSON *resp = cJSON_CreateObject();
  cJSON_AddBoolToObject(resp, "success", true);
  cJSON_AddNumberToObject(resp, "taps", taps);
  cJSON_AddNumberToObject(resp, "peak", (double)peak);
  cJSON_AddBoolToObject(resp, "normalized", peak > 1e-6f);
  web_send_json(req, resp);
  return ESP_OK;
}

static esp_err_t dsp_fir_get_handler(httpd_req_t *req) {
  static float fl[AUDIO_DSP_FIR_TAPS], fr[AUDIO_DSP_FIR_TAPS];
  size_t taps = 0;
  if (audio_dsp_get_fir(fl, fr, &taps, AUDIO_DSP_FIR_TAPS) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "FIR read failed");
    return ESP_FAIL;
  }
  const size_t cap = 12000;
  char *buf = malloc(cap);
  if (!buf) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  size_t o = 0;
  o = app(buf, cap, o, "{\"success\":true,\"taps\":%u,\"left\":[", (unsigned)taps);
  for (size_t i = 0; i < taps && o + 24 < cap; ++i)
    o = app(buf, cap, o, "%s%.6g", i ? "," : "", (double)fl[i]);
  o = app(buf, cap, o, "],\"right\":[");
  for (size_t i = 0; i < taps && o + 24 < cap; ++i)
    o = app(buf, cap, o, "%s%.6g", i ? "," : "", (double)fr[i]);
  o = app(buf, cap, o, "]}");
  if (o >= cap) o = cap - 1;
  buf[o] = '\0';
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  const esp_err_t err = httpd_resp_send(req, buf, (ssize_t)o);
  free(buf);
  return err;
}

static esp_err_t dsp_fir_reset_post_handler(httpd_req_t *req) {
  (void)req;
  audio_dsp_reset_fir();
  audio_dsp_params_t p;
  audio_dsp_get_params(&p);
  p.fir_enabled = false;
  (void)audio_dsp_set_params(&p);
  cJSON *resp = cJSON_CreateObject();
  cJSON_AddBoolToObject(resp, "success", true);
  web_send_json(req, resp);
  return ESP_OK;
}

/* ---- Real-time FFT WebSocket (/ws/rta) ---- */

static httpd_handle_t s_rta_httpd;
static volatile int s_rta_fd = -1;
static volatile bool s_rta_busy;
static char s_rta_buf[900];
static TaskHandle_t s_rta_sender;

static void rta_sess_free(void *ctx) {
  const int fd = (int)(uintptr_t)ctx - 1;
  if (fd >= 0 && s_rta_fd == fd) {
    s_rta_fd = -1;
    audio_dsp_rta_set_client(false);
  }
}

static esp_err_t rta_on_upgrade(httpd_req_t *req) {
  const int fd = httpd_req_to_sockfd(req);
  s_rta_fd = fd;
  req->sess_ctx = (void *)(uintptr_t)(fd + 1);
  req->free_ctx = rta_sess_free;
  audio_dsp_rta_set_client(true);
  return ESP_OK;
}

static esp_err_t rta_ws_handler(httpd_req_t *req) {
  if (req->method == HTTP_GET) return ESP_OK;
  static uint8_t drain[128];
  httpd_ws_frame_t f;
  memset(&f, 0, sizeof(f));
  esp_err_t err = httpd_ws_recv_frame(req, &f, 0);
  if (err != ESP_OK || f.len == 0) return err;
  if (f.len > sizeof(drain)) return ESP_FAIL;
  f.payload = drain;
  return httpd_ws_recv_frame(req, &f, f.len);
}

static void rta_send_work(void *arg) {
  (void)arg;
  const int fd = s_rta_fd;
  if (fd >= 0 && httpd_ws_get_fd_info(s_rta_httpd, fd) == HTTPD_WS_CLIENT_WEBSOCKET) {
    const size_t n = audio_dsp_rta_json(s_rta_buf, sizeof(s_rta_buf));
    if (n > 0) {
      httpd_ws_frame_t f;
      memset(&f, 0, sizeof(f));
      f.type = HTTPD_WS_TYPE_TEXT;
      f.final = true;
      f.payload = (uint8_t *)s_rta_buf;
      f.len = n;
      if (httpd_ws_send_frame_async(s_rta_httpd, fd, &f) != ESP_OK) {
        s_rta_fd = -1;
        audio_dsp_rta_set_client(false);
        httpd_sess_trigger_close(s_rta_httpd, fd);
      }
    }
  }
  s_rta_busy = false;
}

static void rta_sender_task(void *arg) {
  (void)arg;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(30));
    if (s_rta_fd < 0 || s_rta_busy) continue;
    s_rta_busy = true;
    if (httpd_queue_work(s_rta_httpd, rta_send_work, NULL) != ESP_OK) {
      s_rta_busy = false;
    }
  }
}

static void rta_register(httpd_handle_t server) {
  if (s_rta_sender) return;
  s_rta_httpd = server;
  httpd_uri_t uri = {
      .uri = "/ws/rta",
      .method = HTTP_GET,
      .handler = rta_ws_handler,
      .user_ctx = NULL,
      .is_websocket = true,
      .ws_post_handshake_cb = rta_on_upgrade,
  };
  if (httpd_register_uri_handler(server, &uri) != ESP_OK) return;
  if (xTaskCreate(rta_sender_task, "rta_ws", 4096, NULL, 2, &s_rta_sender) != pdPASS) {
    s_rta_sender = NULL;
  }
}

static esp_err_t eq_get_handler(httpd_req_t *req) {
  audio_eq_config_t cfg;
  esp_err_t err = audio_eq_get_active_config(&cfg);
  if (err != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        esp_err_to_name(err));
    return err;
  }

  cJSON *root = cJSON_CreateObject();
  cJSON_AddBoolToObject(root, "success", true);
  eq_config_to_json(&cfg, root);
  output_mute_to_json(root);
  char *out = cJSON_PrintUnformatted(root);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t send_err = httpd_resp_sendstr(req, out ? out : "{}");
  free(out);
  cJSON_Delete(root);
  return send_err;
}

static bool json_number(const cJSON *obj, const char *name, float *out) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive((cJSON *)obj, name);
  if (!cJSON_IsNumber(v) || !out) return false;
  *out = (float)v->valuedouble;
  return true;
}

/* Optional fields of the amplifier outputs: absent = keep the active value,
 * present with a wrong type or value = the whole request is refused (the
 * ranges are checked by audio_eq_validate_config). */
static bool opt_number(const cJSON *obj, const char *name, float *out) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive((cJSON *)obj, name);
  if (!v) return true;
  if (!cJSON_IsNumber(v)) return false;
  *out = (float)v->valuedouble;
  return true;
}

static bool opt_invert(const cJSON *obj, const char *name, uint8_t bit,
                       uint8_t *mask) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive((cJSON *)obj, name);
  if (!v) return true;
  if (!cJSON_IsBool(v)) return false;
  if (cJSON_IsTrue(v)) *mask |= bit;
  else *mask &= (uint8_t)~bit;
  return true;
}

static bool parse_eq_outputs(const cJSON *root, audio_eq_config_t *cfg) {
  const cJSON *mode = cJSON_GetObjectItemCaseSensitive((cJSON *)root, "output_mode");
  if (mode) {
    audio_eq_output_mode_t m;
    if (!cJSON_IsString(mode) ||
        !audio_eq_output_mode_from_name(mode->valuestring, &m))
      return false;
    cfg->output_mode = (uint8_t)m;
  }
  const cJSON *tw = cJSON_GetObjectItemCaseSensitive((cJSON *)root, "tweeter_output");
  if (tw) {
    if (!cJSON_IsString(tw)) return false;
    if (strcmp(tw->valuestring, "left") == 0) cfg->tweeter_output = 0U;
    else if (strcmp(tw->valuestring, "right") == 0) cfg->tweeter_output = 1U;
    else return false;
  }
  const cJSON *slope =
      cJSON_GetObjectItemCaseSensitive((cJSON *)root, "crossover_slope_db");
  if (slope) {
    if (!cJSON_IsNumber(slope)) return false;
    const double s = slope->valuedouble;
    if (s != 12.0 && s != 24.0 && s != 48.0) return false;
    cfg->xover_slope_db = (uint8_t)s;
  }
  return opt_number(root, "crossover_hz", &cfg->xover_hz) &&
         opt_invert(root, "left_invert", 1U, &cfg->invert_mask) &&
         opt_invert(root, "right_invert", 2U, &cfg->invert_mask) &&
         opt_number(root, "left_delay_ms", &cfg->left_delay_ms) &&
         opt_number(root, "right_delay_ms", &cfg->right_delay_ms);
}

static bool parse_eq_output(cJSON *array, audio_eq_output_config_t *output) {
  if (!cJSON_IsArray(array) || !output) return false;
  const int count = cJSON_GetArraySize(array);
  if (count < 0 || count > (int)AUDIO_EQ_MAX_FILTERS_PER_CHANNEL) return false;
  output->filter_count = (uint8_t)count;

  for (int i = 0; i < count; ++i) {
    cJSON *item = cJSON_GetArrayItem(array, i);
    if (!cJSON_IsObject(item)) return false;
    cJSON *f_enabled = cJSON_GetObjectItemCaseSensitive(item, "enabled");
    cJSON *type = cJSON_GetObjectItemCaseSensitive(item, "type");
    audio_eq_filter_type_t parsed_type;
    audio_eq_filter_config_t *f = &output->filters[i];
    if (!cJSON_IsBool(f_enabled) || !cJSON_IsString(type) ||
        !audio_eq_filter_type_from_name(type->valuestring, &parsed_type) ||
        !json_number(item, "frequency_hz", &f->frequency_hz) ||
        !json_number(item, "gain_db", &f->gain_db) ||
        !json_number(item, "q", &f->q)) {
      return false;
    }
    f->enabled = cJSON_IsTrue(f_enabled) ? 1U : 0U;
    f->type = (uint8_t)parsed_type;
  }
  return true;
}

static esp_err_t eq_post_handler(httpd_req_t *req) {
  if (req->content_len <= 0 || req->content_len > 16384) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid EQ body");
    return ESP_FAIL;
  }

  char *body = malloc((size_t)req->content_len + 1U);
  if (!body) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    return ESP_ERR_NO_MEM;
  }
  esp_err_t recv_err = web_recv_json(req, body, (size_t)req->content_len + 1U);
  if (recv_err != ESP_OK) {
    free(body);
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid EQ body");
    return recv_err;
  }

  cJSON *root = cJSON_Parse(body);
  free(body);
  if (!root) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  /* Start from the active config: what the body leaves out is kept (a page
   * that does not know the bi-amp fields must not turn the crossover off). */
  audio_eq_config_t cfg;
  if (audio_eq_get_active_config(&cfg) != ESP_OK ||
      cfg.version != AUDIO_EQ_CONFIG_VERSION)
    audio_eq_default_config(&cfg);
  const uint8_t active_output_mode = cfg.output_mode;
  const uint8_t active_tweeter_output = cfg.tweeter_output;
  cJSON *enabled = cJSON_GetObjectItemCaseSensitive(root, "enabled");
  cJSON *mode = cJSON_GetObjectItemCaseSensitive(root, "channel_mode");
  cJSON *left = cJSON_GetObjectItemCaseSensitive(root, "left_filters");
  cJSON *right = cJSON_GetObjectItemCaseSensitive(root, "right_filters");
  cJSON *shared = cJSON_GetObjectItemCaseSensitive(root, "shared_filters");
  audio_eq_channel_mode_t parsed_mode;

  bool valid = cJSON_IsBool(enabled) && cJSON_IsString(mode) &&
               audio_eq_channel_mode_from_name(mode->valuestring, &parsed_mode) &&
               json_number(root, "left_preamp_db", &cfg.left_preamp_db) &&
               json_number(root, "right_preamp_db", &cfg.right_preamp_db) &&
               parse_eq_output(left, &cfg.left) &&
               parse_eq_output(right, &cfg.right) &&
               parse_eq_outputs(root, &cfg);

  if (valid && shared) {
    valid = parse_eq_output(shared, &cfg.shared) &&
            json_number(root, "shared_preamp_db", &cfg.shared_preamp_db);
    cfg.legacy_output_eq = 0U;
  }

  if (valid) {
    cfg.enabled = cJSON_IsTrue(enabled) ? 1U : 0U;
    cfg.channel_mode = (uint8_t)parsed_mode;
    valid = audio_eq_validate_config(&cfg);
  }
  cJSON_Delete(root);

  if (!valid) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid EQ settings");
    return ESP_ERR_INVALID_ARG;
  }

  char action[12] = "both";
  char query[48];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    (void)httpd_query_key_value(query, "action", action, sizeof(action));
  }

  const bool preview = strcmp(action, "preview") == 0;
  /* Live edits from a stale page must not change the physical wiring. */
  if (preview &&
      (cfg.output_mode != active_output_mode ||
       (cfg.output_mode == AUDIO_EQ_OUTPUT_BIAMP &&
        cfg.tweeter_output != active_tweeter_output))) {
    httpd_resp_set_status(req, "409 Conflict");
    return httpd_resp_sendstr(
        req, "Speaker wiring changed. Reload the page or confirm the wiring with Apply & Save.");
  }

  const bool do_apply = strcmp(action, "save") != 0;
  const bool do_save = !preview && strcmp(action, "apply") != 0;
  esp_err_t err = ESP_OK;
  if (do_apply) err = audio_eq_apply_config(&cfg);
  if (err == ESP_OK && do_save) err = audio_eq_save_config(&cfg);
  if (err != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        esp_err_to_name(err));
    return err;
  }

  AP_LOGI(TAG, "EQ %s%s", do_apply ? "applied" : "",
           do_save ? (do_apply ? " + saved" : "saved") : "");
  httpd_resp_set_type(req, "application/json");
  char response[96];
  snprintf(response, sizeof(response),
           "{\"success\":true,\"applied\":%s,\"saved\":%s,\"restarting\":false}",
           do_apply ? "true" : "false", do_save ? "true" : "false");
  return httpd_resp_sendstr(req, response);
}

static void remote_to_json(cJSON *root, const rtsp_remote_status_t *status) {
  cJSON_AddBoolToObject(root, "connected", status->connected);
  cJSON_AddNumberToObject(root, "id", status->id);
  cJSON_AddNumberToObject(root, "command", status->command);
  cJSON_AddStringToObject(root, "result", rtsp_remote_result_name(status->result));
  cJSON_AddNumberToObject(root, "rtsp_status", status->response_code);
}

static esp_err_t remote_get_handler(httpd_req_t *req) {
  rtsp_remote_status_t status;
  rtsp_remote_get_status(&status);
  cJSON *root = cJSON_CreateObject();
  if (!root) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  remote_to_json(root, &status);
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  web_send_json(req, root);
  return ESP_OK;
}

static esp_err_t snapcast_get_handler(httpd_req_t *req) {
  snapcast_info_t info;
  snapcast_client_get_info(&info);
  char host[72] = {0};
  snapcast_client_get_host(host, sizeof(host));
  cJSON *root = cJSON_CreateObject();
  if (!root) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  cJSON_AddBoolToObject(root, "success", true);
  cJSON_AddStringToObject(root, "host", host);
  cJSON_AddStringToObject(root, "state", info.state);
  cJSON_AddStringToObject(root, "server", info.server);
  cJSON_AddStringToObject(root, "codec", info.codec);
  cJSON_AddStringToObject(root, "error", info.error);
  cJSON_AddNumberToObject(root, "diff_ms", info.diff_ms);
  cJSON_AddNumberToObject(root, "buffer_ms", info.buffer_ms);
  cJSON_AddNumberToObject(root, "latency_ms", info.latency_ms);
  cJSON_AddNumberToObject(root, "sample_rate", info.sample_rate);
  cJSON_AddNumberToObject(root, "channels", info.channels);
  cJSON_AddNumberToObject(root, "bits", info.bits);
  cJSON_AddNumberToObject(root, "volume", info.volume);
  cJSON_AddBoolToObject(root, "muted", info.muted);
  cJSON_AddBoolToObject(root, "synced", info.synced);
  cJSON_AddNumberToObject(root, "underflows", audio_receiver_local_underflows());
  cJSON_AddNumberToObject(root, "chunks_total", info.chunks_total);
  cJSON_AddNumberToObject(root, "chunks_dropped", info.chunks_dropped);
  cJSON_AddNumberToObject(root, "tune_ppm", info.tune_ppm);
  cJSON_AddNumberToObject(root, "buffered_ms", info.sample_rate
      ? (double)((uint64_t)audio_receiver_local_buffered() * 1000ULL / info.sample_rate)
      : 0);
  web_send_json(req, root);
  return ESP_OK;
}

static esp_err_t snapcast_post_handler(httpd_req_t *req) {
  char body[160];
  if (web_recv_json(req, body, sizeof(body)) != ESP_OK)
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid command");
  cJSON *root = cJSON_Parse(body);
  const cJSON *h = cJSON_GetObjectItemCaseSensitive(root, "host");
  if (!cJSON_IsObject(root) || !cJSON_IsString(h) || strlen(h->valuestring) >= 72) {
    cJSON_Delete(root);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid host");
  }
  esp_err_t err = snapcast_client_set_host(h->valuestring);
  cJSON_Delete(root);
  root = cJSON_CreateObject();
  if (!root) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  cJSON_AddBoolToObject(root, "success", err == ESP_OK);
  if (err != ESP_OK) cJSON_AddStringToObject(root, "error", esp_err_to_name(err));
  web_send_json(req, root);
  return ESP_OK;
}

static esp_err_t remote_post_handler(httpd_req_t *req) {
  char body[96];
  if (web_recv_json(req, body, sizeof(body)) != ESP_OK)
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid command");
  cJSON *root = cJSON_Parse(body);
  const cJSON *value = cJSON_GetObjectItemCaseSensitive(root, "command");
  static const char *const names[] = {"play", "pause", "toggle", "stop", "next", "previous", "volume_down", "volume_up"};
  int command = -1;
  if (cJSON_IsObject(root) && cJSON_IsString(value)) {
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
      if (strcmp(value->valuestring, names[i]) == 0) command = (int)i;
  }
  cJSON_Delete(root);
  if (command < 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unknown command");
  root = cJSON_CreateObject();
  if (!root) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
  uint32_t id;
  esp_err_t err = rtsp_remote_enqueue((uint8_t)command, &id);
  if (err != ESP_OK) {
    cJSON_Delete(root);
    httpd_resp_set_status(req, err == ESP_ERR_INVALID_STATE ? "409 Conflict" : "503 Service Unavailable");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, err == ESP_ERR_INVALID_STATE ?
        "Too many commands waiting" : "No AirPlay session. Start AirPlay first.");
  }
  cJSON_AddNumberToObject(root, "id", id);
  cJSON_AddStringToObject(root, "result", "queued");
  httpd_resp_set_status(req, "202 Accepted");
  web_send_json(req, root);
  return ESP_OK;
}

const char *web_role_name(void) { return "receiver"; }

esp_err_t web_role_source_stop(void) {
  rtsp_server_stop();
  return ESP_OK;
}

bool web_role_source_idle(void) { return rtsp_server_is_idle(); }

esp_err_t web_role_source_start(void) { return rtsp_server_start(); }

void web_role_register(httpd_handle_t server) {
  ESP_ERROR_CHECK(device_reset_register(server));
#define REG(U, M, H)                                                     \
  do {                                                                   \
    httpd_uri_t x = {.uri = U, .method = M, .handler = H};               \
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &x));             \
  } while (0)
  REG("/eq", HTTP_GET, eq_page_handler);
  REG("/eq.js", HTTP_GET, eq_js_handler);
  REG("/dsp", HTTP_GET, dsp_page_handler);
  REG("/api/dsp", HTTP_GET, dsp_get_handler);
  REG("/api/dsp", HTTP_POST, dsp_post_handler);
  REG("/api/dsp/preset", HTTP_POST, dsp_preset_post_handler);
  REG("/api/dsp/stats", HTTP_GET, dsp_stats_get_handler);
  REG("/api/dsp/import", HTTP_POST, dsp_import_post_handler);
  REG("/api/dsp/export", HTTP_GET, dsp_export_get_handler);
  REG("/api/dsp/fir", HTTP_GET, dsp_fir_get_handler);
  REG("/api/dsp/fir", HTTP_POST, dsp_fir_post_handler);
  REG("/api/dsp/fir/reset", HTTP_POST, dsp_fir_reset_post_handler);
  REG("/api/eq", HTTP_GET, eq_get_handler);
  REG("/api/eq", HTTP_POST, eq_post_handler);
  REG("/api/audio/mute", HTTP_POST, output_mute_post_handler);
  REG("/api/audio/latency", HTTP_GET, latency_get_handler);
  REG("/api/audio/latency", HTTP_POST, latency_post_handler);
  REG("/api/audio/latency/measure", HTTP_POST, latency_measure_handler);
  REG("/api/audio/loudness", HTTP_GET, loudness_get_handler);
  REG("/api/audio/loudness", HTTP_POST, loudness_post_handler);
  REG("/api/audio/remote", HTTP_GET, remote_get_handler);
  REG("/api/audio/remote", HTTP_POST, remote_post_handler);
  REG("/api/snapcast", HTTP_GET, snapcast_get_handler);
  REG("/api/snapcast", HTTP_POST, snapcast_post_handler);
#undef REG
  rta_register(server);
}
