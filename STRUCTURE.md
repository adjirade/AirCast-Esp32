# Modular Project Structure

This firmware is split into independent components under `components/` and
feature folders under `main/`. Each module can be developed, tested and
replaced without touching the AirPlay protocol stack.

```
components/
  airplay_options/   # menuconfig options (web admin password, etc.)
  ap2_core/          # AirPlay 2 protocol (RTSP, mDNS, HAP, crypto)
  apple_clock/       # sender clock (PTP)
  audio_dsp/         # custom DSP chain (see below), PCM5102A / PAM8406
  fdk_aac/           # AAC decoder
  helpers/           # sockets, DNS, events
  log_stream/        # live log over WebSocket
  ota/               # firmware update
  settings/          # NVS settings
  web_server/        # HTTP server + shared pages/APIs
  wifi/              # WiFi scan/connect

main/
  main.c             # boot orchestration only
  sound_engine.*     # audio engine facade
  web_receiver.c     # web -> audio bridge (EQ, DSP, latency, mute, remote)
  snapcast_client.*  # Snapcast client + AirPlay/Snapcast arbiter
  amp_control.*      # amplifier power
  device_reset.*     # reset flows
  audio/             # decoders, EQ, loudness, playout, DSP hook
  network/           # PTP clock

tools/dsp/           # host-side DSP tooling (Rust, cargo)
tools/idf/           # ESP-IDF wrapper for Windows/Git Bash + build script
tools/dev/           # mock API server used to preview the pages on a PC
data/www/            # embedded web pages
  index.html         # setup: name, Wi-Fi, system, advanced
  dsp.html           # DSP tuning: response graph, meters, every block
  eq.html            # speaker EQ, crossover, loudness (legacy page)
  logs.html          # live logs
```

## Hardware target
- Board: Seeed XIAO ESP32S3
- DAC: PCM5102A (I2S, no MCLK)
- Amplifier: PAM8406 (analog in from the DAC, BTL output)
- I2S pins: BCK=GPIO3, WS=GPIO4, DO=GPIO5, MCLK unused
- Amp control GPIO: GPIO6 (optional)

## audio_dsp
`components/audio_dsp` is the custom signal chain. The ESP-IDF core stays C;
only the host-side tools are Rust.

Speaker routing, the 24-band EQ, the LR2/LR4/LR8 crossover and ISO 226
loudness run before this chain in `audio_eq` / `audio_loudness`.

Signal flow, all float32, stereo interleaved:

1. preamp −6 dB + DC blocker
2. virtual bass (sidechain taken before the subsonic filter)
3. subsonic protection, Butterworth 4th order (cannot be bypassed)
4. transient shaper below 160 Hz
6. dynamic bass (low shelf 160 Hz, follows the playback volume)
7. warmth (even harmonics) + exciter
7b. sub-harmonic synthesizer (octave divider of the 80–130 Hz bass band)
8. stereo width / ambience / mono
8b. all-pass phase alignment, 2 bands
8c. crosstalk cancellation (inverted delayed cross feed, 20–500 µs)
9. two-band DRC, crossover LR4 180 Hz
9c. auto level: slow RMS leveler (150 ms attack, 1.5 s release, -50 dBFS gate)
10. limiter, 1.5 ms lookahead, ceiling −1 dBFS, hard clamp

Real-time rules: no malloc, no logging, no flash access and no blocking lock
inside `audio_dsp_process()`. Parameters are designed on the web task and
published through a seqlock; the audio task copies them and ramps the
coefficients over ~30 ms, so a slider never clicks. Every block except the
subsonic filter and the limiter's safety clamp has an on/off flag.
Settings are saved to NVS 1.5 s after the last change (debounced).

Files:
- `src/audio_dsp.c` — chain, parameters, presets, NVS, metering
- `src/dsp_biquad.c` — RBJ designs + coefficient smoothing (kernel: esp-dsp
  `dsps_biquad_sf32_ansi` / `dsps_biquad_f32_ansi`)
- `src/dsp_dynamics.c` — envelopes, compressor curve, lookahead limiter

HTTP API (registered by `main/web_receiver.c`):

| Method, URI | Purpose |
|---|---|
| GET `/api/dsp` | every parameter + preset names |
| POST `/api/dsp` | partial update of the same object |
| POST `/api/dsp/preset` | `{"preset":0..4}` or `{"name":"Night"}` |
| GET `/api/dsp/stats` | CPU, block time, levels, gain reduction |

Pages: `/dsp` is the tuning page. It contains the DSP chain, the speaker EQ,
crossover and loudness controls (loaded by `data/www/eq.js`). `/eq` redirects
to `/dsp#speaker`.

## Snapcast
`main/snapcast_client.c` makes the speaker a Snapcast client (binary protocol
over TCP 1704): Hello -> ServerSettings -> CodecHeader -> WireChunk, plus Time
sync every second and the median clock offset. Codecs: PCM (`pcm`), FLAC
(`flac`) and Opus (`opus`) via `esp_audio_codec`. Decoded stereo PCM goes to
the local PCM ring of `audio_receiver`, so Snapcast uses the same EQ, loudness,
DSP chain and limiter as AirPlay.

- Server address: `GET/POST /api/snapcast` (`{"host":"192.168.1.12"}` or
  `{"host":""}`). Empty means auto-discovery of `_snapcast._tcp` via mDNS.
- AirPlay always wins: while AirPlay plays (`!audio_receiver_is_idle()`) the
  Snapcast socket is closed and the local path stops. When AirPlay is idle the
  client reconnects and plays the server stream again.
- The playback task queues decoded chunks by server timestamp and writes each
  chunk into the ring just ahead of its scheduled time (`bufferMs - latency`),
  so multiroom sync follows the Snapcast server clock.

## Build
```
tools/idf/build.sh              # build
tools/idf/build.sh flash COM5   # build, flash and monitor
```
ESP-IDF and the toolchain store live inside the project in `.tools/`
(`esp-idf-v6.1`, `espressif`, `chrome-test`), which is gitignored;
`tools/idf/env.sh` points at them and nothing is installed outside the project.
