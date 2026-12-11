# Permadice DSP Specification (`dsp-spec.md`)

Human-locked engineering contract for `randomize-core/` (Zone 1) and `targets/vst3/` (Zone 2).
No DSP code or test threshold may be weakened to pass a measurement; defects must be fixed in `randomize-core/`.

---

## 1. Signal Flow & Topology

### DSP Chain Order (per stereo frame)
```
Input (L, R)
  │
  ├──► [Dry Path] ──► PDC Delay Ring (D_active samples) ──────────────────────┐
  │                                                                            │
  └──► [Wet Path]                                                              │
         1. Timing       (dual-tap Cubic Hermite fractional delay, 0..160 ms)  │
         2. Pitch        (pitch-synchronous Cubic Hermite shifter, L/R locked) │
         3. Formant      (stereo-envelope WOLA cepstral warp, 75% COLA Hann)   │
         4. Distortion   (adaptive 8x/4x/2x HIIR + overflow-proof ADAA1 tanh)  │
         5. Volume       (per-draw attenuation, -28..0 dB)                     │
         6. Panorama     (constant-sum stereo pan: L = 1 - u, R = 1 + u)       │
         7. Ambience     (600 Hz HPF → pre-delay → 3 early taps → 4 damped     │
                          combs → 2 Schroeder allpass diffusers)               │
         │                                                                     │
         ▼                                                                     ▼
   [Wet Pad Ring (D_active - D_core)] ──► Linear Dry/Wet Mix ──► Bypass Xfade ──► Output (L, R)
```

> **Note on UI order vs DSP order:** The editor groups controls left-to-right by sonic character (`Formant, Pitch, Time, Distortion, Pan, Ambience, Volume`). The DSP chain intentionally places `Timing → Pitch → Formant` first (time/spectral transforms before saturation), `Volume` before `Ambience` (quiet ghost hits feed proportionally less reverb), and `Ambience` last so room tails ring naturally across stereo panorama.

---

## 2. Supported Sample Rates & Headroom

- **Supported sample rates:** `44.1, 48, 88.2, 96, 176.4, 192 kHz` (internal floor `8,000 Hz`).
- **Clean float headroom:** When `distortion == 0`, the processor passes signals up to at least `+24 dBFS` (`15.85` linear) without unintended clipping or non-finite values.
- **Unity gain at neutral:** When all 7 module amounts are `0.0` (and fade-outs have settled), `Output == Input` bit-for-bit with `0` latency.
- **Panorama law (intentional):** Constant-sum `L = 1 - u`, `R = 1 + u` (`u ∈ [-1, +1]`), preserving exact `0 dB` mono-sum `(L + R) / 2` across all pan positions while allowing up to `+6.02 dB` peak on the panned channel within floating-point headroom.
- **Non-finite input policy:** `clampf` and module entry points never propagate `NaN`/`Inf` into recursive filter, envelope, delay, or FFT state.

---

## 3. Sample-Rate Scaling & Latency (PDC)

Let `srScale = 1` for `fs ≤ 56 kHz`, `2` for `56 kHz < fs ≤ 112 kHz`, `4` for `fs > 112 kHz`.

| Module | Latency (samples) | Time @ 48 / 96 / 192 kHz | Notes |
|---|---:|---:|---|
| Timing, Volume, Pan, Ambience | `0` | `0.00 ms` | Zero-latency |
| Pitch (`pitch > 0`) | `256 * srScale` | `5.33 ms` | `256 / 512 / 1024` samples; splice & correlation scale by `srScale` |
| Formant (`formant > 0`) | `256 * srScale` | `5.33 ms` | WOLA `N = 256 * srScale`, `H = N / 4` (75% overlap), 256-pt audible-band (`0..24 kHz`, `lifter = 24`) cepstrum |
| Distortion (`distortion > 0`) | `4` (44.1–96k) / `3` (176.4–192k) | `0.08 / 0.04 / 0.016 ms` | Adaptive HIIR oversampling (`8x` / `4x` / `2x`) + ADAA1 (`~352–384 kHz` internal rate) |

- **Reported PDC:** `D_active = D_pitch + D_formant + D_distortion` (sums only active modules; `0` when all three are `0%`).
- **Bypass semantics:** Reported PDC remains constant at `D_active` when bypassed. Wet/dry crossfades smoothly over `15 ms`; `core_.process()` only switches to its idle pass-through at the exact sample the bypass ramp completes (sample-accurate sub-blocking preserves prime block-size invariance).
- **Reverb tail reporting:** `getTailLengthSeconds()` reports `4.0 s` (covering max comb feedback `0.93` with `~40 ms` combs → `~3.8 s` RT60 + `160 ms` Timing).

---

## 4. Module Mathematical Contracts

1. **Timing & Pitch Fractional Delays (Ch. 6):**
   - 4-point **Cubic Hermite (Catmull–Rom)** interpolation with unsigned power-of-two bitmask wrapping (`& (N - 1)`) and causal guard margin `≥ 2` samples (at `delay < 1.0`, falls back safely without reading future samples).
   - Dual-tap crossfade on Timing redraws (no Doppler pitch slur); click-free crossfade when toggling `timing` across `0%`.
2. **Formant WOLA (Ch. 9):**
   - Dual periodic Hann window (`w_a = w_s = Hann`) at 75% overlap (`H = N / 4`), normalized by `2 / 3` (exact COLA).
   - Real L+R packed complex FFTs with precomputed twiddle tables (zero trig calls inside `process()`).
   - Shared stereo power spectrum for cepstral envelope estimation (stereo-coherent imaging, halves cepstral FFTs), raised-cosine lifter taper over `[0.75 * lifter, lifter]`, and clamped `std::exp(clamp(cepRe, -30, 30))`.
   - Explicit Hermitian symmetry (`im[0] = 0`, `im[N/2] = 0`).
   - Identity reconstruction (`ratio = 1.0`) nulls against `N`-sample delayed input below `-120 dBFS`.
3. **Distortion (Ch. 4):**
   - Adaptive minimum-phase elliptic polyphase HIIR oversampling targeting `~352–384 kHz` internal rate:
     - `fs ≤ 56 kHz`: `8×` (`3+3`, `2+2`, `1+1` allpass stages)
     - `56 < fs ≤ 112 kHz`: `4×` (`3+3`, `2+2`)
     - `fs > 112 kHz`: `2×` (`3+3`)
   - Overflow-proof first-order ADAA on `tanh`: `F1(x) = |x| + log1p(exp(-2|x|)) - ln 2` with `ε = 1e-6` linear midpoint fallback (in `double`), level makeup `(1 + 0.35 * distAmt) / drive^0.42`, symmetric (zero DC bias), smooth crossfade across `distortion == 0%`.
4. **Ambience (Ch. 1, 5):**
   - `600 Hz` 1-pole send HPF (`exp(-2π * 600 / fs)`).
   - Sample-rate-invariant comb lowpass damping: `a_sr = pow(d.ambDamp, 44100 / fs)`, smoothed per sample alongside `curAmbWet`, `curAmbFeedback`, `curAmbEarlyGain`.
   - Smooth fade-out when `ambience` drops to `0%`, clearing delay buffers once faded below `-100 dB` (no stale tail replay on re-enable).
5. **Smoothing & Crossfades (Ch. 1, 5, 12):**
   - All smoothing time constants and crossfades (`kEntryXfadeSec = 3.0 ms` equal-power quarter-sine for delayed Pitch/Formant entry/exit, `padXfade = 5.5 ms`, `dryXfade = 3.0 ms`, `declickXfade = 2.0 ms`, module gate ramps `= 5.0 ms`) are expressed in **seconds** (never fixed sample counts).
   - Portable denormal flushing (`|x| < 1e-24 → 0`) on all recursive core states.

---

## 5. Threading, Musical Time & Persistence Contracts

- **Audio thread (`processBlock` / `RandomizeCore::process`):** Zero heap allocations, zero locks/mutexes, zero syscalls/OS message posts, `noexcept`, verified with Clang RTSan (`-fsanitize=realtime`, `[[clang::nonblocking]]`).
- **Telemetry & pending draw handoff:** Wait-free atomic/seqlock snapshots; `RandomizeCore::getTelemetry()` is thread-safe and lock-free.
- **Host PDC updates:** Never call `triggerAsyncUpdate()` from `processBlock()` or audio-thread parameter callbacks; poll an atomic dirty flag on a message-thread timer.
- **MIDI & Transport:** Monotonic sample-accurate MIDI Note-On sub-blocking; host PPQ beat-grid locking when playing; transport start (`stopped → playing`) reseeds deterministically from `seed ^ mix64(ppqTicks)`; loop wraps while playing preserve fresh variations while resetting `hostStep` to avoid burst triggers.
- **Host Bus & Buffer Safety:** Guard `numSamples <= 0 || numChannels <= 0`; downmix mono outputs cleanly as `0.5 * (L + R)` via pre-allocated stereo scratch storage (never alias `R = L`).
- **Persistence:** Immutable APVTS parameter IDs + explicit `schemaVersion = 2` on state XML with backward-compatible loading of v1/legacy sessions and finite clamping on restore.

---

## 6. Anti-Goodhart Verification Thresholds

| Gate | Requirement |
|---|---|
| Single-Tone Aliasing (`15 kHz` @ `-1 dBFS`, max `+15 dB` drive) | Peak alias spur `≤ -70 dBFS` across `44.1 / 48 / 96 / 192 kHz` |
| HIIR Resampler Passband Flatness (`DC .. 0.40 fs`) | Within `±0.1 dB` |
| Two-Tone IMD (`18.5 + 19.5 kHz` @ `-6 dBFS` each) | Non-baseband folded aliases `≤ -70 dBFS` |
| Clean Headroom (`-60` to `+24 dBFS` sweep, `distortion = 0`) | Linearity error `≤ ±0.05 dB` |
| Modulation Click Detector (`440 Hz` sine, full sweep across `0%` on every knob + bypass) | No step spikes above band-limited slew bound |
| Prime Block-Size Invariance (`{1, 3, 7, 13, 37, 113, 257, 512}`) | Peak residual `≤ 1e-5` (`-100 dBFS`, `-120 dBFS` on linear/deterministic paths) |
| STFT Identity Reconstruction (`formantRatio = 1.0`, `44.1–192 kHz`) | Null residual `≤ -120 dBFS` |
| Multi-SR Parity & Live SR Switch (`44.1 → 96 → 192 → 44.1 kHz`) | Reverb HF decay & formant spectral centroid consistent across rates; zero crashes/NaNs |
| Chaos & Denormals (`NaN`/`Inf` injection, `0 dBFS` Dirac, `5 s` silence) | `0` output `NaN`/`Inf`; silence/active CPU ratio `< 1.25×` |
| Sanitizers & Tail Latency (`B = 64`, `48 / 96 / 192 kHz`) | ASan + UBSan + TSan + RTSan clean; bare-metal thread CPU `p99.9 < 25%` (`--assert`); virtualized CI `med < 20%`, `p95 < 25%` (`--assert-ci`) |
| Host Validation | `PermadiceEditorTests` pass, `auval -v aumf Pmdc Akbt` pass, `pluginval` (CI / when installed) |
