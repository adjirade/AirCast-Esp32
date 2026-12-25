//! Host-side DSP tooling for the airplay-esp32 firmware.
//!
//! This crate is intentionally host-only: it runs on a PC (Linux/macOS) and is
//! used to design filters, generate DSP configuration blobs and run tests.
//! It is NOT compiled into the ESP32 firmware, which stays in C/C++ for
//! stability and real-time performance.

/// A single biquad filter (Direct Form II Transposed).
#[derive(Clone, Copy, Debug)]
pub struct Biquad {
    pub b0: f32,
    pub b1: f32,
    pub b2: f32,
    pub a1: f32,
    pub a2: f32,
    z1: f32,
    z2: f32,
}

impl Biquad {
    pub fn new(b0: f32, b1: f32, b2: f32, a1: f32, a2: f32) -> Self {
        Self { b0, b1, b2, a1, a2, z1: 0.0, z2: 0.0 }
    }

    /// Peaking EQ (constant-Q) biquad coefficients.
    pub fn peaking(fs: f32, f0: f32, q: f32, gain_db: f32) -> Self {
        let a = 10f32.powf(gain_db / 40.0);
        let w0 = 2.0 * core::f32::consts::PI * f0 / fs;
        let cosw = w0.cos();
        let sinw = w0.sin();
        let alpha = sinw / (2.0 * q);
        let b0 = 1.0 + alpha * a;
        let b1 = -2.0 * cosw;
        let b2 = 1.0 - alpha * a;
        let a0 = 1.0 + alpha / a;
        let a1 = -2.0 * cosw;
        let a2 = 1.0 - alpha / a;
        Self::new(b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0)
    }

    pub fn process(&mut self, x: f32) -> f32 {
        let y = self.b0 * x + self.z1;
        self.z1 = self.b1 * x - self.a1 * y + self.z2;
        self.z2 = self.b2 * x - self.a2 * y;
        y
    }

    pub fn reset(&mut self) {
        self.z1 = 0.0;
        self.z2 = 0.0;
    }

    /// Magnitude response in dB at frequency `f` (Hz) for sample rate `fs`.
    pub fn mag_db(&self, f: f32, fs: f32) -> f32 {
        let w = 2.0 * core::f32::consts::PI * f / fs;
        let cosw = w.cos();
        let cos2 = (2.0 * w).cos();
        let num = self.b0 * self.b0 + self.b1 * self.b1 + self.b2 * self.b2
            + 2.0 * (self.b0 * self.b1 + self.b1 * self.b2) * cosw
            + 2.0 * self.b0 * self.b2 * cos2;
        let den = 1.0 + self.a1 * self.a1 + self.a2 * self.a2
            + 2.0 * (self.a1 + self.a1 * self.a2) * cosw
            + 2.0 * self.a2 * cos2;
        10.0 * (num / den).log10()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn peaking_zero_gain_is_unity() {
        let f = Biquad::peaking(48000.0, 1000.0, 1.0, 0.0);
        // At f0 the gain should be ~0 dB
        let g = f.mag_db(1000.0, 48000.0);
        assert!(g.abs() < 0.01, "gain at f0 = {}", g);
    }

    #[test]
    fn peaking_boosts_at_f0() {
        let f = Biquad::peaking(48000.0, 1000.0, 1.0, 6.0);
        let g = f.mag_db(1000.0, 48000.0);
        assert!((g - 6.0).abs() < 0.1, "gain at f0 = {}", g);
    }

    #[test]
    fn process_stable() {
        let mut f = Biquad::peaking(48000.0, 1000.0, 1.0, 3.0);
        // Feed DC; output should settle, not blow up
        let mut last = 0.0;
        for _ in 0..1000 {
            last = f.process(1.0);
        }
        assert!(last.is_finite());
        assert!(last.abs() < 100.0);
    }
}
