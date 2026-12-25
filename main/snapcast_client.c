/* SPDX-License-Identifier: Apache-2.0 */
/* Snapcast client for the AirPlay receiver.
 *
 * Speaks the Snapcast binary protocol (little endian, TCP port 1704):
 *   Hello -> ServerSettings -> CodecHeader -> WireChunk + Time sync.
 * Codecs: pcm (raw WAV header), flac and opus (esp_audio_codec).
 * Decoded stereo PCM is queued with its server timestamp and written to the
 * local PCM ring of audio_receiver at the scheduled time, so it goes through
 * the same EQ, loudness, DSP chain and limiter as AirPlay.
 *
 * Arbitration: AirPlay always wins. When AirPlay is busy the Snapcast socket
 * is closed and the local path stops; when AirPlay is idle the client
 * connects again automatically.
 */
#include "snapcast_client.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "audio_receiver.h"
#include "cJSON.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_flac_dec.h"
#include "esp_opus_dec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mdns.h"
#include "nvs.h"
#include "settings.h"
#include "wifi.h"

static const char *TAG = "snapcast";

#define SC_NVS_NS "snapcast"
#define SC_NVS_HOST "host"
#define SC_DEFAULT_PORT 1704
#define SC_MAX_MSG 20480u
#define SC_QUEUE_LEN 128
#define SC_QUEUE_FLOW_HIGH 56
#define SC_QUEUE_FLOW_LOW 40
#define SC_DEC_IN_CAP 16384u
#define SC_OUT_CAP 8192u
#define SC_PIPELINE_US 90000   /* 8 I2S DMA blocks (80 ms) + DSP block */
#define SC_LATE_DROP_US 400000 /* drop chunks later than this */
#define SC_MAX_HOST 72

enum { SC_MSG_CODEC = 1, SC_MSG_WIRE = 2, SC_MSG_SETTINGS = 3, SC_MSG_TIME = 4,
       SC_MSG_HELLO = 5, SC_MSG_CLIENT_INFO = 7, SC_MSG_ERROR = 8 };

typedef enum { SC_CODEC_NONE = 0, SC_CODEC_PCM, SC_CODEC_FLAC, SC_CODEC_OPUS } sc_codec_t;

typedef struct {
  int64_t ts_us; /* server timestamp of the first frame in this chunk */
  uint32_t frames;
  int16_t *pcm; /* stereo interleaved, PSRAM */
} sc_chunk_t;

typedef struct {
  sc_chunk_t *items;
  int head, tail, count;
  SemaphoreHandle_t lock;
} sc_queue_t;

typedef struct {
  volatile bool active;       /* Snapcast session owns the output */
  volatile bool suspended;    /* AirPlay is busy */
  volatile uint32_t epoch;    /* bumps to cancel playback and network loops */
  volatile uint32_t cfg_gen;  /* bumps when host changes */
  volatile int state;         /* 0 off, 1 searching, 2 connecting, 3 connected, 4 playing, 5 error, 6 suspended */
  volatile int64_t diff_us;   /* server wallclock - local monotonic clock */
  volatile bool sync_valid;
  volatile int32_t buffer_ms, latency_ms, volume;
  volatile bool muted;
  volatile uint32_t rate;
  volatile uint8_t channels, bits;
  volatile int codec;
  int sock;
  int64_t last_chunk_us;
  uint32_t chunks_total, chunks_dropped;
  char server[SC_MAX_HOST];
  char host[SC_MAX_HOST];       /* RAM copy of the NVS server host */
  char client_name[64];         /* AirPlay device name for Hello */
  char error[96];
  char codec_name[16];
  esp_audio_simple_dec_handle_t dec;
  uint8_t *rx;
  uint8_t *dec_in;
  uint32_t dec_in_len;
  uint8_t *out_buf;
  sc_queue_t queue;
  int64_t diffs[15];
  int64_t rtts[15];
  int diff_count, diff_pos;
  SemaphoreHandle_t info_lock;
  TaskHandle_t play_task;
  volatile bool play_running;
} sc_state_t;

static sc_state_t g;
static bool s_decoders_registered;
static bool alloc_dec_buffers(void);

/* ------------------------- little endian helpers ------------------------- */
static uint16_t get_u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t get_u32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static int32_t get_i32(const uint8_t *p) { return (int32_t)get_u32(p); }
static void put_u16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_u32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static void set_state(int st, const char *err) {
  __atomic_store_n(&g.state, st, __ATOMIC_RELEASE);
  if (err && g.info_lock) {
    xSemaphoreTake(g.info_lock, portMAX_DELAY);
    snprintf(g.error, sizeof(g.error), "%s", err);
    xSemaphoreGive(g.info_lock);
  }
}

/* ------------------------------ NVS host -------------------------------- */
void snapcast_client_get_host(char *host, size_t len) {
  if (!host || len == 0) return;
  host[0] = '\0';
  if (g.info_lock) xSemaphoreTake(g.info_lock, portMAX_DELAY);
  snprintf(host, len, "%s", g.host);
  if (g.info_lock) xSemaphoreGive(g.info_lock);
}

esp_err_t snapcast_client_set_host(const char *host) {
  char clean[SC_MAX_HOST] = {0};
  if (host) {
    while (*host == ' ' || *host == '\t') host++;
    size_t n = strlen(host);
    while (n > 0 && (host[n - 1] == ' ' || host[n - 1] == '\t' || host[n - 1] == '\r' ||
                     host[n - 1] == '\n'))
      n--;
    if (n >= sizeof(clean)) return ESP_ERR_INVALID_SIZE;
    memcpy(clean, host, n);
  }
  nvs_handle_t h;
  esp_err_t err = nvs_open(SC_NVS_NS, NVS_READWRITE, &h);
  if (err != ESP_OK) return err;
  if (clean[0] == '\0') {
    err = nvs_erase_key(h, SC_NVS_HOST);
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
  } else {
    err = nvs_set_str(h, SC_NVS_HOST, clean);
  }
  if (err == ESP_OK) err = nvs_commit(h);
  nvs_close(h);
  if (err == ESP_OK) {
    if (g.info_lock) xSemaphoreTake(g.info_lock, portMAX_DELAY);
    snprintf(g.host, sizeof(g.host), "%s", clean);
    if (g.info_lock) xSemaphoreGive(g.info_lock);
  }
  __atomic_add_fetch(&g.cfg_gen, 1, __ATOMIC_ACQ_REL);
  ESP_LOGI(TAG, "server host set to \"%s\"", clean);
  return err;
}

/* --------------------------- chunk queue -------------------------------- */
static bool queue_init(void) {
  if (g.queue.items) return true;
  g.queue.items = heap_caps_calloc(SC_QUEUE_LEN, sizeof(sc_chunk_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!g.queue.items) g.queue.items = calloc(SC_QUEUE_LEN, sizeof(sc_chunk_t));
  if (!g.queue.items) return false;
  if (!g.queue.lock) g.queue.lock = xSemaphoreCreateMutex();
  return g.queue.lock != NULL;
}

static void queue_clear(void) {
  if (!g.queue.items || !g.queue.lock) return;
  xSemaphoreTake(g.queue.lock, portMAX_DELAY);
  while (g.queue.count > 0) {
    sc_chunk_t *c = &g.queue.items[g.queue.head];
    if (c->pcm) free(c->pcm);
    c->pcm = NULL;
    g.queue.head = (g.queue.head + 1) % SC_QUEUE_LEN;
    g.queue.count--;
  }
  g.queue.head = g.queue.tail = g.queue.count = 0;
  xSemaphoreGive(g.queue.lock);
}

static bool queue_push(const sc_chunk_t *c) {
  if (!g.queue.items || !g.queue.lock) return false;
  xSemaphoreTake(g.queue.lock, portMAX_DELAY);
  if (g.queue.count >= SC_QUEUE_LEN) {
    /* Drop the oldest chunk to keep latency bounded. */
    sc_chunk_t *old = &g.queue.items[g.queue.head];
    if (old->pcm) free(old->pcm);
    old->pcm = NULL;
    g.queue.head = (g.queue.head + 1) % SC_QUEUE_LEN;
    g.queue.count--;
    __atomic_add_fetch(&g.chunks_dropped, 1, __ATOMIC_RELAXED);
  }
  g.queue.items[g.queue.tail] = *c;
  g.queue.tail = (g.queue.tail + 1) % SC_QUEUE_LEN;
  g.queue.count++;
  xSemaphoreGive(g.queue.lock);
  return true;
}

static bool queue_pop(sc_chunk_t *out) {
  if (!g.queue.items || !g.queue.lock) return false;
  bool ok = false;
  xSemaphoreTake(g.queue.lock, portMAX_DELAY);
  if (g.queue.count > 0) {
    *out = g.queue.items[g.queue.head];
    g.queue.items[g.queue.head].pcm = NULL;
    g.queue.head = (g.queue.head + 1) % SC_QUEUE_LEN;
    g.queue.count--;
    ok = true;
  }
  xSemaphoreGive(g.queue.lock);
  return ok;
}

static int queue_length(void) {
  if (!g.queue.items || !g.queue.lock) return 0;
  xSemaphoreTake(g.queue.lock, portMAX_DELAY);
  int n = g.queue.count;
  xSemaphoreGive(g.queue.lock);
  return n;
}

/* ----------------------------- sockets ---------------------------------- */
static int tcp_connect(const char *ip, uint16_t port, uint32_t timeout_ms) {
  int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd < 0) return -1;
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons(port);
  sa.sin_addr.s_addr = inet_addr(ip);
  int flags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  int r = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
  if (r < 0 && errno != EINPROGRESS) {
    close(fd);
    return -1;
  }
  if (r < 0) {
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    r = select(fd + 1, NULL, &wfds, NULL, &tv);
    if (r <= 0) {
      close(fd);
      return -1;
    }
    int soerr = 0;
    socklen_t sl = sizeof(soerr);
    getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
    if (soerr != 0) {
      close(fd);
      return -1;
    }
  }
  fcntl(fd, F_SETFL, flags); /* back to blocking */
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  return fd;
}

/* Non-blocking send with a bounded total wait. A stalled peer must not block
 * the Snapcast task (time sync and arbitration share this task). */
static int send_all(int fd, const uint8_t *buf, size_t len) {
  size_t off = 0;
  int64_t deadline = esp_timer_get_time() + 2000000LL;
  while (off < len) {
    int n = send(fd, buf + off, len - off, 0);
    if (n > 0) {
      off += (size_t)n;
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
      int64_t remain = deadline - esp_timer_get_time();
      if (remain <= 0) return -1;
      fd_set wfds;
      FD_ZERO(&wfds);
      FD_SET(fd, &wfds);
      struct timeval tv;
      int64_t usec = remain > 50000 ? 50000 : remain;
      tv.tv_sec = 0;
      tv.tv_usec = (long)usec;
      int r = select(fd + 1, NULL, &wfds, NULL, &tv);
      if (r < 0) return -1;
      continue;
    }
    return -1;
  }
  return 0;
}

/* Read up to len bytes while preserving partial progress in *off.
 * Returns 1 on complete, 0 on timeout (buf/off keep partial data), -1 on
 * close/error. Keeping partial header bytes is required: dropping them and
 * restarting at buf[0] desynchronises the Snapcast framing on weak Wi-Fi. */
static int recv_exact_into(int fd, uint8_t *buf, size_t len, size_t *off,
                           uint32_t timeout_ms) {
  int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
  while (*off < len) {
    int64_t remain = deadline - esp_timer_get_time();
    if (remain <= 0) return 0;
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    struct timeval tv;
    int64_t usec = remain > 50000 ? 50000 : remain;
    tv.tv_sec = 0;
    tv.tv_usec = (long)usec;
    int r = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (r < 0) return -1;
    if (r == 0) continue;
    int n = recv(fd, buf + *off, len - *off, 0);
    if (n <= 0) {
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
      return -1;
    }
    *off += (size_t)n;
  }
  return 1;
}

/* Read exactly len bytes. Returns len, 0 on close/error, -1 on timeout. */
static int recv_exact(int fd, uint8_t *buf, size_t len, uint32_t timeout_ms) {
  size_t off = 0;
  int r = recv_exact_into(fd, buf, len, &off, timeout_ms);
  if (r == 1) return (int)len;
  if (r == 0) return -1;
  return 0;
}

/* Send a base message header + payload. */
static int send_message(int fd, uint16_t type, uint16_t id, const uint8_t *payload,
                        uint32_t size) {
  uint8_t hdr[26];
  memset(hdr, 0, sizeof(hdr));
  put_u16(hdr + 0, type);
  put_u16(hdr + 2, id);
  put_u16(hdr + 4, 0); /* refersTo */
  int64_t now = esp_timer_get_time();
  put_u32(hdr + 6, (uint32_t)(now / 1000000));
  put_u32(hdr + 10, (uint32_t)(now % 1000000));
  put_u32(hdr + 22, size);
  if (send_all(fd, hdr, sizeof(hdr)) != 0) return -1;
  if (size > 0 && send_all(fd, payload, size) != 0) return -1;
  return 0;
}

static int send_json(int fd, uint16_t type, const char *json) {
  size_t n = strlen(json);
  uint8_t *buf = malloc(4 + n);
  if (!buf) return -1;
  put_u32(buf, (uint32_t)n);
  memcpy(buf + 4, json, n);
  int r = send_message(fd, type, 0, buf, (uint32_t)(4 + n));
  free(buf);
  return r;
}

static int send_time_request(int fd, uint16_t id) {
  uint8_t payload[8] = {0};
  uint8_t hdr[26];
  memset(hdr, 0, sizeof(hdr));
  put_u16(hdr + 0, SC_MSG_TIME);
  put_u16(hdr + 2, id);
  int64_t now = esp_timer_get_time();
  put_u32(hdr + 6, (uint32_t)(now / 1000000));
  put_u32(hdr + 10, (uint32_t)(now % 1000000));
  put_u32(hdr + 22, 8);
  if (send_all(fd, hdr, sizeof(hdr)) != 0) return -1;
  return send_all(fd, payload, sizeof(payload));
}

/* --------------------------- discovery ---------------------------------- */
static bool resolve_server(char *ip, size_t ip_cap, uint16_t *port, bool *used_mdns) {
  char host[SC_MAX_HOST] = {0};
  if (g.info_lock) xSemaphoreTake(g.info_lock, portMAX_DELAY);
  snprintf(host, sizeof(host), "%s", g.host);
  if (g.info_lock) xSemaphoreGive(g.info_lock);
  if (used_mdns) *used_mdns = false;
  if (host[0]) {
    char *colon = strrchr(host, ':');
    uint16_t p = SC_DEFAULT_PORT;
    if (colon) {
      int pv = atoi(colon + 1);
      if (pv > 0 && pv < 65536) p = (uint16_t)pv;
      *colon = '\0';
    }
    *port = p;
    /* Plain IPv4? */
    struct in_addr a;
    if (inet_aton(host, &a) != 0) {
      snprintf(ip, ip_cap, "%s", host);
      return true;
    }
    /* .local host name or mDNS name: resolve via mDNS A query. */
    char name[SC_MAX_HOST];
    snprintf(name, sizeof(name), "%s", host);
    size_t l = strlen(name);
    if (l > 6 && strcasecmp(name + l - 6, ".local") == 0) name[l - 6] = '\0';
    esp_ip4_addr_t addr;
    if (mdns_query_a(name, 1500, &addr) == ESP_OK) {
      snprintf(ip, ip_cap, IPSTR, IP2STR(&addr));
      return true;
    }
    /* Fall back to DNS (lwIP getaddrinfo). */
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *ai = NULL;
    if (getaddrinfo(host, NULL, &hints, &ai) == 0 && ai) {
      struct sockaddr_in *sin = (struct sockaddr_in *)ai->ai_addr;
      snprintf(ip, ip_cap, "%s", inet_ntoa(sin->sin_addr));
      freeaddrinfo(ai);
      return true;
    }
    if (ai) freeaddrinfo(ai);
    snprintf(ip, ip_cap, "%s", host);
    return true;
  }
  /* Auto-discover _snapcast._tcp via mDNS. */
  mdns_result_t *res = NULL;
  if (mdns_query_ptr("_snapcast", "_tcp", 2000, 3, &res) == ESP_OK && res) {
    bool found = false;
    for (mdns_result_t *r = res; r && !found; r = r->next) {
      uint16_t p = r->port ? r->port : SC_DEFAULT_PORT;
      for (mdns_ip_addr_t *a = r->addr; a; a = a->next) {
        if (a->addr.type == ESP_IPADDR_TYPE_V4) {
          snprintf(ip, ip_cap, IPSTR, IP2STR(&a->addr.u_addr.ip4));
          *port = p;
          found = true;
          break;
        }
      }
    }
    mdns_query_results_free(res);
    if (found) {
      if (used_mdns) *used_mdns = true;
      return true;
    }
  }
  return false;
}

/* --------------------------- decoder helpers ---------------------------- */
static void decoder_close(void) {
  if (g.dec) {
    esp_audio_simple_dec_close(g.dec);
    g.dec = NULL;
  }
  g.dec_in_len = 0;
}

static void update_status_rate(uint32_t rate, uint8_t ch, uint8_t bits, const char *codec) {
  __atomic_store_n(&g.rate, rate, __ATOMIC_RELEASE);
  __atomic_store_n(&g.channels, ch, __ATOMIC_RELEASE);
  __atomic_store_n(&g.bits, bits, __ATOMIC_RELEASE);
  if (codec && g.info_lock) {
    xSemaphoreTake(g.info_lock, portMAX_DELAY);
    snprintf(g.codec_name, sizeof(g.codec_name), "%s", codec);
    xSemaphoreGive(g.info_lock);
  }
}

static void open_decoder_opus(uint32_t rate, uint8_t channels) {
  esp_opus_dec_cfg_t ocfg = ESP_OPUS_DEC_CONFIG_DEFAULT();
  ocfg.sample_rate = rate ? rate : 48000;
  ocfg.channel = channels ? channels : 2;
  ocfg.frame_duration = ESP_OPUS_DEC_FRAME_DURATION_INVALID;
  ocfg.self_delimited = false;
  esp_audio_simple_dec_cfg_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_RAW_OPUS;
  cfg.dec_cfg = &ocfg;
  cfg.cfg_size = sizeof(ocfg);
  cfg.use_frame_dec = false;
  esp_audio_err_t err = esp_audio_simple_dec_open(&cfg, &g.dec);
  if (err != ESP_AUDIO_ERR_OK) {
    ESP_LOGW(TAG, "opus decoder open failed: %d", (int)err);
    g.dec = NULL;
  }
}

static void open_decoder_flac(void) {
  esp_audio_simple_dec_cfg_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC;
  /* Snapcast sends one complete FLAC frame per WireChunk. Decode the frame
   * directly: the stream parser in this codec build rejects valid frames. */
  cfg.use_frame_dec = true;
  esp_audio_err_t err = esp_audio_simple_dec_open(&cfg, &g.dec);
  if (err != ESP_AUDIO_ERR_OK) {
    ESP_LOGW(TAG, "flac decoder open failed: %d", (int)err);
    g.dec = NULL;
  }
}

/* Convert raw decoded PCM to stereo int16, apply volume, enqueue. */
static void push_pcm(int64_t ts_us, const uint8_t *src, uint32_t bytes, uint8_t ch,
                     uint8_t bits) {
  if (!src || bytes == 0 || ch == 0) return;
  uint32_t bps = (bits + 7) / 8;
  if (bps == 0) return;
  uint32_t frame_bytes = bps * ch;
  uint32_t frames = bytes / frame_bytes;
  if (frames == 0) return;
  int16_t *pcm = heap_caps_malloc((size_t)frames * 4u, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!pcm) pcm = malloc((size_t)frames * 4u);
  if (!pcm) {
    __atomic_add_fetch(&g.chunks_dropped, 1, __ATOMIC_RELAXED);
    return;
  }
  if (bps == 2 && ch == 2) {
    /* Common case (Snapcast FLAC/PCM 16-bit stereo): already in the layout. */
    memcpy(pcm, src, (size_t)frames * 4u);
  } else if (bps == 2 && ch == 1) {
    /* 16-bit mono: duplicate to both outputs. */
    const uint8_t *p = src;
    for (uint32_t i = 0; i < frames; ++i, p += 2) {
      const int16_t v = (int16_t)(p[0] | (p[1] << 8));
      pcm[i * 2] = v;
      pcm[i * 2 + 1] = v;
    }
  } else {
    for (uint32_t i = 0; i < frames; ++i) {
      int16_t s[2] = {0, 0};
      for (uint8_t c = 0; c < ch && c < 2; ++c) {
        const uint8_t *p = src + (size_t)(i * ch + c) * bps;
        int16_t v;
        if (bps == 1) v = (int16_t)(((int32_t)p[0] - 128) << 8);
        else if (bps == 2) v = (int16_t)(p[0] | (p[1] << 8));
        else if (bps == 3) v = (int16_t)((p[2] << 8) | p[1]);
        else v = (int16_t)((p[3] << 8) | p[2]);
        s[c] = v;
      }
      if (ch == 1) s[1] = s[0];
      pcm[i * 2] = s[0];
      pcm[i * 2 + 1] = s[1];
    }
  }
  int vol = __atomic_load_n(&g.volume, __ATOMIC_RELAXED);
  bool muted = __atomic_load_n(&g.muted, __ATOMIC_RELAXED);
  if (muted) {
    memset(pcm, 0, (size_t)frames * 4u);
  } else if (vol >= 0 && vol < 100) {
    for (uint32_t i = 0; i < frames * 2u; ++i) pcm[i] = (int16_t)(((int32_t)pcm[i] * vol) / 100);
  }
  sc_chunk_t c = {.ts_us = ts_us, .frames = frames, .pcm = pcm};
  if (!queue_push(&c)) free(pcm);
  __atomic_add_fetch(&g.chunks_total, 1, __ATOMIC_RELAXED);
  g.last_chunk_us = esp_timer_get_time();
}

/* Run the simple decoder over one chunk of input. Header input is consumed
 * without producing audio. */
static void decode_with_simple_dec(const uint8_t *data, uint32_t len, bool is_header,
                                   int64_t ts_us) {
  if (!g.dec || !g.out_buf || !g.dec_in) return;
  uint8_t *rawbuf;
  uint32_t rawlen;
  if (g.codec == SC_CODEC_OPUS) {
    /* One Opus packet per wire chunk; no accumulation. */
    rawbuf = (uint8_t *)data;
    rawlen = len;
  } else {
    if (len > SC_DEC_IN_CAP - g.dec_in_len) {
      ESP_LOGW(TAG, "decoder input overflow, dropping %u bytes", (unsigned)len);
      g.dec_in_len = 0;
      return;
    }
    memcpy(g.dec_in + g.dec_in_len, data, len);
    g.dec_in_len += len;
    rawbuf = g.dec_in;
    rawlen = g.dec_in_len;
  }
  uint8_t local_opus[2048];
  if (g.codec == SC_CODEC_OPUS) {
    rawbuf = local_opus;
    if (len > sizeof(local_opus)) {
      __atomic_add_fetch(&g.chunks_dropped, 1, __ATOMIC_RELAXED);
      return;
    }
    memcpy(local_opus, data, len);
    rawlen = len;
  }
  esp_audio_simple_dec_raw_t raw;
  memset(&raw, 0, sizeof(raw));
  raw.buffer = rawbuf;
  raw.len = rawlen;
  raw.eos = false;
  uint32_t guard = 0;
  while (raw.len > 0 && guard++ < 32) {
    esp_audio_simple_dec_out_t out;
    memset(&out, 0, sizeof(out));
    out.buffer = g.out_buf;
    out.len = SC_OUT_CAP;
    uint32_t before = raw.len;
    raw.consumed = 0;
    esp_audio_err_t err = esp_audio_simple_dec_process(g.dec, &raw, &out);
    if (err == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
      if (out.needed_size > SC_OUT_CAP && out.needed_size <= 131072) {
        uint8_t *nb = heap_caps_realloc(g.out_buf, out.needed_size,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!nb) break;
        g.out_buf = nb;
      }
      continue;
    }
    if (err == ESP_AUDIO_ERR_DATA_LACK) break;
    if (err != ESP_AUDIO_ERR_OK && err != ESP_AUDIO_ERR_CONTINUE) {
      if (!is_header) ESP_LOGW(TAG, "decode error %d", (int)err);
      break;
    }
    if (out.decoded_size > 0) {
      /* Learn the real stream format once. */
      esp_audio_simple_dec_info_t info;
      memset(&info, 0, sizeof(info));
      if (esp_audio_simple_dec_get_info(g.dec, &info) == ESP_AUDIO_ERR_OK &&
          info.sample_rate > 0 && info.channel > 0) {
        if (g.channels != info.channel || g.bits != info.bits_per_sample ||
            g.rate != info.sample_rate) {
          update_status_rate(info.sample_rate, info.channel, info.bits_per_sample, NULL);
        }
      }
      if (!is_header && ts_us > 0) {
        /* One complete frame per WireChunk: push the decoder output directly
         * instead of copying it to an intermediate buffer first. */
        push_pcm(ts_us, g.out_buf, out.decoded_size,
                 __atomic_load_n(&g.channels, __ATOMIC_RELAXED),
                 __atomic_load_n(&g.bits, __ATOMIC_RELAXED));
      }
    }
    if (raw.len == before && out.decoded_size == 0) break;
    /* The simple decoder reports consumed bytes in raw.consumed; the caller
     * advances the input cursor. */
    if (out.decoded_size == 0 && raw.consumed == 0) break;
    if (raw.consumed > raw.len) raw.consumed = raw.len;
    raw.len -= raw.consumed;
    raw.buffer += raw.consumed;
  }
  if (g.codec != SC_CODEC_OPUS) {
    if (raw.len > 0 && raw.buffer != g.dec_in) {
      memmove(g.dec_in, raw.buffer, raw.len);
      g.dec_in_len = raw.len;
    } else if (raw.len > 0) {
      g.dec_in_len = raw.len;
    } else {
      g.dec_in_len = 0;
    }
  }
}

/* Handle CodecHeader (type 1). */
static bool handle_codec_header(const uint8_t *buf, uint32_t size) {
  decoder_close();
  g.codec = SC_CODEC_NONE;
  if (size < 8) return false;
  uint32_t codec_len = get_u32(buf);
  if (4 + codec_len + 4 > size) return false;
  char codec[24] = {0};
  uint32_t cl = codec_len < sizeof(codec) - 1 ? codec_len : sizeof(codec) - 1;
  memcpy(codec, buf + 4, cl);
  const uint8_t *payload = buf + 4 + codec_len + 4;
  uint32_t payload_len = get_u32(buf + 4 + codec_len);
  if ((uint32_t)(payload - buf) + payload_len > size) payload_len = size - (uint32_t)(payload - buf);
  ESP_LOGI(TAG, "codec header: %s (%u bytes payload)", codec, (unsigned)payload_len);

  if (strcmp(codec, "pcm") == 0) {
    uint32_t rate = 48000;
    uint8_t ch = 2, bits = 16;
    if (payload_len >= 44 && memcmp(payload, "RIFF", 4) == 0) {
      ch = (uint8_t)get_u16(payload + 22);
      rate = get_u32(payload + 24);
      bits = (uint8_t)get_u16(payload + 34);
    }
    if (ch < 1 || ch > 2) ch = 2;
    if (rate < 8000 || rate > 192000) rate = 48000;
    if (bits != 8 && bits != 16 && bits != 24 && bits != 32) bits = 16;
    g.codec = SC_CODEC_PCM;
    update_status_rate(rate, ch, bits, "pcm");
    ESP_LOGI(TAG, "PCM stream %u Hz %u ch %u bit", (unsigned)rate, ch, bits);
    return true;
  }
  if (strcmp(codec, "flac") == 0) {
    uint32_t rate = 48000;
    uint8_t ch = 2, bits = 16;
    /* FLAC stream header: "fLaC" + metadata block header + STREAMINFO. */
    if (payload_len >= 8 + 18 && memcmp(payload, "fLaC", 4) == 0) {
      const uint8_t *si = payload + 8 + 10; /* sample rate field at +18 from payload */
      uint32_t sr = ((uint32_t)si[0] << 12) | ((uint32_t)si[1] << 4) | (si[2] >> 4);
      uint8_t c = (uint8_t)(((si[2] >> 1) & 0x07) + 1);
      uint8_t b = (uint8_t)((((si[2] & 0x01) << 4) | (si[3] >> 4)) + 1);
      if (sr >= 8000 && sr <= 192000) rate = sr;
      if (c >= 1 && c <= 2) ch = c;
      if (b >= 8 && b <= 32) bits = b;
    }
    if (!alloc_dec_buffers()) return false;
    open_decoder_flac();
    if (!g.dec) return false;
    g.codec = SC_CODEC_FLAC;
    update_status_rate(rate, ch, bits, "flac");
    g.dec_in_len = 0;
    /* Frame decoder: STREAMINFO is only used to report format; each WireChunk
     * carries a complete self-describing FLAC frame. */
    ESP_LOGI(TAG, "FLAC stream %u Hz %u ch %u bit", (unsigned)rate, ch, bits);
    return true;
  }
  if (strcmp(codec, "opus") == 0) {
    uint32_t rate = 48000;
    uint8_t ch = 2, bits = 16;
    if (payload_len >= 12 && memcmp(payload, "OPUS", 4) == 0) {
      rate = get_u32(payload + 4);
      bits = (uint8_t)get_u16(payload + 8);
      ch = (uint8_t)get_u16(payload + 10);
    }
    if (rate < 8000 || rate > 48000) rate = 48000;
    if (ch < 1 || ch > 2) ch = 2;
    if (bits != 16) bits = 16;
    if (!alloc_dec_buffers()) return false;
    open_decoder_opus(rate, ch);
    if (!g.dec) return false;
    g.codec = SC_CODEC_OPUS;
    update_status_rate(rate, ch, bits, "opus");
    ESP_LOGI(TAG, "OPUS stream %u Hz %u ch", (unsigned)rate, ch);
    return true;
  }
  if (strcmp(codec, "null") == 0) {
    ESP_LOGI(TAG, "codec null: stream silent");
    update_status_rate(48000, 2, 16, "null");
    g.codec = SC_CODEC_NONE;
    return true;
  }
  ESP_LOGW(TAG, "unsupported codec: %s", codec);
  update_status_rate(48000, 2, 16, codec);
  return false;
}

/* Handle WireChunk (type 2). */
static void handle_wire_chunk(const uint8_t *buf, uint32_t size) {
  if (size < 12) return;
  int32_t sec = get_i32(buf);
  int32_t usec = get_i32(buf + 4);
  uint32_t dlen = get_u32(buf + 8);
  if (dlen > size - 12) dlen = size - 12;
  if (dlen == 0) return;
  int64_t ts_us = (int64_t)sec * 1000000LL + (int64_t)usec;
  const uint8_t *data = buf + 12;
  switch (g.codec) {
    case SC_CODEC_PCM:
      push_pcm(ts_us, data, dlen, __atomic_load_n(&g.channels, __ATOMIC_RELAXED),
               __atomic_load_n(&g.bits, __ATOMIC_RELAXED));
      break;
    case SC_CODEC_FLAC:
    case SC_CODEC_OPUS:
      decode_with_simple_dec(data, dlen, false, ts_us);
      break;
    default:
      break;
  }
}

static void handle_server_settings(const uint8_t *buf, uint32_t size) {
  if (size < 4) return;
  uint32_t jlen = get_u32(buf);
  if (jlen > size - 4) jlen = size - 4;
  char json[512];
  uint32_t n = jlen < sizeof(json) - 1 ? jlen : sizeof(json) - 1;
  memcpy(json, buf + 4, n);
  json[n] = '\0';
  cJSON *root = cJSON_Parse(json);
  if (!root) {
    ESP_LOGW(TAG, "bad ServerSettings JSON");
    return;
  }
  int32_t buffer_ms = 1000, latency = 0, volume = 100;
  bool muted = false;
  const cJSON *v;
  v = cJSON_GetObjectItemCaseSensitive(root, "bufferMs");
  if (cJSON_IsNumber(v)) buffer_ms = v->valueint;
  v = cJSON_GetObjectItemCaseSensitive(root, "latency");
  if (cJSON_IsNumber(v)) latency = v->valueint;
  v = cJSON_GetObjectItemCaseSensitive(root, "volume");
  if (cJSON_IsNumber(v)) volume = v->valueint;
  v = cJSON_GetObjectItemCaseSensitive(root, "muted");
  if (cJSON_IsBool(v)) muted = cJSON_IsTrue(v);
  if (buffer_ms < 0) buffer_ms = 0;
  if (buffer_ms > 5000) buffer_ms = 5000;
  if (latency < 0) latency = 0;
  if (volume < 0) volume = 0;
  if (volume > 100) volume = 100;
  __atomic_store_n(&g.buffer_ms, buffer_ms, __ATOMIC_RELEASE);
  __atomic_store_n(&g.latency_ms, latency, __ATOMIC_RELEASE);
  __atomic_store_n(&g.volume, volume, __ATOMIC_RELEASE);
  __atomic_store_n(&g.muted, muted, __ATOMIC_RELEASE);
  ESP_LOGI(TAG, "server settings: buffer=%ld ms latency=%ld ms volume=%ld%% muted=%d",
           (long)buffer_ms, (long)latency, (long)volume, muted ? 1 : 0);
  cJSON_Delete(root);
}

static void handle_time(const uint8_t *buf, uint32_t size, int32_t srv_sent_sec,
                        int32_t srv_sent_usec, int64_t rx_local_us) {
  if (size < 8) return;
  int32_t lat_sec = get_i32(buf);
  int32_t lat_usec = get_i32(buf + 4);
  int64_t lat_us = (int64_t)lat_sec * 1000000LL + (int64_t)lat_usec;
  int64_t t3 = (int64_t)srv_sent_sec * 1000000LL + (int64_t)srv_sent_usec;
  /* diff = ((t2 - t1) - (t4 - t3)) / 2 = server time - local monotonic time.
   * RTT = (t2 - t1) + (t4 - t3). Wi-Fi jitter is asymmetric, so the sample
   * with the lowest RTT has the smallest offset error. A plain median can
   * keep a biased offset from the initial burst of requests. */
  const int64_t t4_minus_t3 = rx_local_us - t3;
  int64_t rtt = lat_us + t4_minus_t3;
  if (rtt < 0) rtt = 0;
  int64_t sample = (lat_us - t4_minus_t3) / 2;
  g.diffs[g.diff_pos] = sample;
  g.rtts[g.diff_pos] = rtt;
  g.diff_pos = (g.diff_pos + 1) % (int)(sizeof(g.diffs) / sizeof(g.diffs[0]));
  if (g.diff_count < (int)(sizeof(g.diffs) / sizeof(g.diffs[0]))) g.diff_count++;
  int n = g.diff_count;
  int best = -1;
  for (int i = 0; i < n; ++i) {
    if (best < 0 || g.rtts[i] < g.rtts[best]) best = i;
  }
  int64_t off = best >= 0 ? g.diffs[best] : sample;
  int64_t best_rtt = best >= 0 ? g.rtts[best] : rtt;
  __atomic_store_n(&g.diff_us, off, __ATOMIC_RELEASE);
  if (n >= 3 && !__atomic_load_n(&g.sync_valid, __ATOMIC_RELAXED)) {
    __atomic_store_n(&g.sync_valid, true, __ATOMIC_RELEASE);
    ESP_LOGI(TAG, "time synced: diff=%+ld ms (rtt=%ld ms samples=%d)",
             (long)(off / 1000), (long)(best_rtt / 1000), n);
  }
}

/* ---------------------------- playback task ----------------------------- */
static void play_task(void *arg) {
  (void)arg;
  bool local_started = false;
  g.play_running = true;
  ESP_LOGI(TAG, "player task started");
  while (__atomic_load_n(&g.epoch, __ATOMIC_ACQUIRE) == (uint32_t)(uintptr_t)arg &&
         audio_receiver_is_idle() &&
         __atomic_load_n(&g.state, __ATOMIC_ACQUIRE) != 6) {
    if (!__atomic_load_n(&g.sync_valid, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g.codec, __ATOMIC_ACQUIRE) == SC_CODEC_NONE) {
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    sc_chunk_t c;
    if (!queue_pop(&c)) {
      vTaskDelay(1);
      continue;
    }
    const uint32_t rate = __atomic_load_n(&g.rate, __ATOMIC_ACQUIRE);
    const int32_t buffer_ms = __atomic_load_n(&g.buffer_ms, __ATOMIC_ACQUIRE);
    const int32_t latency_ms = __atomic_load_n(&g.latency_ms, __ATOMIC_ACQUIRE);
    /* Ring prebuffer target (buffer lead minus the playout pipeline). The
     * local playout task outputs silence until the ring holds this much, then
     * starts consuming; after an underflow it re-primes the same way. This
     * keeps the prebuffer in the 256 KB ring instead of a deep PSRAM chunk
     * queue, so recovery bursts do not exhaust memory. */
    if (rate >= 8000u && rate <= 192000u) {
      int32_t ring_ms = buffer_ms - latency_ms - (int32_t)(SC_PIPELINE_US / 1000);
      if (ring_ms < 100) ring_ms = 100;
      if (ring_ms > 2400) ring_ms = 2400;
      audio_receiver_local_set_target_frames((uint32_t)((uint64_t)ring_ms * rate / 1000u));
    }
    /* After a network outage longer than the buffer, skip chunks that are
     * already far past their play time so latency does not grow after each
     * outage. With stalls shorter than the buffer this never triggers. */
    {
      int64_t play_us = (int64_t)buffer_ms * 1000LL - (int64_t)latency_ms * 1000LL;
      if (play_us < 0) play_us = 0;
      int64_t diff = __atomic_load_n(&g.diff_us, __ATOMIC_ACQUIRE);
      int64_t target = c.ts_us + play_us - diff;
      if (target < esp_timer_get_time() - SC_LATE_DROP_US) {
        __atomic_add_fetch(&g.chunks_dropped, 1, __ATOMIC_RELAXED);
        free(c.pcm);
        continue;
      }
    }
    if (!local_started) {
      if (audio_receiver_local_start(rate) != ESP_OK) {
        free(c.pcm);
        vTaskDelay(pdMS_TO_TICKS(50));
        continue;
      }
      local_started = true;
      ESP_LOGI(TAG, "local PCM started at %u Hz (%s)", (unsigned)rate,
               g.codec_name);
    }
    /* Append as soon as the ring has room; the playout task paces it at the
     * I2S rate and handles prefill / underflow recovery. */
    uint32_t off = 0;
    while (off < c.frames &&
           __atomic_load_n(&g.epoch, __ATOMIC_ACQUIRE) == (uint32_t)(uintptr_t)arg &&
           audio_receiver_is_idle() &&
           __atomic_load_n(&g.state, __ATOMIC_ACQUIRE) != 6) {
      uint32_t w = audio_receiver_local_write(c.pcm + (size_t)off * 2u, c.frames - off);
      if (w == 0) {
        vTaskDelay(1);
      } else {
        off += w;
      }
    }
    free(c.pcm);
    if (off < c.frames) break;
    __atomic_store_n(&g.state, 4, __ATOMIC_RELEASE);
  }
  if (local_started) audio_receiver_local_stop();
  g.play_running = false;
  ESP_LOGI(TAG, "player task stopped");
  vTaskDelete(NULL);
}

/* --------------------------- session (net) ------------------------------ */
static void free_buffers(void) {
  decoder_close();
  if (g.rx) { free(g.rx); g.rx = NULL; }
  if (g.dec_in) { free(g.dec_in); g.dec_in = NULL; }
  if (g.out_buf) { free(g.out_buf); g.out_buf = NULL; }
  g.dec_in_len = 0;
}

/* Decoder buffers are only needed for FLAC/Opus. Raw PCM streams use about
 * 190 KB/s less PSRAM this way, leaving headroom for the chunk queue during
 * buffer refill bursts on a weak Wi-Fi link. */
static bool alloc_dec_buffers(void) {
  if (!g.dec_in) g.dec_in = heap_caps_malloc(SC_DEC_IN_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!g.out_buf) g.out_buf = heap_caps_malloc(SC_OUT_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!g.dec_in || !g.out_buf) return false;
  g.dec_in_len = 0;
  return true;
}

static bool alloc_buffers(void) {
  g.rx = heap_caps_malloc(SC_MAX_MSG, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!g.rx) {
    free_buffers();
    return false;
  }
  g.dec_in_len = 0;
  return true;
}

static bool session_wanted(uint32_t cfg_gen) {
  return __atomic_load_n(&g.cfg_gen, __ATOMIC_ACQUIRE) == cfg_gen &&
         __atomic_load_n(&g.state, __ATOMIC_ACQUIRE) != 6;
}

static void net_session(int fd) {
  uint16_t next_id = 1;
  int64_t next_time_us = esp_timer_get_time();
  int quick_left = 16;
  uint32_t cfg_gen = __atomic_load_n(&g.cfg_gen, __ATOMIC_ACQUIRE);
  /* select() drives all reads/writes, so non-blocking sends cannot stall the
   * task for long on a full TCP window. */
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  uint8_t hdr[26];
  size_t hdr_off = 0;

  while (session_wanted(cfg_gen) && audio_receiver_is_idle()) {
    /* Flow control: during a stall recovery the server bursts many chunks.
     * Hold the excess in TCP instead of decoding all of it into PSRAM; the
     * ring is paced by I2S and drains one chunk per 20 ms anyway. */
    if (queue_length() >= SC_QUEUE_FLOW_HIGH) {
      int64_t deadline = esp_timer_get_time() + 20000LL;
      while (queue_length() > SC_QUEUE_FLOW_LOW &&
             session_wanted(cfg_gen) && audio_receiver_is_idle() &&
             esp_timer_get_time() < deadline) {
        vTaskDelay(1);
      }
    }
    int64_t now = esp_timer_get_time();
    if (now >= next_time_us) {
      if (send_time_request(fd, next_id++) != 0) break;
      if (quick_left > 0) {
        quick_left--;
        next_time_us = now + 50000;
      } else {
        next_time_us = now + 1000000;
      }
    }
    int r = recv_exact_into(fd, hdr, sizeof(hdr), &hdr_off, 60);
    if (r == 0) continue; /* timeout: keep partial header, service timers */
    if (r < 0) {
      ESP_LOGW(TAG, "server closed connection");
      break;
    }
    hdr_off = 0;
    uint16_t type = get_u16(hdr + 0);
    int32_t sent_sec = get_i32(hdr + 6);
    int32_t sent_usec = get_i32(hdr + 10);
    uint32_t size = get_u32(hdr + 22);
    if (size > SC_MAX_MSG) {
      ESP_LOGW(TAG, "message too large: type=%u size=%u", type, (unsigned)size);
      break;
    }
    if (size > 0) {
      /* Wi-Fi jitter on weak links can stall a body read for >2 s; a
       * longer timeout avoids needless session resets (ESP reconnect gap). */
      int r2 = recv_exact(fd, g.rx, size, 5000);
      if (r2 <= 0) {
        ESP_LOGW(TAG, "body read failed (type=%u size=%u r=%d)", type, (unsigned)size, r2);
        break;
      }
    }
    int64_t rx_local = esp_timer_get_time();
    switch (type) {
      case SC_MSG_TIME:
        handle_time(g.rx, size, sent_sec, sent_usec, rx_local);
        break;
      case SC_MSG_SETTINGS:
        handle_server_settings(g.rx, size);
        break;
      case SC_MSG_CODEC:
        handle_codec_header(g.rx, size);
        break;
      case SC_MSG_WIRE:
        handle_wire_chunk(g.rx, size);
        break;
      case SC_MSG_ERROR: {
        uint32_t code = size >= 4 ? get_u32(g.rx) : 0;
        char msg[80] = {0};
        if (size >= 12) {
          uint32_t sl = get_u32(g.rx + 4);
          if (sl > size - 12) sl = size - 12;
          if (sl > sizeof(msg) - 1) sl = sizeof(msg) - 1;
          memcpy(msg, g.rx + 8, sl);
        }
        ESP_LOGE(TAG, "server error %u: %s", (unsigned)code, msg);
        set_state(5, msg[0] ? msg : "server error");
        return;
      }
      default:
        break;
    }
  }
}

static void close_session(void) {
  __atomic_add_fetch(&g.epoch, 1, __ATOMIC_ACQ_REL);
  if (g.sock >= 0) {
    shutdown(g.sock, SHUT_RDWR);
    close(g.sock);
    g.sock = -1;
  }
  /* Let the player task notice the epoch change and exit. */
  vTaskDelay(pdMS_TO_TICKS(15));
  for (int i = 0; i < 150 && g.play_running; ++i) vTaskDelay(pdMS_TO_TICKS(10));
  audio_receiver_local_stop();
  vTaskDelay(pdMS_TO_TICKS(20));
  queue_clear();
  free_buffers();
  g.sync_valid = false;
  g.diff_count = 0;
  g.diff_pos = 0;
  g.codec = SC_CODEC_NONE;
  __atomic_store_n(&g.chunks_total, 0, __ATOMIC_RELAXED);
}

/* --------------------------- arbiter task ------------------------------- */
static void snapcast_task(void *arg) {
  (void)arg;
  ESP_LOGI(TAG, "Snapcast client task started");
  while (1) {
    if (!wifi_is_connected()) {
      set_state(1, NULL);
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (!audio_receiver_is_idle()) {
      set_state(6, NULL);
      g.suspended = true;
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }
    g.suspended = false;
    set_state(1, NULL); /* searching */
    char ip[64] = {0};
    uint16_t port = SC_DEFAULT_PORT;
    bool mdns = false;
    if (!resolve_server(ip, sizeof(ip), &port, &mdns)) {
      set_state(1, NULL);
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    if (g.info_lock) {
      xSemaphoreTake(g.info_lock, portMAX_DELAY);
      snprintf(g.server, sizeof(g.server), "%s:%u", ip, (unsigned)port);
      xSemaphoreGive(g.info_lock);
    }
    set_state(2, NULL); /* connecting */
    int fd = tcp_connect(ip, port, 4000);
    if (fd < 0) {
      ESP_LOGW(TAG, "connect failed: %s:%u(s)", ip, (unsigned)port);
      set_state(5, "connect failed");
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    g.sock = fd;
    if (!alloc_buffers()) {
      ESP_LOGE(TAG, "out of PSRAM for Snapcast buffers");
      set_state(5, "out of memory");
      close(fd);
      g.sock = -1;
      vTaskDelay(pdMS_TO_TICKS(3000));
      continue;
    }
    /* Reserve the 256 KB local ring now, while the PSRAM heap is still one
     * large free block. Allocating it after the chunk queue has grown can
     * fail on fragmentation, especially with FLAC/Opus decoder buffers. */
    if (audio_receiver_local_reserve() != ESP_OK) {
      ESP_LOGW(TAG, "local ring reserve failed: psram free=%u largest=%u",
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    }
    /* Reset per-session state. */
    g.diff_count = 0;
    g.diff_pos = 0;
    g.sync_valid = false;
    g.codec = SC_CODEC_NONE;
    __atomic_store_n(&g.chunks_total, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g.chunks_dropped, 0, __ATOMIC_RELAXED);
    g.last_chunk_us = esp_timer_get_time();
    __atomic_store_n(&g.buffer_ms, 1000, __ATOMIC_RELEASE);
    __atomic_store_n(&g.latency_ms, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g.volume, 100, __ATOMIC_RELEASE);
    __atomic_store_n(&g.muted, false, __ATOMIC_RELEASE);
    if (g.info_lock) {
      xSemaphoreTake(g.info_lock, portMAX_DELAY);
      g.codec_name[0] = '\0';
      g.error[0] = '\0';
      xSemaphoreGive(g.info_lock);
    }

    /* Hello with device name and MAC. */
    char mac[24] = {0};
    wifi_get_mac_str(mac, sizeof(mac));
    char name[96];
    snprintf(name, sizeof(name), "%s", g.client_name[0] ? g.client_name : "AirPlay Speaker");
    char json[512];
    snprintf(json, sizeof(json),
             "{\"Arch\":\"esp32\",\"ClientName\":\"%s\",\"HostName\":\"%s\","
             "\"ID\":\"%s\",\"Instance\":1,\"MAC\":\"%s\",\"OS\":\"ESP-IDF\","
             "\"SnapStreamProtocolVersion\":2,\"Version\":\"0.35.0\"}",
             name, name, mac, mac);
    if (send_json(fd, SC_MSG_HELLO, json) != 0) {
      ESP_LOGW(TAG, "hello send failed");
      close(fd);
      g.sock = -1;
      free_buffers();
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    ESP_LOGI(TAG, "connected to Snapcast server %s:%u%s", ip, (unsigned)port,
             mdns ? " (mDNS)" : "");

    /* Start the playback task for this session. */
    uint32_t epoch = __atomic_add_fetch(&g.epoch, 1, __ATOMIC_ACQ_REL);
    if (xTaskCreatePinnedToCore(play_task, "snap_play", 4096, (void *)(uintptr_t)epoch, 6,
                                &g.play_task, 1) != pdPASS) {
      ESP_LOGE(TAG, "player task create failed");
      close(fd);
      g.sock = -1;
      free_buffers();
      __atomic_add_fetch(&g.epoch, 1, __ATOMIC_ACQ_REL);
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    set_state(3, NULL); /* connected; play_task switches to playing */

    net_session(fd);
    close_session();
    set_state(1, NULL);
    /* Brief pause before reconnecting. */
    vTaskDelay(pdMS_TO_TICKS(250));
  }
}

/* ------------------------------ public ---------------------------------- */
esp_err_t snapcast_client_init(void) {
  memset(&g, 0, sizeof(g));
  g.sock = -1;
  g.state = 0;
  g.volume = 100;
  g.buffer_ms = 1000;
  g.codec = SC_CODEC_NONE;
  g.info_lock = xSemaphoreCreateMutex();
  if (!g.info_lock) return ESP_ERR_NO_MEM;
  /* Read NVS here on the caller's internal stack (the Snapcast task uses a
   * PSRAM stack, which must not touch flash/NVS). */
  {
    nvs_handle_t h;
    if (nvs_open(SC_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
      size_t sz = sizeof(g.host);
      if (nvs_get_str(h, SC_NVS_HOST, g.host, &sz) != ESP_OK) g.host[0] = '\0';
      nvs_close(h);
    }
    char dev[64] = {0};
    if (settings_get_device_name(dev, sizeof(dev)) == ESP_OK && dev[0])
      snprintf(g.client_name, sizeof(g.client_name), "%s", dev);
  }
  if (!queue_init()) return ESP_ERR_NO_MEM;
  if (!s_decoders_registered) {
    /* Register only the decoders we use; the default registrar drags in LC3,
     * whose symbols collide with fdk_aac. */
    esp_flac_dec_register();
    esp_opus_dec_register();
    s_decoders_registered = true;
  }
  /* PSRAM stack: FLAC/Opus decoding needs more stack than internal RAM can
   * spare, and the task does not call NVS or other flash APIs. */
  if (xTaskCreatePinnedToCoreWithCaps(snapcast_task, "snapcast", 24576, NULL, 4, NULL, 0,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
    ESP_LOGE(TAG, "Snapcast task create failed");
    return ESP_ERR_NO_MEM;
  }
  ESP_LOGI(TAG, "Snapcast client initialized");
  return ESP_OK;
}

void snapcast_client_get_info(snapcast_info_t *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  int st = __atomic_load_n(&g.state, __ATOMIC_ACQUIRE);
  const char *names[] = {"off", "searching", "connecting", "connected", "playing",
                         "error", "suspended"};
  snprintf(out->state, sizeof(out->state), "%s",
           (st >= 0 && st < 7) ? names[st] : "off");
  out->diff_ms = __atomic_load_n(&g.diff_us, __ATOMIC_ACQUIRE) / 1000;
  out->buffer_ms = __atomic_load_n(&g.buffer_ms, __ATOMIC_ACQUIRE);
  out->latency_ms = __atomic_load_n(&g.latency_ms, __ATOMIC_ACQUIRE);
  out->sample_rate = __atomic_load_n(&g.rate, __ATOMIC_ACQUIRE);
  out->channels = __atomic_load_n(&g.channels, __ATOMIC_ACQUIRE);
  out->bits = __atomic_load_n(&g.bits, __ATOMIC_ACQUIRE);
  out->volume = __atomic_load_n(&g.volume, __ATOMIC_ACQUIRE);
  out->muted = __atomic_load_n(&g.muted, __ATOMIC_ACQUIRE);
  out->synced = __atomic_load_n(&g.sync_valid, __ATOMIC_ACQUIRE);
  out->chunks_total = __atomic_load_n(&g.chunks_total, __ATOMIC_RELAXED);
  out->chunks_dropped = __atomic_load_n(&g.chunks_dropped, __ATOMIC_RELAXED);
  out->tune_ppm = audio_receiver_local_tune_ppm();
  if (g.info_lock) {
    xSemaphoreTake(g.info_lock, portMAX_DELAY);
    snprintf(out->server, sizeof(out->server), "%s", g.server);
    snprintf(out->codec, sizeof(out->codec), "%s", g.codec_name);
    snprintf(out->error, sizeof(out->error), "%s", g.error);
    xSemaphoreGive(g.info_lock);
  }
}
