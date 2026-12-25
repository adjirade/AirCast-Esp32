"""Preview the embedded web pages on a PC.

    python tools/dev/mock_web.py [port]
    open http://127.0.0.1:8081/dsp

Serves data/www and fakes the firmware APIs with the firmware defaults so the
layout and the graphs can be checked without a board.
"""

import http.server
import json
import os
import socketserver
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "data", "www")

DSP = {
    "success": True,
    "version": "1.0.0",
    "presets": ["Flat", "Horeg Punch", "Immersive", "Vocal", "Night"],
    "enabled": True,
    "mute": False,
    "master_gain_db": 0.0,
    "preamp_db": -6.0,
    "dc_blocker": True,
    "vb_enabled": True,
    "vb_mix_db": -7.0,
    "vb_freq_low_hz": 45.0,
    "vb_freq_high_hz": 95.0,
    "vb_drive": 2.5,
    "vb_bias": 0.3,
    "subsonic_hz": 95.0,
    "transient_enabled": True,
    "transient_amount_db": 1.9,
    "transient_crossover_hz": 160.0,
    "dyn_bass_enabled": True,
    "dyn_bass_max_db": 4.0,
    "sub_enabled": False,
    "sub_mix_db": -9.0,
    "sub_freq_low_hz": 80.0,
    "sub_freq_high_hz": 130.0,
    "allpass_enabled": False,
    "allpass_freq_hz": [300.0, 1200.0],
    "allpass_q": [1.0, 1.0],
    "xtc_enabled": False,
    "xtc_delay_us": 150.0,
    "xtc_gain": 0.35,
    "xtc_hp_hz": 250.0,
    "warmth_enabled": True,
    "warmth_amount": 0.05,
    "exciter_enabled": True,
    "exciter_mix": 0.15,
    "exciter_hz": 4500.0,
    "stereo_mode": "stereo",
    "width": 1.3,
    "ambience_enabled": False,
    "ambience_mix": 0.08,
    "drc_enabled": True,
    "drc_crossover_hz": 180.0,
    "drc_low": {"threshold_db": -14.0, "ratio": 4.0, "attack_ms": 10.0,
                "release_ms": 100.0, "knee_db": 6.0},
    "drc_high": {"threshold_db": -12.0, "ratio": 2.0, "attack_ms": 5.0,
                 "release_ms": 150.0, "knee_db": 6.0},
    "agc_enabled": False,
    "agc_target_db": -18.0,
    "agc_max_boost_db": 6.0,
    "agc_max_cut_db": 6.0,
    "limiter_enabled": True,
    "limiter_ceiling_db": -1.0,
    "limiter_release_ms": 60.0,
    "soft_mute_db": -60.0,
}

STATS = {
    "success": True, "running": True, "block_ms": 10.88, "cpu_us": 742.0,
    "cpu_pct": 6.8, "in_db": -12.4, "out_db": -3.1, "rms_l_db": -18.2,
    "rms_r_db": -19.6, "limiter_gr_db": -1.8, "drc_gr_db": -3.2,
    "agc_gain_db": 0.0,
}

INFO = {
    "success": True,
    "info": {
        "ip": "192.168.1.50", "mac": "AA:BB:CC:DD:EE:FF",
        "device_name": "Living Room", "wifi_connected": True,
        "free_heap": 152000, "firmware_version": "v4.5.13",
        "uptime_s": 3725, "reset_reason": "Power on", "wifi_ssid": "Home",
        "wifi_rssi": -55, "wifi_channel": 6, "wifi_phy": "11n",
        "wifi_bssid": "AA:BB:CC:DD:EE:FF",
    },
}

EQ = {
    "success": True, "enabled": True, "channel_mode": "stereo",
    "output_mode": "mono", "tweeter_output": "left", "crossover_hz": 2500,
    "crossover_slope_db": 24, "left_preamp_db": 0, "right_preamp_db": 0,
    "shared_preamp_db": 0, "legacy_output_eq": False, "left_filters": [],
    "right_filters": [], "shared_filters": [], "left_invert": False,
    "right_invert": False, "left_delay_ms": 0, "right_delay_ms": 0,
    "left_muted": False, "right_muted": False,
}

LOUD = {
    "success": True, "enabled": True, "reference_db": 5, "reference_max_db": 20,
    "output_db": -10.0, "correction_db": 5.0, "sample_rate": 44100,
    "low": {"hz": 100, "slope": 0.5, "db_per_db": 0.5},
    "high": {"hz": 8000, "slope": 0.5, "db_per_db": 0.3},
}

PAGES = {"/": "/index.html", "/dsp": "/dsp.html", "/eq": "/dsp.html", "/logs": "/logs.html"}


class Handler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=ROOT, **kwargs)

    def log_message(self, *args):
        pass

    def _json(self, obj, code=200):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        path = self.path.split("?")[0]
        if path.startswith("/api/dsp/stats"):
            return self._json(STATS)
        if path.startswith("/api/dsp"):
            return self._json(DSP)
        if path.startswith("/api/eq"):
            return self._json(EQ)
        if path.startswith("/api/audio/loudness"):
            return self._json(LOUD)
        if path.startswith("/api/audio/latency"):
            return self._json({"success": True, "latency_us": 450, "default_us": 450,
                               "measure_available": False})
        if path.startswith("/api/system/info"):
            return self._json(INFO)
        if path.startswith("/api/wifi/scan"):
            return self._json({"success": True, "networks": [
                {"ssid": "Home", "rssi": -45}, {"ssid": "Guest", "rssi": -70},
                {"ssid": "Kantor", "rssi": -82}]})
        if path in PAGES:
            self.path = PAGES[path]
        return super().do_GET()

    def do_POST(self):
        n = int(self.headers.get("Content-Length", 0))
        if n:
            self.rfile.read(n)
        return self._json({"success": True})


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8081
    socketserver.TCPServer.allow_reuse_address = True
    with socketserver.TCPServer(("127.0.0.1", port), Handler) as httpd:
        print(f"preview http://127.0.0.1:{port}/  (pages: /, /dsp, /eq, /logs)")
        httpd.serve_forever()
