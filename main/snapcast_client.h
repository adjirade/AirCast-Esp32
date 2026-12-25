/* SPDX-License-Identifier: Apache-2.0 */
/* Snapcast client (binary protocol over TCP 1704) with an arbiter against AirPlay.
 * Decodes PCM/FLAC/OPUS chunks and plays them through the local PCM path of
 * audio_receiver, so Snapcast goes through the same EQ, DSP and limiter. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
  char state[20];   /* off / searching / connecting / connected / playing / suspended / error */
  char server[72];  /* ip:port of the current/target server */
  char codec[16];   /* pcm / flac / opus */
  char error[96];
  int64_t diff_ms;  /* server time - local time (epoch offset) */
  int32_t buffer_ms;
  int32_t latency_ms;
  uint32_t sample_rate;
  uint8_t channels;
  uint8_t bits;
  int volume;
  bool muted;
  bool synced;
  uint32_t chunks_total;
  uint32_t chunks_dropped;
  int32_t tune_ppm; /* I2S clock correction from the drift servo */
} snapcast_info_t;

esp_err_t snapcast_client_init(void);

/* Server host saved in NVS ("ip" or "ip:port"); empty = auto-discover via mDNS. */
void snapcast_client_get_host(char *host, size_t len);
esp_err_t snapcast_client_set_host(const char *host);

void snapcast_client_get_info(snapcast_info_t *out);
