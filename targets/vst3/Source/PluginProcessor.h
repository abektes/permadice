/* SPDX-License-Identifier: AGPL-3.0-or-later */
// PluginProcessor.h — Permadice VST3/AU wrapper around the portable randomize core,
// with 6 trigger modes, 32 presets, per-module lock pins, meta-randomizer, and
// wait-free frame-accurate scope telemetry.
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

class PermadiceAudioProcessor : public juce::AudioProcessor,
                                private juce::AudioProcessorValueTreeState::Listener,
                                private juce::Timer {
public:
    static constexpr int kNumPresets = 32;
    static constexpr int kStateSchemaVersion = 2;
    static const PermadicePreset kFactoryPresets[kNumPresets];

    struct ScopeFrame {
        float inEnv  = 0.0f;
        float outEnv = 0.0f;
        float det    = 0.0f;
        bool  trig   = false;
    };

    PermadiceAudioProcessor();
    ~PermadiceAudioProcessor() override;

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override {}
    bool isBusesLayoutSupported(const BusesLayout&) const override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "Permadice"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    // Ambience rings for up to ~3.8 s (RT60 at 0.93 feedback), plus up to 160 ms of Time delay.
    double getTailLengthSeconds() const override { return 4.0; }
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

    // Real-time visualization & manual dice trigger (wait-free)
    randomize::Telemetry getTelemetry() const;
    ScopeFrame consumePeakScopeFrame();
    void triggerManualRoll();

    // Editor parameter & size access
    juce::AudioProcessorValueTreeState& state() { return apvts; }
    int getUiWidth() const { return uiWidth_; }
    int getUiHeight() const { return uiHeight_; }
    void setUiSize(int w, int h) { uiWidth_ = w; uiHeight_ = h; }

private:
    struct ScopedLatencyBatch {
        PermadiceAudioProcessor& owner;
        bool active = false;
        explicit ScopedLatencyBatch(PermadiceAudioProcessor& o) : owner(o) {
            auto* mm = juce::MessageManager::getInstanceWithoutCreating();
            active = (mm == nullptr || mm->isThisTheMessageThread());
            if (active) ++owner.latencyBatchDepth_;
        }
        ~ScopedLatencyBatch() {
            if (active && --owner.latencyBatchDepth_ == 0) owner.updateReportedLatency();
        }
    };

    // Wait-free triple buffer (single-writer audio -> reader UI/state)
    template <typename T>
    struct TripleBuffer {
        std::array<T, 3> slots{};
        mutable std::atomic<uint8_t> published{0}; // bits 0..1 = latest idx, bit 2 = new flag
        uint8_t writeIdx = 1;
        mutable uint8_t readIdx = 2;
        std::atomic<bool> hasData{false};

        void write(const T& v) noexcept {
            slots[writeIdx] = v;
            const uint8_t prev = published.exchange((uint8_t)(writeIdx | 0x4u), std::memory_order_acq_rel);
            writeIdx = (uint8_t)(prev & 0x3u);
            hasData.store(true, std::memory_order_release);
        }

        std::optional<T> read() const noexcept {
            if (!hasData.load(std::memory_order_acquire)) return {};
            const uint8_t cur = published.load(std::memory_order_relaxed);
            if (cur & 0x4u) {
                const uint8_t prev = published.exchange(readIdx, std::memory_order_acq_rel);
                readIdx = (uint8_t)(prev & 0x3u);
            }
            return slots[readIdx];
        }
    };

    // Wait-free single-producer/single-consumer ring for UI/state -> audio draw restores.
    // Monotonic sequence counters ensure popLatest() never clobbers a concurrent push().
    static constexpr size_t kPendingDrawRingSize = 16; // power of two
    struct PendingDrawQueue {
        struct Entry {
            randomize::DrawState draw{};
            uint64_t seq = 0;
        };
        std::array<Entry, kPendingDrawRingSize> ring{};
        std::atomic<size_t> head{0}; // consumer (audio)
        std::atomic<size_t> tail{0}; // producer (UI/state under producerLock)
        mutable juce::CriticalSection producerLock;
        randomize::DrawState lastQueued{};
        std::atomic<uint64_t> pushedSeq{0};
        std::atomic<uint64_t> poppedSeq{0};

        void push(const randomize::DrawState& d) {
            const juce::ScopedLock lock(producerLock);
            const uint64_t seq = pushedSeq.load(std::memory_order_relaxed) + 1u;
            lastQueued = d;
            const size_t t = tail.load(std::memory_order_relaxed);
            const size_t next = (t + 1u) & (kPendingDrawRingSize - 1u);
            if (next != head.load(std::memory_order_acquire)) {
                ring[t] = Entry{d, seq};
                tail.store(next, std::memory_order_release);
                pushedSeq.store(seq, std::memory_order_release);
            }
        }

        bool popLatest(randomize::DrawState& out) noexcept {
            size_t h = head.load(std::memory_order_relaxed);
            const size_t t = tail.load(std::memory_order_acquire);
            if (h == t) return false;
            uint64_t latestSeq = 0;
            while (h != t) {
                out = ring[h].draw;
                latestSeq = ring[h].seq;
                h = (h + 1u) & (kPendingDrawRingSize - 1u);
            }
            head.store(h, std::memory_order_release);
            poppedSeq.store(latestSeq, std::memory_order_release);
            return true;
        }

        void clear() {
            const juce::ScopedLock lock(producerLock);
            head.store(tail.load(std::memory_order_relaxed), std::memory_order_release);
            poppedSeq.store(pushedSeq.load(std::memory_order_relaxed), std::memory_order_release);
        }

        std::optional<randomize::DrawState> peekPending() const {
            const juce::ScopedLock lock(producerLock);
            if (pushedSeq.load(std::memory_order_relaxed) > poppedSeq.load(std::memory_order_acquire))
                return lastQueued;
            return {};
        }
    };

    // Exact sample-counted linear ramp for deterministic prime-block-size-invariant bypass
    class ExactLinearRamp {
    public:
        void reset(double sampleRate, double rampSeconds) noexcept {
            rampLengthSamples_ = std::max(1, (int)std::round(sampleRate * rampSeconds));
            stepsRemaining_ = 0;
            step_ = 0.0f;
        }

        void setCurrentAndTarget(float v) noexcept {
            current_ = target_ = v;
            stepsRemaining_ = 0;
            step_ = 0.0f;
        }

        void setTarget(float newTarget) noexcept {
            if (juce::exactlyEqual(newTarget, target_)) return;
            target_ = newTarget;
            if (juce::exactlyEqual(current_, target_)) {
                stepsRemaining_ = 0;
                step_ = 0.0f;
            } else {
                stepsRemaining_ = rampLengthSamples_;
                step_ = (target_ - current_) / (float)stepsRemaining_;
            }
        }

        bool  isSmoothing() const noexcept      { return stepsRemaining_ > 0; }
        int   getStepsRemaining() const noexcept { return stepsRemaining_; }
        float getTarget() const noexcept        { return target_; }
        float getCurrent() const noexcept       { return current_; }

        float getNext() noexcept {
            if (stepsRemaining_ <= 0) return current_;
            --stepsRemaining_;
            if (stepsRemaining_ == 0) {
                current_ = target_;
                step_ = 0.0f;
            } else {
                current_ += step_;
            }
            return current_;
        }

    private:
        float current_ = 1.0f;
        float target_  = 1.0f;
        float step_    = 0.0f;
        int   stepsRemaining_ = 0;
        int   rampLengthSamples_ = 720;
    };

    enum ParamSlot : int {
        kSlotPitch = 0,
        kSlotFormant,
        kSlotPanorama,
        kSlotAmbience,
        kSlotTime,
        kSlotDistortion,
        kSlotVolume,
        kSlotSensitivity,
        kSlotMix,
        kSlotSmooth,
        kSlotLength,
        kNumParamSlots,
    };

    void parameterChanged(const juce::String& parameterID, float newValue) override;
    void timerCallback() override;
    void ensureLatencyTimerRunning();
    int  desiredLatencySamples() const noexcept;
    void updateReportedLatency();
    void resetLatencyPaths(int activeLatency, bool clearRings) noexcept;
    void saveCurrentToSlot(int slot);
    void loadFromSlot(int slot);
    void replaceStateExactly(const juce::ValueTree& tree);
    void syncParamsFromApvts();
    void processStereoBlock(float* L, float* R, int blockStart, int numSamples, int totalBlockSamples,
                            const juce::MidiBuffer& midiMessages,
                            float& blockOutPkL, float& blockOutPkR);
    void processSegment(float* L, float* R, int start, int numSamples,
                        float& blockOutPkL, float& blockOutPkR);
    void publishTelemetry(float outPeakL, float outPeakR);
    void updateLatencyPaths(int activeLatency, int coreLatency);
    std::optional<randomize::DrawState> currentDraw() const;
    void queueDraw(const randomize::DrawState& draw);

    randomize::RandomizeCore core_;
    randomize::Params coreParams_{};
    juce::AudioProcessorValueTreeState apvts;

    juce::RangedAudioParameter* params_[kNumParamSlots] = {};
    juce::RangedAudioParameter* triggerParam_    = nullptr;
    juce::RangedAudioParameter* pitchQuantParam_ = nullptr;
    juce::AudioParameterBool*   freezeParam_     = nullptr;
    juce::AudioParameterBool*   bypassParam_     = nullptr;

    std::atomic<double>  currentSampleRate_{48000.0};
    std::atomic<bool>    inAudioCallback_{false};
    std::atomic<uint8_t> moduleLockMask_{0};
    std::atomic<bool>    pendingManualRoll_{false};
    uint32_t lastSeenTriggerCount_ = 0;

    // Lock-free peak accumulator between 30 Hz UI frames
    std::atomic<float> accumInPeak_{0.0f};
    std::atomic<float> accumOutPeak_{0.0f};
    std::atomic<float> accumDetPeak_{0.0f};
    std::atomic<bool>  accumTrig_{false};

    // Wait-free telemetry & draw snapshots (zero SpinLocks on the audio thread)
    TripleBuffer<randomize::Telemetry> telemetryTriple_;
    TripleBuffer<randomize::DrawState> drawTriple_;
    PendingDrawQueue pendingDrawQueue_;
    mutable juce::CriticalSection uiReadLock_; // serializes non-audio readers of triple buffers

    // Repeatable renders: each transport start restarts the random sequence from this
    // seed mixed with the start position. A manual roll picks a new seed.
    std::atomic<uint64_t> seed_{0};
    bool wasPlaying_ = false;

    // Dynamic reported latency: sum of active Pitch, Formant, and Distortion delays,
    // scaled cleanly up to 192 kHz (max 1024 + 1024 + 4 = 2052 samples).
    static constexpr int kMaxLatency = randomize::kMaxTotalLatencySamples;
    static constexpr int kRingSize   = 8192; // power of two
    static constexpr int kMaxChunk   = kRingSize - kMaxLatency;
    std::atomic<int>  reportedLatency_{0};
    std::atomic<bool> latencyDirty_{false};
    int     latencyBatchDepth_ = 0; // message-thread only
    juce::AudioBuffer<float> dryRing_{2, kRingSize};
    juce::AudioBuffer<float> wetRing_{2, kRingSize};
    juce::AudioBuffer<float> monoScratch_{2, kMaxChunk};
    int64_t ringClock_       = 0;
    int     dryDelay_        = 0;
    int     dryPrev_         = 0;
    float   dryXfade_        = 1.0f;
    int     coreLatency_     = 0;
    int     padNow_          = 0;
    int     padPrev_         = 0;
    int     padNext_         = -1;
    int64_t padSwitchAt_     = 0;
    bool    padCrossfade_    = false;
    float   padXfade_        = 1.0f;
    float   declickL_        = 0.0f;
    float   declickR_        = 0.0f;
    float   declickXfade_    = 1.0f;
    float   lastWetL_        = 0.0f;
    float   lastWetR_        = 0.0f;

    // Sample-rate-invariant crossfade increments (computed in prepareToPlay)
    float   padXfadeInc_     = 1.0f / 264.0f;
    float   declickXfadeInc_ = 1.0f / 96.0f;
    float   dryXfadeInc_     = 1.0f / 144.0f;

    // Bypass (1 = active) and dry/wet, both ramped and applied after the latency padding.
    ExactLinearRamp            wetGain_;
    juce::SmoothedValue<float> mixGain_{1.0f};

    std::atomic<int> currentPreset_{0};
    std::atomic<int> activeSlot_{0}; // 0 = A, 1 = B
    int uiWidth_       = 1120;
    int uiHeight_      = 720;
    juce::ValueTree slotState_[2];
    juce::CriticalSection slotLock_; // guards slotState_ and slot switching (UI and host state threads)

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PermadiceAudioProcessor)
};
