// SPDX-License-Identifier: AGPL-3.0-or-later
// tests/dsp_runner.cpp — Standalone Zone-1 headless runner for Anti-Goodhart
// verification, sanitizers (ASan/UBSan/TSan/RTSan), and tail-latency benchmarks.
// Zero JUCE or OS UI dependencies. Compiles cleanly as C++17 or C++20.

#include "randomize/core.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(__APPLE__) || defined(__linux__)
#include <time.h>
#endif

namespace {

inline double threadCpuMicroseconds() noexcept {
#if defined(CLOCK_THREAD_CPUTIME_ID)
    struct timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (double)ts.tv_sec * 1.0e6 + (double)ts.tv_nsec * 1.0e-3;
#else
    using Clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::micro>(Clock::now().time_since_epoch()).count();
#endif
}

struct Args {
    std::string mode = "process";
    std::string inPath;
    std::string outPath;
    float sr = 48000.0f;
    uint64_t seed = 0x123456789ABCDEF0ull;
    std::vector<size_t> blockSizes = {512};
    randomize::Params p{};

    bool useDrawOverride = false;
    randomize::DrawState draw{};

    // Optional parameter step or linear ramp (for click sweeps)
    std::string sweepParam;
    int64_t sweepStartSample = -1;
    int64_t sweepEndSample = -1;
    float sweepFrom = 0.0f;
    float sweepTo = 0.0f;
    // Optional second toggle (e.g. mid-fade re-enable test)
    int64_t sweepReenableSample = -1;
    float sweepReenableTo = 0.0f;

    bool assertBench = false;
    bool assertCiBench = false;
};

void setParamByName(randomize::Params& p, const std::string& name, float v) {
    if (name == "pitch") p.pitch = v;
    else if (name == "formant") p.formant = v;
    else if (name == "panorama") p.panorama = v;
    else if (name == "ambience") p.ambience = v;
    else if (name == "timing" || name == "time") p.timing = v;
    else if (name == "distortion") p.distortion = v;
    else if (name == "volume") p.volume = v;
    else if (name == "sensitivity") p.sensitivity = v;
    else if (name == "length") p.length = v;
    else if (name == "bpm") p.bpm = v;
    else if (name == "mix") p.mix = v;
    else if (name == "smooth") p.smooth = v;
    else if (name == "bypass") p.bypass = (v >= 0.5f);
    else if (name == "freeze") p.freezeDraw = (v >= 0.5f);
    else if (name == "trigger") p.trigger = static_cast<randomize::TriggerMode>((int)v);
    else if (name == "pitch_quant") p.pitchQuant = static_cast<randomize::PitchQuantMode>((int)v);
}

void setDrawByName(randomize::DrawState& d, const std::string& name, float v) {
    if (name == "pitchCents") d.pitchCents = v;
    else if (name == "formantOctaves") d.formantOctaves = v;
    else if (name == "panOffset") d.panOffset = v;
    else if (name == "delayMs") d.delayMs = v;
    else if (name == "hot") d.hot = (v >= 0.5f);
    else if (name == "driveDb") d.driveDb = v;
    else if (name == "distMakeup") d.distMakeup = v;
    else if (name == "volumeDb") d.volumeDb = v;
    else if (name == "ambWet") d.ambWet = v;
    else if (name == "ambPreDelayMs") d.ambPreDelayMs = v;
    else if (name == "ambRoomScale") d.ambRoomScale = v;
    else if (name == "ambFeedback") d.ambFeedback = v;
    else if (name == "ambDamp") d.ambDamp = v;
    else if (name == "ambEarlyGain") d.ambEarlyGain = v;
}

std::vector<size_t> parseSizes(const std::string& s) {
    std::vector<size_t> out;
    std::stringstream ss(s);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
        if (!tok.empty()) {
            const long v = std::atol(tok.c_str());
            if (v > 0) out.push_back((size_t)v);
        }
    }
    if (out.empty()) out.push_back(512);
    return out;
}

Args parseArgs(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        const std::string k = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) return "";
            return argv[++i];
        };
        if (k == "--mode") a.mode = next();
        else if (k == "--in") a.inPath = next();
        else if (k == "--out") a.outPath = next();
        else if (k == "--sr") a.sr = std::strtof(next().c_str(), nullptr);
        else if (k == "--seed") a.seed = std::strtoull(next().c_str(), nullptr, 0);
        else if (k == "--blocks") a.blockSizes = parseSizes(next());
        else if (k == "--param") {
            const std::string kv = next();
            const auto eq = kv.find('=');
            if (eq != std::string::npos)
                setParamByName(a.p, kv.substr(0, eq), std::strtof(kv.substr(eq + 1).c_str(), nullptr));
        } else if (k == "--draw") {
            a.useDrawOverride = true;
            const std::string kv = next();
            const auto eq = kv.find('=');
            if (eq != std::string::npos)
                setDrawByName(a.draw, kv.substr(0, eq), std::strtof(kv.substr(eq + 1).c_str(), nullptr));
        } else if (k == "--sweep-param") a.sweepParam = next();
        else if (k == "--sweep-start") a.sweepStartSample = std::atoll(next().c_str());
        else if (k == "--sweep-end") a.sweepEndSample = std::atoll(next().c_str());
        else if (k == "--sweep-from") a.sweepFrom = std::strtof(next().c_str(), nullptr);
        else if (k == "--sweep-to") a.sweepTo = std::strtof(next().c_str(), nullptr);
        else if (k == "--sweep-reenable") a.sweepReenableSample = std::atoll(next().c_str());
        else if (k == "--sweep-reenable-to") a.sweepReenableTo = std::strtof(next().c_str(), nullptr);
        else if (k == "--assert") a.assertBench = true;
        else if (k == "--assert-ci") a.assertCiBench = true;
    }
    return a;
}

int runProcess(const Args& a) {
    std::ifstream in(a.inPath, std::ios::binary);
    if (!in) {
        std::cerr << "Cannot open input: " << a.inPath << "\n";
        return 1;
    }
    in.seekg(0, std::ios::end);
    const std::streamsize bytes = in.tellg();
    in.seekg(0, std::ios::beg);
    const size_t totalFloats = (size_t)bytes / sizeof(float);
    const size_t totalFrames = totalFloats / 2;
    std::vector<float> interleaved(totalFrames * 2);
    in.read(reinterpret_cast<char*>(interleaved.data()), (std::streamsize)(interleaved.size() * sizeof(float)));

    std::vector<float> L(totalFrames), R(totalFrames);
    for (size_t i = 0; i < totalFrames; ++i) {
        L[i] = interleaved[2 * i];
        R[i] = interleaved[2 * i + 1];
    }

    randomize::RandomizeCore core(a.sr, a.seed);
    randomize::Params curP = a.p;
    if (!a.sweepParam.empty()) setParamByName(curP, a.sweepParam, a.sweepFrom);
    core.setParams(curP);
    if (a.useDrawOverride) {
        core.setDrawState(a.draw);
    }

    size_t pos = 0;
    size_t blkIdx = 0;
    while (pos < totalFrames) {
        const size_t n = std::min(a.blockSizes[blkIdx % a.blockSizes.size()], totalFrames - pos);
        ++blkIdx;

        if (!a.sweepParam.empty() && a.sweepStartSample >= 0) {
            if (a.sweepReenableSample >= 0 && (int64_t)pos >= a.sweepReenableSample) {
                setParamByName(curP, a.sweepParam, a.sweepReenableTo);
                core.setParams(curP);
            } else if ((int64_t)pos >= a.sweepStartSample) {
                float val = a.sweepTo;
                if (a.sweepEndSample > a.sweepStartSample && (int64_t)pos < a.sweepEndSample) {
                    const float frac = (float)((int64_t)pos - a.sweepStartSample)
                                     / (float)(a.sweepEndSample - a.sweepStartSample);
                    val = a.sweepFrom + frac * (a.sweepTo - a.sweepFrom);
                }
                setParamByName(curP, a.sweepParam, val);
                core.setParams(curP);
            }
        }

        core.process(L.data() + pos, R.data() + pos, n);
        pos += n;
    }

    for (size_t i = 0; i < totalFrames; ++i) {
        interleaved[2 * i] = L[i];
        interleaved[2 * i + 1] = R[i];
    }
    std::ofstream out(a.outPath, std::ios::binary);
    if (!out) {
        std::cerr << "Cannot open output: " << a.outPath << "\n";
        return 1;
    }
    out.write(reinterpret_cast<const char*>(interleaved.data()),
              (std::streamsize)(interleaved.size() * sizeof(float)));
    return 0;
}

int runLiveSrSwitch() {
    const float rates[] = {48000.0f, 96000.0f, 192000.0f, 44100.0f, 88200.0f, 176400.0f};
    randomize::RandomizeCore core(48000.0f, 0xCAFEBABE12345678ull);
    randomize::Params p{};
    p.pitch = 0.7f;
    p.formant = 0.7f;
    p.timing = 0.8f;
    p.distortion = 0.8f;
    p.volume = 0.5f;
    p.panorama = 0.6f;
    p.ambience = 0.8f;
    p.mix = 0.75f;
    p.smooth = 0.25f;
    p.trigger = randomize::TriggerMode::Transient;

    std::vector<float> L(512), R(512);
    for (float sr : rates) {
        core.reinit(sr);
        core.setParams(p);
        for (int blk = 0; blk < 120; ++blk) {
            for (size_t i = 0; i < 512; ++i) {
                const float t = (float)(blk * 512 + i) / sr;
                const float hit = 0.8f * std::exp(-std::fmod(t, 0.15f) * 28.0f)
                                * std::sin(2.0f * 3.14159265f * 440.0f * t);
                L[i] = hit;
                R[i] = hit * 0.9f;
            }
            core.process(L.data(), R.data(), 512);
            for (size_t i = 0; i < 512; ++i) {
                if (!std::isfinite(L[i]) || !std::isfinite(R[i])) {
                    std::cerr << "FAIL: non-finite output after live SR switch to " << sr << "\n";
                    return 1;
                }
            }
        }
    }
    std::cout << "PASS: live SR switch across 6 rates (44.1..192 kHz)\n";
    return 0;
}

void rtAudioStep(randomize::RandomizeCore& core,
                 const randomize::Params& p,
                 float* L, float* R, size_t n,
                 bool doTrigger, bool doMidi) noexcept RANDOMIZE_NONBLOCKING {
    core.setParams(p);
    if (doTrigger) core.forceTrigger();
    if (doMidi) core.onMidiNote();
    core.process(L, R, n);
    volatile auto telem = core.getTelemetry();
    volatile auto draw = core.getDrawState();
    (void)telem;
    (void)draw;
}

int runRtsan() {
    const float rates[] = {48000.0f, 96000.0f, 192000.0f};
    std::vector<float> L(256, 0.0f), R(256, 0.0f);
    for (float sr : rates) {
        randomize::RandomizeCore core(sr, 0xA1B2C3D4ull);
        randomize::Params p{};
        p.pitch = 0.7f;
        p.formant = 0.7f;
        p.timing = 0.6f;
        p.distortion = 0.8f;
        p.volume = 0.5f;
        p.panorama = 0.6f;
        p.ambience = 0.7f;
        p.mix = 0.8f;
        p.smooth = 0.15f;
        core.setParams(p);

        for (int mode = 0; mode < randomize::kNumTriggerModes; ++mode) {
            p.trigger = static_cast<randomize::TriggerMode>(mode);
            const bool isMidi = (p.trigger == randomize::TriggerMode::Midi);
            for (int blk = 0; blk < 64; ++blk) {
                for (size_t i = 0; i < 256; ++i) {
                    const float x = 0.5f * std::sin(0.11f * (float)(blk * 256 + i));
                    L[i] = x;
                    R[i] = -x;
                }
                rtAudioStep(core, p, L.data(), R.data(), 256, (blk % 16 == 0), (isMidi && blk % 8 == 0));
            }
        }
        p.pitch = 0.0f; p.formant = 0.0f; p.distortion = 0.0f; p.ambience = 0.0f;
        for (int blk = 0; blk < 16; ++blk) rtAudioStep(core, p, L.data(), R.data(), 256, false, false);
        p.bypass = true;
        rtAudioStep(core, p, L.data(), R.data(), 256, false, false);
        p.bypass = false; p.pitch = 0.6f; p.formant = 0.6f; p.distortion = 0.6f; p.ambience = 0.6f;
        for (int blk = 0; blk < 16; ++blk) rtAudioStep(core, p, L.data(), R.data(), 256, false, false);
    }
    std::cout << "PASS: RTSan nonblocking audio path verified across 48/96/192 kHz and all 6 trigger modes\n";
    return 0;
}

int runTsan() {
    randomize::RandomizeCore core(48000.0f, 0xFACEB00Cull);
    randomize::Params p{};
    p.pitch = 0.6f; p.formant = 0.6f; p.timing = 0.5f;
    p.distortion = 0.7f; p.volume = 0.4f; p.panorama = 0.5f; p.ambience = 0.6f;
    p.trigger = randomize::TriggerMode::Sync;
    core.setParams(p);

    std::atomic<bool> done{false};
    std::thread uiThread([&] {
        uint64_t sink = 0;
        while (!done.load(std::memory_order_acquire)) {
            const auto t = core.getTelemetry();
            sink += t.triggerCount + (t.outPeakL > 0.0f ? 1u : 0u);
        }
        if (sink == 0xFFFFFFFFFFFFFFFFull) std::cerr << "unreachable\n";
    });

    std::vector<float> L(64), R(64);
    for (int blk = 0; blk < 20000; ++blk) {
        for (int i = 0; i < 64; ++i) {
            const float x = 0.4f * std::sin(0.07f * (float)(blk * 64 + i));
            L[(size_t)i] = x;
            R[(size_t)i] = x * 0.8f;
        }
        core.process(L.data(), R.data(), 64);
    }
    done.store(true, std::memory_order_release);
    uiThread.join();
    std::cout << "PASS: TSan concurrent audio + getTelemetry stress clean\n";
    return 0;
}

int runBench(bool assertBareMetal, bool assertCi) {
    const float rates[] = {48000.0f, 96000.0f, 192000.0f};
    constexpr size_t B = 64;
    constexpr int kWarmup = 500;
    constexpr int kIters = 8000;
    bool allPassed = true;

    for (float sr : rates) {
        randomize::RandomizeCore core(sr, 0xBEEF1234ull);
        randomize::Params p{};
        p.pitch = 0.75f; p.formant = 0.75f; p.timing = 0.6f;
        p.distortion = 0.85f; p.volume = 0.5f; p.panorama = 0.6f; p.ambience = 0.85f;
        p.mix = 0.8f; p.smooth = 0.2f; p.trigger = randomize::TriggerMode::Sync;
        core.setParams(p);

        std::vector<float> L(B), R(B);
        std::vector<double> timesUs;
        timesUs.reserve(kIters);

        auto fillActive = [&](int blk) {
            for (size_t i = 0; i < B; ++i) {
                const float x = 0.5f * std::sin(0.13f * (float)(blk * (int)B + (int)i));
                L[i] = x; R[i] = x * 0.85f;
            }
        };

        for (int b = 0; b < kWarmup; ++b) {
            fillActive(b);
            core.process(L.data(), R.data(), B);
        }
        std::vector<double> wallTimesUs;
        wallTimesUs.reserve(kIters);
        for (int b = 0; b < kIters; ++b) {
            fillActive(b + kWarmup);
            const auto w0 = std::chrono::steady_clock::now();
            const double c0 = threadCpuMicroseconds();
            core.process(L.data(), R.data(), B);
            const double c1 = threadCpuMicroseconds();
            const auto w1 = std::chrono::steady_clock::now();
            timesUs.push_back(std::max(0.0, c1 - c0));
            wallTimesUs.push_back(std::chrono::duration<double, std::micro>(w1 - w0).count());
        }
        std::sort(timesUs.begin(), timesUs.end());
        std::sort(wallTimesUs.begin(), wallTimesUs.end());
        const double budgetUs  = 1.0e6 * (double)B / (double)sr;
        const double medUs     = timesUs[timesUs.size() / 2];
        const double p95Us     = timesUs[(size_t)(timesUs.size() * 0.95)];
        const double p99Us     = timesUs[(size_t)(timesUs.size() * 0.99)];
        const double p999Us    = timesUs[(size_t)(timesUs.size() * 0.999)];
        const double maxUs     = timesUs.back();
        const double wallP999  = wallTimesUs[(size_t)(wallTimesUs.size() * 0.999)];

        // Denormal chaos check: prime reverb tail with Dirac, then feed 4 seconds of pure silence.
        std::fill(L.begin(), L.end(), 0.0f);
        std::fill(R.begin(), R.end(), 0.0f);
        L[0] = 1.0f; R[0] = 1.0f;
        core.process(L.data(), R.data(), B);
        std::vector<double> silTimes;
        const int silBlocks = std::min(6000, (int)(4.0f * sr / (float)B));
        silTimes.reserve((size_t)silBlocks);
        for (int b = 0; b < silBlocks; ++b) {
            std::fill(L.begin(), L.end(), 0.0f);
            std::fill(R.begin(), R.end(), 0.0f);
            const double c0 = threadCpuMicroseconds();
            core.process(L.data(), R.data(), B);
            const double c1 = threadCpuMicroseconds();
            silTimes.push_back(std::max(0.0, c1 - c0));
        }
        const size_t half = silTimes.size() / 2;
        std::sort(silTimes.begin() + (std::ptrdiff_t)half, silTimes.end());
        const double silMed = silTimes[half + (silTimes.size() - half) / 2];
        const double silenceRatio = silMed / std::max(medUs, 0.001);

        const double medPct  = 100.0 * medUs / budgetUs;
        const double p95Pct  = 100.0 * p95Us / budgetUs;
        const double p999Pct = 100.0 * p999Us / budgetUs;
        // Bare-metal gate (--assert): thread CPU p99.9 < 25% of T_budget & silence_ratio < 1.25x.
        // Shared VM CI gate (--assert-ci): med < 20%, p95 < 25%, & silence_ratio < 1.25x
        // (macOS Virtualization.framework counts ~200 us host vCPU steal time into p99.9).
        const bool okBareMetal = (p999Pct < 25.0) && (silenceRatio < 1.25);
        const bool okCi        = (medPct < 20.0) && (p95Pct < 25.0) && (silenceRatio < 1.25);
        const bool ok          = (assertCi && !assertBareMetal) ? okCi : okBareMetal;

        std::printf("[%s] BENCH sr=%.0f B=%zu budget=%.1fus | cpu med=%.2fus(%.1f%%) p95=%.2fus(%.1f%%) p99=%.2fus p99.9=%.2fus(%.2f%%) max=%.2fus | wall p99.9=%.2fus | silence_ratio=%.2fx\n",
                    ok ? "PASS" : "FAIL", sr, B, budgetUs, medUs, medPct, p95Us, p95Pct,
                    p99Us, p999Us, p999Pct, maxUs, wallP999, silenceRatio);
        if (!ok) allPassed = false;
    }
    return ((assertBareMetal || assertCi) && !allPassed) ? 1 : 0;
}

} // namespace

int main(int argc, char** argv) {
    const Args a = parseArgs(argc, argv);
    if (a.mode == "process") return runProcess(a);
    if (a.mode == "live_sr") return runLiveSrSwitch();
    if (a.mode == "rtsan")   return runRtsan();
    if (a.mode == "tsan")    return runTsan();
    if (a.mode == "bench")   return runBench(a.assertBench, a.assertCiBench);
    std::cerr << "Unknown mode: " << a.mode << "\n";
    return 2;
}
