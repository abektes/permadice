/* SPDX-License-Identifier: AGPL-3.0-or-later */
// PluginProcessor.cpp — Permadice: 7 modules + sensitivity + length + 6 trigger modes
// + pro controls (mix, smooth, pitch_quant, freeze_draw, per-module lock mask, meta-randomizer)
// + 32 factory presets + wait-free frame-accurate scope telemetry.
#include "PluginProcessor.h"
#include "PluginEditor.h"

#include <cmath>
#include <random>

namespace {

static_assert(std::atomic<float>::is_always_lock_free, "std::atomic<float> must be lock-free");
static_assert(std::atomic<int>::is_always_lock_free, "std::atomic<int> must be lock-free");
static_assert(std::atomic<bool>::is_always_lock_free, "std::atomic<bool> must be lock-free");

struct ParamDef {
    const char* id;
    const char* name;
    float def;
};

constexpr ParamDef kFloatDefs[10] = {
    {"pitch",       "Pitch",       0.0f},
    {"formant",     "Formant",     0.0f},
    {"panorama",    "Panorama",    0.0f},
    {"ambience",    "Ambience",    0.0f},
    {"time",        "Time",        0.0f},
    {"distortion",  "Distortion",  0.0f},
    {"volume",      "Volume",      0.0f},
    {"sensitivity", "Sensitivity", 1.0f},
    {"mix",         "Dry/Wet Mix", 1.0f},
    {"smooth",      "Smooth",      0.0f},
};

void atomicMaxFloat(std::atomic<float>& target, float val) noexcept {
    float cur = target.load(std::memory_order_relaxed);
    while (val > cur && !target.compare_exchange_weak(cur, val, std::memory_order_relaxed)) {}
}

uint64_t mix64(uint64_t x) noexcept { // splitmix64 finalizer
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

uint64_t freshSeed() {
    std::random_device rd;
    return mix64(((uint64_t)rd() << 32) ^ (uint64_t)rd());
}

// Draws are saved as a DRAW child: the core's sample-rate-independent DrawState.
struct DrawField {
    const char* name;
    float randomize::DrawState::* member;
};
constexpr DrawField kDrawFields[] = {
    {"pitchCents", &randomize::DrawState::pitchCents},
    {"formantOctaves", &randomize::DrawState::formantOctaves},
    {"panOffset", &randomize::DrawState::panOffset},
    {"delayMs", &randomize::DrawState::delayMs},
    {"driveDb", &randomize::DrawState::driveDb},
    {"distMakeup", &randomize::DrawState::distMakeup},
    {"volumeDb", &randomize::DrawState::volumeDb},
    {"ambWet", &randomize::DrawState::ambWet},
    {"ambPreDelayMs", &randomize::DrawState::ambPreDelayMs},
    {"ambRoomScale", &randomize::DrawState::ambRoomScale},
    {"ambFeedback", &randomize::DrawState::ambFeedback},
    {"ambDamp", &randomize::DrawState::ambDamp},
    {"ambEarlyGain", &randomize::DrawState::ambEarlyGain},
};

juce::ValueTree drawToTree(const randomize::DrawState& draw) {
    juce::ValueTree tree("DRAW");
    for (const auto& f : kDrawFields) tree.setProperty(f.name, draw.*f.member, nullptr);
    tree.setProperty("hot", draw.hot, nullptr);
    return tree;
}

std::optional<randomize::DrawState> drawFromTree(const juce::ValueTree& tree) {
    if (!tree.isValid()) return {};
    randomize::DrawState draw;
    for (const auto& f : kDrawFields) {
        const float val = (float)tree.getProperty(f.name, draw.*f.member);
        if (std::isfinite(val)) draw.*f.member = val;
    }
    draw.hot = (bool)tree.getProperty("hot", false);
    return draw;
}

} // namespace

// 32 factory presets: Init, 7 single-module Focus starters (in panel order), then
// Drums, Melodic, Drift LFO, Phrase Gate, MIDI, Prob Sync, and Sound Design sets.
// trigger: 0=TRANSIENT, 1=SYNC, 2=MIDI, 3=DRIFT LFO, 4=PHRASE GATE, 5=PROB SYNC
// pitchQuant: 0=FREE, 1=SEMITONES, 2=FIFTHS & OCT, 3=PENTATONIC, 4=MINOR SCALE
const PermadicePreset PermadiceAudioProcessor::kFactoryPresets[PermadiceAudioProcessor::kNumPresets] = {
    // name                             pitch   form    pan     amb     time    dist    vol     sens   trig len  mix    smooth quant
    {"Init",                            0.000f, 0.000f, 0.000f, 0.000f, 0.000f, 0.000f, 0.000f, 1.00f, 0,   2,   1.00f, 0.00f, 0},

    // --- Focus: Single-Module Starters (left-to-right panel order) ---
    {"Focus: Formant Morph",            0.000f, 0.680f, 0.160f, 0.000f, 0.000f, 0.000f, 0.000f, 0.88f, 0,   2,   1.00f, 0.06f, 0},
    {"Focus: Pitch Toss",               0.780f, 0.000f, 0.000f, 0.000f, 0.000f, 0.000f, 0.000f, 0.88f, 0,   2,   1.00f, 0.02f, 1},
    {"Focus: Stereo Flam",              0.000f, 0.000f, 0.340f, 0.000f, 0.580f, 0.000f, 0.140f, 0.88f, 0,   2,   0.50f, 0.00f, 0},
    {"Focus: Grit Scatter",             0.000f, 0.000f, 0.000f, 0.000f, 0.000f, 0.620f, 0.140f, 0.88f, 0,   2,   1.00f, 0.02f, 0},
    {"Focus: Wide Pan Toss",            0.000f, 0.000f, 0.760f, 0.160f, 0.000f, 0.000f, 0.000f, 0.88f, 0,   2,   1.00f, 0.04f, 0},
    {"Focus: Room Roulette",            0.000f, 0.000f, 0.240f, 0.860f, 0.000f, 0.000f, 0.000f, 0.85f, 0,   2,   1.00f, 0.14f, 0},
    {"Focus: Velocity Ghost",           0.000f, 0.000f, 0.100f, 0.000f, 0.140f, 0.000f, 0.420f, 0.88f, 0,   2,   1.00f, 0.02f, 0},

    // --- Drums & Percussion ---
    {"Drums: Loop Glue",                0.050f, 0.000f, 0.140f, 0.100f, 0.120f, 0.160f, 0.140f, 0.82f, 0,   2,   1.00f, 0.03f, 0},
    {"Drums: Hi-Hat Humanizer",         0.070f, 0.000f, 0.280f, 0.100f, 0.160f, 0.100f, 0.240f, 0.88f, 0,   2,   1.00f, 0.02f, 0},
    {"Drums: Snare Ghost & Room",       0.090f, 0.000f, 0.180f, 0.520f, 0.200f, 0.220f, 0.340f, 0.84f, 0,   2,   1.00f, 0.04f, 0},
    {"Drums: Drunk Pocket",             0.080f, 0.000f, 0.220f, 0.160f, 0.520f, 0.260f, 0.260f, 0.84f, 0,   2,   1.00f, 0.02f, 0},
    {"Drums: Industrial Parallel",      0.260f, 0.420f, 0.460f, 0.560f, 0.000f, 0.880f, 0.220f, 0.88f, 0,   2,   0.55f, 0.04f, 0},
    {"Drums: Percussion Scatter",       0.180f, 0.280f, 0.680f, 0.320f, 0.380f, 0.180f, 0.220f, 0.88f, 0,   2,   1.00f, 0.03f, 0},

    // --- Melodic & Harmonic ---
    {"Melodic: Fifths Harmonizer",      1.000f, 0.000f, 0.520f, 0.440f, 0.000f, 0.120f, 0.100f, 0.82f, 0,   2,   0.48f, 0.14f, 2},
    {"Melodic: Fifths Arp (1/16)",      1.000f, 0.000f, 0.560f, 0.360f, 0.000f, 0.180f, 0.180f, 1.00f, 1,   4,   1.00f, 0.10f, 2},
    {"Melodic: Pentatonic Bounce",      0.920f, 0.000f, 0.540f, 0.360f, 0.000f, 0.200f, 0.180f, 1.00f, 1,   9,   1.00f, 0.08f, 3},
    {"Melodic: Minor Cloud (Mix)",      0.920f, 0.000f, 0.580f, 0.840f, 0.000f, 0.080f, 0.080f, 1.00f, 1,   1,   0.48f, 0.42f, 4},

    // --- Continuous Drift LFO (No Transients Needed) ---
    {"Drift: Vintage Tape Wow",         0.090f, 0.000f, 0.140f, 0.140f, 0.000f, 0.280f, 0.120f, 0.32f, 3,   2,   1.00f, 0.90f, 0},
    {"Drift: Lush Stereo Chorus",       0.065f, 0.000f, 0.680f, 0.400f, 0.000f, 0.000f, 0.000f, 0.52f, 3,   2,   0.50f, 0.92f, 0},
    {"Drift: Haunted Formant Pad",      0.240f, 0.660f, 0.620f, 0.860f, 0.000f, 0.200f, 0.140f, 0.24f, 3,   2,   0.78f, 0.96f, 0},

    // --- Phrase Gate (Switches Silently Between Phrases) ---
    {"Gate: Vocal Phrase Doubler",      0.075f, 0.000f, 0.560f, 0.300f, 0.000f, 0.080f, 0.000f, 0.42f, 4,   2,   0.46f, 0.18f, 0},
    {"Gate: Loop Variator",             0.060f, 0.000f, 0.400f, 0.340f, 0.160f, 0.260f, 0.180f, 0.42f, 4,   2,   1.00f, 0.12f, 0},
    {"Gate: Foley Mutator",             0.360f, 0.360f, 0.460f, 0.320f, 0.260f, 0.220f, 0.220f, 0.45f, 4,   2,   1.00f, 0.05f, 0},

    // --- MIDI Triggered ---
    {"MIDI: Harmonic Performer",        0.920f, 0.000f, 0.540f, 0.420f, 0.000f, 0.160f, 0.160f, 1.00f, 2,   2,   1.00f, 0.10f, 3},
    {"MIDI: Chaos Dice",                0.760f, 0.440f, 0.540f, 0.360f, 0.460f, 0.420f, 0.280f, 1.00f, 2,   2,   1.00f, 0.03f, 1},

    // --- Polyrhythmic / Probabilistic Sync ---
    {"Prob Sync: Rhythmic Chopper",     0.000f, 0.000f, 0.620f, 0.180f, 0.000f, 0.360f, 0.680f, 0.50f, 5,   4,   1.00f, 0.06f, 0},
    {"Prob Sync: Dotted Groove",        0.900f, 0.000f, 0.560f, 0.280f, 0.220f, 0.320f, 0.320f, 0.55f, 5,  15,   1.00f, 0.08f, 3},
    {"Prob Sync: Glitch 1/32",          0.740f, 0.580f, 0.600f, 0.200f, 0.760f, 0.440f, 0.460f, 0.32f, 5,   5,   1.00f, 0.01f, 1},

    // --- Sound Design & SFX ---
    {"SFX: Voice Bender",               0.740f, 0.720f, 0.240f, 0.220f, 0.000f, 0.180f, 0.100f, 0.42f, 4,   2,   1.00f, 0.08f, 0},
    {"SFX: Creature Shifter",           0.780f, 0.820f, 0.360f, 0.440f, 0.180f, 0.460f, 0.200f, 0.82f, 0,   2,   1.00f, 0.10f, 0},
    {"SFX: Sci-Fi Telemetry",           0.950f, 0.780f, 0.660f, 0.400f, 0.560f, 0.420f, 0.320f, 1.00f, 1,  22,   1.00f, 0.04f, 1},
};

static juce::AudioProcessorValueTreeState::ParameterLayout makeLayout() {
    juce::AudioProcessorValueTreeState::ParameterLayout layout;
    for (const auto& d : kFloatDefs) {
        layout.add(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{d.id, 1},
            d.name,
            juce::NormalisableRange<float>(0.0f, 1.0f),
            d.def,
            juce::AudioParameterFloatAttributes()
                .withStringFromValueFunction([](float v, int) { return juce::String(v * 100.0f, 1) + "%"; })
                .withValueFromStringFunction([](const juce::String& text) {
                    return juce::jlimit(0.0f, 1.0f, text.retainCharacters("0123456789.-").getFloatValue() / 100.0f);
                })));
    }

    juce::StringArray lengthChoices;
    for (int i = 0; i < randomize::kNumLengthDivisions; ++i) {
        lengthChoices.add(randomize::kLengthDivisionNames[i]);
    }
    layout.add(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{"length", 1}, "Length", lengthChoices, 2)); // default 1/4

    juce::StringArray triggerChoices;
    for (int i = 0; i < randomize::kNumTriggerModes; ++i) {
        triggerChoices.add(randomize::kTriggerModeNames[i]);
    }
    layout.add(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{"trigger", 1}, "Trigger", triggerChoices, 0));

    juce::StringArray quantChoices;
    for (int i = 0; i < randomize::kNumPitchQuantModes; ++i) {
        quantChoices.add(randomize::kPitchQuantModeNames[i]);
    }
    layout.add(std::make_unique<juce::AudioParameterChoice>(
        juce::ParameterID{"pitch_quant", 1}, "Pitch Quantize", quantChoices, 0));

    layout.add(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{"freeze_draw", 1}, "Lock Draw", false));

    layout.add(std::make_unique<juce::AudioParameterBool>(
        juce::ParameterID{"bypass", 1}, "Bypass", false));

    return layout;
}

PermadiceAudioProcessor::PermadiceAudioProcessor()
    : AudioProcessor(BusesProperties()
                         .withInput("Input", juce::AudioChannelSet::stereo(), true)
                         .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      core_(48000.0f),
      apvts(*this, nullptr, "PARAMS", makeLayout()) {
    for (int i = 0; i < 10; ++i) {
        params_[i] = apvts.getParameter(kFloatDefs[i].id);
    }
    params_[kSlotLength] = apvts.getParameter("length");
    triggerParam_        = apvts.getParameter("trigger");
    pitchQuantParam_     = apvts.getParameter("pitch_quant");
    freezeParam_         = static_cast<juce::AudioParameterBool*>(apvts.getParameter("freeze_draw"));
    bypassParam_         = static_cast<juce::AudioParameterBool*>(apvts.getParameter("bypass"));

    slotState_[0] = apvts.copyState();
    slotState_[1] = apvts.copyState();
    seed_.store(freshSeed(), std::memory_order_relaxed);
    apvts.addParameterListener("pitch", this);
    apvts.addParameterListener("formant", this);
    apvts.addParameterListener("distortion", this);
    const int initialLatency = desiredLatencySamples();
    reportedLatency_.store(initialLatency, std::memory_order_relaxed);
    setLatencySamples(initialLatency);

    ensureLatencyTimerRunning();
}

PermadiceAudioProcessor::~PermadiceAudioProcessor() {
    stopTimer();
    apvts.removeParameterListener("pitch", this);
    apvts.removeParameterListener("formant", this);
    apvts.removeParameterListener("distortion", this);
}

void PermadiceAudioProcessor::ensureLatencyTimerRunning() {
    if (auto* mm = juce::MessageManager::getInstanceWithoutCreating(); mm != nullptr && mm->isThisTheMessageThread()) {
        if (!isTimerRunning()) startTimer(15);
    }
}

int PermadiceAudioProcessor::desiredLatencySamples() const noexcept {
    randomize::Params p{};
    p.pitch      = params_[kSlotPitch]->getValue();
    p.formant    = params_[kSlotFormant]->getValue();
    p.distortion = params_[kSlotDistortion]->getValue();
    return randomize::activeLatencySamples(p, currentSampleRate_.load(std::memory_order_relaxed));
}

void PermadiceAudioProcessor::parameterChanged(const juce::String&, float) {
    updateReportedLatency();
}

void PermadiceAudioProcessor::updateReportedLatency() {
    auto* mm = juce::MessageManager::getInstanceWithoutCreating();
    const bool headlessNonAudio = (mm == nullptr && !inAudioCallback_.load(std::memory_order_relaxed));
    const bool onMessageThread  = (mm != nullptr && mm->isThisTheMessageThread()) || headlessNonAudio;
    if (onMessageThread && latencyBatchDepth_ > 0) return;

    const int latency = desiredLatencySamples();
    if (latency == reportedLatency_.exchange(latency, std::memory_order_relaxed))
        return;

    if (onMessageThread) {
        latencyDirty_.store(false, std::memory_order_relaxed);
        setLatencySamples(latency);
    } else {
        // Strictly wait-free: message-thread timerCallback() applies setLatencySamples().
        latencyDirty_.store(true, std::memory_order_release);
    }
}

void PermadiceAudioProcessor::timerCallback() {
    if (latencyDirty_.exchange(false, std::memory_order_acquire)) {
        setLatencySamples(reportedLatency_.load(std::memory_order_relaxed));
    }
}

void PermadiceAudioProcessor::resetLatencyPaths(int activeLatency, bool clearRings) noexcept {
    if (clearRings) {
        dryRing_.clear();
        wetRing_.clear();
    }
    dryDelay_ = dryPrev_ = activeLatency;
    dryXfade_ = 1.0f;
    coreLatency_ = 0;
    padNow_ = padPrev_ = activeLatency;
    padNext_ = -1;
    padXfade_ = 1.0f;
    declickXfade_ = 1.0f;
    lastWetL_ = lastWetR_ = 0.0f;
}

void PermadiceAudioProcessor::prepareToPlay(double sampleRate, int) {
    const double safeSr = (std::isfinite(sampleRate) && sampleRate > 8000.0) ? sampleRate : 48000.0;
    currentSampleRate_.store(safeSr, std::memory_order_relaxed);

    const auto keep = currentDraw();
    pendingDrawQueue_.clear();
    core_.reinit((float)safeSr);
    if (keep) core_.setDrawState(*keep);
    syncParamsFromApvts();
    wetGain_.reset(safeSr, 0.015);
    wetGain_.setCurrentAndTarget(coreParams_.bypass ? 0.0f : 1.0f);
    mixGain_.reset(safeSr, 0.02);
    mixGain_.setCurrentAndTargetValue(coreParams_.mix);
    coreParams_.mix = 1.0f; // the plugin mixes against a dry signal delayed to match
    core_.setParams(coreParams_);

    padXfadeInc_     = 1.0f / std::max(1.0f, 0.0055f * (float)safeSr);
    declickXfadeInc_ = 1.0f / std::max(1.0f, 0.0020f * (float)safeSr);
    dryXfadeInc_     = 1.0f / std::max(1.0f, 0.0030f * (float)safeSr);

    const int latency = desiredLatencySamples();
    monoScratch_.clear();
    ringClock_ = 0;
    resetLatencyPaths(latency, true);
    wasPlaying_ = false;
    telemetryTriple_.write(core_.getTelemetry());
    if (keep) drawTriple_.write(*keep);
    reportedLatency_.store(latency, std::memory_order_relaxed);
    latencyDirty_.store(false, std::memory_order_relaxed);
    setLatencySamples(latency);

    ensureLatencyTimerRunning();
}

bool PermadiceAudioProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const {
    const auto& in  = layouts.getMainInputChannelSet();
    const auto& out = layouts.getMainOutputChannelSet();
    const bool validIn  = (in == juce::AudioChannelSet::mono() || in == juce::AudioChannelSet::stereo());
    const bool validOut = (out == juce::AudioChannelSet::mono() || out == juce::AudioChannelSet::stereo());
    return validIn && validOut;
}

const juce::String PermadiceAudioProcessor::getProgramName(int index) {
    if (index >= 0 && index < kNumPresets) {
        return kFactoryPresets[index].name;
    }
    return {};
}

// Runs on the message/host thread: only parameters and atomics are touched here.
// The audio thread applies them to the core and performs the draw.
void PermadiceAudioProcessor::setCurrentProgram(int index) {
    if (index < 0 || index >= kNumPresets) return;
    currentPreset_.store(index, std::memory_order_relaxed);
    const auto& pr = kFactoryPresets[index];

    {
        ScopedLatencyBatch batch(*this);
        auto set = [&](const char* id, float value) {
            if (auto* p = apvts.getParameter(id)) {
                p->beginChangeGesture();
                p->setValueNotifyingHost(p->convertTo0to1(value));
                p->endChangeGesture();
            }
        };
        set("pitch",       pr.pitch);
        set("formant",     pr.formant);
        set("panorama",    pr.panorama);
        set("ambience",    pr.ambience);
        set("time",        pr.timing);
        set("distortion",  pr.distortion);
        set("volume",      pr.volume);
        set("sensitivity", pr.sensitivity);
        set("trigger",     (float)pr.trigger);
        set("length",      (float)pr.lengthIdx);
        set("mix",         pr.mix);
        set("smooth",      pr.smooth);
        set("pitch_quant", (float)pr.pitchQuant);
        set("freeze_draw", 0.0f);
    }

    triggerManualRoll();
    const juce::ScopedLock lock(slotLock_);
    saveCurrentToSlot(activeSlot_.load(std::memory_order_relaxed));
}

void PermadiceAudioProcessor::saveCurrentToSlot(int slot) {
    if (slot == 0 || slot == 1) {
        slotState_[slot] = apvts.copyState();
        slotState_[slot].setProperty("currentPreset", currentPreset_.load(std::memory_order_relaxed), nullptr);
        if (const auto draw = currentDraw())
            slotState_[slot].appendChild(drawToTree(*draw), nullptr);
    }
}

void PermadiceAudioProcessor::loadFromSlot(int slot) {
    if ((slot == 0 || slot == 1) && slotState_[slot].isValid()) {
        currentPreset_.store(juce::jlimit(0, kNumPresets - 1,
            (int)slotState_[slot].getProperty("currentPreset", currentPreset_.load(std::memory_order_relaxed))),
            std::memory_order_relaxed);
        auto tree = slotState_[slot].createCopy();
        const auto draw = tree.getChildWithName("DRAW");
        tree.removeChild(draw, nullptr);
        const auto& parameters = getParameters();
        {
            ScopedLatencyBatch batch(*this);
            for (auto* p : parameters) p->beginChangeGesture();
            replaceStateExactly(tree);
            for (auto* p : parameters) p->endChangeGesture();
        }
        if (const auto restored = drawFromTree(draw))
            queueDraw(*restored);
    }
}

void PermadiceAudioProcessor::replaceStateExactly(const juce::ValueTree& tree) {
    apvts.replaceState(tree);
    for (auto* parameter : getParameters()) {
        auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter);
        if (ranged == nullptr) continue;
        const auto saved = tree.getChildWithProperty("id", ranged->paramID);
        if (!saved.isValid()) continue;
        const float value = ranged->convertTo0to1((float)saved.getProperty("value"));
        if (!juce::exactlyEqual(ranged->getValue(), value)) ranged->setValueNotifyingHost(value);
    }
}

void PermadiceAudioProcessor::setActiveSlot(int slot) {
    if (slot != 0 && slot != 1) return;
    const juce::ScopedLock lock(slotLock_);
    if (slot == activeSlot_.load(std::memory_order_relaxed)) return;
    saveCurrentToSlot(activeSlot_.load(std::memory_order_relaxed));
    activeSlot_.store(slot, std::memory_order_relaxed);
    loadFromSlot(slot);
}

void PermadiceAudioProcessor::copyActiveSlotToOther() {
    const juce::ScopedLock lock(slotLock_);
    const int active = activeSlot_.load(std::memory_order_relaxed);
    saveCurrentToSlot(active);
    slotState_[1 - active] = slotState_[active].createCopy();
}

void PermadiceAudioProcessor::toggleModuleLock(uint8_t bit) {
    moduleLockMask_.fetch_xor(bit, std::memory_order_relaxed);
}

void PermadiceAudioProcessor::randomizeUnlockedKnobs() {
    std::mt19937 rng(std::random_device{}());
    std::uniform_real_distribution<float> dist(0.05f, 0.78f);

    struct ModMap {
        const char* id;
        uint8_t lockBit;
    };
    constexpr ModMap kMods[7] = {
        {"pitch",      randomize::kLockPitch},
        {"formant",    randomize::kLockFormant},
        {"panorama",   randomize::kLockPanorama},
        {"ambience",   randomize::kLockAmbience},
        {"time",       randomize::kLockTiming},
        {"distortion", randomize::kLockDistortion},
        {"volume",     randomize::kLockVolume},
    };

    const uint8_t mask = getModuleLockMask();
    {
        ScopedLatencyBatch batch(*this);
        for (const auto& m : kMods) {
            if ((mask & m.lockBit) == 0) {
                if (auto* p = apvts.getParameter(m.id)) {
                    p->beginChangeGesture();
                    p->setValueNotifyingHost(dist(rng));
                    p->endChangeGesture();
                }
            }
        }
    }
    triggerManualRoll();
}

void PermadiceAudioProcessor::triggerManualRoll() {
    seed_.store(freshSeed(), std::memory_order_relaxed);
    pendingManualRoll_.store(true, std::memory_order_relaxed);
    accumTrig_.store(true, std::memory_order_relaxed);
}

std::optional<randomize::DrawState> PermadiceAudioProcessor::currentDraw() const {
    if (const auto pending = pendingDrawQueue_.peekPending()) return pending;
    const juce::ScopedLock lock(uiReadLock_);
    return drawTriple_.read();
}

void PermadiceAudioProcessor::queueDraw(const randomize::DrawState& draw) {
    pendingDrawQueue_.push(draw);
}

randomize::Telemetry PermadiceAudioProcessor::getTelemetry() const {
    const juce::ScopedLock lock(uiReadLock_);
    if (const auto snap = telemetryTriple_.read()) return *snap;
    return {};
}

PermadiceAudioProcessor::ScopeFrame PermadiceAudioProcessor::consumePeakScopeFrame() {
    ScopeFrame f;
    f.inEnv  = accumInPeak_.exchange(0.0f, std::memory_order_relaxed);
    f.outEnv = accumOutPeak_.exchange(0.0f, std::memory_order_relaxed);
    f.det    = accumDetPeak_.exchange(0.0f, std::memory_order_relaxed);
    f.trig   = accumTrig_.exchange(false, std::memory_order_relaxed);
    return f;
}

void PermadiceAudioProcessor::syncParamsFromApvts() {
    coreParams_.pitch          = params_[kSlotPitch]->getValue();
    coreParams_.formant        = params_[kSlotFormant]->getValue();
    coreParams_.panorama       = params_[kSlotPanorama]->getValue();
    coreParams_.ambience       = params_[kSlotAmbience]->getValue();
    coreParams_.timing         = params_[kSlotTime]->getValue();
    coreParams_.distortion     = params_[kSlotDistortion]->getValue();
    coreParams_.volume         = params_[kSlotVolume]->getValue();
    coreParams_.sensitivity    = params_[kSlotSensitivity]->getValue();
    coreParams_.mix            = params_[kSlotMix]->getValue();
    coreParams_.smooth         = params_[kSlotSmooth]->getValue();
    coreParams_.length         = params_[kSlotLength]->getValue();
    coreParams_.freezeDraw     = freezeParam_ ? freezeParam_->get() : false;
    coreParams_.bypass         = bypassParam_ ? bypassParam_->get() : false;
    coreParams_.moduleLockMask = moduleLockMask_.load(std::memory_order_relaxed);

    if (triggerParam_) {
        const int tIdx = std::clamp(
            (int)std::round(triggerParam_->getValue() * (float)(randomize::kNumTriggerModes - 1)),
            0, randomize::kNumTriggerModes - 1);
        coreParams_.trigger = static_cast<randomize::TriggerMode>(tIdx);
    }

    if (pitchQuantParam_) {
        const int qIdx = std::clamp(
            (int)std::round(pitchQuantParam_->getValue() * (float)(randomize::kNumPitchQuantModes - 1)),
            0, randomize::kNumPitchQuantModes - 1);
        coreParams_.pitchQuant = static_cast<randomize::PitchQuantMode>(qIdx);
    }
}

void PermadiceAudioProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages) {
    juce::ScopedNoDenormals noDenormals;
    const int numSamples  = buffer.getNumSamples();
    const int numChannels = buffer.getNumChannels();
    if (numSamples <= 0 || numChannels <= 0) return;

    struct AudioScope {
        std::atomic<bool>& flag;
        explicit AudioScope(std::atomic<bool>& f) noexcept : flag(f) { flag.store(true, std::memory_order_relaxed); }
        ~AudioScope() noexcept { flag.store(false, std::memory_order_relaxed); }
    } audioScope(inAudioCallback_);

    // Wait-free drain of any restored draw (project load or A/B switch) before setParams.
    randomize::DrawState restoredDraw;
    if (pendingDrawQueue_.popLatest(restoredDraw)) {
        core_.setDrawState(restoredDraw);
    }

    syncParamsFromApvts();

    // Host tempo and transport: Sync and Prob. sync follow the host's beat grid while it plays.
    bool playing = false;
    std::optional<double> ppq;
    if (auto* ph = getPlayHead()) {
        if (const auto pos = ph->getPosition()) {
            if (const auto bpm = pos->getBpm()) {
                if (*bpm > 10.0) coreParams_.bpm = (float)*bpm;
            }
            if (const auto beat = pos->getPpqPosition()) ppq = *beat;
            playing = pos->getIsPlaying();
        }
    }
    coreParams_.transportPlaying = playing;
    coreParams_.ppqKnown         = ppq.has_value();
    coreParams_.ppqPosition      = ppq.value_or(0.0);

    const bool requestedBypass = coreParams_.bypass;
    wetGain_.setTarget(requestedBypass ? 0.0f : 1.0f);
    mixGain_.setTargetValue(coreParams_.mix);
    coreParams_.mix = 1.0f;

    const double sr = currentSampleRate_.load(std::memory_order_relaxed);
    const int activeLatency = randomize::activeLatencySamples(coreParams_, sr);

    // Strictly wait-free latency update notification (polled by message-thread timerCallback).
    if (activeLatency != reportedLatency_.load(std::memory_order_relaxed)) {
        reportedLatency_.store(activeLatency, std::memory_order_relaxed);
        latencyDirty_.store(true, std::memory_order_release);
    }

    // Determine whether bypass finishes ramping mid-block for sample-accurate prime-block invariance.
    const bool bypassCompletesMidBlock = requestedBypass && wetGain_.isSmoothing()
                                      && wetGain_.getStepsRemaining() < numSamples;
    const int bypassSplitSample = bypassCompletesMidBlock ? wetGain_.getStepsRemaining() : -1;

    coreParams_.bypass = requestedBypass && !wetGain_.isSmoothing();
    core_.setParams(coreParams_);

    const auto computeCoreLatency = [&](const randomize::Params& cp) noexcept {
        return (cp.bypass || !randomize::anyModuleActive(cp)) ? 0 : activeLatency;
    };

    // Transport start: same seed + same start position = same draws, so a bounce
    // renders what playback played.
    if (playing && !wasPlaying_) {
        const auto position = (uint64_t)std::llround(ppq.value_or(0.0) * 960.0);
        core_.restart(mix64(seed_.load(std::memory_order_relaxed) ^ mix64(position)));
        resetLatencyPaths(activeLatency, true);
    }
    wasPlaying_ = playing;

    if (pendingManualRoll_.exchange(false, std::memory_order_relaxed)) {
        core_.forceTrigger();
    }

    updateLatencyPaths(activeLatency, computeCoreLatency(coreParams_));

    float blockOutPkL = 0.0f;
    float blockOutPkR = 0.0f;
    const double beatsPerSample = std::max(1.0, (double)coreParams_.bpm) / (60.0 * sr);
    const double blockStartPpq = coreParams_.ppqPosition;

    // Helper to execute stereo processing (splitting at bypass ramp completion if mid-block, zero allocations)
    auto runStereo = [&](float* L, float* R, int offsetInBuffer, int n) {
        const int localSplit = bypassSplitSample - offsetInBuffer;
        if (bypassSplitSample > 0 && localSplit > 0 && localSplit < n) {
            processStereoBlock(L, R, offsetInBuffer, localSplit, numSamples, midiMessages, blockOutPkL, blockOutPkR);
            coreParams_.bypass = true;
            if (coreParams_.ppqKnown)
                coreParams_.ppqPosition = blockStartPpq + (double)(offsetInBuffer + localSplit) * beatsPerSample;
            core_.setParams(coreParams_);
            updateLatencyPaths(activeLatency, 0);
            processStereoBlock(L + localSplit, R + localSplit, offsetInBuffer + localSplit,
                               n - localSplit, numSamples, midiMessages, blockOutPkL, blockOutPkR);
        } else {
            if (bypassSplitSample > 0 && offsetInBuffer >= bypassSplitSample && !coreParams_.bypass) {
                coreParams_.bypass = true;
                if (coreParams_.ppqKnown)
                    coreParams_.ppqPosition = blockStartPpq + (double)offsetInBuffer * beatsPerSample;
                core_.setParams(coreParams_);
                updateLatencyPaths(activeLatency, 0);
            }
            processStereoBlock(L, R, offsetInBuffer, n, numSamples, midiMessages, blockOutPkL, blockOutPkR);
        }
    };

    const bool monoOut = (getTotalNumOutputChannels() == 1 || numChannels == 1);
    if (numChannels == 1) {
        // Mono-in / mono-out: process in pre-allocated stereo scratch and downmix 0.5 * (L + R).
        float* mono = buffer.getWritePointer(0);
        int done = 0;
        while (done < numSamples) {
            const int chunk = std::min(kMaxChunk, numSamples - done);
            float* sL = monoScratch_.getWritePointer(0);
            float* sR = monoScratch_.getWritePointer(1);
            std::memcpy(sL, mono + done, (size_t)chunk * sizeof(float));
            std::memcpy(sR, mono + done, (size_t)chunk * sizeof(float));
            runStereo(sL, sR, done, chunk);
            for (int i = 0; i < chunk; ++i) {
                mono[done + i] = 0.5f * (sL[i] + sR[i]);
            }
            done += chunk;
        }
    } else {
        // Mono input on a stereo output: JUCE leaves the second channel uninitialised.
        if (getTotalNumInputChannels() == 1) {
            buffer.copyFrom(1, 0, buffer, 0, 0, numSamples);
        }
        float* L = buffer.getWritePointer(0);
        float* R = buffer.getWritePointer(1);
        runStereo(L, R, 0, numSamples);
        if (monoOut) {
            // Stereo-in / mono-out: downmix both processed channels cleanly into output 0.
            blockOutPkL = blockOutPkR = 0.0f;
            for (int i = 0; i < numSamples; ++i) {
                const float m = 0.5f * (L[i] + R[i]);
                L[i] = m;
                blockOutPkL = std::max(blockOutPkL, std::fabs(m));
            }
            blockOutPkR = blockOutPkL;
        }
    }

    publishTelemetry(blockOutPkL, blockOutPkR);
}

void PermadiceAudioProcessor::processStereoBlock(float* L, float* R, int blockStart, int numSamples,
                                                 int totalBlockSamples,
                                                 const juce::MidiBuffer& midiMessages,
                                                 float& blockOutPkL, float& blockOutPkR) {
    // In MIDI trigger mode each note-on draws at its own sample position (monotonic, zero alloc).
    // Notes sharing a position (chords) count as one draw; out-of-range timestamps clamp cleanly.
    int start = 0;
    if (coreParams_.trigger == randomize::TriggerMode::Midi && numSamples > 0 && totalBlockSamples > 0) {
        int lastNotePos = -1;
        const int blockEnd = blockStart + numSamples;
        for (const auto meta : midiMessages) {
            if (!meta.getMessage().isNoteOn()) continue;
            const int clamped = juce::jlimit(0, totalBlockSamples - 1, meta.samplePosition);
            if (clamped < blockStart || clamped >= blockEnd) continue;
            const int relPos = clamped - blockStart;
            const int pos = std::max(start, relPos);
            if (pos == lastNotePos) continue;
            processSegment(L, R, start, pos - start, blockOutPkL, blockOutPkR);
            core_.onMidiNote();
            start = lastNotePos = pos;
        }
    }
    processSegment(L, R, start, numSamples - start, blockOutPkL, blockOutPkR);
}

void PermadiceAudioProcessor::updateLatencyPaths(int activeLatency, int coreLatency) {
    const int targetPad = activeLatency - coreLatency;

    if (ringClock_ == 0 && activeLatency != dryDelay_) {
        resetLatencyPaths(activeLatency, false);
    }

    if (activeLatency != dryDelay_) {
        const int prevActive = dryDelay_;
        dryPrev_ = prevActive;
        dryDelay_ = activeLatency;
        dryXfade_ = 0.0f;

        if (activeLatency < prevActive && coreLatency < coreLatency_) {
            declickL_ = lastWetL_;
            declickR_ = lastWetR_;
            declickXfade_ = 0.0f;
        }

        coreLatency_ = coreLatency;
        padPrev_ = padNow_;
        padNow_ = targetPad;
        padNext_ = -1;
        padXfade_ = (padNow_ != padPrev_ && targetPad > 0) ? 0.0f : 1.0f;
        return;
    }

    if (coreLatency == coreLatency_) return;
    coreLatency_ = coreLatency;
    if (padNext_ >= 0) padNow_ = padNext_;
    padNext_ = targetPad;
    padSwitchAt_ = ringClock_ + padNow_;
    padCrossfade_ = padNext_ > padNow_;
}

void PermadiceAudioProcessor::processSegment(float* L, float* R, int start, int numSamples,
                                             float& blockOutPkL, float& blockOutPkR) {
    if (numSamples > kMaxChunk) {
        processSegment(L, R, start, kMaxChunk, blockOutPkL, blockOutPkR);
        processSegment(L, R, start + kMaxChunk, numSamples - kMaxChunk, blockOutPkL, blockOutPkR);
        return;
    }
    if (numSamples <= 0) return;
    constexpr int64_t mask = kRingSize - 1;
    float* l = L + start;
    float* r = R + start;
    float* dryL = dryRing_.getWritePointer(0);
    float* dryR = dryRing_.getWritePointer(1);
    float* wetL = wetRing_.getWritePointer(0);
    float* wetR = wetRing_.getWritePointer(1);
    for (int i = 0; i < numSamples; ++i) {
        const auto w = (size_t)((ringClock_ + i) & mask);
        dryL[w] = std::isfinite(l[i]) ? l[i] : 0.0f;
        dryR[w] = std::isfinite(r[i]) ? r[i] : 0.0f;
    }

    core_.process(l, r, (std::size_t)numSamples);

    for (int i = 0; i < numSamples; ++i) {
        const int64_t t = ringClock_ + i;
        wetL[(size_t)(t & mask)] = l[i];
        wetR[(size_t)(t & mask)] = r[i];
        if (padNext_ >= 0 && t >= padSwitchAt_) {
            padPrev_ = padNow_;
            padNow_ = padNext_;
            padNext_ = -1;
            padXfade_ = padCrossfade_ ? 0.0f : 1.0f;
        }
        auto tap = [t](const float* ring, int delay) noexcept { return ring[(size_t)((t - delay) & mask)]; };
        float wl = tap(wetL, padNow_);
        float wr = tap(wetR, padNow_);
        if (padXfade_ < 1.0f) {
            const float k = randomize::smoothstep01(padXfade_);
            const float ol = tap(wetL, padPrev_), orr = tap(wetR, padPrev_);
            wl = ol + k * (wl - ol);
            wr = orr + k * (wr - orr);
            padXfade_ = std::min(1.0f, padXfade_ + padXfadeInc_);
        }
        if (declickXfade_ < 1.0f) {
            const float k = randomize::smoothstep01(declickXfade_);
            wl = declickL_ + k * (wl - declickL_);
            wr = declickR_ + k * (wr - declickR_);
            declickXfade_ = std::min(1.0f, declickXfade_ + declickXfadeInc_);
        }
        lastWetL_ = wl;
        lastWetR_ = wr;
        float dl = tap(dryL, dryDelay_);
        float dr = tap(dryR, dryDelay_);
        if (dryXfade_ < 1.0f) {
            const float k = randomize::smoothstep01(dryXfade_);
            const float odl = tap(dryL, dryPrev_), odr = tap(dryR, dryPrev_);
            dl = odl + k * (dl - odl);
            dr = odr + k * (dr - odr);
            dryXfade_ = std::min(1.0f, dryXfade_ + dryXfadeInc_);
        }
        const bool holdWet = padNext_ >= 0 && wetGain_.getTarget() > 0.5f;
        const float g = holdWet ? wetGain_.getCurrent() : wetGain_.getNext();
        const float m = mixGain_.getNextValue() * g;
        l[i] = dl + m * (wl - dl);
        r[i] = dr + m * (wr - dr);
        blockOutPkL = std::max(blockOutPkL, std::fabs(l[i]));
        blockOutPkR = std::max(blockOutPkR, std::fabs(r[i]));
    }
    ringClock_ += numSamples;
}

void PermadiceAudioProcessor::publishTelemetry(float outPeakL, float outPeakR) {
    auto telem = core_.getTelemetry();
    telem.outPeakL = outPeakL;
    telem.outPeakR = outPeakR;
    if (telem.triggerCount != lastSeenTriggerCount_) {
        lastSeenTriggerCount_ = telem.triggerCount;
        accumTrig_.store(true, std::memory_order_relaxed);
    }
    atomicMaxFloat(accumInPeak_,  0.5f * (telem.inPeakL + telem.inPeakR));
    atomicMaxFloat(accumOutPeak_, 0.5f * (outPeakL + outPeakR));
    atomicMaxFloat(accumDetPeak_, telem.detectorNorm);

    telemetryTriple_.write(telem);
    drawTriple_.write(core_.getDrawState());
}

// Saved layout (schemaVersion 2): active APVTS tree with schemaVersion, lock mask,
// active slot, preset, seed, DRAW child, and AB_SLOTS child holding both A/B trees.
void PermadiceAudioProcessor::getStateInformation(juce::MemoryBlock& destData) {
    const juce::ScopedLock lock(slotLock_);
    saveCurrentToSlot(activeSlot_.load(std::memory_order_relaxed));
    auto stateCopy = apvts.copyState();
    stateCopy.setProperty("schemaVersion", kStateSchemaVersion, nullptr);
    stateCopy.setProperty("moduleLockMask", (int)getModuleLockMask(), nullptr);
    stateCopy.setProperty("activeSlot", activeSlot_.load(std::memory_order_relaxed), nullptr);
    stateCopy.setProperty("currentPreset", currentPreset_.load(std::memory_order_relaxed), nullptr);
    stateCopy.setProperty("seed", juce::String::toHexString((juce::int64)seed_.load(std::memory_order_relaxed)), nullptr);
    if (const auto draw = currentDraw()) stateCopy.appendChild(drawToTree(*draw), nullptr);
    juce::ValueTree slots("AB_SLOTS");
    for (const auto& slot : slotState_) slots.appendChild(slot.createCopy(), nullptr);
    stateCopy.appendChild(slots, nullptr);
    juce::MemoryOutputStream mo(destData, true);
    mo.writeString(stateCopy.toXmlString());
}

void PermadiceAudioProcessor::setStateInformation(const void* data, int sizeInBytes) {
    if (data == nullptr || sizeInBytes <= 0) return;
    juce::MemoryInputStream mi(data, (std::size_t)sizeInBytes, false);
    const juce::String xml = mi.readString();
    if (auto e = juce::parseXML(xml)) {
        if (e->hasTagName(apvts.state.getType())) {
            auto vt = juce::ValueTree::fromXml(*e);
            const int schemaVersion = (int)vt.getProperty("schemaVersion", 1);
            juce::ignoreUnused(schemaVersion); // v1 -> v2 is strictly additive and backward-compatible
            const auto slots = vt.getChildWithName("AB_SLOTS");
            vt.removeChild(slots, nullptr);
            const auto draw = vt.getChildWithName("DRAW");
            vt.removeChild(draw, nullptr);
            if (const auto seed = (uint64_t)vt.getProperty("seed", "").toString().getHexValue64(); seed != 0)
                seed_.store(seed, std::memory_order_relaxed);
            const int mask = (int)vt.getProperty("moduleLockMask", 0);
            moduleLockMask_.store((uint8_t)(mask & 0x7F), std::memory_order_relaxed);

            const juce::ScopedLock lock(slotLock_);
            activeSlot_.store(juce::jlimit(0, 1, (int)vt.getProperty("activeSlot", 0)), std::memory_order_relaxed);
            currentPreset_.store(juce::jlimit(0, kNumPresets - 1, (int)vt.getProperty("currentPreset", 0)), std::memory_order_relaxed);
            {
                ScopedLatencyBatch batch(*this);
                replaceStateExactly(vt);
            }
            for (int i = 0; i < 2; ++i) {
                const auto saved = slots.getChild(i);
                slotState_[i] = saved.hasType(apvts.state.getType()) ? saved.createCopy() : apvts.copyState();
            }
            if (const auto restored = drawFromTree(draw)) queueDraw(*restored);
            saveCurrentToSlot(activeSlot_.load(std::memory_order_relaxed));
            ensureLatencyTimerRunning();
        }
    }
}

juce::AudioProcessorEditor* PermadiceAudioProcessor::createEditor() {
    ensureLatencyTimerRunning();
    return new PermadiceAudioProcessorEditor(*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() {
    return new PermadiceAudioProcessor();
}
