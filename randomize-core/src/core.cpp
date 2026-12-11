/* SPDX-License-Identifier: AGPL-3.0-or-later */
// randomize/src/core.cpp — implementation of the portable randomize core.
//
// Module chain (see dsp-spec.md):
//   timing -> pitch -> formant -> distortion -> volume -> panorama -> ambience
#include "randomize/core.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <vector>

namespace randomize {

namespace {

static_assert(std::atomic<float>::is_always_lock_free, "std::atomic<float> must be lock-free");
static_assert(std::atomic<uint32_t>::is_always_lock_free, "std::atomic<uint32_t> must be lock-free");
static_assert(std::atomic<bool>::is_always_lock_free, "std::atomic<bool> must be lock-free");

inline constexpr double kPiD = 3.14159265358979323846;
inline constexpr float  kPi  = 3.14159265358979323846f;
inline constexpr double kLn2 = 0.693147180559945309417;

inline uint64_t xorshift64(uint64_t& s) noexcept RANDOMIZE_NONBLOCKING {
    if (s == 0) s = 0x9E3779B97F4A7C15ull;
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
}

inline float u01(uint64_t& s) noexcept RANDOMIZE_NONBLOCKING {
    return (float)((xorshift64(s) >> 40) * (1.0 / 16777216.0));
}

inline float urange(uint64_t& s, float lo, float hi) noexcept RANDOMIZE_NONBLOCKING {
    return lo + (hi - lo) * u01(s);
}

inline float dbToLin(float db) noexcept RANDOMIZE_NONBLOCKING {
    return std::pow(10.0f, db / 20.0f);
}

inline float clampf(float v, float lo, float hi) noexcept RANDOMIZE_NONBLOCKING {
    if (!std::isfinite(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}

inline float clampfDefault(float v, float lo, float hi, float fallback) noexcept RANDOMIZE_NONBLOCKING {
    if (!std::isfinite(v)) return fallback;
    return v < lo ? lo : (v > hi ? hi : v);
}

inline float sanitizeAudio(float x) noexcept RANDOMIZE_NONBLOCKING {
    return std::isfinite(x) ? x : 0.0f;
}

inline float flushDenormal(float x) noexcept RANDOMIZE_NONBLOCKING {
    return (std::fabs(x) < 1.0e-24f) ? 0.0f : x;
}

inline double flushDenormal(double x) noexcept RANDOMIZE_NONBLOCKING {
    return (std::fabs(x) < 1.0e-24) ? 0.0 : x;
}

// 4-point Cubic Hermite (Catmull-Rom) fractional delay kernel.
inline float cubicHermite(float ym1, float y0, float y1, float y2, float t) noexcept RANDOMIZE_NONBLOCKING {
    const float c0 = y0;
    const float c1 = 0.5f * (y1 - ym1);
    const float c2 = ym1 - 2.5f * y0 + 2.0f * y1 - 0.5f * y2;
    const float c3 = 0.5f * (y2 - ym1) + 1.5f * (y0 - y1);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

// Overflow-proof first antiderivative of tanh(x):
//   ln(cosh(x)) = |x| + ln(1 + exp(-2|x|)) - ln(2)
inline double adaaTanhF1(double x) noexcept RANDOMIZE_NONBLOCKING {
    const double ax = std::fabs(x);
    return ax + std::log1p(std::exp(-2.0 * ax)) - kLn2;
}

// Exact minimum-phase elliptic polyphase halfband allpass coefficients (Ch. 4):
//   Stage 1 (3+3, tbw=0.08): 0.0000 dB passband ripple to 0.42*fs, -94.9 dB stopband
//   Stage 2 (2+2, tbw=0.25): 0.0000 dB passband ripple to 0.25*fs2x, -109 dB stopband
//   Stage 3 (1+1, tbw=0.35): 0.0000 dB passband ripple to 0.15*fs4x, -80+ dB stopband
// Smaller coefficients (A) have LONGER delay; larger coefficients (B) have SHORTER delay.
inline constexpr double kHiirS1A[3] = {0.045362164349, 0.337149687979, 0.708064136364};
inline constexpr double kHiirS1B[3] = {0.168087481235, 0.522377854308, 0.897445591173};
inline constexpr double kHiirS2A[2] = {0.042454709865, 0.393319893190};
inline constexpr double kHiirS2B[2] = {0.170739850497, 0.745713588720};
inline constexpr double kHiirS3A[1] = {0.115747255040};
inline constexpr double kHiirS3B[1] = {0.546742101615};

template <size_t N>
struct AllpassCascade {
    double x1[N] = {};
    double y1[N] = {};

    void clear() noexcept RANDOMIZE_NONBLOCKING {
        for (size_t i = 0; i < N; ++i) {
            x1[i] = 0.0;
            y1[i] = 0.0;
        }
    }

    inline double process(double x, const double (&coeffs)[N]) noexcept RANDOMIZE_NONBLOCKING {
        for (size_t i = 0; i < N; ++i) {
            const double y = flushDenormal(coeffs[i] * (x - y1[i]) + x1[i]);
            x1[i] = x;
            y1[i] = y;
            x = y;
        }
        return x;
    }
};

template <size_t N>
struct HiirUpsampler2x {
    AllpassCascade<N> apA;
    AllpassCascade<N> apB;

    void clear() noexcept RANDOMIZE_NONBLOCKING {
        apA.clear();
        apB.clear();
    }

    inline void process(double in, double& out0, double& out1,
                        const double (&cA)[N], const double (&cB)[N]) noexcept RANDOMIZE_NONBLOCKING {
        // out0 = even sample y[2n] (longer delay path A); out1 = odd sample y[2n+1] (shorter path B)
        out0 = apA.process(in, cA);
        out1 = apB.process(in, cB);
    }
};

template <size_t N>
struct HiirDownsampler2x {
    AllpassCascade<N> apA;
    AllpassCascade<N> apB;

    void clear() noexcept RANDOMIZE_NONBLOCKING {
        apA.clear();
        apB.clear();
    }

    inline double process(double in0, double in1,
                          const double (&cA)[N], const double (&cB)[N]) noexcept RANDOMIZE_NONBLOCKING {
        // in0 is earlier (carries z^-1 relative to in1) -> shorter allpass path B; in1 -> longer path A
        return 0.5 * (apA.process(in1, cA) + apB.process(in0, cB));
    }
};

struct DistortionChannel {
    HiirUpsampler2x<3> up1;
    HiirUpsampler2x<2> up2;
    HiirUpsampler2x<1> up3;
    HiirDownsampler2x<1> dn3;
    HiirDownsampler2x<2> dn2;
    HiirDownsampler2x<3> dn1;
    double adaaXPrev  = 0.0;
    double adaaF1Prev = 0.0;

    void clear() noexcept RANDOMIZE_NONBLOCKING {
        up1.clear();
        up2.clear();
        up3.clear();
        dn3.clear();
        dn2.clear();
        dn1.clear();
        adaaXPrev  = 0.0;
        adaaF1Prev = 0.0;
    }

    inline double adaaTanh(double x) noexcept RANDOMIZE_NONBLOCKING {
        const double f1 = adaaTanhF1(x);
        const double dx = x - adaaXPrev;
        double y = 0.0;
        if (std::fabs(dx) > 1.0e-6) {
            y = (f1 - adaaF1Prev) / dx;
        } else {
            y = std::tanh(0.5 * (x + adaaXPrev));
        }
        adaaXPrev  = x;
        adaaF1Prev = f1;
        return y;
    }

    inline float process(float xIn, double drive, int osFactor) noexcept RANDOMIZE_NONBLOCKING {
        const double x = static_cast<double>(xIn);
        if (osFactor == 8) {
            double s2_0, s2_1;
            up1.process(x, s2_0, s2_1, kHiirS1A, kHiirS1B);
            double s4[4];
            up2.process(s2_0, s4[0], s4[1], kHiirS2A, kHiirS2B);
            up2.process(s2_1, s4[2], s4[3], kHiirS2A, kHiirS2B);
            double r4[4];
            for (int k = 0; k < 4; ++k) {
                double s8_0, s8_1;
                up3.process(s4[k], s8_0, s8_1, kHiirS3A, kHiirS3B);
                const double w0 = adaaTanh(drive * s8_0);
                const double w1 = adaaTanh(drive * s8_1);
                r4[k] = dn3.process(w0, w1, kHiirS3A, kHiirS3B);
            }
            const double r2_0 = dn2.process(r4[0], r4[1], kHiirS2A, kHiirS2B);
            const double r2_1 = dn2.process(r4[2], r4[3], kHiirS2A, kHiirS2B);
            return static_cast<float>(dn1.process(r2_0, r2_1, kHiirS1A, kHiirS1B));
        }
        if (osFactor == 4) {
            double s2_0, s2_1;
            up1.process(x, s2_0, s2_1, kHiirS1A, kHiirS1B);
            double s4[4];
            up2.process(s2_0, s4[0], s4[1], kHiirS2A, kHiirS2B);
            up2.process(s2_1, s4[2], s4[3], kHiirS2A, kHiirS2B);
            for (int k = 0; k < 4; ++k) s4[k] = adaaTanh(drive * s4[k]);
            const double r2_0 = dn2.process(s4[0], s4[1], kHiirS2A, kHiirS2B);
            const double r2_1 = dn2.process(s4[2], s4[3], kHiirS2A, kHiirS2B);
            return static_cast<float>(dn1.process(r2_0, r2_1, kHiirS1A, kHiirS1B));
        }
        // 2x (>= 176.4 kHz -> 352.8..384 kHz internal)
        double s2_0, s2_1;
        up1.process(x, s2_0, s2_1, kHiirS1A, kHiirS1B);
        const double w0 = adaaTanh(drive * s2_0);
        const double w1 = adaaTanh(drive * s2_1);
        return static_cast<float>(dn1.process(w0, w1, kHiirS1A, kHiirS1B));
    }
};

// Wait-free per-field atomic Telemetry storage (100% TSan & RTSan clean).
struct AtomicTelemetry {
    std::atomic<uint32_t> triggerCount{0};
    std::atomic<float>    pitchCents{0.0f};
    std::atomic<float>    formantOctaves{0.0f};
    std::atomic<float>    panOffset{0.0f};
    std::atomic<float>    delayMs{0.0f};
    std::atomic<float>    driveDb{0.0f};
    std::atomic<bool>     distHot{false};
    std::atomic<float>    volumeDb{0.0f};
    std::atomic<float>    ambRoomPct{100.0f};
    std::atomic<float>    ambWetPct{0.0f};
    std::atomic<float>    inPeakL{0.0f};
    std::atomic<float>    inPeakR{0.0f};
    std::atomic<float>    outPeakL{0.0f};
    std::atomic<float>    outPeakR{0.0f};
    std::atomic<float>    detectorNorm{0.0f};
    std::atomic<float>    thresholdNorm{0.5f};

    void store(const Telemetry& t) noexcept RANDOMIZE_NONBLOCKING {
        pitchCents.store(t.pitchCents, std::memory_order_relaxed);
        formantOctaves.store(t.formantOctaves, std::memory_order_relaxed);
        panOffset.store(t.panOffset, std::memory_order_relaxed);
        delayMs.store(t.delayMs, std::memory_order_relaxed);
        driveDb.store(t.driveDb, std::memory_order_relaxed);
        distHot.store(t.distHot, std::memory_order_relaxed);
        volumeDb.store(t.volumeDb, std::memory_order_relaxed);
        ambRoomPct.store(t.ambRoomPct, std::memory_order_relaxed);
        ambWetPct.store(t.ambWetPct, std::memory_order_relaxed);
        inPeakL.store(t.inPeakL, std::memory_order_relaxed);
        inPeakR.store(t.inPeakR, std::memory_order_relaxed);
        outPeakL.store(t.outPeakL, std::memory_order_relaxed);
        outPeakR.store(t.outPeakR, std::memory_order_relaxed);
        detectorNorm.store(t.detectorNorm, std::memory_order_relaxed);
        thresholdNorm.store(t.thresholdNorm, std::memory_order_relaxed);
        triggerCount.store(t.triggerCount, std::memory_order_release);
    }

    Telemetry load() const noexcept RANDOMIZE_NONBLOCKING {
        Telemetry t;
        t.triggerCount   = triggerCount.load(std::memory_order_acquire);
        t.pitchCents     = pitchCents.load(std::memory_order_relaxed);
        t.formantOctaves = formantOctaves.load(std::memory_order_relaxed);
        t.panOffset      = panOffset.load(std::memory_order_relaxed);
        t.delayMs        = delayMs.load(std::memory_order_relaxed);
        t.driveDb        = driveDb.load(std::memory_order_relaxed);
        t.distHot        = distHot.load(std::memory_order_relaxed);
        t.volumeDb       = volumeDb.load(std::memory_order_relaxed);
        t.ambRoomPct     = ambRoomPct.load(std::memory_order_relaxed);
        t.ambWetPct      = ambWetPct.load(std::memory_order_relaxed);
        t.inPeakL        = inPeakL.load(std::memory_order_relaxed);
        t.inPeakR        = inPeakR.load(std::memory_order_relaxed);
        t.outPeakL       = outPeakL.load(std::memory_order_relaxed);
        t.outPeakR       = outPeakR.load(std::memory_order_relaxed);
        t.detectorNorm   = detectorNorm.load(std::memory_order_relaxed);
        t.thresholdNorm  = thresholdNorm.load(std::memory_order_relaxed);
        return t;
    }
};

// Compute period in beats (1.0 = quarter note) for the 24 Sync length divisions.
float syncDivisionBeats(float normLength) noexcept RANDOMIZE_NONBLOCKING {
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

float snapToScale(float semitones, const float* degs, int count) noexcept RANDOMIZE_NONBLOCKING {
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

inline constexpr float kFifthsScale[] = {-12.0f, -7.0f, -5.0f, 0.0f, 5.0f, 7.0f, 12.0f};
inline constexpr float kPentaScale[]  = {-12.0f, -9.0f, -7.0f, -5.0f, -2.0f, 0.0f, 3.0f, 5.0f, 7.0f, 10.0f, 12.0f};
inline constexpr float kMinorScale[]  = {-12.0f, -10.0f, -9.0f, -7.0f, -5.0f, -4.0f, -2.0f, 0.0f, 2.0f, 3.0f, 5.0f, 7.0f, 8.0f, 10.0f, 12.0f};

float quantizePitchCents(float rawCents, PitchQuantMode mode) noexcept RANDOMIZE_NONBLOCKING {
    if (mode == PitchQuantMode::Free) return rawCents;
    const float st = rawCents * 0.01f;
    if (mode == PitchQuantMode::Semitones) {
        return std::round(st) * 100.0f;
    }
    if (mode == PitchQuantMode::FifthOct) {
        return snapToScale(st, kFifthsScale, 7);
    }
    if (mode == PitchQuantMode::Pentatonic) {
        return snapToScale(st, kPentaScale, 11);
    }
    if (mode == PitchQuantMode::ScaleMinor) {
        return snapToScale(st, kMinorScale, 15);
    }
    return rawCents;
}

// Convert 44.1 kHz reference 1-pole damping coeff to exact sample-rate-invariant coeff.
inline float scaleDampToSampleRate(float damp441, float sr) noexcept RANDOMIZE_NONBLOCKING {
    const float clamped = clampf(damp441, 0.0f, 0.99f);
    if (clamped <= 1.0e-5f) return 0.0f;
    return std::pow(clamped, 44100.0f / sr);
}

} // namespace

// ------------------------------------------------------------------- Impl

struct RandomizeCore::Impl {
    float sr = 44100.0f;
    int   srScale = 1;      // 1 (<=56k), 2 (<=112k), 4 (>112k)
    int   distOsFactor = 8; // 8 (<=56k), 4 (<=112k), 2 (>112k)
    Params p{};

    uint64_t rng = 0x9E3779B97F4A7C15ull;

    // Cached sample-rate-dependent constants (computed once in reset(), never per block)
    float attFast = 0.0f;
    float relFast = 0.0f;
    float attSlow = 0.0f;
    float relSlow = 0.0f;
    float ambPreXfadeInc = 0.0f;
    float moduleFadeInc  = 0.0f; // 5 ms enable/disable crossfade step
    float timingGateInc  = 0.0f; // 5 ms timing enable/disable crossfade step
    int   entryXfadeSamples = 72; // ~1.5 ms scaled with sample rate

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
        float ambDamp      = 0.30f; // 44.1 kHz reference (persisted in DrawState)
        float ambDampSr    = 0.30f; // sample-rate-invariant 1-pole damping coeff
        float ambEarlyGain = 0.70f;
        // Comb/allpass/early lengths scale with sample rate only (never per draw)
        int   ambCombDelays[2][4]  = {{1117, 1301, 1493, 1709}, {1153, 1361, 1543, 1759}};
        int   ambApDelays[2][2]    = {{223, 557}, {251, 593}};
        int   ambEarlyDelays[2][3] = {{211, 479, 853}, {241, 523, 919}};
    } d;

    // Smoothed per-sample parameters to avoid clicks on mid-stream redraws & 0% crossings
    float curGain          = 1.0f;
    float curPanL          = 1.0f;
    float curPanR          = 1.0f;
    float curDrive         = 1.0f;
    float curDistMakeup    = 1.0f;
    float curDistMix       = 0.0f; // 0..1 smooth crossfade across distortion == 0%
    float curDelaySamples  = 0.0f;
    float prevDelaySamples = 0.0f;
    float delayXfade       = 1.0f;
    bool  delayXfadeIsGate = false;
    float curPitchRate     = 1.0f;
    float curFormantRatio  = 1.0f;
    float curAmbWet        = 0.0f;
    float curAmbFeedback   = 0.65f;
    float curAmbDampSr     = 0.30f;
    float curAmbPreDelay   = 441.0f;
    float prevAmbPreDelay  = 441.0f;
    float ambPreXfade      = 1.0f;
    float curAmbEarlyGain  = 0.70f;
    float curMix           = 1.0f;
    float mixAlpha         = 0.0f;

    Telemetry       telem{};
    AtomicTelemetry atomicTelem{};

    bool latched   = false;
    bool everDrawn = false;

    // --- timing delay line (power of two; 65536 covers 160 ms @ 192 kHz = 30720 smp) ---
    static constexpr size_t kDelayBufSize = 65536;
    static constexpr size_t kDelayBufMask = kDelayBufSize - 1;
    std::vector<float> delayBuf[2];
    size_t delayPos = 0;

    // --- pitch-synchronous delay-line shifter (SR-scaled, centered at 256*srScale) ---
    static constexpr size_t kPitchBufSize = 8192; // power of two (> 4 * 476 + headroom)
    static constexpr size_t kPitchBufMask = kPitchBufSize - 1;
    int pitchLatencySmp = kPitchLatencySamples;
    int pitchHeadroom   = 36;
    int pitchMaxDelay   = 476;
    int pitchMinJump    = 160;
    int pitchMaxJump    = 440;
    int pitchSpliceXfade = 64;
    int pitchCorrLen    = 64;
    std::vector<float> pitchBuf[2];
    size_t pitchWrite     = 0;
    float  pitchDelayCur  = (float)kPitchLatencySamples;
    float  pitchDelayPrev = (float)kPitchLatencySamples;
    int    pitchSplicePos = 64;

    // --- formant WOLA (SR-scaled: N = 256/512/1024, H = N/4, packed L+R FFT + shared 256-pt audible-band cepstrum) ---
    static constexpr int kMaxFftN = 1024;
    static constexpr int kCepN    = 256; // bins 0..128 cover 0..24 kHz at 48/96/192 kHz
    static constexpr int kCepHalf = kCepN / 2;
    int    fftN      = 256;
    int    fftHop    = 64;
    size_t fftMask   = 255;
    std::array<float, kMaxFftN>     fWin{};
    std::array<float, kCepN>        fLifterWin{};
    std::array<float, kMaxFftN / 2> fTwiddleCos{};
    std::array<float, kMaxFftN / 2> fTwiddleSin{};
    std::array<int,   kMaxFftN>     fBitRev{};
    std::array<float, kCepN / 2>    fCepTwiddleCos{};
    std::array<float, kCepN / 2>    fCepTwiddleSin{};
    std::array<int,   kCepN>        fCepBitRev{};
    float  fInput[2][kMaxFftN]    = {};
    float  fOla[2][kMaxFftN]      = {};
    float  fOutQueue[2][kMaxFftN] = {};
    size_t fWritePos   = 0;
    size_t fEmitPos    = 64;
    size_t fReadPos    = 0;
    size_t fHopCounter = 0;

    // --- distortion (adaptive 8x/4x/2x HIIR + overflow-proof ADAA1) ---
    DistortionChannel distCh[2];

    // --- stereo room ambience (power-of-two buffers sized for 192 kHz) ---
    static constexpr size_t kPreDelayMax  = 8192;
    static constexpr size_t kPreDelayMask = kPreDelayMax - 1;
    static constexpr size_t kCombMax      = 16384;
    static constexpr size_t kCombMask     = kCombMax - 1;
    static constexpr size_t kApMax        = 4096;
    static constexpr size_t kApMask       = kApMax - 1;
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

    // Stateful modules active tracking
    bool mainPathActive = false;
    bool dryPassActive  = false;
    bool pitchActive    = false;
    bool formantActive  = false;
    bool timingActive   = false;
    bool distActive     = false;
    bool ambienceActive = false;
    bool ambienceDirty  = false; // true while ambience buffers contain non-zero tail
    int  pitchWarmup    = 0;
    int  pitchXfade     = 72;
    int  formantWarmup  = 0;
    int  formantXfade   = 72;
    int  timingWarmup   = 0;

    explicit Impl(float sampleRate) { reset(sampleRate); }

    void configureFftTables() {
        fftN    = kFormantLatencySamples * srScale;
        fftHop  = fftN / 4;
        fftMask = (size_t)(fftN - 1);

        for (int i = 0; i < fftN; ++i) {
            fWin[(size_t)i] = (float)(0.5 * (1.0 - std::cos(2.0 * kPiD * (double)i / (double)fftN)));
        }
        // Smooth raised-cosine taper on the upper quarter of the 256-pt cepstral lifter (lifter = 24).
        constexpr int kLifter = 24;
        constexpr int kTaperStart = (kLifter * 3) / 4;
        for (int i = 0; i < kCepN; ++i) {
            const int q = std::min(i, kCepN - i);
            float w = 0.0f;
            if (q <= kTaperStart) {
                w = 1.0f;
            } else if (q < kLifter) {
                const double t = (double)(q - kTaperStart) / (double)(kLifter - kTaperStart);
                w = (float)(0.5 * (1.0 + std::cos(kPiD * t)));
            }
            fLifterWin[(size_t)i] = w;
        }
        auto buildTables = [](int n, float* twCos, float* twSin, int* bitRev) {
            for (int k = 0; k < n / 2; ++k) {
                const double ang = 2.0 * kPiD * (double)k / (double)n;
                twCos[k] = (float)std::cos(ang);
                twSin[k] = (float)std::sin(ang);
            }
            int bits = 0;
            for (int tmp = n; tmp > 1; tmp >>= 1) ++bits;
            for (int i = 0; i < n; ++i) {
                int rev = 0, x = i;
                for (int b = 0; b < bits; ++b) {
                    rev = (rev << 1) | (x & 1);
                    x >>= 1;
                }
                bitRev[i] = rev;
            }
        };
        buildTables(fftN,  fTwiddleCos.data(),    fTwiddleSin.data(),    fBitRev.data());
        buildTables(kCepN, fCepTwiddleCos.data(), fCepTwiddleSin.data(), fCepBitRev.data());
    }

    // Radix-2 complex FFT using precomputed double-precision twiddles (zero trig, zero alloc).
    static void runRadix2Fft(float* re, float* im, int n, bool inverse,
                             const float* twCos, const float* twSin,
                             const int* bitRev) noexcept RANDOMIZE_NONBLOCKING {
        for (int i = 0; i < n; ++i) {
            const int j = bitRev[i];
            if (i < j) {
                std::swap(re[i], re[j]);
                std::swap(im[i], im[j]);
            }
        }
        const float sign = inverse ? 1.0f : -1.0f;
        for (int len = 2; len <= n; len <<= 1) {
            const int half = len >> 1;
            const int step = n / len;
            for (int i = 0; i < n; i += len) {
                int tw = 0;
                for (int k = 0; k < half; ++k, tw += step) {
                    const float cwr = twCos[tw];
                    const float cwi = sign * twSin[tw];
                    const float ur = re[i + k], ui = im[i + k];
                    const float vr = re[i + k + half] * cwr - im[i + k + half] * cwi;
                    const float vi = re[i + k + half] * cwi + im[i + k + half] * cwr;
                    re[i + k]        = ur + vr;
                    im[i + k]        = ui + vi;
                    re[i + k + half] = ur - vr;
                    im[i + k + half] = ui - vi;
                }
            }
        }
        if (inverse) {
            const float inv = 1.0f / (float)n;
            for (int i = 0; i < n; ++i) {
                re[i] *= inv;
                im[i] *= inv;
            }
        }
    }

    inline void fft(float* re, float* im, bool inverse) const noexcept RANDOMIZE_NONBLOCKING {
        runRadix2Fft(re, im, fftN, inverse, fTwiddleCos.data(), fTwiddleSin.data(), fBitRev.data());
    }

    inline void fftCep(float* re, float* im, bool inverse) const noexcept RANDOMIZE_NONBLOCKING {
        runRadix2Fft(re, im, kCepN, inverse, fCepTwiddleCos.data(), fCepTwiddleSin.data(), fCepBitRev.data());
    }

    void reset(float sampleRate) {
        sr = (std::isfinite(sampleRate) && sampleRate > 8000.0f) ? sampleRate : 44100.0f;
        srScale      = latencyScaleForSampleRate((double)sr);
        distOsFactor = distortionOversampleFactor((double)sr);

        // Cache SR-dependent envelope & crossfade constants
        attFast        = 1.0f - std::exp(-1.0f / (0.0010f * sr));
        relFast        = 1.0f - std::exp(-1.0f / (0.0080f * sr));
        attSlow        = 1.0f - std::exp(-1.0f / (0.0280f * sr));
        relSlow        = 1.0f - std::exp(-1.0f / (0.0450f * sr));
        mixAlpha       = 1.0f - std::exp(-1.0f / (0.0050f * sr));
        ambPreXfadeInc = 1.0f / (0.020f * sr);
        moduleFadeInc  = 1.0f / (0.005f * sr);
        timingGateInc  = 1.0f / (0.005f * sr);
        entryXfadeSamples = std::max(16, (int)std::round(0.0030f * sr));

        // Sample-rate-scaled pitch shifter geometry (~5.33 ms latency, ~9.2 ms max jump, ~1.33 ms splice)
        pitchLatencySmp  = kPitchLatencySamples * srScale;
        pitchHeadroom    = 36 * srScale;
        pitchMaxDelay    = 476 * srScale;
        pitchMinJump     = 160 * srScale;
        pitchMaxJump     = pitchMaxDelay - pitchHeadroom;
        pitchSpliceXfade = 64 * srScale;
        pitchCorrLen     = 64 * srScale;

        configureFftTables();

        for (int c = 0; c < 2; ++c) {
            delayBuf[c].assign(kDelayBufSize, 0.0f);
            pitchBuf[c].assign(kPitchBufSize, 0.0f);
            std::fill(fInput[c], fInput[c] + kMaxFftN, 0.0f);
            std::fill(fOla[c], fOla[c] + kMaxFftN, 0.0f);
            std::fill(fOutQueue[c], fOutQueue[c] + kMaxFftN, 0.0f);
            distCh[c].clear();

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
        fWritePos   = 0;
        fEmitPos    = (size_t)fftHop;
        fReadPos    = 0;
        fHopCounter = 0;

        configureAmbienceLengths();
        d.ambDampSr   = scaleDampToSampleRate(d.ambDamp, sr);
        curAmbDampSr  = d.ambDampSr;

        delayPos = 0;
        pitchWrite = 0;
        pitchDelayCur  = (float)pitchLatencySmp;
        pitchDelayPrev = (float)pitchLatencySmp;
        pitchSplicePos = pitchSpliceXfade;
        pitchWarmup = 0;
        pitchXfade = 0;
        formantWarmup = 0;
        formantXfade = 0;
        timingWarmup = 0;
        curMix = 1.0f;
        mainPathActive = dryPassActive = pitchActive = formantActive = false;
        timingActive = distActive = ambienceActive = ambienceDirty = false;
        ambPrePos = 0;
        envFast = envSlow = 0.0f;
        detectorCooldown = 0;
        detectorArmed = true;
        gateActive = false;
        gateSilenceSamples = 0;
        syncCounter = 0;
        latched = false;
        everDrawn = false;
        atomicTelem.store(telem);
    }

    void clearTimingAndPitch() noexcept RANDOMIZE_NONBLOCKING {
        for (int c = 0; c < 2; ++c) {
            std::fill(delayBuf[c].begin(), delayBuf[c].end(), 0.0f);
            std::fill(pitchBuf[c].begin(), pitchBuf[c].end(), 0.0f);
        }
    }

    void clearFormantOla() noexcept RANDOMIZE_NONBLOCKING {
        for (int c = 0; c < 2; ++c) {
            std::fill(fOla[c], fOla[c] + fftN, 0.0f);
            std::fill(fOutQueue[c], fOutQueue[c] + fftN, 0.0f);
        }
        fEmitPos    = (size_t)fftHop;
        fReadPos    = 0;
        fHopCounter = 0;
    }

    void clearFormant() noexcept RANDOMIZE_NONBLOCKING {
        for (int c = 0; c < 2; ++c) {
            std::fill(fInput[c], fInput[c] + fftN, 0.0f);
        }
        fWritePos = 0;
        clearFormantOla();
    }

    void clearDistortion() noexcept RANDOMIZE_NONBLOCKING {
        distCh[0].clear();
        distCh[1].clear();
    }

    void clearAmbience() noexcept RANDOMIZE_NONBLOCKING {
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
        ambienceDirty = false;
    }

    // An early-return block (bypass, all amounts at zero) feeds no module buffers.
    void markIdle(bool fromDryPass = false) noexcept RANDOMIZE_NONBLOCKING {
        mainPathActive = pitchActive = formantActive = ambienceActive = false;
        timingActive = distActive = false;
        dryPassActive = fromDryPass;
    }

    double beatsPerSample() const noexcept RANDOMIZE_NONBLOCKING {
        return std::max(1.0, (double)p.bpm) / (60.0 * (double)sr);
    }

    void advanceHostBeat(std::size_t n) noexcept RANDOMIZE_NONBLOCKING {
        if (hostLocked) hostBeat += (double)n * beatsPerSample();
    }

    void resetDspState() noexcept RANDOMIZE_NONBLOCKING {
        clearTimingAndPitch();
        clearFormant();
        clearDistortion();
        clearAmbience();
        delayPos = 0;
        pitchWrite = 0;
        pitchDelayCur  = (float)pitchLatencySmp;
        pitchDelayPrev = (float)pitchLatencySmp;
        pitchSplicePos = pitchSpliceXfade;
        pitchWarmup = 0;
        pitchXfade = (p.pitch > 0.0f) ? entryXfadeSamples : 0;
        formantWarmup = 0;
        formantXfade = (p.formant > 0.0f) ? entryXfadeSamples : 0;
        timingWarmup = 0;
        ambPrePos = 0;
        envFast = envSlow = 0.0f;
        detectorCooldown = 0;
        detectorArmed = true;
        gateActive = false;
        gateSilenceSamples = 0;
        syncCounter = 0;

        snapSmoothedParams();
    }

    // Fixed reverb topology lengths (44.1 kHz base, mutually prime-ish, L/R decorrelated).
    void configureAmbienceLengths() noexcept RANDOMIZE_NONBLOCKING {
        constexpr int kBaseCombs[2][4] = {{1117, 1301, 1493, 1709}, {1153, 1361, 1543, 1759}};
        constexpr int kBaseAps[2][2]   = {{223, 557}, {251, 593}};
        constexpr int kBaseEarly[2][3] = {{211, 479, 853}, {241, 523, 919}};
        const float srRatio = sr / 44100.0f;
        for (int c = 0; c < 2; ++c) {
            for (int k = 0; k < 4; ++k)
                d.ambCombDelays[c][k] = std::clamp((int)std::round((float)kBaseCombs[c][k] * srRatio), 64, (int)kCombMax - 4);
            for (int k = 0; k < 2; ++k)
                d.ambApDelays[c][k] = std::clamp((int)std::round((float)kBaseAps[c][k] * srRatio), 16, (int)kApMax - 4);
            for (int k = 0; k < 3; ++k)
                d.ambEarlyDelays[c][k] = std::clamp((int)std::round((float)kBaseEarly[c][k] * srRatio), 32, (int)kPreDelayMax - 4);
        }
        ambHpCoef = std::exp(-2.0f * kPi * 600.0f / sr);
    }

    void snapSmoothedParams() noexcept RANDOMIZE_NONBLOCKING {
        curGain          = (p.volume > 0.0f) ? d.gain : 1.0f;
        curPanL          = (p.panorama > 0.0f) ? d.panL : 1.0f;
        curPanR          = (p.panorama > 0.0f) ? d.panR : 1.0f;
        curDrive         = d.drive;
        curDistMakeup    = d.distMakeup;
        curDistMix       = (p.distortion > 0.0f) ? 1.0f : 0.0f;
        curDelaySamples  = (p.timing > 0.0f) ? d.delaySamples : 0.0f;
        prevDelaySamples = curDelaySamples;
        delayXfade       = 1.0f;
        delayXfadeIsGate = false;
        curPitchRate     = d.pitchRate;
        curFormantRatio  = d.formantRatio;
        curAmbWet        = (p.ambience > 0.0f) ? d.ambWet : 0.0f;
        curAmbFeedback   = d.ambFeedback;
        curAmbDampSr     = d.ambDampSr;
        curAmbPreDelay   = d.ambPreDelay;
        prevAmbPreDelay  = d.ambPreDelay;
        ambPreXfade      = 1.0f;
        curAmbEarlyGain  = d.ambEarlyGain;
        curMix           = clampf(p.mix, 0.0f, 1.0f);
    }

    void beginTimingHandoff(float targetDelay, bool isGate) noexcept RANDOMIZE_NONBLOCKING {
        if (delayXfade < 0.5f) curDelaySamples = prevDelaySamples;
        prevDelaySamples = curDelaySamples;
        curDelaySamples  = targetDelay;
        delayXfade       = (std::fabs(prevDelaySamples - curDelaySamples) < 0.5f) ? 1.0f : 0.0f;
        delayXfadeIsGate = isGate;
    }

    DrawState drawState() const noexcept RANDOMIZE_NONBLOCKING {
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

    void applyDrawState(const DrawState& s) noexcept RANDOMIZE_NONBLOCKING {
        d.pitchCents   = clampfDefault(s.pitchCents, kPitchMinCents, kPitchMaxCents, 0.0f);
        d.pitchRate    = std::pow(2.0f, d.pitchCents / 1200.0f);
        d.formantRatio = std::pow(2.0f, clampfDefault(s.formantOctaves, -kFormantMaxOctaves, kFormantMaxOctaves, 0.0f));
        const float pan = clampfDefault(s.panOffset, -1.0f, 1.0f, 0.0f);
        d.panL         = 1.0f - pan;
        d.panR         = 1.0f + pan;
        d.delaySamples = clampfDefault(s.delayMs * 0.001f * sr, 0.0f, (float)kDelayBufSize - 8.0f, 0.0f);
        d.hot          = s.hot;
        d.drive        = dbToLin(clampfDefault(s.driveDb, 0.0f, kDriveMaxDb, 0.0f));
        d.distMakeup   = clampfDefault(s.distMakeup, 0.0f, 4.0f, 1.0f);
        d.gain         = dbToLin(clampfDefault(s.volumeDb, -kVolumeMaxDropDb, 0.0f, 0.0f));
        d.ambDry       = 1.0f;
        d.ambWet       = clampfDefault(s.ambWet, 0.0f, kAmbienceMaxWet, 0.0f);
        d.ambPreDelay  = clampfDefault(s.ambPreDelayMs * 0.001f * sr, 8.0f, (float)kPreDelayMax - 8.0f, 0.010f * sr);
        d.ambRoomScale = clampfDefault(s.ambRoomScale, 0.5f, 2.0f, 1.0f);
        d.ambFeedback  = clampfDefault(s.ambFeedback, 0.0f, 0.93f, 0.65f);
        d.ambDamp      = clampfDefault(s.ambDamp, 0.0f, 0.99f, 0.30f);
        d.ambDampSr    = scaleDampToSampleRate(d.ambDamp, sr);
        d.ambEarlyGain = clampfDefault(s.ambEarlyGain, 0.0f, 2.0f, 0.70f);

        telem.pitchCents     = d.pitchCents;
        telem.formantOctaves = std::log2(d.formantRatio);
        telem.panOffset      = 0.5f * (d.panR - d.panL);
        telem.delayMs        = d.delaySamples * 1000.0f / sr;
        telem.driveDb        = 20.0f * std::log10(d.drive);
        telem.distHot        = d.hot && telem.driveDb > 0.001f;
        telem.volumeDb       = 20.0f * std::log10(d.gain);
        telem.ambRoomPct     = d.ambRoomScale * 100.0f;
        telem.ambWetPct      = d.ambWet * 100.0f;
        atomicTelem.store(telem);

        everDrawn = true;
        latched   = true;
        snapSmoothedParams();
    }

    void redraw(bool snapImmediately = false) noexcept RANDOMIZE_NONBLOCKING {
        // Sensitivity also seeds/mixes the RNG pool as a secondary behavior
        rng ^= (uint64_t)(clampf(p.sensitivity, 0.0f, 1.0f) * 65536.0f) + 1u;
        const uint8_t locks = everDrawn ? p.moduleLockMask : 0u;

        // 1. Pitch
        const float pitchAmt = clampf(p.pitch, 0.0f, 1.0f);
        const float pitchTaper = pitchAmt * (0.35f + 0.65f * pitchAmt * pitchAmt);
        const float rawCents = urange(rng, kPitchMinCents, kPitchMaxCents) * pitchTaper;
        if (!(locks & kLockPitch)) {
            d.pitchCents = (pitchAmt > 0.0f) ? quantizePitchCents(rawCents, p.pitchQuant) : 0.0f;
            d.pitchRate  = std::pow(2.0f, d.pitchCents / 1200.0f);
            telem.pitchCents = (pitchAmt > 0.0f) ? d.pitchCents : 0.0f;
        }

        // 2. Formant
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

        // 4. Timing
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
            if (everDrawn && !snapImmediately && p.timing > 0.0f) {
                beginTimingHandoff(drawnDelay, false);
            }
            d.delaySamples = drawnDelay;
            telem.delayMs  = (timAmt > 0.0f) ? (d.delaySamples * 1000.0f / sr) : 0.0f;
        }

        // 5. Distortion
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

        // 6. Volume
        const float volAmt = clampf(p.volume, 0.0f, 1.0f);
        const float minDropDb = 3.0f * volAmt;
        const float maxDropDb = kVolumeMaxDropDb * volAmt;
        const float dropDb = urange(rng, minDropDb, maxDropDb);
        if (!(locks & kLockVolume)) {
            d.gain = dbToLin(-dropDb);
            telem.volumeDb = (volAmt > 0.0f) ? -dropDb : 0.0f;
        }

        // 7. Ambience
        const float ambAmt    = clampf(p.ambience, 0.0f, 1.0f);
        const float ambTaper  = std::pow(ambAmt, 1.25f);
        const float drawnRoom = urange(rng, 0.74f, 1.26f);
        const float roomNorm  = (drawnRoom - 0.74f) / 0.52f;
        const float drawnPre  = urange(rng, 0.004f, 0.016f) * sr * (0.8f + 0.4f * roomNorm);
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
            d.ambDampSr    = scaleDampToSampleRate(drawnDamp, sr);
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
        atomicTelem.store(telem);
    }

    // ---- per-sample helpers ------------------------------------------------

    // 4-point Cubic Hermite delay read with power-of-two bitmask wrap (causal guard at delay < 1).
    static inline float readDelayCubic(const float* buf, size_t pos, float delaySamples, size_t mask) noexcept RANDOMIZE_NONBLOCKING {
        const float maxD = (float)(mask - 3);
        const float d = clampf(delaySamples, 0.0f, maxD);
        const size_t dInt = (size_t)d;
        const float frac = d - (float)dInt;
        if (dInt == 0) {
            const float y0 = buf[pos];
            const float y1 = buf[(pos - 1u) & mask];
            return y0 + frac * (y1 - y0);
        }
        const float ym1 = buf[(pos - dInt + 1u) & mask];
        const float y0  = buf[(pos - dInt) & mask];
        const float y1  = buf[(pos - dInt - 1u) & mask];
        const float y2  = buf[(pos - dInt - 2u) & mask];
        return cubicHermite(ym1, y0, y1, y2, frac);
    }

    inline float readPitchTap(int c, float delay) const noexcept RANDOMIZE_NONBLOCKING {
        return readDelayCubic(pitchBuf[c].data(), pitchWrite, delay, kPitchBufMask);
    }

    float findPitchJump(float curDelay, bool shiftUp) const noexcept RANDOMIZE_NONBLOCKING {
        const int refInt = (int)std::round(curDelay);
        const int maxS = shiftUp ? pitchMaxJump : std::min(pitchMaxJump, refInt - pitchHeadroom);
        const int minS = std::min(pitchMinJump, maxS);
        if (maxS <= 16) return (float)pitchLatencySmp;

        const int corrStep = 2 * srScale;
        const int coarseStep = 4 * srScale;
        float eRef = 0.0f;
        for (int k = 0; k < pitchCorrLen; k += corrStep) {
            const size_t idx = (pitchWrite - (size_t)refInt - (size_t)k) & kPitchBufMask;
            const float l = pitchBuf[0][idx], r = pitchBuf[1][idx];
            eRef += l * l + r * r;
        }
        if (eRef < 1e-8f) {
            const float fallback = 0.5f * (float)(minS + maxS);
            return shiftUp ? (curDelay + fallback) : std::max((float)pitchHeadroom, curDelay - fallback);
        }

        auto errAt = [&](int S) noexcept RANDOMIZE_NONBLOCKING {
            const int cand = shiftUp ? (refInt + S) : (refInt - S);
            float err2 = 0.0f;
            for (int k = 0; k < pitchCorrLen; k += corrStep) {
                const size_t iA = (pitchWrite - (size_t)refInt - (size_t)k) & kPitchBufMask;
                const size_t iB = (pitchWrite - (size_t)cand - (size_t)k) & kPitchBufMask;
                const float d0 = pitchBuf[0][iA] - pitchBuf[0][iB];
                const float d1 = pitchBuf[1][iA] - pitchBuf[1][iB];
                err2 += d0 * d0 + d1 * d1;
            }
            return err2;
        };

        int bestS = (minS + maxS) / 2;
        float bestErr = 1e30f;
        for (int S = minS; S <= maxS; S += coarseStep) {
            const float e = errAt(S);
            if (e < bestErr) { bestErr = e; bestS = S; }
        }
        const int rLo = std::max(minS, bestS - coarseStep + srScale);
        const int rHi = std::min(maxS, bestS + coarseStep - srScale);
        for (int S = rLo; S <= rHi; S += srScale) {
            const float e = errAt(S);
            if (e < bestErr) { bestErr = e; bestS = S; }
        }
        if (srScale > 1) {
            const int fLo = std::max(minS, bestS - srScale + 1);
            const int fHi = std::min(maxS, bestS + srScale - 1);
            for (int S = fLo; S <= fHi; ++S) {
                const float e = errAt(S);
                if (e < bestErr) { bestErr = e; bestS = S; }
            }
        }
        return shiftUp ? (curDelay + (float)bestS) : (curDelay - (float)bestS);
    }

    inline float processPitch(int c, float in, float spliceK) noexcept RANDOMIZE_NONBLOCKING {
        pitchBuf[c][pitchWrite] = in;
        float out = readPitchTap(c, pitchDelayCur);
        if (spliceK < 1.0f) {
            const float prev = readPitchTap(c, pitchDelayPrev);
            out = prev + spliceK * (out - prev);
        }
        return out;
    }

    // Stereo-coupled Formant WOLA: packs real L & R into 1 forward + 1 inverse FFT,
    // computes 1 shared stereo cepstral envelope (2x faster + zero stereo image skew).
    void processFormantStereo(float inL, float inR, float ratio,
                              float& outL, float& outR) noexcept RANDOMIZE_NONBLOCKING {
        const int N = fftN;
        const size_t mask = fftMask;
        fInput[0][fWritePos] = inL;
        fInput[1][fWritePos] = inR;
        fWritePos = (fWritePos + 1u) & mask;

        ++fHopCounter;
        if (fHopCounter == (size_t)fftHop) {
            fHopCounter = 0;

            float zRe[kMaxFftN];
            float zIm[kMaxFftN];
            for (int i = 0; i < N; ++i) {
                const size_t idx = (fWritePos + (size_t)i) & mask;
                const float w = fWin[(size_t)i];
                zRe[i] = fInput[0][idx] * w;
                zIm[i] = fInput[1][idx] * w;
            }
            fft(zRe, zIm, false);

            // Fast identity path when formantRatio == 1.0 (exact COLA reconstruction <-120 dBFS)
            if (std::fabs(ratio - 1.0f) >= 1.0e-6f) {
                const int half = N >> 1;
                float lRe[kMaxFftN / 2 + 1], lIm[kMaxFftN / 2 + 1];
                float rRe[kMaxFftN / 2 + 1], rIm[kMaxFftN / 2 + 1];

                lRe[0] = zRe[0]; lIm[0] = 0.0f;
                rRe[0] = zIm[0]; rIm[0] = 0.0f;
                lRe[half] = zRe[half]; lIm[half] = 0.0f;
                rRe[half] = zIm[half]; rIm[half] = 0.0f;
                for (int k = 1; k < half; ++k) {
                    const int m = N - k;
                    lRe[k] = 0.5f * (zRe[k] + zRe[m]);
                    lIm[k] = 0.5f * (zIm[k] - zIm[m]);
                    rRe[k] = 0.5f * (zIm[k] + zIm[m]);
                    rIm[k] = 0.5f * (zRe[m] - zRe[k]);
                }

                // Shared stereo audible-band (0..24 kHz -> 129 bins) log-RMS -> 256-pt tapered cepstrum.
                // Keeping cepstrum fixed at 256 pts gives identical spectral resolution across 48/96/192 kHz
                // while eliminating 5x ultrasonic FFT/transcendental burst overhead at 192 kHz.
                float cepRe[kCepN];
                float cepIm[kCepN];
                for (int k = 0; k <= kCepHalf; ++k) {
                    const float pwr = 0.5f * (lRe[k] * lRe[k] + lIm[k] * lIm[k]
                                            + rRe[k] * rRe[k] + rIm[k] * rIm[k]);
                    cepRe[k] = 0.5f * std::log(pwr + 1.0e-24f);
                    cepIm[k] = 0.0f;
                }
                for (int k = 1; k < kCepHalf; ++k) {
                    cepRe[kCepN - k] = cepRe[k];
                    cepIm[kCepN - k] = 0.0f;
                }
                fftCep(cepRe, cepIm, false);
                for (int i = 0; i < kCepN; ++i) {
                    const float lw = fLifterWin[(size_t)i];
                    cepRe[i] *= lw;
                    cepIm[i] *= lw;
                }
                fftCep(cepRe, cepIm, true);

                float mag[kCepHalf + 1];
                for (int k = 0; k <= kCepHalf; ++k) {
                    mag[k] = std::exp(clampf(cepRe[k], -30.0f, 30.0f));
                }

                float eBefore = 0.0f, eAfter = 0.0f;
                for (int k = 1; k <= kCepHalf; ++k) {
                    const float pBefore = lRe[k] * lRe[k] + lIm[k] * lIm[k]
                                        + rRe[k] * rRe[k] + rIm[k] * rIm[k];
                    eBefore += pBefore;
                    const float srcBin = clampf((float)k / ratio, 1.0f, (float)kCepHalf);
                    const int i0 = (int)srcBin;
                    const int i1 = std::min(i0 + 1, kCepHalf);
                    const float frac = srcBin - (float)i0;
                    const float warped = mag[i0] + frac * (mag[i1] - mag[i0]);
                    const float g = clampf(warped / (mag[k] + 1.0e-12f), 0.05f, 20.0f);
                    lRe[k] *= g; lIm[k] *= g;
                    rRe[k] *= g; rIm[k] *= g;
                    eAfter += pBefore * g * g;
                }
                const float eNorm = (eAfter > 1.0e-18f && eBefore > 1.0e-18f)
                                        ? clampf(std::sqrt(eBefore / eAfter), 0.5f, 2.2f)
                                        : 1.0f;
                for (int k = 1; k <= half; ++k) {
                    lRe[k] *= eNorm; lIm[k] *= eNorm;
                    rRe[k] *= eNorm; rIm[k] *= eNorm;
                }
                // Enforce exact Hermitian symmetry on DC & Nyquist
                lIm[0] = 0.0f; rIm[0] = 0.0f;
                lIm[half] = 0.0f; rIm[half] = 0.0f;

                // Repack L + j*R for a single inverse FFT
                zRe[0] = lRe[0]; zIm[0] = rRe[0];
                zRe[half] = lRe[half]; zIm[half] = rRe[half];
                for (int k = 1; k < half; ++k) {
                    const int m = N - k;
                    zRe[k] = lRe[k] - rIm[k];
                    zIm[k] = lIm[k] + rRe[k];
                    zRe[m] = lRe[k] + rIm[k];
                    zIm[m] = rRe[k] - lIm[k];
                }
            }

            fft(zRe, zIm, true);

            for (int i = 0; i < N; ++i) {
                const float w = fWin[(size_t)i];
                fOla[0][i] += zRe[i] * w;
                fOla[1][i] += zIm[i] * w;
            }
            constexpr float kColaNorm = 2.0f / 3.0f;
            size_t ep = fEmitPos;
            for (int i = 0; i < fftHop; ++i) {
                fOutQueue[0][ep] = fOla[0][i] * kColaNorm;
                fOutQueue[1][ep] = fOla[1][i] * kColaNorm;
                ep = (ep + 1u) & mask;
            }
            fEmitPos = ep;
            const int rem = N - fftHop;
            for (int i = 0; i < rem; ++i) {
                fOla[0][i] = fOla[0][i + fftHop];
                fOla[1][i] = fOla[1][i + fftHop];
            }
            for (int i = rem; i < N; ++i) {
                fOla[0][i] = 0.0f;
                fOla[1][i] = 0.0f;
            }
        }

        outL = fOutQueue[0][fReadPos];
        outR = fOutQueue[1][fReadPos];
        fOutQueue[0][fReadPos] = 0.0f;
        fOutQueue[1][fReadPos] = 0.0f;
        fReadPos = (fReadPos + 1u) & mask;
    }

    float processAmbience(int c, float dry, float preW) noexcept RANDOMIZE_NONBLOCKING {
        // 1-pole high-pass (~600 Hz, sample-rate correct) on the reverb send
        ambHpLp[c] = flushDenormal(ambHpCoef * ambHpLp[c] + (1.0f - ambHpCoef) * dry);
        const float hpIn = dry - ambHpLp[c];

        // 1. Write high-passed signal into pre-delay / early-reflection ring buffer
        auto& pre = ambPreBuf[c];
        pre[ambPrePos] = hpIn;

        // Read pre-delayed input into the reverb tank (Cubic Hermite + dual-tap crossfade)
        float preDelayed = readDelayCubic(pre.data(), ambPrePos, curAmbPreDelay, kPreDelayMask);
        if (preW < 1.0f) {
            const float old = readDelayCubic(pre.data(), ambPrePos, prevAmbPreDelay, kPreDelayMask);
            preDelayed = old + preW * (preDelayed - old);
        }

        // 3 early reflection taps (5-21 ms) with alternating polarity for spatial width
        const size_t e0 = (ambPrePos - (size_t)d.ambEarlyDelays[c][0]) & kPreDelayMask;
        const size_t e1 = (ambPrePos - (size_t)d.ambEarlyDelays[c][1]) & kPreDelayMask;
        const size_t e2 = (ambPrePos - (size_t)d.ambEarlyDelays[c][2]) & kPreDelayMask;
        const float early = curAmbEarlyGain * (0.60f * pre[e0] - 0.45f * pre[e1] + 0.32f * pre[e2]);

        // 2. 4 parallel lowpass-damped feedback comb filters (SR-invariant & smoothed damping)
        float tank = 0.0f;
        const float fb = curAmbFeedback;
        const float damp = curAmbDampSr;
        const float oneMinusDamp = 1.0f - damp;
        for (int k = 0; k < 4; ++k) {
            auto& cb = ambCombBuf[c][k];
            const size_t cpos = ambCombPos[c][k];
            const size_t rpos = (cpos - (size_t)d.ambCombDelays[c][k]) & kCombMask;
            const float y = cb[rpos];
            const float lp = flushDenormal(y * oneMinusDamp + ambCombLp[c][k] * damp);
            ambCombLp[c][k] = lp;
            cb[cpos] = flushDenormal(preDelayed + fb * lp);
            ambCombPos[c][k] = (cpos + 1u) & kCombMask;
            tank += (k & 1) ? -y : y;
        }
        tank *= kAmbTankGain;

        // 3. 2 series Schroeder allpass diffusers on the late reverb tank (Moorer topology)
        constexpr float kApGain = 0.6f;
        for (int k = 0; k < 2; ++k) {
            auto& ab = ambApBuf[c][k];
            const size_t apos = ambApPos[c][k];
            const size_t rpos = (apos - (size_t)d.ambApDelays[c][k]) & kApMask;
            const float bufOut = ab[rpos];
            const float inVal  = flushDenormal(tank + kApGain * bufOut);
            ab[apos] = inVal;
            tank = bufOut - kApGain * inVal;
            ambApPos[c][k] = (apos + 1u) & kApMask;
        }

        const float wet = early + tank;
        return d.ambDry * dry + curAmbWet * wet * kAmbWetGain;
    }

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
    const uint64_t keepRng     = impl_ ? impl_->rng : 0x9E3779B97F4A7C15ull;
    const bool keepLatched     = impl_ ? impl_->latched : false;
    const bool keepEverDrawn   = impl_ ? impl_->everDrawn : false;
    const DrawState keepDraw   = impl_ ? impl_->drawState() : DrawState{};
    const TriggerMode keepTrig = impl_ ? impl_->p.trigger : TriggerMode::Transient;
    delete impl_;
    impl_ = new Impl(sampleRate);
    impl_->rng = keepRng;
    if (keepTrig == TriggerMode::Midi) {
        impl_->applyDrawState(keepDraw);
        impl_->latched = keepLatched;
        impl_->everDrawn = keepEverDrawn;
    }
}

void RandomizeCore::setParams(const Params& p) noexcept RANDOMIZE_NONBLOCKING {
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

void RandomizeCore::onTransient() noexcept RANDOMIZE_NONBLOCKING {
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
    impl_->detectorCooldown = (int)(0.10f * impl_->sr);
    impl_->detectorArmed = false;
}

void RandomizeCore::onMidiNote() noexcept RANDOMIZE_NONBLOCKING {
    if (!impl_->p.freezeDraw) {
        impl_->redraw(false);
    }
    impl_->latched = true;
}

void RandomizeCore::forceTrigger() noexcept RANDOMIZE_NONBLOCKING {
    impl_->redraw(false);
    impl_->latched = true;
}

DrawState RandomizeCore::getDrawState() const noexcept RANDOMIZE_NONBLOCKING {
    return impl_->drawState();
}

void RandomizeCore::setDrawState(const DrawState& draw) noexcept RANDOMIZE_NONBLOCKING {
    impl_->applyDrawState(draw);
}

void RandomizeCore::restart(uint64_t seed) noexcept RANDOMIZE_NONBLOCKING {
    impl_->rng = seed ? seed : 0x9E3779B97F4A7C15ull;
    impl_->resetDspState();
    impl_->markIdle();
    impl_->hostStep = Impl::kNoStep;
    if (!impl_->p.freezeDraw) {
        impl_->redraw(true);
    }
    impl_->latched = true;
}

Telemetry RandomizeCore::getTelemetry() const noexcept RANDOMIZE_NONBLOCKING {
    return impl_ ? impl_->atomicTelem.load() : Telemetry{};
}

void RandomizeCore::process(float* L, float* R, std::size_t nframes) noexcept RANDOMIZE_NONBLOCKING {
    const Params& p = impl_->p;
    if (nframes == 0 || L == nullptr || R == nullptr) return;

    // Sanitize non-finite host samples and track input peak levels
    float inPkL = 0.0f, inPkR = 0.0f;
    for (std::size_t n = 0; n < nframes; ++n) {
        const float inL = sanitizeAudio(L[n]);
        const float inR = sanitizeAudio(R[n]);
        L[n] = inL;
        R[n] = inR;
        inPkL = std::max(inPkL, std::fabs(inL));
        inPkR = std::max(inPkR, std::fabs(inR));
    }
    impl_->telem.inPeakL = inPkL;
    impl_->telem.inPeakR = inPkR;

    const float sens = clampf(p.sensitivity, 0.0f, 1.0f);
    impl_->telem.thresholdNorm = 1.0f - 0.85f * sens;

    if (p.bypass) {
        impl_->telem.outPeakL = inPkL;
        impl_->telem.outPeakR = inPkR;
        impl_->telem.detectorNorm = std::min(1.0f, 0.5f * (inPkL + inPkR) * 1.6f);
        impl_->atomicTelem.store(impl_->telem);
        impl_->markIdle(false);
        impl_->advanceHostBeat(nframes);
        return;
    }

    const bool anyActive = anyModuleActive(p);
    const bool anyFading = impl_->mainPathActive && (
        impl_->curAmbWet > 1.0e-5f ||
        impl_->curDistMix > 1.0e-5f ||
        impl_->pitchXfade > 0 ||
        impl_->formantXfade > 0 ||
        std::fabs(impl_->curGain - 1.0f) > 1.0e-5f ||
        std::fabs(impl_->curPanL - 1.0f) > 1.0e-5f ||
        std::fabs(impl_->curPanR - 1.0f) > 1.0e-5f ||
        impl_->delayXfade < 1.0f ||
        impl_->curDelaySamples > 0.01f);

    if (!anyActive && !anyFading) {
        if (impl_->ambienceDirty) impl_->clearAmbience();
        impl_->telem.outPeakL = inPkL;
        impl_->telem.outPeakR = inPkR;
        impl_->telem.detectorNorm = std::min(1.0f, 0.5f * (inPkL + inPkR) * 1.6f);
        impl_->atomicTelem.store(impl_->telem);
        impl_->markIdle(true);
        impl_->advanceHostBeat(nframes);
        return; // bit-exact passthrough
    }

    const bool liveTransition  = impl_->mainPathActive || impl_->dryPassActive;
    const bool pitchBufferCold = !impl_->mainPathActive;
    if (!impl_->mainPathActive) {
        impl_->clearTimingAndPitch();
        impl_->clearFormant();
        impl_->clearDistortion();
        impl_->clearAmbience();
        impl_->pitchXfade   = 0;
        impl_->formantXfade = 0;
        impl_->curMix       = clampf(p.mix, 0.0f, 1.0f);
    }

    // Ensure an initial draw exists before configuring module transitions
    if (!impl_->everDrawn) {
        impl_->redraw(true);
    }

    // Smoothly handle module 0% <-> >0% transitions
    if (p.timing > 0.0f && !impl_->timingActive) {
        if (liveTransition) {
            impl_->beginTimingHandoff(impl_->d.delaySamples, true);
            impl_->timingWarmup = (!impl_->mainPathActive && impl_->curDelaySamples > 0.5f)
                                      ? (int)std::ceil(impl_->curDelaySamples) + 2
                                      : 0;
        } else {
            impl_->prevDelaySamples = impl_->d.delaySamples;
            impl_->curDelaySamples  = impl_->d.delaySamples;
            impl_->delayXfade       = 1.0f;
            impl_->delayXfadeIsGate = false;
            impl_->timingWarmup     = 0;
        }
    } else if (p.timing <= 0.0f && impl_->timingActive) {
        if (impl_->timingWarmup > 0) {
            impl_->timingWarmup = 0;
            impl_->prevDelaySamples = 0.0f;
            impl_->curDelaySamples  = 0.0f;
            impl_->delayXfade       = 1.0f;
            impl_->delayXfadeIsGate = false;
        } else {
            impl_->beginTimingHandoff(0.0f, true);
        }
    }

    if (p.distortion > 0.0f && !impl_->distActive) {
        // Only clear HIIR/ADAA state when fully faded out (re-enabling mid-fade stays click-free).
        if (impl_->curDistMix <= 1.0e-5f) {
            impl_->clearDistortion();
        }
        impl_->curDistMix = liveTransition ? impl_->curDistMix : 1.0f;
    }

    if (p.pitch > 0.0f && !impl_->pitchActive) {
        if (impl_->pitchXfade == 0) {
            impl_->pitchDelayCur  = (float)impl_->pitchLatencySmp;
            impl_->pitchDelayPrev = (float)impl_->pitchLatencySmp;
            impl_->pitchSplicePos = impl_->pitchSpliceXfade;
            if (liveTransition) {
                impl_->pitchWarmup = pitchBufferCold ? impl_->pitchLatencySmp : 0;
            } else {
                impl_->pitchWarmup = 0;
                impl_->pitchXfade  = impl_->entryXfadeSamples;
            }
        }
    } else if (p.pitch <= 0.0f && impl_->pitchActive && impl_->pitchWarmup > 0) {
        impl_->pitchWarmup = 0;
        impl_->pitchXfade  = 0;
    }

    if (p.formant > 0.0f && !impl_->formantActive) {
        if (impl_->formantXfade == 0) {
            if (impl_->mainPathActive) impl_->clearFormantOla();
            if (liveTransition) {
                impl_->formantWarmup = impl_->fftN;
            } else {
                impl_->formantWarmup = 0;
                impl_->formantXfade  = impl_->entryXfadeSamples;
            }
        }
    } else if (p.formant <= 0.0f && impl_->formantActive && impl_->formantWarmup > 0) {
        impl_->formantWarmup = 0;
        impl_->formantXfade  = 0;
    }

    if (p.ambience > 0.0f && !impl_->ambienceActive && impl_->curAmbWet <= 1.0e-5f) {
        impl_->clearAmbience();
    }

    impl_->mainPathActive = true;
    impl_->dryPassActive  = false;
    impl_->timingActive   = p.timing > 0.0f;
    impl_->distActive     = p.distortion > 0.0f;
    impl_->pitchActive    = p.pitch > 0.0f;
    impl_->formantActive  = p.formant > 0.0f;
    impl_->ambienceActive = p.ambience > 0.0f;

    // Envelope detector thresholds (cached att/rel coeffs from reset())
    const float attFast     = impl_->attFast;
    const float relFast     = impl_->relFast;
    const float attSlow     = impl_->attSlow;
    const float relSlow     = impl_->relSlow;
    const float minThresh   = transientFloorGain(sens);
    const float ratioThresh = 1.32f + 1.15f * (1.0f - sens);

    // Sync / Euclidean mode period in samples
    const float bpm = clampf(p.bpm, 20.0f, 300.0f);
    const double divisionBeats = syncDivisionBeats(p.length);
    const size_t syncPeriod = (size_t)std::max(64.0, (60.0 / (double)bpm) * divisionBeats * (double)impl_->sr);

    const double beatsPerSample = impl_->beatsPerSample();
    auto clockStep = [&]() noexcept RANDOMIZE_NONBLOCKING {
        if (impl_->hostLocked) {
            const double pos = impl_->hostBeat / divisionBeats;
            const int64_t step = (int64_t)std::floor(pos + 1e-9);
            const bool fire = impl_->hostStep == Impl::kNoStep
                ? pos - (double)step < beatsPerSample / divisionBeats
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

    const size_t driftPeriod = (size_t)std::max(256.0f, driftPeriodSeconds(sens) * impl_->sr);

    const float smoothAmt = (p.trigger == TriggerMode::Drift)
                                ? std::max(0.55f, clampf(p.smooth, 0.0f, 1.0f))
                                : clampf(p.smooth, 0.0f, 1.0f);
    const float smoothTau = smoothingSeconds(smoothAmt, false);
    const float smoothAlpha = 1.0f - std::exp(-1.0f / (smoothTau * impl_->sr));
    const float ambAlpha    = 1.0f - std::exp(-1.0f / (std::max(0.015f, smoothTau) * impl_->sr));
    const float delayXfadeIncDraw = 1.0f / ((0.0015f + 0.060f * smoothAmt * smoothAmt) * impl_->sr);
    const float timingGateInc = impl_->timingGateInc;
    const float ambPreXfadeInc = impl_->ambPreXfadeInc;
    const float moduleFadeInc = impl_->moduleFadeInc;
    const float invEntryXfade = 1.0f / (float)impl_->entryXfadeSamples;
    const float invPitchSplice = 1.0f / (float)impl_->pitchSpliceXfade;
    const float targetMix = clampf(p.mix, 0.0f, 1.0f);
    const float mixAlpha  = impl_->mixAlpha;

    float outPkL = 0.0f, outPkR = 0.0f;
    float maxDetNorm = 0.0f;

    for (std::size_t n = 0; n < nframes; ++n) {
        const float dryL = L[n];
        const float dryR = R[n];
        const float xAmp = 0.5f * (std::fabs(dryL) + std::fabs(dryR));

        impl_->envFast = flushDenormal(impl_->envFast + (xAmp > impl_->envFast ? attFast : relFast) * (xAmp - impl_->envFast));
        impl_->envSlow = flushDenormal(impl_->envSlow + (xAmp > impl_->envSlow ? attSlow : relSlow) * (xAmp - impl_->envSlow));

        if (p.trigger == TriggerMode::Transient) {
            if (sens > 0.001f) {
                if (impl_->detectorCooldown > 0) --impl_->detectorCooldown;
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
                if (!p.freezeDraw) impl_->redraw(false);
            }
            maxDetNorm = std::max(maxDetNorm, std::min(1.0f, xAmp * 1.6f));
        } else if (p.trigger == TriggerMode::Drift) {
            if (++impl_->syncCounter >= driftPeriod) {
                impl_->syncCounter = 0;
                if (!p.freezeDraw) impl_->redraw(false);
            }
            maxDetNorm = std::max(maxDetNorm, std::min(1.0f, xAmp * 1.6f));
        } else if (p.trigger == TriggerMode::Gate) {
            const float openThresh  = std::max(0.0015f, minThresh * 1.2f);
            const float closeThresh = openThresh * 0.45f;
            if (impl_->envFast > openThresh) {
                impl_->gateActive = true;
                impl_->gateSilenceSamples = 0;
            } else if (impl_->gateActive && impl_->envSlow < closeThresh) {
                if (++impl_->gateSilenceSamples >= (int)(0.035f * impl_->sr)) {
                    impl_->gateActive = false;
                    impl_->gateSilenceSamples = 0;
                    if (!p.freezeDraw) impl_->redraw(false);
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

        // Smoothly glide per-sample parameters toward active targets (or neutral when knob == 0)
        const float targetGain   = (p.volume > 0.0f) ? impl_->d.gain : 1.0f;
        const float targetPanL   = (p.panorama > 0.0f) ? impl_->d.panL : 1.0f;
        const float targetPanR   = (p.panorama > 0.0f) ? impl_->d.panR : 1.0f;
        const float targetAmbWet = (p.ambience > 0.0f) ? impl_->d.ambWet : 0.0f;

        impl_->curGain         = flushDenormal(impl_->curGain         + smoothAlpha * (targetGain           - impl_->curGain));
        impl_->curPanL         = flushDenormal(impl_->curPanL         + smoothAlpha * (targetPanL           - impl_->curPanL));
        impl_->curPanR         = flushDenormal(impl_->curPanR         + smoothAlpha * (targetPanR           - impl_->curPanR));
        impl_->curDrive        = flushDenormal(impl_->curDrive        + smoothAlpha * (impl_->d.drive       - impl_->curDrive));
        impl_->curDistMakeup   = flushDenormal(impl_->curDistMakeup   + smoothAlpha * (impl_->d.distMakeup  - impl_->curDistMakeup));

        if (p.distortion > 0.0f) {
            if (impl_->curDistMix < 1.0f) impl_->curDistMix = std::min(1.0f, impl_->curDistMix + moduleFadeInc);
        } else if (impl_->curDistMix > 0.0f) {
            impl_->curDistMix = std::max(0.0f, impl_->curDistMix - moduleFadeInc);
        }

        float wDelay = 1.0f;
        if (impl_->timingWarmup > 0) {
            --impl_->timingWarmup;
            wDelay = 0.0f;
        } else if (impl_->delayXfade < 1.0f) {
            const float inc = impl_->delayXfadeIsGate ? timingGateInc : delayXfadeIncDraw;
            impl_->delayXfade = std::min(1.0f, impl_->delayXfade + inc);
            wDelay = smoothstep01(impl_->delayXfade);
        }

        impl_->curAmbWet       = flushDenormal(impl_->curAmbWet       + ambAlpha * (targetAmbWet           - impl_->curAmbWet));
        impl_->curAmbFeedback  = flushDenormal(impl_->curAmbFeedback  + ambAlpha * (impl_->d.ambFeedback   - impl_->curAmbFeedback));
        impl_->curAmbDampSr    = flushDenormal(impl_->curAmbDampSr    + ambAlpha * (impl_->d.ambDampSr     - impl_->curAmbDampSr));
        impl_->curAmbEarlyGain = flushDenormal(impl_->curAmbEarlyGain + ambAlpha * (impl_->d.ambEarlyGain  - impl_->curAmbEarlyGain));

        float wAmbPre = 1.0f;
        if (impl_->ambPreXfade < 1.0f) {
            impl_->ambPreXfade = std::min(1.0f, impl_->ambPreXfade + ambPreXfadeInc);
            wAmbPre = smoothstep01(impl_->ambPreXfade);
        }

        if (smoothAmt > 0.001f) {
            impl_->curPitchRate    += smoothAlpha * (impl_->d.pitchRate - impl_->curPitchRate);
            impl_->curFormantRatio += smoothAlpha * (impl_->d.formantRatio - impl_->curFormantRatio);
        } else {
            impl_->curPitchRate    = impl_->d.pitchRate;
            impl_->curFormantRatio = impl_->d.formantRatio;
        }

        const float pitchSpliceK = (impl_->pitchSplicePos < impl_->pitchSpliceXfade)
            ? smoothstep01((float)impl_->pitchSplicePos * invPitchSplice)
            : 1.0f;

        float xL = dryL;
        float xR = dryR;

        // 1. Timing (Cubic Hermite dual-tap delay, click-free 0% crossing)
        {
            impl_->delayBuf[0][impl_->delayPos] = xL;
            impl_->delayBuf[1][impl_->delayPos] = xR;
            const bool runTiming = (p.timing > 0.0f) || (wDelay < 1.0f) || (impl_->curDelaySamples > 0.01f);
            if (runTiming) {
                const float curL = Impl::readDelayCubic(impl_->delayBuf[0].data(), impl_->delayPos, impl_->curDelaySamples, Impl::kDelayBufMask);
                const float curR = Impl::readDelayCubic(impl_->delayBuf[1].data(), impl_->delayPos, impl_->curDelaySamples, Impl::kDelayBufMask);
                if (wDelay < 1.0f) {
                    const float prevL = Impl::readDelayCubic(impl_->delayBuf[0].data(), impl_->delayPos, impl_->prevDelaySamples, Impl::kDelayBufMask);
                    const float prevR = Impl::readDelayCubic(impl_->delayBuf[1].data(), impl_->delayPos, impl_->prevDelaySamples, Impl::kDelayBufMask);
                    xL = prevL + wDelay * (curL - prevL);
                    xR = prevR + wDelay * (curR - prevR);
                } else {
                    xL = curL;
                    xR = curR;
                }
            }
        }

        // 2. Pitch (Cubic Hermite pitch-synchronous shifter; equal-power fade-in/out across delayed path)
        const bool runPitch = (p.pitch > 0.0f) || (impl_->pitchXfade > 0);
        if (runPitch) {
            const float wetL = impl_->processPitch(0, xL, pitchSpliceK);
            const float wetR = impl_->processPitch(1, xR, pitchSpliceK);
            if (impl_->pitchWarmup == 0) {
                if (impl_->pitchXfade < impl_->entryXfadeSamples) {
                    const float theta = (0.5f * kPi) * ((float)impl_->pitchXfade * invEntryXfade);
                    const float wDry = std::cos(theta);
                    const float wWet = std::sin(theta);
                    xL = wDry * xL + wWet * wetL;
                    xR = wDry * xR + wWet * wetR;
                } else {
                    xL = wetL;
                    xR = wetR;
                }
            }
        } else {
            impl_->pitchBuf[0][impl_->pitchWrite] = xL;
            impl_->pitchBuf[1][impl_->pitchWrite] = xR;
        }

        // 3. Formant (stereo-packed WOLA cepstral warp; equal-power fade-in/out across delayed path)
        const bool runFormant = (p.formant > 0.0f) || (impl_->formantXfade > 0);
        if (runFormant) {
            float wetL = 0.0f, wetR = 0.0f;
            impl_->processFormantStereo(xL, xR, impl_->curFormantRatio, wetL, wetR);
            if (impl_->formantWarmup == 0) {
                if (impl_->formantXfade < impl_->entryXfadeSamples) {
                    const float theta = (0.5f * kPi) * ((float)impl_->formantXfade * invEntryXfade);
                    const float wDry = std::cos(theta);
                    const float wWet = std::sin(theta);
                    xL = wDry * xL + wWet * wetL;
                    xR = wDry * xR + wWet * wetR;
                } else {
                    xL = wetL;
                    xR = wetR;
                }
            }
        } else {
            impl_->fInput[0][impl_->fWritePos] = xL;
            impl_->fInput[1][impl_->fWritePos] = xR;
            impl_->fWritePos = (impl_->fWritePos + 1u) & impl_->fftMask;
        }

        // 4. Distortion (adaptive 8x/4x/2x minimum-phase HIIR + overflow-proof ADAA1)
        if (p.distortion > 0.0f || impl_->curDistMix > 1.0e-5f) {
            const double drv = static_cast<double>(impl_->curDrive);
            const float mk = impl_->curDistMakeup;
            const float satL = impl_->distCh[0].process(xL, drv, impl_->distOsFactor) * mk;
            const float satR = impl_->distCh[1].process(xR, drv, impl_->distOsFactor) * mk;
            if (impl_->curDistMix < 0.9999f) {
                const float dm = smoothstep01(impl_->curDistMix);
                xL = xL + dm * (satL - xL);
                xR = xR + dm * (satR - xR);
            } else {
                xL = satL;
                xR = satR;
            }
        }

        // 5. Volume (smoothed continuously across 0% -> zero clicks)
        xL *= impl_->curGain;
        xR *= impl_->curGain;

        // 6. Panorama (constant-sum L=1-u, R=1+u, smoothed continuously across 0%)
        xL *= impl_->curPanL;
        xR *= impl_->curPanR;

        // 7. Ambience (smooth fade-out to zero on disable, clearing tank once silent)
        if (p.ambience > 0.0f || impl_->curAmbWet > 1.0e-5f) {
            impl_->ambienceDirty = true;
            xL = impl_->processAmbience(0, xL, wAmbPre);
            xR = impl_->processAmbience(1, xR, wAmbPre);
        } else if (impl_->ambienceDirty) {
            impl_->clearAmbience();
        }

        if (std::fabs(targetMix - impl_->curMix) > 1.0e-6f) {
            impl_->curMix = flushDenormal(impl_->curMix + mixAlpha * (targetMix - impl_->curMix));
        } else {
            impl_->curMix = targetMix;
        }
        if (impl_->curMix < 0.9999f) {
            xL = dryL + impl_->curMix * (xL - dryL);
            xR = dryR + impl_->curMix * (xR - dryR);
        }

        L[n] = xL;
        R[n] = xR;
        outPkL = std::max(outPkL, std::fabs(xL));
        outPkR = std::max(outPkR, std::fabs(xR));

        // Advance shared stereo write pointers and pitch-synchronous read heads
        impl_->delayPos = (impl_->delayPos + 1u) & Impl::kDelayBufMask;
        if (runPitch) {
            if (p.pitch > 0.0f) {
                if (impl_->pitchWarmup > 0) --impl_->pitchWarmup;
                else if (impl_->pitchXfade < impl_->entryXfadeSamples) ++impl_->pitchXfade;
            } else if (impl_->pitchXfade > 0) {
                --impl_->pitchXfade;
            }

            if (impl_->pitchSplicePos < impl_->pitchSpliceXfade) ++impl_->pitchSplicePos;

            const bool atRest = impl_->d.pitchRate == 1.0f && std::fabs(1.0f - impl_->curPitchRate) < 1e-4f;
            if (atRest) impl_->curPitchRate = 1.0f;

            const float delta = 1.0f - impl_->curPitchRate;
            if (impl_->pitchSplicePos >= impl_->pitchSpliceXfade) {
                if (atRest && std::fabs(impl_->pitchDelayCur - (float)impl_->pitchLatencySmp) > 0.5f) {
                    impl_->pitchDelayPrev = impl_->pitchDelayCur;
                    impl_->pitchDelayCur  = (float)impl_->pitchLatencySmp;
                    impl_->pitchSplicePos = 0;
                } else if (delta < 0.0f && impl_->pitchDelayCur <= (float)impl_->pitchHeadroom) {
                    impl_->pitchDelayPrev = impl_->pitchDelayCur;
                    impl_->pitchDelayCur  = impl_->findPitchJump(impl_->pitchDelayCur, true);
                    impl_->pitchSplicePos = 0;
                } else if (delta > 0.0f && impl_->pitchDelayCur >= (float)impl_->pitchMaxDelay) {
                    impl_->pitchDelayPrev = impl_->pitchDelayCur;
                    impl_->pitchDelayCur  = impl_->findPitchJump(impl_->pitchDelayCur, false);
                    impl_->pitchSplicePos = 0;
                }
            }
            impl_->pitchDelayCur  += delta;
            impl_->pitchDelayPrev += delta;
        }
        impl_->pitchWrite = (impl_->pitchWrite + 1u) & Impl::kPitchBufMask;
        if (runFormant) {
            if (p.formant > 0.0f) {
                if (impl_->formantWarmup > 0) --impl_->formantWarmup;
                else if (impl_->formantXfade < impl_->entryXfadeSamples) ++impl_->formantXfade;
            } else if (impl_->formantXfade > 0) {
                --impl_->formantXfade;
            }
        }
        impl_->ambPrePos = (impl_->ambPrePos + 1u) & Impl::kPreDelayMask;
        if (impl_->hostLocked) impl_->hostBeat += beatsPerSample;
    }

    impl_->telem.outPeakL = outPkL;
    impl_->telem.outPeakR = outPkR;
    impl_->telem.detectorNorm = maxDetNorm;
    impl_->atomicTelem.store(impl_->telem);
}

} // namespace randomize
