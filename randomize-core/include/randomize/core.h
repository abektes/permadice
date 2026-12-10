// SPDX-License-Identifier: AGPL-3.0-or-later
// randomize/core.h — public API of the portable randomize DSP core.
//
// Per-hit randomization of seven effects (pitch, formant, panorama, ambience,
// timing, distortion, volume) with 6 trigger modes (Transient, Sync, Midi, Drift
// LFO, Phrase Gate, Euclidean Prob), per-module lock mask, musical pitch
// quantization, adjustable glide smoothing, dry/wet mix, and lock-free telemetry.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

#if defined(__clang__) && defined(__has_cpp_attribute)
#if __has_cpp_attribute(clang::nonblocking)
#define RANDOMIZE_NONBLOCKING [[clang::nonblocking]]
#else
#define RANDOMIZE_NONBLOCKING
#endif
#else
#define RANDOMIZE_NONBLOCKING
#endif

namespace randomize {

// Draw ranges and control curves, shared by the DSP and by UI readouts so the
// two can never disagree.
inline constexpr float kPitchMinCents     = -950.0f;
inline constexpr float kPitchMaxCents     = 600.0f;
inline constexpr float kFormantMaxOctaves = 1.8f;
inline constexpr float kTimingMaxMs       = 160.0f;
inline constexpr float kDriveMaxDb        = 15.0f;
inline constexpr float kVolumeMaxDropDb   = 28.0f;
inline constexpr float kAmbienceMaxWet    = 0.60f;

// Base wet-path delays at 44.1/48 kHz (scale by 2x at 88.2/96 kHz and 4x at
// 176.4/192 kHz via latencyScaleForSampleRate so physical latency stays ~5.3 ms
// and spectral/pitch resolution stays consistent across sample rates).
inline constexpr int kPitchLatencySamples      = 256;
inline constexpr int kFormantLatencySamples    = 256;
inline constexpr int kDistortionLatencySamples = 4;

inline constexpr int latencyScaleForSampleRate(double sampleRate) noexcept {
    return sampleRate > 112000.0 ? 4 : (sampleRate > 56000.0 ? 2 : 1);
}

inline constexpr int pitchLatencySamples(double sampleRate) noexcept {
    return kPitchLatencySamples * latencyScaleForSampleRate(sampleRate);
}

inline constexpr int formantLatencySamples(double sampleRate) noexcept {
    return kFormantLatencySamples * latencyScaleForSampleRate(sampleRate);
}

// Adaptive HIIR minimum-phase oversampling latency (8x @ <=56 kHz, 4x @ <=112 kHz,
// 2x @ >112 kHz, keeping internal saturator rate at ~352-384 kHz).
inline constexpr int distortionOversampleFactor(double sampleRate) noexcept {
    return 8 / latencyScaleForSampleRate(sampleRate);
}

inline constexpr int distortionLatencySamples(double sampleRate) noexcept {
    return latencyScaleForSampleRate(sampleRate) == 4 ? 3 : 4;
}

// Branchless C1 cubic Hermite smoothstep on [0, 1] (zero trig calls).
inline constexpr float smoothstep01(float t) noexcept {
    return t * t * (3.0f - 2.0f * t);
}

// Maximum combined wet-path latency across all supported rates up to 192 kHz.
inline constexpr int kMaxTotalLatencySamples =
    kPitchLatencySamples * 4 + kFormantLatencySamples * 4 + kDistortionLatencySamples;

// Timing ceiling for a 0..1 amount: cubic taper reaching kTimingMaxMs at 1.
inline float timingCeilingMs(float amount) noexcept {
    return 16.0f * amount + 144.0f * amount * amount * amount;
}

// Transient trigger: absolute detector floor (linear gain) for a 0..1 sensitivity.
inline float transientFloorGain(float sensitivity) noexcept {
    return 0.20f * std::pow(10.0f, -2.2f * sensitivity);
}

// Drift trigger: seconds between draws for a 0..1 sensitivity.
inline float driftPeriodSeconds(float sensitivity) noexcept {
    const float inverse = 1.0f - sensitivity;
    return 0.10f + 2.90f * inverse * inverse;
}

// Euclidean / Prob. sync trigger: chance that a grid step draws.
inline float syncProbability(float sensitivity) noexcept {
    return 0.10f + 0.90f * sensitivity;
}

// Glide time constant between draws. Drift mode never glides faster than 0.55.
inline float smoothingSeconds(float smooth, bool driftMode) noexcept {
    const float amount = driftMode ? std::max(0.55f, smooth) : smooth;
    return 0.0020f + 0.180f * amount * amount;
}

enum class TriggerMode : uint8_t {
    Transient = 0, // redraw per detected audio transient (broadband + HF spectral flux)
    Auto      = 0, // alias for Transient (backward compatibility)
    Sync      = 1, // redraw on tempo-synced note division (Length + BPM)
    Midi      = 2, // redraw on MIDI note-on; latches draw when no MIDI note arrives
    Frozen    = 2, // alias for Midi/latched mode (backward compatibility)
    Drift     = 3, // continuous self-triggering LFO drift (Sensitivity sets drift speed)
    Gate      = 4, // phrase-gate: redraws silently in the gap between audio phrases
    Euclidean = 5, // tempo-synced grid with probability density controlled by Sensitivity
};

inline constexpr int kNumTriggerModes = 6;
inline constexpr const char* kTriggerModeNames[kNumTriggerModes] = {
    "TRANSIENT",
    "SYNC",
    "MIDI",
    "DRIFT LFO",
    "PHRASE GATE",
    "PROB SYNC",
};

enum class PitchQuantMode : uint8_t {
    Free       = 0, // Continuous cents shift
    Semitones  = 1, // Quantized to chromatic semitones (100c steps)
    FifthOct   = 2, // Quantized to musical 4ths, 5ths, and octaves (-12, -7, -5, 0, +5, +7)
    Pentatonic = 3, // Quantized to Minor Pentatonic intervals
    ScaleMinor = 4, // Quantized to Natural Minor scale intervals
};

inline constexpr int kNumPitchQuantModes = 5;
inline constexpr const char* kPitchQuantModeNames[kNumPitchQuantModes] = {
    "FREE (CENTS)",
    "SEMITONES",
    "FIFTHS & OCT",
    "PENTATONIC",
    "MINOR SCALE",
};

// Bitmask indices for Params::moduleLockMask (per-module freeze pins)
enum ModuleLockBit : uint8_t {
    kLockPitch      = 1u << 0,
    kLockFormant    = 1u << 1,
    kLockPanorama   = 1u << 2,
    kLockAmbience   = 1u << 3,
    kLockTiming     = 1u << 4,
    kLockDistortion = 1u << 5,
    kLockVolume     = 1u << 6,
};

// The 24 note-length divisions for Sync mode: straight, triplet, dotted and quintuplet.
inline constexpr int kNumLengthDivisions = 24;
inline constexpr const char* kLengthDivisionNames[kNumLengthDivisions] = {
    "1/1",            "1/2",            "1/4",            "1/8",            "1/16",            "1/32",
    "1/1 Triplet",    "1/2 Triplet",    "1/4 Triplet",    "1/8 Triplet",    "1/16 Triplet",    "1/32 Triplet",
    "1/1 Dotted",     "1/2 Dotted",     "1/4 Dotted",     "1/8 Dotted",     "1/16 Dotted",     "1/32 Dotted",
    "1/1 Quintuplet", "1/2 Quintuplet", "1/4 Quintuplet", "1/8 Quintuplet", "1/16 Quintuplet", "1/32 Quintuplet",
};

struct Params {
    // Randomization amounts, 0..1 (0 = module bypassed, bit-exact path when all 0).
    float pitch      = 0.0f; // continuous or quantized cents shift up to -950..+600c at 1.0
    float formant    = 0.0f; // smooth spectral-envelope warp (stereo-coherent L/R)
    float panorama   = 0.0f; // constant-sum stereo pan (L = 1-u, R = 1+u)
    float ambience   = 0.0f; // stereo room/chamber reverb (early reflections + Moorer tank)
    float timing     = 0.0f; // per-transient delay offset (cubic taper, up to ~160 ms at 100%)
    float distortion = 0.0f; // anti-aliased HIIR + ADAA1 tanh saturator with randomized pre-gain
    float volume     = 0.0f; // per-draw gain attenuation scaled by amount

    // Global controls.
    float sensitivity = 1.0f;      // 0..1; controls transient detector threshold / drift speed / prob
    float length      = 0.086957f; // 0..1; Sync note division (default 2/23 = 1/4)
    float bpm         = 120.0f;    // host tempo in BPM for Sync mode
    bool  bypass      = false;     // global bypass (ON/OFF switch)
    TriggerMode trigger = TriggerMode::Transient;

    // Pro extensions (defaults preserve 100% original behavior).
    float mix            = 1.0f;   // 0..1 global Dry/Wet mix (1.0 = 100% wet)
    float smooth         = 0.0f;   // 0..1 parameter glide/slew time between draws
    PitchQuantMode pitchQuant = PitchQuantMode::Free;
    bool  freezeDraw     = false;  // when true, locks all modules ("Happy Accident Lock")
    uint8_t moduleLockMask = 0;    // bitmask of individually locked modules (ModuleLockBit)

    // Host transport: while it plays, Sync and Prob. sync step on the host's beat grid
    // instead of a free-running clock.
    double ppqPosition      = 0.0;   // beat position at the start of the next process() (negative in count-in)
    bool   ppqKnown         = false; // the host reported ppqPosition
    bool   transportPlaying = false;
};

inline constexpr bool anyModuleActive(const Params& p) noexcept {
    return p.pitch > 0.0f || p.formant > 0.0f || p.panorama > 0.0f ||
           p.ambience > 0.0f || p.timing > 0.0f || p.distortion > 0.0f || p.volume > 0.0f;
}

inline constexpr int activeLatencySamples(const Params& p, double sampleRate) noexcept {
    return (p.pitch > 0.0f ? pitchLatencySamples(sampleRate) : 0)
         + (p.formant > 0.0f ? formantLatencySamples(sampleRate) : 0)
         + (p.distortion > 0.0f ? distortionLatencySamples(sampleRate) : 0);
}

// One draw's random offsets in sample-rate-independent units, so a host can save a
// kept draw with its project and restore it exactly.
struct DrawState {
    float pitchCents     = 0.0f;
    float formantOctaves = 0.0f;
    float panOffset      = 0.0f;   // u in the constant-sum law L = 1 - u, R = 1 + u
    float delayMs        = 0.0f;
    bool  hot            = false;
    float driveDb        = 0.0f;
    float distMakeup     = 1.0f;
    float volumeDb       = 0.0f;
    float ambWet         = 0.0f;
    float ambPreDelayMs  = 10.0f;
    float ambRoomScale   = 1.0f;
    float ambFeedback    = 0.65f;
    float ambDamp        = 0.30f;
    float ambEarlyGain   = 0.70f;
};

// Real-time signal & random draw telemetry for UI visualization.
struct Telemetry {
    uint32_t triggerCount      = 0;
    float    pitchCents        = 0.0f;   // -950 .. +600 cents
    float    formantOctaves    = 0.0f;   // -1.8 .. +1.8 octaves
    float    panOffset         = 0.0f;   // -1.0 (Left) .. +1.0 (Right)
    float    delayMs           = 0.0f;   // 0.0 .. 160 ms
    float    driveDb           = 0.0f;   // 0.0 .. 15.0 dB
    bool     distHot           = false;
    float    volumeDb          = 0.0f;   // -28.0 .. 0.0 dB
    float    ambRoomPct        = 100.0f; // 72 .. 128 %
    float    ambWetPct         = 0.0f;   // 0 .. 60 %
    float    inPeakL           = 0.0f;
    float    inPeakR           = 0.0f;
    float    outPeakL          = 0.0f;
    float    outPeakR          = 0.0f;
    float    detectorNorm      = 0.0f;   // 0..1 normalized onset spike level
    float    thresholdNorm     = 0.5f;   // 0..1 normalized threshold level
};

class RandomizeCore {
public:
    explicit RandomizeCore(float sampleRate);
    explicit RandomizeCore(float sampleRate, uint64_t seed); // deterministic (tests)

    // Set all parameters (audio-thread safe, lock-free, no allocations).
    void setParams(const Params& p) noexcept RANDOMIZE_NONBLOCKING;

    // Host-notified transient (shims/tests call this on onset).
    // In Transient/Sync: advances the draw. In Midi/Frozen: latches first draw
    // and resets DSP state on repeat calls so frozen renders are byte-identical.
    void onTransient() noexcept RANDOMIZE_NONBLOCKING;

    // Explicit MIDI note-on trigger (advances the draw when trigger == TriggerMode::Midi).
    void onMidiNote() noexcept RANDOMIZE_NONBLOCKING;

    // Force an immediate new random draw (e.g. from UI "ROLL / DICE" button).
    void forceTrigger() noexcept RANDOMIZE_NONBLOCKING;

    // Current draw, and restoring one (e.g. from a saved project). A restored draw
    // counts as the first draw, so it is not replaced on the next process().
    DrawState getDrawState() const noexcept RANDOMIZE_NONBLOCKING;
    void setDrawState(const DrawState& draw) noexcept RANDOMIZE_NONBLOCKING;

    // Transport start: clears DSP state and the clock, reseeds the random sequence and,
    // unless the draw is frozen, draws from it. The same seed, start position, input
    // and parameters then render the same output. Call after setParams().
    void restart(uint64_t seed) noexcept RANDOMIZE_NONBLOCKING;

    // Read latest signal & randomization telemetry snapshot (wait-free, thread-safe).
    Telemetry getTelemetry() const noexcept RANDOMIZE_NONBLOCKING;

    // Fresh state, new sample rate (off-thread prepare / panic semantics; allocates).
    void reinit(float sampleRate);

    // In-place stereo processing. nframes > 0. No allocations, no locks.
    void process(float* L, float* R, std::size_t nframes) noexcept RANDOMIZE_NONBLOCKING;

    ~RandomizeCore();
    RandomizeCore(const RandomizeCore&) = delete;
    RandomizeCore& operator=(const RandomizeCore&) = delete;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace randomize
