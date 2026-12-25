# Changelog

## v4.5.13 - 2026-12-25

### ESP32 firmware

- Added ESP32 Snapcast client for PCM streaming from the phone server.
- Added audio DSP pipeline, biquad filters, dynamics, and bi-amp crossover.
- Added web UI pages for DSP, EQ, and logs.
- Added REW filter import and shared EQ presets.
- Kept AirPlay working with priority when active.
- Stored FIR coefficients in SPIFFS.
- Improved Wi-Fi/Snapcast stability (longer body read timeout).

### Windows app

- Built `SnapcastServerRust.exe` release (WASAPI audio capture + Snapcast server).

### Android app

- Built `SnapcastServer.apk` v1.4 (Rust core, REMOTE_SUBMIX capture, root execution, wake/Wi-Fi locks).
- New modern UI (status card, host card, log panel).

### Release files

- `airplay-esp32_v4.5.13_flash.bin`: merged flash image for ESP32-S3.
- `SnapcastServerRust.exe`: Windows server.
- `SnapcastServer.apk`: Android server.

## Previous versions

See git history and tags for earlier releases.
