/* SPDX-License-Identifier: AGPL-3.0-or-later */
// randomize/src/core.cpp — implementation of the portable randomize core.
//
// Module chain:
//   timing -> pitch -> formant -> distortion -> volume -> panorama -> ambience
#include "randomize/core.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <vector>

namespace randomize {

namespace {

inline uint64_t xorshift64(uint64_t& s) {
    if (s == 0) s = 0x9E3779B97F4A7C15ull;
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
}

inline float u01(uint64_t& s) {
    return (float)((xorshift64(s) >> 40) * (1.0 / 16777216.0));
}

inline float urange(uint64_t& s, float lo, float hi) {
    return lo + (hi - lo) * u01(s);
}

inline float dbToLin(float db) { return std::pow(10.0f, db / 20.0f); }

inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

// Iterative radix-2 complex FFT (in-place, no allocations).
void fft(float* re, float* im, int n, bool inverse) {
    for (int i = 1, j = 0; i < n; ++i) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        const float ang = (float)((inverse ? 2.0 : -2.0) * M_PI / len);
        const float wr = std::cos(ang), wi = std::sin(ang);
        for (int i = 0; i < n; i += len) {
            float cwr = 1.0f, cwi = 0.0f;
            for (int k = 0; k < len / 2; ++k) {
                const float ur = re[i + k], ui = im[i + k];
                const float vr = re[i + k + len / 2] * cwr - im[i + k + len / 2] * cwi;
                const float vi = re[i + k + len / 2] * cwi + im[i + k + len / 2] * cwr;
                re[i + k] = ur + vr;
                im[i + k] = ui + vi;
                re[i + k + len / 2] = ur - vr;
                im[i + k + len / 2] = ui - vi;
                const float nwr = cwr * wr - cwi * wi;
                cwi = cwr * wi + cwi * wr;
                cwr = nwr;
            }
        }
    }
    if (inverse) {
        const float inv = 1.0f / n;
        for (int i = 0; i < n; ++i) {
            re[i] *= inv;
            im[i] *= inv;
        }
    }
}

inline float hann(int i, int n) {
    return 0.5f * (1.0f - std::cos(2.0f * (float)M_PI * i / n));
}

// Compute period in beats (1.0 = quarter note) for the 24 Sync length divisions.
float syncDivisionBeats(float normLength) {
    const int idx = std::clamp((int)std::round(clampf(normLength, 0.0f, 1.0f) * 23.0f), 0, 23);
    const int grp = idx / 6;
    const int sub = idx % 6;
    const float baseBeats = 4.0f / (float)(1 << sub); // 1, 1/2, 1/4, 1/8, 1/16, 1/32
    float mult = 1.0f;
    if (grp == 1) mult = 2.0f / 3.0f; // Triplet
    else if (grp == 2) mult = 1.5f;   // Dotted
    else if (grp == 3) mult = 0.8f;   // Tuplets (quintuplet)
    return baseBeats * mult;
}

float snapToScale(float semitones, const float* degs, int count) {
    float best = degs[0];
    float bestDiff = std::fabs(semitones - best);
    for (int i = 1; i < count; ++i) {
        const float diff = std::fabs(semitones - degs[i]);
        if (diff < bestDiff) {
            bestDiff = diff;
            best = degs[i];
        }
    }
    return best * 100.0f;
}

float quantizePitchCents(float rawCents, PitchQuantMode mode) {
    if (mode == PitchQuantMode::Free) return rawCents;
    const float st = rawCents * 0.01f;
    if (mode == PitchQuantMode::Semitones) {
        return std::round(st) * 100.0f;
    }
    if (mode == PitchQuantMode::FifthOct) {
        static constexpr float kFifths[] = {-12.0f, -7.0f, -5.0f, 0.0f, 5.0f, 7.0f, 12.0f};
        return snapToScale(st, kFifths, 7);
    }
    if (mode == PitchQuantMode::Pentatonic) {
        static constexpr float kPenta[] = {-12.0f, -9.0f, -7.0f, -5.0f, -2.0f, 0.0f, 3.0f, 5.0f, 7.0f, 10.0f, 12.0f};
        return snapToScale(st, kPenta, 11);
    }
    if (mode == PitchQuantMode::ScaleMinor) {
        static constexpr float kMinor[] = {-12.0f, -10.0f, -9.0f, -7.0f, -5.0f, -4.0f, -2.0f, 0.0f, 2.0f, 3.0f, 5.0f, 7.0f, 8.0f, 10.0f, 12.0f};
        return snapToScale(st, kMinor, 15);
    }
    return rawCents;
}

} // namespace

// ------------------------------------------------------------------- Impl

struct RandomizeCore::Impl {
    float sr = 44100.0f;
    Params p{};

    uint64_t rng = 0x9E3779B97F4A7C15ull;

    struct Draw {
        float pitchCents   = 0.0f;
        float pitchRate    = 1.0f;
        float formantRatio = 1.0f;
        float panL         = 1.0f;
        float panR         = 1.0f;
        float delaySamples = 0.0f;
        bool  hot          = false;
        float drive        = 1.0f;
        float distMakeup   = 1.0f;
        float gain         = 1.0f;

        // Ambience parameters (stereo algorithmic room/chamber reverb + early reflections)
        float ambDry       = 1.0f;
        float ambWet       = 0.0f;
        float ambPreDelay  = 441.0f;
        float ambRoomScale = 1.0f;
        float ambFeedback  = 0.65f;
        float ambDamp      = 0.30f;
        float ambEarlyGain = 0.70f;
        // Comb/allpass/early lengths scale with sample rate only (never per draw): sliding a
        // comb length under a ringing tail produces audible pitch warble.
        int   ambCombDelays[2][4] = {{1117, 1301, 1493, 1709}, {1153, 1361, 1543, 1759}};
        int   ambApDelays[2][2]   = {{223, 557}, {251, 593}};
        int   ambEarlyDelays[2][3] = {{211, 479, 853}, {241, 523, 919}};
    } d;

    // Smoothed per-sample parameters to avoid clicks on mid-stream redraws
    float curGain          = 1.0f;
    float curPanL          = 1.0f;
    float curPanR          = 1.0f;
    float curDrive         = 1.0f;
    float curDistMakeup    = 1.0f;
    float curDelaySamples  = 0.0f;
    float prevDelaySamples = 0.0f;
    float delayXfade       = 1.0f;
    float curPitchRate     = 1.0f;
    float curFormantRatio  = 1.0f;
    float curAmbWet        = 0.0f;
    float curAmbFeedback   = 0.65f;
    float curAmbPreDelay   = 441.0f;   // target pre-delay tap
    float prevAmbPreDelay  = 441.0f;   // fading-out pre-delay tap
    float ambPreXfade      = 1.0f;
    float curAmbEarlyGain  = 0.70f;

    Telemetry telem{};

    bool latched   = false;
    bool everDrawn = false;

    // --- timing delay line ---
    static constexpr size_t kDelayBufSize = 32768;
    std::vector<float> delayBuf[2];
    size_t delayPos = 0;

    // --- pitch granular (shared relative delay phase across L/R) ---
    static constexpr int kGrain = 1024;
    static constexpr int kPitchBufSize = 2048;
    std::vector<float> pitchBuf[2];
    size_t pitchWrite = 0;
    float pitchRelDelay = 0.0f; // in [0, kGrain)
    // 0..1 crossfade from the two heads to the plain resting tap (kGrain / 2 back).
    // Rises while a 0-cent draw holds, so the heads never freeze apart as a comb.
    float pitchRestMix = 0.0f;

    // --- formant WOLA (stereo-coherent ratio) ---
    static constexpr int kFftN = 512;
    static constexpr int kFftHop = 128;
    std::vector<float> fWin;
    float fInput[2][(size_t)kFftN];
    float fOla[2][(size_t)kFftN];
    float fOutQueue[2][(size_t)kFftN];
    size_t fWritePos[2]   = {0, 0};
    size_t fEmitPos[2]    = {(size_t)(kFftN - kFftHop), (size_t)(kFftN - kFftHop)};
    size_t fReadPos[2]    = {0, 0};
    size_t fHopCounter[2] = {0, 0};

    // --- stereo room ambience (pre-delay + early taps + 4 damped combs + 2 allpasses) ---
    static constexpr size_t kPreDelayMax = 4096;
    static constexpr size_t kCombMax     = 8192;
    static constexpr size_t kApMax       = 4096;
    std::vector<float> ambPreBuf[2];
    size_t ambPrePos = 0;
    float  ambHpLp[2] = {0.0f, 0.0f};
    float  ambHpCoef  = 0.918f;
    std::vector<float> ambCombBuf[2][4];
    size_t ambCombPos[2][4] = {};
    float  ambCombLp[2][4]  = {};
    std::vector<float> ambApBuf[2][2];
    size_t ambApPos[2][2]   = {};

    // --- transient detector, gate & sync clock ---
    float  envFast            = 0.0f;
    float  envSlow            = 0.0f;
    float  prevDry            = 0.0f;
    int    detectorCooldown   = 0;
    bool   detectorArmed      = true;
    bool   gateActive         = false;
    int    gateSilenceSamples = 0;
    size_t syncCounter        = 0;

    // Host-locked clock for Sync / Prob. sync while the host transport plays.
    static constexpr int64_t kNoStep = std::numeric_limits<int64_t>::min();
    double  hostBeat   = 0.0;
    int64_t hostStep   = kNoStep;
    bool    hostLocked = false;

    // Stateful modules that ran on the last main-path block. A module that starts
    // running again clears its buffers first, so it never replays a stale tail.
    bool mainPathActive = false;
    bool pitchActive    = false;
    bool formantActive  = false;
    bool ambienceActive = false;

    explicit Impl(float sampleRate) { reset(sampleRate); }

    void reset(float sampleRate) {
        sr = sampleRate > 8000.0f ? sampleRate : 44100.0f;
        for (int c = 0; c < 2; ++c) {
            delayBuf[c].assign(kDelayBufSize, 0.0f);
            pitchBuf[c].assign(kPitchBufSize, 0.0f);
            std::fill(fInput[c], fInput[c] + kFftN, 0.0f);
            std::fill(fOla[c], fOla[c] + kFftN, 0.0f);
            std::fill(fOutQueue[c], fOutQueue[c] + kFftN, 0.0f);
            fWritePos[c] = 0;
            fEmitPos[c] = (size_t)(kFftN - kFftHop);
            fReadPos[c] = 0;
            fHopCounter[c] = 0;

            ambPreBuf[c].assign(kPreDelayMax, 0.0f);
            ambHpLp[c] = 0.0f;
            for (int k = 0; k < 4; ++k) {
                ambCombBuf[c][k].assign(kCombMax, 0.0f);
                ambCombPos[c][k] = 0;
                ambCombLp[c][k] = 0.0f;
            }
            for (int k = 0; k < 2; ++k) {
                ambApBuf[c][k].assign(kApMax, 0.0f);
                ambApPos[c][k] = 0;
            }
        }
        fWin.resize(kFftN);
        for (int i = 0; i < kFftN; ++i) fWin[i] = hann(i, kFftN);
        configureAmbienceLengths();

        delayPos = 0;
        pitchWrite = 0;
        pitchRelDelay = 0.0f;
        pitchRestMix = 0.0f;
        ambPrePos = 0;
        envFast = envSlow = prevDry = 0.0f;
        detectorCooldown = 0;
        detectorArmed = true;
        gateActive = false;
        gateSilenceSamples = 0;
        syncCounter = 0;
        latched = false;
        everDrawn = false;
    }

    void clearTimingAndPitch() {
        for (int c = 0; c < 2; ++c) {
            std::fill(delayBuf[c].begin(), delayBuf[c].end(), 0.0f);
            std::fill(pitchBuf[c].begin(), pitchBuf[c].end(), 0.0f);
        }
    }

    void clearFormant() {
        for (int c = 0; c < 2; ++c) {
            std::fill(fInput[c], fInput[c] + kFftN, 0.0f);
            std::fill(fOla[c], fOla[c] + kFftN, 0.0f);
            std::fill(fOutQueue[c], fOutQueue[c] + kFftN, 0.0f);
            fWritePos[c] = 0;
            fEmitPos[c] = (size_t)(kFftN - kFftHop);
            fReadPos[c] = 0;
            fHopCounter[c] = 0;
        }
    }

    void clearAmbience() {
        for (int c = 0; c < 2; ++c) {
            std::fill(ambPreBuf[c].begin(), ambPreBuf[c].end(), 0.0f);
            ambHpLp[c] = 0.0f;
            for (int k = 0; k < 4; ++k) {
                std::fill(ambCombBuf[c][k].begin(), ambCombBuf[c][k].end(), 0.0f);
                ambCombPos[c][k] = 0;
                ambCombLp[c][k] = 0.0f;
            }
            for (int k = 0; k < 2; ++k) {
                std::fill(ambApBuf[c][k].begin(), ambApBuf[c][k].end(), 0.0f);
                ambApPos[c][k] = 0;
            }
        }
    }

    // An early-return block (bypass, all amounts at zero) feeds no module buffers.
    void markIdle() { mainPathActive = pitchActive = formantActive = ambienceActive = false; }

    double beatsPerSample() const { return std::max(1.0, (double)p.bpm) / (60.0 * sr); }
    void advanceHostBeat(std::size_t n) {
        if (hostLocked) hostBeat += (double)n * beatsPerSample();
    }

    void resetDspState() {
        clearTimingAndPitch();
        clearFormant();
        clearAmbience();
        delayPos = 0;
        pitchWrite = 0;
        pitchRelDelay = 0.0f;
        pitchRestMix = 0.0f;
        ambPrePos = 0;
        envFast = envSlow = prevDry = 0.0f;
        detectorCooldown = 0;
        detectorArmed = true;
        gateActive = false;
        gateSilenceSamples = 0;
        syncCounter = 0;

        snapSmoothedParams();
    }

    // Fixed reverb topology lengths (44.1 kHz base, mutually prime-ish, L/R decorrelated).
    // Combs ~25-40 ms, allpasses ~5-13 ms, early taps ~5-21 ms (none under 1 ms => no comb-filter hollowness).
    void configureAmbienceLengths() {
        constexpr int kBaseCombs[2][4] = {{1117, 1301, 1493, 1709}, {1153, 1361, 1543, 1759}};
        constexpr int kBaseAps[2][2]   = {{223, 557}, {251, 593}};
        constexpr int kBaseEarly[2][3] = {{211, 479, 853}, {241, 523, 919}};
        const float srScale = sr / 44100.0f;
        for (int c = 0; c < 2; ++c) {
            for (int k = 0; k < 4; ++k)
                d.ambCombDelays[c][k] = std::clamp((int)std::round(kBaseCombs[c][k] * srScale), 64, (int)kCombMax - 4);
            for (int k = 0; k < 2; ++k)
                d.ambApDelays[c][k] = std::clamp((int)std::round(kBaseAps[c][k] * srScale), 16, (int)kApMax - 4);
            for (int k = 0; k < 3; ++k)
                d.ambEarlyDelays[c][k] = std::clamp((int)std::round(kBaseEarly[c][k] * srScale), 32, (int)kPreDelayMax - 4);
        }
        ambHpCoef = std::exp(-2.0f * (float)M_PI * 600.0f / sr);
    }

    void snapSmoothedParams() {
        curGain          = d.gain;
        curPanL          = d.panL;
        curPanR          = d.panR;
        curDrive         = d.drive;
        curDistMakeup    = d.distMakeup;
        curDelaySamples  = d.delaySamples;
        prevDelaySamples = d.delaySamples;
        delayXfade       = 1.0f;
        curPitchRate     = d.pitchRate;
        curFormantRatio  = d.formantRatio;
        curAmbWet        = d.ambWet;
        curAmbFeedback   = d.ambFeedback;
        curAmbPreDelay   = d.ambPreDelay;
        prevAmbPreDelay  = d.ambPreDelay;
        ambPreXfade      = 1.0f;
        curAmbEarlyGain  = d.ambEarlyGain;
    }

    DrawState drawState() const {
        DrawState s;
        s.pitchCents     = d.pitchCents;
        s.formantOctaves = std::log2(d.formantRatio);
        s.panOffset      = 0.5f * (d.panR - d.panL);
        s.delayMs        = d.delaySamples * 1000.0f / sr;
        s.hot            = d.hot;
        s.driveDb        = 20.0f * std::log10(std::max(d.drive, 1e-6f));
        s.distMakeup     = d.distMakeup;
        s.volumeDb       = 20.0f * std::log10(std::max(d.gain, 1e-6f));
        s.ambWet         = d.ambWet;
        s.ambPreDelayMs  = d.ambPreDelay * 1000.0f / sr;
        s.ambRoomScale   = d.ambRoomScale;
        s.ambFeedback    = d.ambFeedback;
        s.ambDamp        = d.ambDamp;
        s.ambEarlyGain   = d.ambEarlyGain;
        return s;
    }

    void applyDrawState(const DrawState& s) {
        d.pitchCents   = clampf(s.pitchCents, kPitchMinCents, kPitchMaxCents);
        d.pitchRate    = std::pow(2.0f, d.pitchCents / 1200.0f);
        d.formantRatio = std::pow(2.0f, clampf(s.formantOctaves, -kFormantMaxOctaves, kFormantMaxOctaves));
        d.panL         = 1.0f - clampf(s.panOffset, -1.0f, 1.0f);
        d.panR         = 1.0f + clampf(s.panOffset, -1.0f, 1.0f);
        d.delaySamples = clampf(s.delayMs * 0.001f * sr, 0.0f, (float)kDelayBufSize - 8.0f);
        d.hot          = s.hot;
        d.drive        = dbToLin(clampf(s.driveDb, 0.0f, kDriveMaxDb));
        d.distMakeup   = clampf(s.distMakeup, 0.0f, 4.0f);
        d.gain         = dbToLin(clampf(s.volumeDb, -kVolumeMaxDropDb, 0.0f));
        d.ambDry       = 1.0f;
        d.ambWet       = clampf(s.ambWet, 0.0f, kAmbienceMaxWet);
        d.ambPreDelay  = clampf(s.ambPreDelayMs * 0.001f * sr, 8.0f, (float)kPreDelayMax - 8.0f);
        d.ambRoomScale = s.ambRoomScale;
        d.ambFeedback  = clampf(s.ambFeedback, 0.0f, 0.93f);
        d.ambDamp      = clampf(s.ambDamp, 0.0f, 1.0f);
        d.ambEarlyGain = s.ambEarlyGain;

        telem.pitchCents     = d.pitchCents;
        telem.formantOctaves = std::log2(d.formantRatio);
        telem.panOffset      = 0.5f * (d.panR - d.panL);
        telem.delayMs        = d.delaySamples * 1000.0f / sr;
        telem.driveDb        = 20.0f * std::log10(d.drive);
        telem.distHot        = d.hot && telem.driveDb > 0.001f;
        telem.volumeDb       = 20.0f * std::log10(d.gain);
        telem.ambRoomPct     = d.ambRoomScale * 100.0f;
        telem.ambWetPct      = d.ambWet * 100.0f;

        everDrawn = true;
        latched   = true;
        snapSmoothedParams();
    }

    void redraw(bool snapImmediately = false) {
        // Sensitivity also seeds/mixes the RNG pool as a secondary behavior
        rng ^= (uint64_t)(p.sensitivity * 65536.0f) + 1u;
        const uint8_t locks = everDrawn ? p.moduleLockMask : 0u;

        // 1. Pitch: nonlinear taper so 0..50% is musical detune and 50..100% spans -950..+600c
        const float pitchAmt = clampf(p.pitch, 0.0f, 1.0f);
        const float pitchTaper = pitchAmt * (0.35f + 0.65f * pitchAmt * pitchAmt);
        const float rawCents = urange(rng, kPitchMinCents, kPitchMaxCents) * pitchTaper;
        if (!(locks & kLockPitch)) {
            d.pitchCents = (pitchAmt > 0.0f) ? quantizePitchCents(rawCents, p.pitchQuant) : 0.0f;
            d.pitchRate  = std::pow(2.0f, d.pitchCents / 1200.0f);
            telem.pitchCents = (pitchAmt > 0.0f) ? d.pitchCents : 0.0f;
        }

        // 2. Formant: stereo-coherent spectral envelope warp (same ratio on L and R)
        const float formAmt = clampf(p.formant, 0.0f, 1.0f);
        const float fOct = urange(rng, -kFormantMaxOctaves, kFormantMaxOctaves) * formAmt;
        (void)u01(rng);
        if (!(locks & kLockFormant)) {
            d.formantRatio = std::pow(2.0f, fOct);
            telem.formantOctaves = (formAmt > 0.0f) ? fOct : 0.0f;
        }

        // 3. Panorama: constant-sum law (L = 1 - u, R = 1 + u)
        const float panDepth = clampf(p.panorama, 0.0f, 1.0f);
        const float uPan = urange(rng, -panDepth, panDepth);
        if (!(locks & kLockPanorama)) {
            d.panL = 1.0f - uPan;
            d.panR = 1.0f + uPan;
            telem.panOffset = (panDepth > 0.0f) ? uPan : 0.0f;
        }

        // 4. Timing: per-transient delay offset with a cubic musical taper.
        //    Ceiling: 25% -> ~6 ms (flam), 50% -> ~26 ms, 75% -> ~73 ms, 100% -> 160 ms (rhythmic push).
        //    The amount grows both the range and the probability of an offset.
        const float timAmt = clampf(p.timing, 0.0f, 1.0f);
        const float ceilingMs = timingCeilingMs(timAmt);
        float drawnDelay = 0.0f;
        if (u01(rng) < (0.35f + 0.65f * timAmt)) {
            drawnDelay = urange(rng, 2.5f * timAmt, ceilingMs) * 0.001f * sr;
        } else {
            drawnDelay = urange(rng, 0.5f * timAmt, 4.5f * timAmt) * 0.001f * sr;
        }
        drawnDelay = clampf(drawnDelay, 0.0f, (float)kDelayBufSize - 8.0f);
        if (!(locks & kLockTiming)) {
            if (everDrawn && !snapImmediately) {
                // Dual-tap handoff: the currently dominant tap becomes the fade-out tap,
                // the new delay fades in. No read-pointer glide => no Doppler pitch slur.
                if (delayXfade < 0.5f) curDelaySamples = prevDelaySamples;
                prevDelaySamples = curDelaySamples;
                curDelaySamples  = drawnDelay;
                delayXfade       = (std::fabs(prevDelaySamples - drawnDelay) < 0.5f) ? 1.0f : 0.0f;
            }
            d.delaySamples = drawnDelay;
            telem.delayMs  = (timAmt > 0.0f) ? (d.delaySamples * 1000.0f / sr) : 0.0f;
        }

        // 5. Distortion: two-branch pre-gain (35% hot / 65% clean) with level-matched makeup
        const float distAmt = clampf(p.distortion, 0.0f, 1.0f);
        const bool drawnHot = u01(rng) < 0.35f;
        const float driveDb = (drawnHot ? urange(rng, 13.0f, kDriveMaxDb) : urange(rng, 0.0f, 8.0f)) * distAmt;
        if (!(locks & kLockDistortion)) {
            d.hot = drawnHot;
            d.drive = dbToLin(driveDb);
            d.distMakeup = (1.0f + 0.35f * distAmt) / std::pow(d.drive, 0.42f);
            telem.driveDb = (distAmt > 0.0f) ? driveDb : 0.0f;
            telem.distHot = (distAmt > 0.0f) && d.hot;
        }

        // 6. Volume: random attenuation scaled by p.volume (up to -28 dB at 100%, med ~ -10 dB at 50%)
        const float volAmt = clampf(p.volume, 0.0f, 1.0f);
        const float minDropDb = 3.0f * volAmt;
        const float maxDropDb = kVolumeMaxDropDb * volAmt;
        const float dropDb = urange(rng, minDropDb, maxDropDb);
        if (!(locks & kLockVolume)) {
            d.gain = dbToLin(-dropDb);
            telem.volumeDb = (volAmt > 0.0f) ? -dropDb : 0.0f;
        }

        // 7. Ambience: randomized stereo room/chamber reverb.
        //    Per draw: room size (-> decay), pre-delay, damping, early-reflection level, wet level.
        //    Comb lengths stay fixed (sample-rate scaled only) so tails never warble on redraw.
        const float ambAmt    = clampf(p.ambience, 0.0f, 1.0f);
        const float ambTaper  = std::pow(ambAmt, 1.25f);   // level slope: ~16 dB from 25% to 100%
        const float drawnRoom = urange(rng, 0.74f, 1.26f);
        const float roomNorm  = (drawnRoom - 0.74f) / 0.52f;                 // 0..1
        const float drawnPre  = urange(rng, 0.004f, 0.016f) * sr * (0.8f + 0.4f * roomNorm);
        // Decay: knob lengthens the tail (~1.0 s RT60 at 25% -> ~1.8 s at 100%), room size nudges it.
        const float drawnFb   = clampf(0.80f + 0.10f * ambAmt + urange(rng, -0.02f, 0.02f)
                                           + 0.03f * (roomNorm - 0.5f), 0.0f, 0.93f);
        const float drawnDamp = urange(rng, 0.22f, 0.44f);
        const float drawnEarly= urange(rng, 0.55f, 0.85f);
        const float drawnWet  = urange(rng, 0.34f, kAmbienceMaxWet) * ambTaper;
        if (!(locks & kLockAmbience)) {
            d.ambRoomScale = drawnRoom;
            d.ambPreDelay  = clampf(drawnPre, 8.0f, (float)kPreDelayMax - 8.0f);
            if (everDrawn && !snapImmediately) {
                if (ambPreXfade < 0.5f) curAmbPreDelay = prevAmbPreDelay;
                prevAmbPreDelay = curAmbPreDelay;
                curAmbPreDelay  = d.ambPreDelay;
                ambPreXfade     = 0.0f;
            }
            d.ambFeedback  = drawnFb;
            d.ambDamp      = drawnDamp;
            d.ambEarlyGain = drawnEarly;
            d.ambWet       = drawnWet;
            d.ambDry       = 1.0f;
            telem.ambRoomPct = d.ambRoomScale * 100.0f;
            telem.ambWetPct  = (ambAmt > 0.0f) ? (d.ambWet * 100.0f) : 0.0f;
        }

        ++telem.triggerCount;

        if (!everDrawn || snapImmediately) {
            snapSmoothedParams();
        }
        everDrawn = true;
    }

    // ---- per-sample helpers ------------------------------------------------

    float readDelay(const float* buf, size_t pos, float delaySamples, size_t size) {
        float rp = (float)pos - delaySamples;
        while (rp < 0.0f) rp += (float)size;
        const size_t i0 = (size_t)rp % size;
        const size_t i1 = (i0 + 1) % size;
        const float frac = rp - std::floor(rp);
        return buf[i0] * (1.0f - frac) + buf[i1] * frac;
    }

    float processPitch(int c, float in) {
        auto& buf = pitchBuf[c];
        const size_t size = buf.size();
        buf[pitchWrite] = in;

        // Dual Hann-windowed read heads separated by exactly kGrain / 2 in relative delay space.
        // Because w0 + w1 == 1.0 identically for all pitchRelDelay in [0, kGrain) and w == 0 at
        // wrap boundaries (0 and kGrain), grain transitions are 100% click-free.
        float out = 0.0f;
        for (int h = 0; h < 2; ++h) {
            float delay = pitchRelDelay + (h == 1 ? 0.5f * (float)kGrain : 0.0f);
            if (delay >= (float)kGrain) delay -= (float)kGrain;

            const float w = 0.5f * (1.0f - std::cos(2.0f * (float)M_PI * delay / (float)kGrain));
            float rp = (float)pitchWrite - delay;
            while (rp < 0.0f) rp += (float)size;
            const size_t i0 = (size_t)rp % size;
            const size_t i1 = (i0 + 1) % size;
            const float frac = rp - std::floor(rp);
            out += w * (buf[i0] * (1.0f - frac) + buf[i1] * frac);
        }
        if (pitchRestMix > 0.0f) {
            const size_t rest = (pitchWrite + size - (size_t)(kGrain / 2)) % size;
            out += pitchRestMix * (buf[rest] - out);
        }
        return out;
    }

    float processFormant(int c, float in, float ratio) {
        auto& inRing = fInput[c];
        const size_t N = (size_t)kFftN;
        inRing[fWritePos[c]] = in;
        fWritePos[c] = (fWritePos[c] + 1) % N;

        ++fHopCounter[c];
        if (fHopCounter[c] == (size_t)kFftHop) {
            fHopCounter[c] = 0;
            float re[N], im[N];
            for (int i = 0; i < (int)N; ++i) {
                const size_t idx = (fWritePos[c] + (size_t)i) % N;
                re[i] = inRing[idx] * fWin[i];
                im[i] = 0.0f;
            }
            fft(re, im, (int)N, false);

            float mag[(size_t)N / 2 + 1];
            {
                float cepRe[N], cepIm[N];
                for (int i = 0; i < (int)N; ++i) {
                    const float m = std::sqrt(re[i] * re[i] + im[i] * im[i]);
                    cepRe[i] = std::log(m + 1e-12f);
                    cepIm[i] = 0.0f;
                }
                for (int i = 1; i < (int)N / 2; ++i) cepRe[(size_t)N - i] = cepRe[i];
                fft(cepRe, cepIm, (int)N, false);
                const int lifter = 24;
                for (int i = lifter + 1; i < (int)N - lifter - 1; ++i) {
                    cepRe[i] = 0.0f;
                    cepIm[i] = 0.0f;
                }
                fft(cepRe, cepIm, (int)N, true);
                for (int i = 0; i <= (int)N / 2; ++i) mag[i] = std::exp(cepRe[i]);
            }

            float eBefore = 0.0f, eAfter = 0.0f;
            for (int i = 2; i <= (int)N / 2; ++i) {
                const float current = std::sqrt(re[i] * re[i] + im[i] * im[i]) + 1e-12f;
                eBefore += current * current;
                const float srcBin = clampf((float)i / ratio, 2.0f, (float)(N / 2));
                const int i0 = (int)srcBin;
                const int i1 = std::min(i0 + 1, (int)N / 2);
                const float frac = srcBin - std::floor(srcBin);
                const float warped = mag[i0] * (1.0f - frac) + mag[i1] * frac;
                // Move the envelope, keep the harmonics: scale each bin by the ratio of
                // the warped envelope to its own envelope (1 at a zero shift).
                const float g = clampf(warped / (mag[i] + 1e-12f), 0.05f, 20.0f);
                re[i] *= g;
                im[i] *= g;
                eAfter += (re[i] * re[i] + im[i] * im[i]);
            }
            // Energy compensation so formant shifting preserves signal loudness
            const float eNorm = (eAfter > 1e-12f && eBefore > 1e-12f)
                                    ? clampf(std::sqrt(eBefore / eAfter), 0.5f, 2.2f)
                                    : 1.0f;
            for (int i = 2; i <= (int)N / 2; ++i) {
                re[i] *= eNorm;
                im[i] *= eNorm;
                if (i < (int)N / 2) {
                    re[(size_t)N - i] = re[i];
                    im[(size_t)N - i] = -im[i];
                }
            }
            fft(re, im, (int)N, true);

            for (int i = 0; i < (int)N; ++i) fOla[c][(size_t)i] += re[i] * fWin[i];
            for (int i = 0; i < (int)kFftHop; ++i) {
                fOutQueue[c][fEmitPos[c]] = fOla[c][i] * (4.0f / 6.0f);
                fEmitPos[c] = (fEmitPos[c] + 1) % N;
            }
            for (int i = 0; i < (int)N - (int)kFftHop; ++i)
                fOla[c][i] = fOla[c][(size_t)i + (size_t)kFftHop];
            for (int i = 0; i < (int)kFftHop; ++i)
                fOla[c][(size_t)(N - kFftHop) + i] = 0.0f;
        }

        const float out = fOutQueue[c][fReadPos[c]];
        fOutQueue[c][fReadPos[c]] = 0.0f;
        fReadPos[c] = (fReadPos[c] + 1) % N;
        return out;
    }

    float processAmbience(int c, float dry) {
        // 1-pole high-pass (~600 Hz, sample-rate correct) on the reverb send: keeps the room
        // bright and stops low end from muddying the mix (dry path is untouched).
        ambHpLp[c] = ambHpCoef * ambHpLp[c] + (1.0f - ambHpCoef) * dry;
        const float hpIn = dry - ambHpLp[c];

        // 1. Write high-passed signal into pre-delay / early-reflection ring buffer
        auto& pre = ambPreBuf[c];
        pre[ambPrePos] = hpIn;

        // Read pre-delayed input into the reverb tank (dual-tap crossfade on redraw: no pitch bend)
        float preDelayed = readDelay(pre.data(), ambPrePos, curAmbPreDelay, kPreDelayMax);
        if (ambPreXfade < 1.0f) {
            const float w = 0.5f * (1.0f - std::cos((float)M_PI * ambPreXfade));
            const float old = readDelay(pre.data(), ambPrePos, prevAmbPreDelay, kPreDelayMax);
            preDelayed = old * (1.0f - w) + preDelayed * w;
        }

        // 3 early reflection taps (5-21 ms) with alternating polarity for spatial width
        const size_t e0 = (ambPrePos + kPreDelayMax - (size_t)d.ambEarlyDelays[c][0]) % kPreDelayMax;
        const size_t e1 = (ambPrePos + kPreDelayMax - (size_t)d.ambEarlyDelays[c][1]) % kPreDelayMax;
        const size_t e2 = (ambPrePos + kPreDelayMax - (size_t)d.ambEarlyDelays[c][2]) % kPreDelayMax;
        const float early = curAmbEarlyGain * (0.60f * pre[e0] - 0.45f * pre[e1] + 0.32f * pre[e2]);

        // 2. 4 parallel lowpass-damped feedback comb filters (fixed lengths, smoothed decay)
        float tank = 0.0f;
        const float fb = curAmbFeedback;
        const float damp = d.ambDamp;
        for (int k = 0; k < 4; ++k) {
            auto& cb = ambCombBuf[c][k];
            const size_t cpos = ambCombPos[c][k];
            const size_t rpos = (cpos + kCombMax - (size_t)d.ambCombDelays[c][k]) % kCombMax;
            const float y = cb[rpos];
            ambCombLp[c][k] = y * (1.0f - damp) + ambCombLp[c][k] * damp;
            cb[cpos] = preDelayed + fb * ambCombLp[c][k];
            ambCombPos[c][k] = (cpos + 1) % kCombMax;
            tank += (k & 1) ? -y : y;
        }
        tank *= kAmbTankGain;

        // 3. 2 series Schroeder allpass diffusers on the late reverb tank (Moorer topology)
        constexpr float kApGain = 0.6f;
        for (int k = 0; k < 2; ++k) {
            auto& ab = ambApBuf[c][k];
            const size_t apos = ambApPos[c][k];
            const size_t rpos = (apos + kApMax - (size_t)d.ambApDelays[c][k]) % kApMax;
            const float bufOut = ab[rpos];
            const float inVal  = tank + kApGain * bufOut;
            ab[apos] = inVal;
            tank = bufOut - kApGain * inVal;
            ambApPos[c][k] = (apos + 1) % kApMax;
        }

        const float wet = early + tank;
        return d.ambDry * dry + curAmbWet * wet * kAmbWetGain;
    }

    // Tank and wet gains, tuned by ear for a level-matched room at full amount.
    static constexpr float kAmbTankGain = 0.25f;
    static constexpr float kAmbWetGain  = 1.44f;
};

// --------------------------------------------------------------- lifecycle

RandomizeCore::RandomizeCore(float sampleRate) : impl_(new Impl(sampleRate)) {
    impl_->rng ^= ((uint64_t)std::random_device{}() << 32) ^ (uint64_t)std::random_device{}();
}

RandomizeCore::RandomizeCore(float sampleRate, uint64_t seed) : impl_(new Impl(sampleRate)) {
    impl_->rng = seed ? seed : 0x9E3779B97F4A7C15ull;
}

RandomizeCore::~RandomizeCore() { delete impl_; }

void RandomizeCore::reinit(float sampleRate) {
    const uint64_t keepRng       = impl_ ? impl_->rng : 0x9E3779B97F4A7C15ull;
    const bool keepLatched       = impl_ ? impl_->latched : false;
    const bool keepEverDrawn     = impl_ ? impl_->everDrawn : false;
    // Kept in ms, not samples, so a sample-rate change rescales it (and the ambience
    // comb/allpass lengths stay the ones configured for the new rate).
    const DrawState keepDraw     = impl_ ? impl_->drawState() : DrawState{};
    const TriggerMode keepTrig   = impl_ ? impl_->p.trigger : TriggerMode::Transient;
    delete impl_;
    impl_ = new Impl(sampleRate);
    impl_->rng = keepRng;
    if (keepTrig == TriggerMode::Midi) {
        impl_->applyDrawState(keepDraw);
        impl_->latched = keepLatched;
        impl_->everDrawn = keepEverDrawn;
    }
}

void RandomizeCore::setParams(const Params& p) {
    // Follow the host transport. A start or a jump (beyond tempo-ramp drift) resets
    // the step so the clock never fires for the skipped region.
    const bool lock = p.transportPlaying && p.ppqKnown;
    if (lock && (!impl_->hostLocked || std::fabs(p.ppqPosition - impl_->hostBeat) > 0.05))
        impl_->hostStep = Impl::kNoStep;
    if (lock) impl_->hostBeat = p.ppqPosition;
    impl_->hostLocked = lock;

    if (p.trigger != impl_->p.trigger) {
        impl_->latched = false;
        impl_->syncCounter = 0;
        impl_->hostStep = Impl::kNoStep;
        if (p.trigger == TriggerMode::Midi && !impl_->everDrawn) {
            impl_->p = p;
            impl_->redraw(true);
            impl_->resetDspState();
            impl_->latched = true;
            return;
        }
    }
    impl_->p = p;
}

void RandomizeCore::onTransient() {
    if (impl_->p.trigger == TriggerMode::Midi) {
        if (!impl_->latched) {
            impl_->redraw(true);
            impl_->resetDspState();
            impl_->latched = true;
        } else {
            impl_->resetDspState();
        }
        return;
    }
    if (!impl_->p.freezeDraw) {
        impl_->redraw(true);
    }
    // Prevent internal detector from immediately double-triggering on sample 0 of this hit
    impl_->detectorCooldown = (int)(0.10f * impl_->sr);
    impl_->detectorArmed = false;
}

void RandomizeCore::onMidiNote() {
    if (!impl_->p.freezeDraw) {
        impl_->redraw(false);
    }
    impl_->latched = true;
}

void RandomizeCore::forceTrigger() {
    impl_->redraw(false);
    impl_->latched = true;
}

DrawState RandomizeCore::getDrawState() const {
    return impl_->drawState();
}

void RandomizeCore::setDrawState(const DrawState& draw) {
    impl_->applyDrawState(draw);
}

void RandomizeCore::restart(uint64_t seed) {
    impl_->rng = seed ? seed : 0x9E3779B97F4A7C15ull;
    impl_->resetDspState();
    impl_->markIdle();
    impl_->hostStep = Impl::kNoStep;
    if (!impl_->p.freezeDraw) {
        impl_->redraw(true);
    }
    impl_->latched = true;
}

Telemetry RandomizeCore::getTelemetry() const {
    return impl_ ? impl_->telem : Telemetry{};
}

void RandomizeCore::process(float* L, float* R, std::size_t nframes) {
    const Params& p = impl_->p;
    if (nframes == 0) return;

    // Track input peak levels for UI telemetry
    float inPkL = 0.0f, inPkR = 0.0f;
    for (std::size_t n = 0; n < nframes; ++n) {
        inPkL = std::max(inPkL, std::fabs(L[n]));
        inPkR = std::max(inPkR, std::fabs(R[n]));
    }
    impl_->telem.inPeakL = inPkL;
    impl_->telem.inPeakR = inPkR;

    const float sens = clampf(p.sensitivity, 0.0f, 1.0f);
    impl_->telem.thresholdNorm = 1.0f - 0.85f * sens;

    if (p.bypass) {
        impl_->telem.outPeakL = inPkL;
        impl_->telem.outPeakR = inPkR;
        impl_->telem.detectorNorm = std::min(1.0f, 0.5f * (inPkL + inPkR) * 1.6f);
        impl_->markIdle();
        impl_->advanceHostBeat(nframes);
        return;
    }

    const bool anyActive = p.pitch > 0 || p.formant > 0 || p.panorama > 0 ||
                           p.ambience > 0 || p.timing > 0 || p.distortion > 0 || p.volume > 0;
    if (!anyActive) {
        impl_->telem.outPeakL = inPkL;
        impl_->telem.outPeakR = inPkR;
        impl_->telem.detectorNorm = std::min(1.0f, 0.5f * (inPkL + inPkR) * 1.6f);
        impl_->markIdle();
        impl_->advanceHostBeat(nframes);
        return; // bit-exact passthrough
    }

    // Modules starting to run again begin from silence instead of replaying the
    // tail they held when they stopped. The timing and pitch lines are fed on every
    // main-path sample, so they only go stale across an early-return block.
    if (!impl_->mainPathActive) impl_->clearTimingAndPitch();
    if (p.pitch > 0.0f && !impl_->pitchActive) { // resting head: plain 512-sample tap
        impl_->pitchRelDelay = 0.0f;
        impl_->pitchRestMix  = 0.0f;
    }
    if (p.formant > 0.0f && !impl_->formantActive) impl_->clearFormant();
    if (p.ambience > 0.0f && !impl_->ambienceActive) impl_->clearAmbience();
    impl_->mainPathActive = true;
    impl_->pitchActive    = p.pitch > 0.0f;
    impl_->formantActive  = p.formant > 0.0f;
    impl_->ambienceActive = p.ambience > 0.0f;

    // Ensure an initial draw exists before sample 0
    if (!impl_->everDrawn) {
        impl_->redraw(true);
    }

    // Envelope detector constants: fast (1 ms / 8 ms) vs slow (28 ms / 45 ms)
    // Catches drum hits, plucks, and note transitions (+2.4 dB at 100% sens) while never
    // false-triggering on steady continuous sine/synth tones.
    const float attFast = 1.0f - std::exp(-1.0f / (0.0010f * impl_->sr));
    const float relFast = 1.0f - std::exp(-1.0f / (0.0080f * impl_->sr));
    const float attSlow = 1.0f - std::exp(-1.0f / (0.0280f * impl_->sr));
    const float relSlow = 1.0f - std::exp(-1.0f / (0.0450f * impl_->sr));
    const float minThresh   = transientFloorGain(sens);
    const float ratioThresh = 1.32f + 1.15f * (1.0f - sens);

    // Sync / Euclidean mode period in samples
    const float bpm = clampf(p.bpm, 20.0f, 300.0f);
    const size_t syncPeriod = (size_t)std::max(64.0f, (60.0f / bpm) * syncDivisionBeats(p.length) * impl_->sr);

    // Sync / Prob. sync step: on the host's beat grid while it plays, else a free counter.
    const double divisionBeats = syncDivisionBeats(p.length);
    const double beatsPerSample = impl_->beatsPerSample();
    const float restStep = 1.0f / (0.02f * impl_->sr); // pitch resting crossfade: 20 ms
    auto clockStep = [&]() {
        if (impl_->hostLocked) {
            const double pos = impl_->hostBeat / divisionBeats;
            const int64_t step = (int64_t)std::floor(pos + 1e-9);
            const bool fire = impl_->hostStep == Impl::kNoStep
                ? pos - (double)step < beatsPerSample / divisionBeats // started exactly on a step
                : step != impl_->hostStep;
            impl_->hostStep = step;
            return fire;
        }
        if (++impl_->syncCounter >= syncPeriod) {
            impl_->syncCounter = 0;
            return true;
        }
        return false;
    };

    // Drift LFO period in samples (3.0s at sens=0 down to 0.10s at sens=1)
    const size_t driftPeriod = (size_t)std::max(256.0f, driftPeriodSeconds(sens) * impl_->sr);

    // Parameter smoothing coefficient (~2 ms snap at smooth=0, up to ~180 ms glide at smooth=1;
    // Drift LFO mode enforces a minimum 55 ms glide for organic click-free modulation)
    const float smoothAmt = (p.trigger == TriggerMode::Drift)
                                ? std::max(0.55f, clampf(p.smooth, 0.0f, 1.0f))
                                : clampf(p.smooth, 0.0f, 1.0f);
    const float smoothTau = smoothingSeconds(smoothAmt, false); // smoothAmt already holds the Drift floor
    const float smoothAlpha = 1.0f - std::exp(-1.0f / (smoothTau * impl_->sr));
    const float ambAlpha    = 1.0f - std::exp(-1.0f / (std::max(0.015f, smoothTau) * impl_->sr));
    // Timing tap crossfade: 1.5 ms at smooth=0 (masked by the transient), up to ~60 ms at smooth=1
    const float delayXfadeInc = 1.0f / ((0.0015f + 0.060f * smoothAmt * smoothAmt) * impl_->sr);
    const float ambPreXfadeInc = 1.0f / (0.020f * impl_->sr);
    const float wetMix = clampf(p.mix, 0.0f, 1.0f);
    const bool  useMix = wetMix < 0.9999f;

    float outPkL = 0.0f, outPkR = 0.0f;
    float maxDetNorm = 0.0f;

    for (std::size_t n = 0; n < nframes; ++n) {
        const float dryL = L[n];
        const float dryR = R[n];
        const float xAmp = 0.5f * (std::fabs(dryL) + std::fabs(dryR));

        impl_->envFast += (xAmp > impl_->envFast ? attFast : relFast) * (xAmp - impl_->envFast);
        impl_->envSlow += (xAmp > impl_->envSlow ? attSlow : relSlow) * (xAmp - impl_->envSlow);

        if (p.trigger == TriggerMode::Transient) {
            if (sens > 0.001f) {
                if (impl_->detectorCooldown > 0) {
                    --impl_->detectorCooldown;
                }
                if (!impl_->detectorArmed && (impl_->envFast < 1.10f * impl_->envSlow || impl_->detectorCooldown == 0)) {
                    impl_->detectorArmed = true;
                }
                const float req = ratioThresh * impl_->envSlow + minThresh * 0.2f;
                if (req > 1e-6f) {
                    const float normSpike = clampf((impl_->envFast / req) * impl_->telem.thresholdNorm, 0.0f, 1.0f);
                    maxDetNorm = std::max(maxDetNorm, normSpike);
                }
                if (impl_->detectorCooldown == 0 && impl_->detectorArmed &&
                    impl_->envFast > minThresh &&
                    impl_->envFast > req) {
                    if (!p.freezeDraw) {
                        impl_->redraw(false);
                    }
                    impl_->detectorCooldown = (int)(0.090f * impl_->sr);
                    impl_->detectorArmed = false;
                    impl_->envSlow = std::max(impl_->envSlow, impl_->envFast);
                }
            }
        } else if (p.trigger == TriggerMode::Sync) {
            if (clockStep()) {
                if (!p.freezeDraw) {
                    impl_->redraw(false);
                }
            }
            maxDetNorm = std::max(maxDetNorm, std::min(1.0f, xAmp * 1.6f));
        } else if (p.trigger == TriggerMode::Drift) {
            if (++impl_->syncCounter >= driftPeriod) {
                impl_->syncCounter = 0;
                if (!p.freezeDraw) {
                    impl_->redraw(false);
                }
            }
            maxDetNorm = std::max(maxDetNorm, std::min(1.0f, xAmp * 1.6f));
        } else if (p.trigger == TriggerMode::Gate) {
            // Phrase Gate: triggers silently in the gap after an audio phrase ends
            const float openThresh  = std::max(0.0015f, minThresh * 1.2f);
            const float closeThresh = openThresh * 0.45f;
            if (impl_->envFast > openThresh) {
                impl_->gateActive = true;
                impl_->gateSilenceSamples = 0;
            } else if (impl_->gateActive && impl_->envSlow < closeThresh) {
                if (++impl_->gateSilenceSamples >= (int)(0.035f * impl_->sr)) {
                    impl_->gateActive = false;
                    impl_->gateSilenceSamples = 0;
                    if (!p.freezeDraw) {
                        impl_->redraw(false);
                    }
                }
            }
            maxDetNorm = std::max(maxDetNorm, std::min(1.0f, xAmp * 1.6f));
        } else if (p.trigger == TriggerMode::Euclidean) {
            if (clockStep()) {
                const float prob = syncProbability(sens);
                if (!p.freezeDraw && u01(impl_->rng) <= prob) {
                    impl_->redraw(false);
                }
            }
            maxDetNorm = std::max(maxDetNorm, std::min(1.0f, xAmp * 1.6f));
        } else {
            maxDetNorm = std::max(maxDetNorm, std::min(1.0f, xAmp * 1.6f));
        }

        // Smoothly glide per-sample parameters toward target draw
        impl_->curGain         += smoothAlpha * (impl_->d.gain - impl_->curGain);
        impl_->curPanL         += smoothAlpha * (impl_->d.panL - impl_->curPanL);
        impl_->curPanR         += smoothAlpha * (impl_->d.panR - impl_->curPanR);
        impl_->curDrive        += smoothAlpha * (impl_->d.drive - impl_->curDrive);
        impl_->curDistMakeup   += smoothAlpha * (impl_->d.distMakeup - impl_->curDistMakeup);
        // Timing: advance the dual-tap crossfade (curDelaySamples is the target tap, no glide)
        if (impl_->delayXfade < 1.0f) {
            impl_->delayXfade = std::min(1.0f, impl_->delayXfade + delayXfadeInc);
        }
        const float wDelay = 0.5f * (1.0f - std::cos((float)M_PI * impl_->delayXfade));
        // Ambience: slow (>= 15 ms) smoothing so wet/decay changes never click; 20 ms pre-delay tap crossfade
        impl_->curAmbWet       += ambAlpha * (impl_->d.ambWet - impl_->curAmbWet);
        impl_->curAmbFeedback  += ambAlpha * (impl_->d.ambFeedback - impl_->curAmbFeedback);
        impl_->curAmbEarlyGain += ambAlpha * (impl_->d.ambEarlyGain - impl_->curAmbEarlyGain);
        if (impl_->ambPreXfade < 1.0f) {
            impl_->ambPreXfade = std::min(1.0f, impl_->ambPreXfade + ambPreXfadeInc);
        }
        if (smoothAmt > 0.001f) {
            impl_->curPitchRate    += smoothAlpha * (impl_->d.pitchRate - impl_->curPitchRate);
            impl_->curFormantRatio += smoothAlpha * (impl_->d.formantRatio - impl_->curFormantRatio);
        } else {
            impl_->curPitchRate    = impl_->d.pitchRate;
            impl_->curFormantRatio = impl_->d.formantRatio;
        }

        for (int c = 0; c < 2; ++c) {
            float* ch = c == 0 ? L : R;
            const float dry = c == 0 ? dryL : dryR;
            float x = dry;

            // 1. timing (delay from draw)
            {
                auto& buf = impl_->delayBuf[c];
                const size_t size = buf.size();
                buf[impl_->delayPos] = x;
                if (p.timing > 0.0f) {
                    const float cur = impl_->readDelay(buf.data(), impl_->delayPos, impl_->curDelaySamples, size);
                    if (wDelay < 1.0f) {
                        const float prev = impl_->readDelay(buf.data(), impl_->delayPos, impl_->prevDelaySamples, size);
                        x = prev * (1.0f - wDelay) + cur * wDelay;
                    } else {
                        x = cur;
                    }
                }
            }

            // 2. pitch (granular, duration-preserving; stereo-locked phase)
            if (p.pitch > 0.0f) {
                x = impl_->processPitch(c, x) * 1.15f;
            } else {
                impl_->pitchBuf[c][impl_->pitchWrite] = x; // keep the line fresh for re-entry
            }

            // 3. formant (WOLA envelope warp; stereo-coherent ratio)
            if (p.formant > 0.0f) {
                x = impl_->processFormant(c, x, impl_->curFormantRatio);
            }

            // 4. distortion (tanh soft-clip, two-branch pre-gain)
            if (p.distortion > 0.0f) {
                x = std::tanh(impl_->curDrive * x) * impl_->curDistMakeup;
            }

            // 5. volume
            if (p.volume > 0.0f) {
                x *= impl_->curGain;
            }

            // 6. panorama (constant-sum stereo pan: L = 1-u, R = 1+u)
            if (p.panorama > 0.0f) {
                x *= (c == 0 ? impl_->curPanL : impl_->curPanR);
            }

            // 7. ambience (stereo room ambience reverb)
            if (p.ambience > 0.0f) {
                x = impl_->processAmbience(c, x);
            }

            if (useMix) {
                x = dry * (1.0f - wetMix) + x * wetMix;
            }

            ch[n] = x;
            if (c == 0) outPkL = std::max(outPkL, std::fabs(x));
            else        outPkR = std::max(outPkR, std::fabs(x));
        }

        // Advance shared stereo write pointers and pitch read delay
        impl_->delayPos = (impl_->delayPos + 1) % Impl::kDelayBufSize;
        impl_->pitchWrite = (impl_->pitchWrite + 1) % Impl::kPitchBufSize;
        if (p.pitch > 0.0f) {
            impl_->pitchRelDelay += 1.0f - impl_->curPitchRate;
            while (impl_->pitchRelDelay < 0.0f) impl_->pitchRelDelay += (float)Impl::kGrain;
            while (impl_->pitchRelDelay >= (float)Impl::kGrain) impl_->pitchRelDelay -= (float)Impl::kGrain;
            // A 0-cent draw leaves the heads wherever they drifted, two taps up to half a
            // grain apart. Crossfade to the resting tap, then park the heads there: at
            // pitchRelDelay == 0 the heads output exactly that tap, so the switch is silent.
            const bool atRest = impl_->d.pitchRate == 1.0f && std::fabs(1.0f - impl_->curPitchRate) < 1e-4f;
            if (atRest) impl_->curPitchRate = 1.0f; // stop the heads creeping by rounding
            if (atRest && impl_->pitchRelDelay != 0.0f) {
                impl_->pitchRestMix = std::min(1.0f, impl_->pitchRestMix + restStep);
                if (impl_->pitchRestMix >= 1.0f) {
                    impl_->pitchRelDelay = 0.0f;
                    impl_->pitchRestMix  = 0.0f;
                }
            } else if (impl_->pitchRestMix > 0.0f) {
                impl_->pitchRestMix = std::max(0.0f, impl_->pitchRestMix - restStep);
            }
        }
        impl_->ambPrePos = (impl_->ambPrePos + 1) % Impl::kPreDelayMax;
        if (impl_->hostLocked) impl_->hostBeat += beatsPerSample;
    }

    impl_->telem.outPeakL = outPkL;
    impl_->telem.outPeakR = outPkR;
    impl_->telem.detectorNorm = maxDetNorm;
}

} // namespace randomize
