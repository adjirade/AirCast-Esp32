use airplay_dsp_tools::Biquad;

fn main() {
    // Example: design a 1 kHz peaking filter and print its response.
    let f = Biquad::peaking(48000.0, 1000.0, 1.0, 6.0);
    println!("1 kHz peaking +6 dB:");
    for &freq in &[100.0f32, 500.0, 1000.0, 2000.0, 8000.0] {
        println!("  {:>6.0} Hz -> {:+.2} dB", freq, f.mag_db(freq, 48000.0));
    }
}
