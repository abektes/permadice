/* SPDX-License-Identifier: AGPL-3.0-or-later */
// PluginProcessor.h — Permadice VST3 wrapper around the portable randomize core,
// with 6 trigger modes, 32 presets, per-module lock pins, meta-randomizer, and
// frame-accurate scope telemetry.
#pragma once

#include <atomic>
#include <array>
#include <optional>
#include <juce_audio_processors/juce_audio_processors.h>

#include "randomize/core.h"

struct PermadicePreset {
    const char* name;
    float pitch;
    float formant;
    float panorama;
    float ambience;
    float timing;
    float distortion;
    float volume;
    float sensitivity;
    int   trigger;    // 0=TRANSIENT, 1=SYNC, 2=MIDI, 3=DRIFT LFO, 4=PHRASE GATE, 5=PROB SYNC
    int   lengthIdx;  // 0..23 (2 = 1/4)
    float mix;        // 0..1 (1.0 = 100% wet)
    float smooth;     // 0..1 (0.0 = instant snap)
    int   pitchQuant; // 0..4 (0 = Free)
};

class PermadiceAudioProcessor : public juce::AudioProcessor {
public:
    static constexpr int kNumPresets = 32;
    static const PermadicePreset kFactoryPresets[kNumPresets];

    struct ScopeFrame {
        float inEnv  = 0.0f;
        float outEnv = 0.0f;
        float det    = 0.0f;
        bool  trig   = false;
    };

    PermadiceAudioProcessor();
    ~PermadiceAudioProcessor() override = default;

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override {}
    bool isBusesLayoutSupported(const BusesLayout&) const override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "Permadice"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    // Ambience rings for up to ~2.3 s (RT60 at 100%), plus up to 160 ms of Time delay.
    double getTailLengthSeconds() const override { return 2.5; }
    juce::AudioProcessorParameter* getBypassParameter() const override { return bypassParam_; }

    int getNumPrograms() override { return kNumPresets; }
    int getCurrentProgram() override { return currentPreset_.load(std::memory_order_relaxed); }
    void setCurrentProgram(int index) override;
    const juce::String getProgramName(int index) override;
    void changeProgramName(int, const juce::String&) override {}

    void getStateInformation(juce::MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;

    // A/B state slot management
    int getActiveSlot() const { return activeSlot_.load(std::memory_order_relaxed); }
    void setActiveSlot(int slot);
    void copyActiveSlotToOther();

    // Per-module lock mask (bits 0..6 = Pitch, Formant, Pan, Ambience, Time, Distort, Volume)
    uint8_t getModuleLockMask() const { return moduleLockMask_.load(std::memory_order_relaxed); }
    bool isModuleLocked(uint8_t bit) const { return (getModuleLockMask() & bit) != 0; }
    void toggleModuleLock(uint8_t bit);

    // Meta-randomizer: randomizes the 7 module knobs (respecting per-module locks)
    void randomizeUnlockedKnobs();

    // Real-time visualization & manual dice trigger
    // Snapshot published by the audio thread; safe to call from the UI.
    randomize::Telemetry getTelemetry() const;
    ScopeFrame consumePeakScopeFrame();
    void triggerManualRoll();

    // Editor parameter & size access
    juce::AudioProcessorValueTreeState& state() { return apvts; }
    int getUiWidth() const { return uiWidth_; }
    int getUiHeight() const { return uiHeight_; }
    void setUiSize(int w, int h) { uiWidth_ = w; uiHeight_ = h; }

private:
    void saveCurrentToSlot(int slot);
    void loadFromSlot(int slot);
    void replaceStateExactly(const juce::ValueTree& tree);
    void syncParamsFromApvts();
    void processSegment(float* L, float* R, int start, int numSamples);
    void publishTelemetry(float outPeakL, float outPeakR);
    void schedulePad(int coreLatency);
    std::optional<randomize::DrawState> currentDraw() const;
    void queueDraw(const randomize::DrawState& draw);

    randomize::RandomizeCore core_;
    randomize::Params coreParams_{};
    juce::AudioProcessorValueTreeState apvts;

    juce::RangedAudioParameter* params_[11] = {}; // 7 modules + sensitivity + length + mix + smooth
    juce::RangedAudioParameter* triggerParam_    = nullptr;
    juce::RangedAudioParameter* pitchQuantParam_ = nullptr;
    juce::AudioParameterBool*   freezeParam_     = nullptr;
    juce::AudioParameterBool*   bypassParam_     = nullptr;

    std::atomic<uint8_t> moduleLockMask_{0};
    std::atomic<bool> pendingManualRoll_{false};
    uint32_t lastSeenTriggerCount_ = 0;

    // Lock-free peak accumulator between 30 Hz UI frames
    std::atomic<float> accumInPeak_{0.0f};
    std::atomic<float> accumOutPeak_{0.0f};
    std::atomic<float> accumDetPeak_{0.0f};
    std::atomic<bool>  accumTrig_{false};

    // Audio thread writes with a try-lock (never blocks); the UI reads under the lock.
    mutable juce::SpinLock telemetryLock_;
    randomize::Telemetry telemetrySnapshot_{};

    // The current draw as last published by the audio thread (guarded by telemetryLock_),
    // and a restored draw (project or A/B slot) waiting for the audio thread to apply it.
    randomize::DrawState drawSnapshot_{};
    bool hasDrawSnapshot_ = false;
    mutable juce::SpinLock pendingDrawLock_;
    std::optional<randomize::DrawState> pendingDraw_;

    // Repeatable renders: each transport start restarts the random sequence from this
    // seed mixed with the start position. A manual roll picks a new seed.
    std::atomic<uint64_t> seed_{0};
    bool wasPlaying_ = false;

    // Constant reported latency. The dry signal is delayed by kMaxLatency and the core's
    // output is padded by kMaxLatency minus its current wet delay, so dry/wet and other
    // tracks stay aligned whichever modules are on.
    static constexpr int kMaxLatency = randomize::kPitchLatencySamples + randomize::kFormantLatencySamples;
    // A segment's dry input is stored before the core overwrites it in place, so a chunk
    // may span at most kRingSize - kMaxLatency samples or it would overwrite its own tap.
    static constexpr int kRingSize   = 4096; // power of two
    static constexpr int kMaxChunk   = kRingSize - kMaxLatency;
    juce::AudioBuffer<float> dryRing_{2, kRingSize};
    juce::AudioBuffer<float> wetRing_{2, kRingSize};
    int64_t ringClock_     = 0;
    int     coreLatency_   = 0;
    int     padNow_        = kMaxLatency;
    int     padPrev_       = kMaxLatency;
    int     padNext_       = -1;   // pending pad, applied at padSwitchAt_
    int64_t padSwitchAt_   = 0;
    bool    padCrossfade_  = false; // only when the delay shrinks
    float   padXfade_      = 1.0f;

    // Bypass (1 = active) and dry/wet, both ramped and applied after the latency padding.
    juce::SmoothedValue<float> wetGain_{1.0f};
    juce::SmoothedValue<float> mixGain_{1.0f};

    std::atomic<int> currentPreset_{0};
    std::atomic<int> activeSlot_{0}; // 0 = A, 1 = B
    int uiWidth_       = 1120;
    int uiHeight_      = 720;
    juce::ValueTree slotState_[2];
    juce::CriticalSection slotLock_; // guards slotState_ and slot switching (UI and host state threads)

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PermadiceAudioProcessor)
};
