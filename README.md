# AirCast ESP32

AirCast is a wireless audio receiver and Snapcast client for ESP32-S3. It plays AirPlay 2 streams, receives Snapcast streams from a phone or PC, and exposes a web UI for EQ, DSP, Wi-Fi, and logs.

<p align="center">
  <img src="images/aircast-hero.jpg" alt="AirCast ESP32 wireless audio receiver" width="100%">
</p>

## Features

- AirPlay 2 receiver with multiroom sync.
- Snapcast client (TCP 1704, PCM/FLAC/OPUS) with clock sync.
- 24-band parametric EQ, crossover, loudness, and stereo routing.
- Web interface for settings, DSP, EQ, Wi-Fi, and logs.
- I2S output for DACs and amplifiers.
- Firmware updates over Wi-Fi.
- Phone audio capture server for Android.
- Windows Snapcast server with WASAPI capture.

## Project parts

- `firmware/`: ESP32-S3 firmware (this repository).
- `testing/SnapcastServerRust.exe`: Windows Snapcast server.
- `testing/android/app/dist/SnapcastServer.apk`: Android Snapcast server app.

## Hardware

<p align="center">
  <img src="images/aircast-wiring.jpg" alt="ESP32-S3 wiring diagram" width="80%">
</p>

Typical build:

- ESP32-S3 board
- I2S DAC or amplifier (MAX98357A, PCM5102A, or similar)
- Speaker and power supply

## Build firmware

```bash
tools/idf/build.sh build
```

Flash the merged image from a release:

```bash
esptool --chip esp32s3 write_flash 0x0 AirCast_v4.5.13_flash.bin
```

Or flash individual files from `build/`.

## Web interface

<p align="center">
  <img src="images/aircast-webui.jpg" alt="AirCast web interface" width="80%">
</p>

Open the device IP in a browser to change Wi-Fi, EQ, DSP, latency, and Snapcast settings.

## Android app

<p align="center">
  <img src="images/aircast-android.jpg" alt="AirCast Android app" width="40%">
</p>

The Android app captures phone audio with `REMOTE_SUBMIX` and streams it to the ESP32 through the Rust Snapcast server.

## Snapcast

Set the ESP32 Snapcast host to your server:

```text
192.168.1.16:1704
```

The Windows and Android apps can both act as Snapcast servers.

## Release files

- `AirCast_v4.5.13_flash.bin`: merged ESP32 flash image.
- `SnapcastServerRust.exe`: Windows server.
- `SnapcastServer.apk`: Android server.

## Credits

Based on the ESP32 AirPlay 2 project by its original authors. AirCast adds Snapcast client support, DSP work, and phone audio capture tools.

## License

See `LICENSE`.
