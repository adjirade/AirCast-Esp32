# DSP tooling (host-side, Rust)

This crate is **host-only**. It is not compiled into the ESP32 firmware.
The firmware stays in C/C++ for stability and real-time performance.

## Build
- With cargo: `cargo build` / `cargo test`
- With blaze (faster, Linux/macOS only): `blaze build` / `blaze test`

## Platform notes
- blaze supports macOS (Apple Silicon) and Linux (x86-64/ARM64). Windows is
  not supported by blaze; on Windows use cargo under WSL or a Linux VM.
- This crate targets the host only; it does not target ESP32 bare metal.
