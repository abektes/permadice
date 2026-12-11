#!/usr/bin/env python3
"""
Immutable Anti-Goodhart DSP verification suite for Permadice (Zone 1).
Enforces every gate in dsp-spec.md and Chapters 4, 6, 9, 11, 12 of DSP for Vibecoders.

Usage:
    python3 tests/verify_dsp.py /path/to/dsp_runner
"""

import os
import subprocess
import sys
import tempfile
import numpy as np

RUNNER = sys.argv[1] if len(sys.argv) > 1 else "./build/PermadiceDspRunner"


def run_core(stereo_in: np.ndarray, sr: float = 48000.0, params=None, draw=None,
             blocks=(512,), seed: int = 0x123456789ABCDEF0, sweep=None) -> np.ndarray:
    """Invoke dsp_runner on float32 stereo array shape (N, 2); returns float32 (N, 2)."""
    params = params or {}
    draw = draw or {}
    with tempfile.TemporaryDirectory() as td:
        in_p = os.path.join(td, "in.f32")
        out_p = os.path.join(td, "out.f32")
        np.ascontiguousarray(stereo_in, dtype=np.float32).tofile(in_p)
        cmd = [
            RUNNER, "--mode", "process",
            "--in", in_p, "--out", out_p,
            "--sr", str(sr),
            "--seed", str(seed),
            "--blocks", ",".join(str(b) for b in blocks),
        ]
        for k, v in params.items():
            cmd += ["--param", f"{k}={v}"]
        for k, v in draw.items():
            cmd += ["--draw", f"{k}={v}"]
        if sweep is not None:
            cmd += [
                "--sweep-param", sweep["param"],
                "--sweep-start", str(sweep["start"]),
                "--sweep-end", str(sweep.get("end", sweep["start"])),
                "--sweep-from", str(sweep["from"]),
                "--sweep-to", str(sweep["to"]),
            ]
            if "reenable" in sweep:
                cmd += [
                    "--sweep-reenable", str(sweep["reenable"]),
                    "--sweep-reenable-to", str(sweep["reenable_to"]),
                ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(f"dsp_runner failed ({res.returncode}): {res.stderr}")
        out = np.fromfile(out_p, dtype=np.float32).reshape(-1, 2)
        return out


def blackman_harris_fft_db(x: np.ndarray, fs: float):
    N = len(x)
    k = np.arange(N)
    w = (0.35875
         - 0.48829 * np.cos(2.0 * np.pi * k / N)
         + 0.14128 * np.cos(4.0 * np.pi * k / N)
         - 0.01168 * np.cos(6.0 * np.pi * k / N))
    spec = np.fft.rfft(x * w)
    mag = np.abs(spec) / (np.sum(w) / 2.0)
    db = 20.0 * np.log10(np.maximum(mag, 1e-15))
    freqs = np.fft.rfftfreq(N, 1.0 / fs)
    return freqs, db


def biquad_hpf_2khz(x: np.ndarray, fs: float) -> np.ndarray:
    """2nd-order Butterworth HPF at 2 kHz in pure NumPy/Python for slew/click detection."""
    fc = 2000.0
    w0 = 2.0 * np.pi * fc / fs
    c = np.cos(w0)
    s = np.sin(w0)
    alpha = s / np.sqrt(2.0)
    b0 = (1.0 + c) * 0.5
    b1 = -(1.0 + c)
    b2 = (1.0 + c) * 0.5
    a0 = 1.0 + alpha
    a1 = -2.0 * c
    a2 = 1.0 - alpha
    b0 /= a0; b1 /= a0; b2 /= a0; a1 /= a0; a2 /= a0
    y = np.zeros_like(x, dtype=np.float64)
    z1 = 0.0; z2 = 0.0
    for i, xi in enumerate(x):
        yi = b0 * xi + z1
        z1 = b1 * xi - a1 * yi + z2
        z2 = b2 * xi - a2 * yi
        y[i] = yi
    return y


failures = []


def check(name: str, passed: bool, detail: str):
    tag = "PASS" if passed else "FAIL"
    print(f"[{tag}] {name}: {detail}")
    if not passed:
        failures.append(f"{name}: {detail}")


# ---------------------------------------------------------------------------
# Gate 1A: Single-Tone Aliasing (15 kHz @ -1 dBFS, max +15 dB Distortion drive)
# ---------------------------------------------------------------------------
def test_single_tone_aliasing():
    for sr in (44100.0, 48000.0, 96000.0, 192000.0):
        N = 16384
        f0 = 15000.0
        amp = 10.0 ** (-1.0 / 20.0)
        sig = amp * np.sin(2.0 * np.pi * f0 * np.arange(N) / sr)
        stereo = np.stack([sig, sig], axis=1)
        out = run_core(
            stereo, sr=sr,
            params={"distortion": 1.0, "freeze": 1.0},
            draw={"driveDb": 15.0, "distMakeup": 1.0, "hot": 1.0},
        )
        freqs, db = blackman_harris_fft_db(out[2048:2048 + 8192, 0].astype(np.float64), sr)
        mask = (freqs > 50.0) & (freqs < min(22000.0, sr * 0.48))
        for h in range(1, 20, 2):
            mask &= (np.abs(freqs - h * f0) > 180.0)
        peak_db = float(np.max(db[mask]))
        peak_hz = float(freqs[mask][np.argmax(db[mask])])
        check(
            f"Single-Tone Aliasing (15kHz @ {sr/1000:.1f}kHz, +15dB)",
            peak_db <= -70.0,
            f"worst alias = {peak_db:.2f} dBFS @ {peak_hz:.1f} Hz (limit <= -70.0 dBFS)",
        )


# ---------------------------------------------------------------------------
# Gate 1B: HIIR Resampler Passband Flatness (DC .. 0.40 fs, within +-0.1 dB)
# ---------------------------------------------------------------------------
def test_hiir_passband_flatness():
    for sr, os_factor in ((48000.0, 8), (96000.0, 4), (192000.0, 2)):
        N = 4096
        # Low-amplitude impulse (-36 dBFS) stays in the linear regime of tanh (tanh(x)/x > 0.99992)
        amp = 10.0 ** (-36.0 / 20.0)
        sig = np.zeros((N, 2), dtype=np.float32)
        sig[128, :] = amp
        out = run_core(
            sig, sr=sr,
            params={"distortion": 1.0, "freeze": 1.0},
            draw={"driveDb": 0.0, "distMakeup": 1.0, "hot": 0.0},
        )
        imp = out[128:128 + 1024, 0].astype(np.float64) / amp
        H = np.fft.rfft(imp, 4096)
        freqs = np.fft.rfftfreq(4096, 1.0 / sr)
        pb_mask = freqs <= 0.40 * sr
        # In the linear limit, ADAA1's 2-point ramp average has exact transfer |cos(pi*f / (M*fs))|.
        # Factoring out that analytical ADAA1 term isolates the HIIR resampler passband directly.
        adaa_lin = np.cos(np.pi * freqs[pb_mask] / (os_factor * sr))
        hiir_mag_db = 20.0 * np.log10(np.maximum(np.abs(H[pb_mask]) / adaa_lin, 1e-15))
        max_dev = float(np.max(np.abs(hiir_mag_db)))
        # Also verify raw end-to-end audible band (DC..18 kHz) stays flat within +-0.15 dB.
        aud_mask = freqs <= 18000.0
        raw_aud_db = 20.0 * np.log10(np.maximum(np.abs(H[aud_mask]), 1e-15))
        max_aud_dev = float(np.max(np.abs(raw_aud_db)))
        check(
            f"HIIR Passband Flatness ({os_factor}x @ {sr/1000:.0f}kHz, DC..0.40fs)",
            max_dev <= 0.1 and max_aud_dev <= 0.15,
            f"HIIR dev = {max_dev:.5f} dB (limit <= 0.10 dB), raw DC..18kHz = {max_aud_dev:.4f} dB (limit <= 0.15 dB)",
        )


# ---------------------------------------------------------------------------
# Gate 1C: Two-Tone IMD Characterization (18.5 + 19.5 kHz @ -6 dBFS each)
# ---------------------------------------------------------------------------
def test_two_tone_imd():
    sr = 48000.0
    N = 16384
    f1, f2 = 18500.0, 19500.0
    amp = 10.0 ** (-6.0 / 20.0)
    t = np.arange(N) / sr
    sig = amp * (np.sin(2.0 * np.pi * f1 * t) + np.sin(2.0 * np.pi * f2 * t))
    out = run_core(
        np.stack([sig, sig], axis=1), sr=sr,
        params={"distortion": 1.0, "freeze": 1.0},
        draw={"driveDb": 12.0, "distMakeup": 1.0, "hot": 1.0},
    )
    freqs, db = blackman_harris_fft_db(out[2048:2048 + 8192, 0].astype(np.float64), sr)
    mask = (freqs > 50.0) & (freqs < 22500.0)
    legit = [f1, f2]
    for k in range(1, 10):
        legit.append(abs((k + 1) * f1 - k * f2))
        legit.append(abs((k + 1) * f2 - k * f1))
    for lf in legit:
        if 0.0 < lf < sr / 2.0:
            mask &= (np.abs(freqs - lf) > 180.0)
    peak_db = float(np.max(db[mask]))
    peak_hz = float(freqs[mask][np.argmax(db[mask])])
    check(
        "Two-Tone IMD Non-Baseband Aliasing (18.5+19.5kHz)",
        peak_db <= -70.0,
        f"worst folded spur = {peak_db:.2f} dBFS @ {peak_hz:.1f} Hz (limit <= -70.0 dBFS)",
    )


# ---------------------------------------------------------------------------
# Gate 2: Clean Headroom Sweep (-60 to +24 dBFS, distortion = 0)
# ---------------------------------------------------------------------------
def test_clean_headroom():
    sr = 48000.0
    levels_db = np.arange(-60.0, 27.0, 6.0)
    max_err_db = 0.0
    for lvl_db in levels_db:
        amp = 10.0 ** (lvl_db / 20.0)
        t = np.arange(4096) / sr
        sig = amp * np.sin(2.0 * np.pi * 1000.0 * t)
        out = run_core(
            np.stack([sig, sig], axis=1), sr=sr,
            params={"volume": 0.5, "panorama": 0.5, "freeze": 1.0},
            draw={"volumeDb": -6.0, "panOffset": 0.0},
        )
        rms_in = np.sqrt(np.mean(sig[1024:] ** 2))
        rms_out = np.sqrt(np.mean(out[1024:, 0].astype(np.float64) ** 2))
        gain_db = 20.0 * np.log10(max(rms_out, 1e-15) / max(rms_in, 1e-15))
        max_err_db = max(max_err_db, abs(gain_db - (-6.0)))
    check(
        "Clean Float Headroom (-60 to +24 dBFS)",
        max_err_db <= 0.05,
        f"max linearity error = {max_err_db:.4f} dB (limit <= 0.05 dB)",
    )


# ---------------------------------------------------------------------------
# Gate 3: Fractional Delay HF Flatness (Timing at t = 0.5 fractional)
# ---------------------------------------------------------------------------
def test_fractional_delay_hf():
    sr = 48000.0
    N = 8192
    f0 = 12000.0  # fs/4: worst-case -3.01 dB droop for linear interpolation
    sig = 0.5 * np.sin(2.0 * np.pi * f0 * np.arange(N) / sr)
    delay_ms = 10.5 * 1000.0 / sr
    out = run_core(
        np.stack([sig, sig], axis=1), sr=sr,
        params={"timing": 0.5, "freeze": 1.0},
        draw={"delayMs": delay_ms},
    )
    rms_in = np.sqrt(np.mean(sig[2048:] ** 2))
    rms_out = np.sqrt(np.mean(out[2048:, 0].astype(np.float64) ** 2))
    droop_db = 20.0 * np.log10(max(rms_out, 1e-15) / rms_in)
    check(
        "Fractional Delay HF Preservation (12kHz @ t=0.5)",
        droop_db >= -1.2,
        f"attenuation = {droop_db:.2f} dB (linear = -3.01 dB, cubic >= -1.2 dB)",
    )


# ---------------------------------------------------------------------------
# Gate 4: Slew-Rate & Modulation Click Detector (every knob across 0% + mix)
# ---------------------------------------------------------------------------
def test_modulation_clicks():
    sr = 48000.0
    N = 14000
    t = np.arange(N) / sr
    sig = 0.5 * np.sin(2.0 * np.pi * 440.0 * t)
    stereo = np.stack([sig, sig], axis=1)

    # (label, base_params, draw, sweep_dict)
    cases = [
        ("volume 0->1",          {},               {"volumeDb": -18.0},
         {"param": "volume",     "start": 6000, "end": 6000, "from": 0.0, "to": 1.0}),
        ("volume 1->0",          {},               {"volumeDb": -18.0},
         {"param": "volume",     "start": 6000, "end": 6000, "from": 1.0, "to": 0.0}),
        ("panorama 0->1",        {},               {"panOffset": 0.85},
         {"param": "panorama",   "start": 6000, "end": 6000, "from": 0.0, "to": 1.0}),
        ("panorama 1->0",        {},               {"panOffset": 0.85},
         {"param": "panorama",   "start": 6000, "end": 6000, "from": 1.0, "to": 0.0}),
        ("distortion 0->1",      {},               {"driveDb": 12.0, "distMakeup": 0.75},
         {"param": "distortion", "start": 6000, "end": 6000, "from": 0.0, "to": 1.0}),
        ("distortion 1->0",      {},               {"driveDb": 12.0, "distMakeup": 0.75},
         {"param": "distortion", "start": 6000, "end": 6000, "from": 1.0, "to": 0.0}),
        ("distortion mid-fade re-enable", {},      {"driveDb": 12.0, "distMakeup": 0.75},
         {"param": "distortion", "start": 6000, "end": 6000, "from": 1.0, "to": 0.0,
          "reenable": 6128, "reenable_to": 1.0}),
        ("timing 0->1",          {},               {"delayMs": 12.3},
         {"param": "timing",     "start": 6000, "end": 6000, "from": 0.0, "to": 1.0}),
        ("timing 1->0",          {},               {"delayMs": 12.3},
         {"param": "timing",     "start": 6000, "end": 6000, "from": 1.0, "to": 0.0}),
        ("ambience 0->1",        {},               {"ambWet": 0.55, "ambFeedback": 0.88, "ambDamp": 0.30, "ambPreDelayMs": 10.0, "ambEarlyGain": 0.7},
         {"param": "ambience",   "start": 6000, "end": 6000, "from": 0.0, "to": 1.0}),
        ("ambience 1->0",        {},               {"ambWet": 0.55, "ambFeedback": 0.88, "ambDamp": 0.30, "ambPreDelayMs": 10.0, "ambEarlyGain": 0.7},
         {"param": "ambience",   "start": 6000, "end": 6000, "from": 1.0, "to": 0.0}),
        ("pitch 0->1",           {},               {"pitchCents": 300.0},
         {"param": "pitch",      "start": 6000, "end": 6000, "from": 0.0, "to": 1.0}),
        ("pitch 1->0",           {},               {"pitchCents": 300.0},
         {"param": "pitch",      "start": 6000, "end": 6000, "from": 1.0, "to": 0.0}),
        ("formant 0->1",         {},               {"formantOctaves": 0.7},
         {"param": "formant",    "start": 6000, "end": 6000, "from": 0.0, "to": 1.0}),
        ("formant 1->0",         {},               {"formantOctaves": 0.7},
         {"param": "formant",    "start": 6000, "end": 6000, "from": 1.0, "to": 0.0}),
        ("mix ramp 0->1",        {"volume": 1.0},  {"volumeDb": -18.0},
         {"param": "mix",        "start": 6000, "end": 7200, "from": 0.0, "to": 1.0}),
        ("mix step 1->0",        {"volume": 1.0},  {"volumeDb": -18.0},
         {"param": "mix",        "start": 6000, "end": 6000, "from": 1.0, "to": 0.0}),
    ]
    for label, base_p, draw, sweep in cases:
        params = {"freeze": 1.0, "smooth": 0.1}
        params.update(base_p)
        out = run_core(
            stereo, sr=sr,
            params=params,
            draw=draw,
            blocks=(64,),
            sweep=sweep,
        )
        hp = biquad_hpf_2khz(out[:, 0].astype(np.float64), sr)
        before_pk = float(np.max(np.abs(hp[2000:5500])))
        after_pk  = float(np.max(np.abs(hp[9500:13500])))
        trans_pk  = float(np.max(np.abs(hp[5800:8500])))
        base_pk = max(before_pk, after_pk)
        limit = base_pk * 1.35 + 0.008
        check(
            f"Click Detector ({label})",
            trans_pk <= limit,
            f"transition HPF peak = {trans_pk:.5f} (limit <= {limit:.5f}, before={before_pk:.5f}, after={after_pk:.5f})",
        )


# ---------------------------------------------------------------------------
# Gate 5: Randomized Prime Block-Size Invariance
# ---------------------------------------------------------------------------
def test_prime_block_invariance():
    sr = 48000.0
    rng = np.random.default_rng(42)
    N = 48000
    t = np.arange(N) / sr
    noise = 0.15 * rng.standard_normal((N, 2))
    sweep = 0.25 * np.sin(2.0 * np.pi * (200.0 + 4000.0 * t) * t)[:, None]
    impulses = np.zeros((N, 2))
    for k in range(1000, N, 6000):
        impulses[k:k+64] = 0.5 * np.exp(-np.arange(64) / 12.0)[:, None]
    sig = (noise + sweep + impulses).astype(np.float32)

    params = {
        "pitch": 0.6, "formant": 0.6, "timing": 0.5, "distortion": 0.6,
        "volume": 0.5, "panorama": 0.5, "ambience": 0.6, "mix": 0.75,
        "smooth": 0.15, "trigger": 0,
    }
    ref = run_core(sig, sr=sr, params=params, blocks=(4096,))
    primes = (1, 3, 7, 13, 37, 113, 257, 512)
    chunked = run_core(sig, sr=sr, params=params, blocks=primes)
    max_diff = float(np.max(np.abs(ref - chunked)))
    diff_db = 20.0 * np.log10(max(max_diff, 1e-15))
    check(
        "Prime Block-Size Invariance (1,3,7,13,37,113,257,512 vs 4096)",
        max_diff <= 1e-5,
        f"max residual = {max_diff:.2e} ({diff_db:.1f} dBFS, limit <= 1e-5 / -100 dBFS)",
    )


# ---------------------------------------------------------------------------
# Gate 6: STFT Formant Identity Reconstruction (44.1..192 kHz, null <= -120 dBFS)
# ---------------------------------------------------------------------------
def test_stft_identity():
    for sr, lat in ((44100.0, 256), (48000.0, 256), (96000.0, 512), (192000.0, 1024)):
        rng = np.random.default_rng(7)
        N = 16384
        sig = (0.4 * rng.standard_normal((N, 2))).astype(np.float32)
        out = run_core(
            sig, sr=sr,
            params={"formant": 0.5, "freeze": 1.0},
            draw={"formantOctaves": 0.0},
            blocks=(73, 199, 509),
        )
        ref = sig[2048:N - lat]
        test = out[2048 + lat:N]
        res = float(np.max(np.abs(ref - test)))
        res_db = 20.0 * np.log10(max(res, 1e-15))
        check(
            f"STFT Identity Reconstruction ({sr/1000:.1f}kHz, lat={lat})",
            res_db <= -120.0,
            f"null residual = {res_db:.2f} dBFS (limit <= -120.0 dBFS)",
        )


# ---------------------------------------------------------------------------
# Gate 7A: Multi-Sample-Rate Reverb Damping Parity (48 vs 192 kHz)
# ---------------------------------------------------------------------------
def test_multi_sr_reverb_parity():
    ratios_db = {}
    for sr in (48000.0, 192000.0):
        N = int(0.8 * sr)
        sig = np.zeros((N, 2), dtype=np.float32)
        rng = np.random.default_rng(123)
        burst = int(0.002 * sr)
        sig[:burst] = 0.5 * rng.standard_normal((burst, 2))
        out = run_core(
            sig, sr=sr,
            params={"ambience": 1.0, "freeze": 1.0},
            draw={"ambWet": 0.6, "ambFeedback": 0.88, "ambDamp": 0.42, "ambPreDelayMs": 10.0, "ambEarlyGain": 0.6},
        )
        s0, s1 = int(0.15 * sr), int(0.45 * sr)
        tail = out[s0:s1, 0].astype(np.float64)
        spec = np.abs(np.fft.rfft(tail * np.hanning(len(tail)))) ** 2
        freqs = np.fft.rfftfreq(len(tail), 1.0 / sr)
        e_mid = float(np.mean(spec[(freqs >= 1000.0) & (freqs <= 3000.0)]))
        e_hi  = float(np.mean(spec[(freqs >= 7000.0) & (freqs <= 12000.0)]))
        ratios_db[sr] = 10.0 * np.log10(max(e_hi, 1e-18) / max(e_mid, 1e-18))

    delta_db = abs(ratios_db[192000.0] - ratios_db[48000.0])
    check(
        "Multi-SR Reverb Damping Parity (48kHz vs 192kHz)",
        delta_db <= 2.5,
        f"HF/Mid tail tilt: 48k={ratios_db[48000.0]:.2f} dB, 192k={ratios_db[192000.0]:.2f} dB (delta={delta_db:.2f} dB, limit <= 2.5 dB)",
    )


# ---------------------------------------------------------------------------
# Gate 7B: Multi-Sample-Rate Formant Spectral Centroid Parity (48 / 96 / 192 kHz)
# ---------------------------------------------------------------------------
def test_multi_sr_formant_parity():
    centroids = {}
    for sr in (48000.0, 96000.0, 192000.0):
        dur = 0.25
        N = int(dur * sr)
        t = np.arange(N) / sr
        # Band-limited vocal-like harmonic complex (f0=220 Hz, resonant bump around 1.2 kHz, band-limited <= 10 kHz)
        x = np.zeros(N, dtype=np.float64)
        for h in range(1, 46):
            fh = h * 220.0
            env = 1.0 / (1.0 + ((fh - 1200.0) / 450.0) ** 2) + 0.35 / (1.0 + ((fh - 2800.0) / 600.0) ** 2)
            x += env * np.sin(2.0 * np.pi * fh * t)
        x = (0.3 * x / np.max(np.abs(x))).astype(np.float32)
        out = run_core(
            np.stack([x, x], axis=1), sr=sr,
            params={"formant": 1.0, "freeze": 1.0},
            draw={"formantOctaves": 0.75},
        )
        seg = out[int(0.05 * sr):int(0.22 * sr), 0].astype(np.float64)
        spec = np.abs(np.fft.rfft(seg * np.hanning(len(seg)))) ** 2
        freqs = np.fft.rfftfreq(len(seg), 1.0 / sr)
        band = (freqs >= 150.0) & (freqs <= 16000.0)
        centroids[sr] = float(np.sum(freqs[band] * spec[band]) / np.maximum(np.sum(spec[band]), 1e-18))

    ref = centroids[48000.0]
    max_pct = max(abs(centroids[96000.0] - ref), abs(centroids[192000.0] - ref)) / ref * 100.0
    check(
        "Multi-SR Formant Spectral Centroid Parity (48/96/192kHz)",
        max_pct <= 8.0,
        f"centroids: 48k={centroids[48000.0]:.0f}Hz, 96k={centroids[96000.0]:.0f}Hz, 192k={centroids[192000.0]:.0f}Hz (max drift={max_pct:.2f}%, limit <= 8.0%)",
    )


# ---------------------------------------------------------------------------
# Gate 8: NaN / Inf / Extreme Transient Chaos Resilience
# ---------------------------------------------------------------------------
def test_chaos_resilience():
    sr = 48000.0
    N = 16384
    sig = np.zeros((N, 2), dtype=np.float32)
    sig[100, :] = np.nan
    sig[200, :] = np.inf
    sig[300, :] = -np.inf
    sig[400, :] = 1e6
    sig[1000:4000, :] = 0.3 * np.sin(2.0 * np.pi * 440.0 * np.arange(3000) / sr)[:, None]

    out = run_core(
        sig, sr=sr,
        params={
            "pitch": 0.8, "formant": 0.8, "timing": 0.7, "distortion": 1.0,
            "volume": 0.5, "panorama": 0.6, "ambience": 0.8, "mix": 1.0,
        },
        blocks=(64,),
    )
    finite_ok = bool(np.all(np.isfinite(out)))
    recovered = float(np.max(np.abs(out[2000:4000]))) > 0.01 if finite_ok else False
    check(
        "Chaos Resilience (NaN/Inf/+120dBFS injection)",
        finite_ok and recovered,
        f"all_finite={finite_ok}, recovered_signal={recovered}",
    )


# ---------------------------------------------------------------------------
# Gate 9: Live Sample-Rate Switch Stress
# ---------------------------------------------------------------------------
def test_live_sr_switch():
    res = subprocess.run([RUNNER, "--mode", "live_sr"], capture_output=True, text=True)
    check(
        "Live SR Switch (44.1..192 kHz)",
        res.returncode == 0,
        (res.stdout + res.stderr).strip(),
    )


def main():
    print(f"=== Permadice Anti-Goodhart DSP Verification ({RUNNER}) ===")
    test_single_tone_aliasing()
    test_hiir_passband_flatness()
    test_two_tone_imd()
    test_clean_headroom()
    test_fractional_delay_hf()
    test_modulation_clicks()
    test_prime_block_invariance()
    test_stft_identity()
    test_multi_sr_reverb_parity()
    test_multi_sr_formant_parity()
    test_chaos_resilience()
    test_live_sr_switch()
    print("=" * 64)
    if failures:
        print(f"FAILED: {len(failures)} gate(s) failed.")
        sys.exit(1)
    print("ALL ANTI-GOODHART GATES PASSED.")


if __name__ == "__main__":
    main()
