/* SPDX-License-Identifier: AGPL-3.0-or-later */
// PluginProcessor.cpp — Permadice: 7 modules + sensitivity + length + 6 trigger modes
// + pro controls (mix, smooth, pitch_quant, freeze_draw, per-module lock mask, meta-randomizer)
// + 32 factory presets + frame-accurate scope telemetry.
#include "PluginProcessor.h"
#include "PluginEditor.h"

#include <random>

namespace {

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

void atomicMaxFloat(std::atomic<float>& target, float val) {
    float cur = target.load(std::memory_order_relaxed);
    while (val > cur && !target.compare_exchange_weak(cur, val, std::memory_order_relaxed)) {}
}

uint64_t mix64(uint64_t x) { // splitmix64 finalizer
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
    for (const auto& f : kDrawFields) draw.*f.member = (float)tree.getProperty(f.name, draw.*f.member);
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
      core_(44100.0f),
      apvts(*this, nullptr, "PARAMS", makeLayout()) {
    for (int i = 0; i < 10; ++i) {
        params_[i] = apvts.getParameter(kFloatDefs[i].id);
    }
    params_[10]      = apvts.getParameter("length");
    triggerParam_    = apvts.getParameter("trigger");
    pitchQuantParam_ = apvts.getParameter("pitch_quant");
    freezeParam_     = static_cast<juce::AudioParameterBool*>(apvts.getParameter("freeze_draw"));
    bypassParam_     = static_cast<juce::AudioParameterBool*>(apvts.getParameter("bypass"));

    slotState_[0] = apvts.copyState();
    slotState_[1] = apvts.copyState();
    seed_.store(freshSeed());
    setLatencySamples(kMaxLatency);
}

void PermadiceAudioProcessor::prepareToPlay(double sampleRate, int) {
    // reinit starts without a draw (outside MIDI mode); keep the current or restored one.
    // Applied before setParams, which would otherwise draw on a switch into MIDI mode.
    const auto keep = currentDraw();
    {
        const juce::SpinLock::ScopedLockType lock(pendingDrawLock_);
        pendingDraw_.reset();
    }
    core_.reinit((float)sampleRate);
    if (keep) core_.setDrawState(*keep);
    syncParamsFromApvts();
    wetGain_.reset(sampleRate, 0.015);
    wetGain_.setCurrentAndTargetValue(coreParams_.bypass ? 0.0f : 1.0f);
    mixGain_.reset(sampleRate, 0.02);
    mixGain_.setCurrentAndTargetValue(coreParams_.mix);
    coreParams_.mix = 1.0f; // the plugin mixes, against a dry signal delayed to match
    core_.setParams(coreParams_);

    dryRing_.clear();
    wetRing_.clear();
    ringClock_ = 0;
    coreLatency_ = 0;
    padNow_ = padPrev_ = kMaxLatency;
    padNext_ = -1;
    padXfade_ = 1.0f;
    wasPlaying_ = false;
    {
        const juce::SpinLock::ScopedLockType lock(telemetryLock_);
        telemetrySnapshot_ = core_.getTelemetry();
    }
    setLatencySamples(kMaxLatency);
}

bool PermadiceAudioProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const {
    const auto& in = layouts.getMainInputChannelSet();
    return layouts.getMainOutputChannelSet() == juce::AudioChannelSet::stereo()
        && (in == juce::AudioChannelSet::mono() || in == juce::AudioChannelSet::stereo());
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

    // Values are in each parameter's own units (choice index, 0/1 bool, 0..1 float).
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

    triggerManualRoll();
    const juce::ScopedLock lock(slotLock_);
    saveCurrentToSlot(activeSlot_.load());
}

void PermadiceAudioProcessor::saveCurrentToSlot(int slot) {
    if (slot == 0 || slot == 1) {
        slotState_[slot] = apvts.copyState();
        slotState_[slot].setProperty("currentPreset", currentPreset_.load(), nullptr);
        if (const auto draw = currentDraw())
            slotState_[slot].appendChild(drawToTree(*draw), nullptr);
    }
}

void PermadiceAudioProcessor::loadFromSlot(int slot) {
    if ((slot == 0 || slot == 1) && slotState_[slot].isValid()) {
        currentPreset_.store(juce::jlimit(0, kNumPresets - 1,
            (int)slotState_[slot].getProperty("currentPreset", currentPreset_.load())));
        // replaceState notifies the host of each changed value; bracket it so
        // automation in Touch/Latch records the A/B switch as one edit.
        auto tree = slotState_[slot].createCopy();
        const auto draw = tree.getChildWithName("DRAW");
        tree.removeChild(draw, nullptr);
        const auto& parameters = getParameters();
        for (auto* p : parameters) p->beginChangeGesture();
        replaceStateExactly(tree);
        for (auto* p : parameters) p->endChangeGesture();
        if (const auto restored = drawFromTree(draw))
            queueDraw(*restored); // A/B compares draws, not just amounts
    }
}

// replaceState skips a parameter whose rounded value already matches the saved one,
// so a fractional value a host set on an on/off parameter would survive a restore.
// Push every saved value through so the restore is exact.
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
    if (slot == activeSlot_.load()) return;
    saveCurrentToSlot(activeSlot_.load());
    activeSlot_.store(slot);
    loadFromSlot(slot);
}

void PermadiceAudioProcessor::copyActiveSlotToOther() {
    const juce::ScopedLock lock(slotLock_);
    const int active = activeSlot_.load();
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
    for (const auto& m : kMods) {
        if ((mask & m.lockBit) == 0) {
            if (auto* p = apvts.getParameter(m.id)) {
                p->beginChangeGesture();
                p->setValueNotifyingHost(dist(rng));
                p->endChangeGesture();
            }
        }
    }
    triggerManualRoll();
}

void PermadiceAudioProcessor::triggerManualRoll() {
    // processBlock picks this up and calls core_.forceTrigger() on the audio thread.
    // A manual roll also starts a new random sequence for future transport starts.
    seed_.store(freshSeed(), std::memory_order_relaxed);
    pendingManualRoll_.store(true, std::memory_order_relaxed);
    accumTrig_.store(true, std::memory_order_relaxed);
}

std::optional<randomize::DrawState> PermadiceAudioProcessor::currentDraw() const {
    {
        const juce::SpinLock::ScopedLockType lock(pendingDrawLock_);
        if (pendingDraw_) return pendingDraw_;
    }
    const juce::SpinLock::ScopedLockType lock(telemetryLock_);
    if (hasDrawSnapshot_) return drawSnapshot_;
    return {};
}

void PermadiceAudioProcessor::queueDraw(const randomize::DrawState& draw) {
    const juce::SpinLock::ScopedLockType lock(pendingDrawLock_);
    pendingDraw_ = draw;
}

randomize::Telemetry PermadiceAudioProcessor::getTelemetry() const {
    const juce::SpinLock::ScopedLockType lock(telemetryLock_);
    return telemetrySnapshot_;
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
    coreParams_.pitch          = params_[0]->getValue();
    coreParams_.formant        = params_[1]->getValue();
    coreParams_.panorama       = params_[2]->getValue();
    coreParams_.ambience       = params_[3]->getValue();
    coreParams_.timing         = params_[4]->getValue();
    coreParams_.distortion     = params_[5]->getValue();
    coreParams_.volume         = params_[6]->getValue();
    coreParams_.sensitivity    = params_[7]->getValue();
    coreParams_.mix            = params_[8]->getValue();
    coreParams_.smooth         = params_[9]->getValue();
    coreParams_.length         = params_[10]->getValue();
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
    const int numSamples = buffer.getNumSamples();
    if (numSamples <= 0) return;

    // Mono input on a stereo output: JUCE leaves the second channel uninitialised.
    if (getTotalNumInputChannels() == 1 && buffer.getNumChannels() > 1) {
        buffer.copyFrom(1, 0, buffer, 0, 0, numSamples);
    }

    // A restored draw goes in before setParams, which may draw on a switch into MIDI mode.
    {
        const juce::SpinLock::ScopedTryLockType lock(pendingDrawLock_);
        if (lock.isLocked() && pendingDraw_) {
            core_.setDrawState(*pendingDraw_);
            pendingDraw_.reset();
        }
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
    coreParams_.ppqKnown = ppq.has_value();
    coreParams_.ppqPosition = ppq.value_or(0.0);

    // Bypass ramps between wet and dry so it never clicks. The core only takes
    // its own pass-through path once the ramp has fully reached dry.
    wetGain_.setTargetValue(coreParams_.bypass ? 0.0f : 1.0f);
    coreParams_.bypass = coreParams_.bypass && !wetGain_.isSmoothing();
    mixGain_.setTargetValue(coreParams_.mix);
    coreParams_.mix = 1.0f;
    core_.setParams(coreParams_);

    // Transport start: same seed + same start position = same draws, so a bounce
    // renders what playback played.
    if (playing && !wasPlaying_) {
        const auto position = (uint64_t)std::llround(ppq.value_or(0.0) * 960.0); // signed: count-ins differ
        core_.restart(mix64(seed_.load(std::memory_order_relaxed) ^ mix64(position)));
        // Like the core, start from silence rather than the pre-start audio, with the pad
        // switching in once the restarted path is warm.
        dryRing_.clear();
        wetRing_.clear();
        coreLatency_ = 0;
        padNow_ = padPrev_ = kMaxLatency;
        padNext_ = -1;
        padXfade_ = 1.0f;
    }
    wasPlaying_ = playing;

    if (pendingManualRoll_.exchange(false, std::memory_order_relaxed)) {
        core_.forceTrigger();
    }

    const auto& cp = coreParams_;
    const bool anyActive = cp.pitch > 0.0f || cp.formant > 0.0f || cp.panorama > 0.0f || cp.ambience > 0.0f
                        || cp.timing > 0.0f || cp.distortion > 0.0f || cp.volume > 0.0f;
    schedulePad((cp.bypass || !anyActive) ? 0
        : (cp.pitch > 0.0f ? randomize::kPitchLatencySamples : 0)
            + (cp.formant > 0.0f ? randomize::kFormantLatencySamples : 0));

    auto* L = buffer.getWritePointer(0);
    auto* R = buffer.getNumChannels() > 1 ? buffer.getWritePointer(1) : L;

    // In MIDI trigger mode each note-on draws at its own sample position.
    // Notes sharing a position (chords) count as one draw.
    int start = 0;
    if (coreParams_.trigger == randomize::TriggerMode::Midi) {
        int lastNotePos = -1;
        for (const auto meta : midiMessages) {
            if (!meta.getMessage().isNoteOn()) continue;
            const int pos = juce::jlimit(0, numSamples - 1, meta.samplePosition);
            if (pos == lastNotePos) continue;
            processSegment(L, R, start, pos - start);
            core_.onMidiNote();
            start = lastNotePos = pos;
        }
    }
    processSegment(L, R, start, numSamples - start);
}

// The core's wet delay changes when pitch or formant turn on or off. Keep reading the
// old tap until it runs out of old-latency output (padNow_ samples), then switch.
// When the delay grows, both taps show the same input sample at that instant (and the
// new path has filled), so the switch is instant: a crossfade would dip into the cleared
// start of the new stream. When it shrinks, the repeated stretch is crossfaded.
void PermadiceAudioProcessor::schedulePad(int coreLatency) {
    if (coreLatency == coreLatency_) return;
    coreLatency_ = coreLatency;
    if (padNext_ >= 0) padNow_ = padNext_; // an unfinished switch completes now
    padNext_ = kMaxLatency - coreLatency;
    padSwitchAt_ = ringClock_ + padNow_;
    padCrossfade_ = padNext_ > padNow_;
}

void PermadiceAudioProcessor::processSegment(float* L, float* R, int start, int numSamples) {
    if (numSamples > kMaxChunk) {
        processSegment(L, R, start, kMaxChunk);
        processSegment(L, R, start + kMaxChunk, numSamples - kMaxChunk);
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
        dryL[w] = l[i];
        dryR[w] = r[i];
    }

    core_.process(l, r, (std::size_t)numSamples);

    float outPeakL = 0.0f, outPeakR = 0.0f;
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
        auto tap = [t](const float* ring, int delay) { return ring[(size_t)((t - delay) & mask)]; };
        float wl = tap(wetL, padNow_);
        float wr = tap(wetR, padNow_);
        if (padXfade_ < 1.0f) {
            const float k = 0.5f - 0.5f * std::cos(juce::MathConstants<float>::pi * padXfade_);
            const float ol = tap(wetL, padPrev_), orr = tap(wetR, padPrev_);
            wl = ol + k * (wl - ol);
            wr = orr + k * (wr - orr);
            padXfade_ = std::min(1.0f, padXfade_ + 1.0f / 256.0f);
        }
        const float dl = tap(dryL, kMaxLatency);
        const float dr = tap(dryR, kMaxLatency);
        // Coming out of bypass, the effect only reaches this tap at the pad switch; hold
        // the wet fade until then so dry fades into real wet rather than switching to it.
        const bool holdWet = padNext_ >= 0 && wetGain_.getTargetValue() > 0.5f;
        const float g = holdWet ? wetGain_.getCurrentValue() : wetGain_.getNextValue();
        const float m = mixGain_.getNextValue() * g;
        l[i] = dl + m * (wl - dl);
        r[i] = dr + m * (wr - dr);
        outPeakL = std::max(outPeakL, std::fabs(l[i]));
        outPeakR = std::max(outPeakR, std::fabs(r[i]));
    }
    ringClock_ += numSamples;
    publishTelemetry(outPeakL, outPeakR);
}

void PermadiceAudioProcessor::publishTelemetry(float outPeakL, float outPeakR) {
    // Accumulate peak telemetry across audio blocks for the 30 Hz UI scope
    auto telem = core_.getTelemetry();
    telem.outPeakL = outPeakL; // measured after the plugin's own dry/wet and bypass
    telem.outPeakR = outPeakR;
    if (telem.triggerCount != lastSeenTriggerCount_) {
        lastSeenTriggerCount_ = telem.triggerCount;
        accumTrig_.store(true, std::memory_order_relaxed);
    }
    atomicMaxFloat(accumInPeak_,  0.5f * (telem.inPeakL + telem.inPeakR));
    atomicMaxFloat(accumOutPeak_, 0.5f * (outPeakL + outPeakR));
    atomicMaxFloat(accumDetPeak_, telem.detectorNorm);

    const auto draw = core_.getDrawState();
    const juce::SpinLock::ScopedTryLockType lock(telemetryLock_);
    if (lock.isLocked()) {
        telemetrySnapshot_ = telem;
        drawSnapshot_ = draw;
        hasDrawSnapshot_ = true;
    }
}

// Saved layout: the active APVTS tree, carrying the lock mask, active slot, preset and
// seed as properties, a DRAW child with the current draw, and an AB_SLOTS child holding
// both A/B trees (each with its own DRAW).
void PermadiceAudioProcessor::getStateInformation(juce::MemoryBlock& destData) {
    const juce::ScopedLock lock(slotLock_);
    saveCurrentToSlot(activeSlot_.load());
    auto stateCopy = apvts.copyState();
    stateCopy.setProperty("moduleLockMask", (int)getModuleLockMask(), nullptr);
    stateCopy.setProperty("activeSlot", activeSlot_.load(), nullptr);
    stateCopy.setProperty("currentPreset", currentPreset_.load(), nullptr);
    stateCopy.setProperty("seed", juce::String::toHexString((juce::int64)seed_.load()), nullptr);
    if (const auto draw = currentDraw()) stateCopy.appendChild(drawToTree(*draw), nullptr);
    juce::ValueTree slots("AB_SLOTS");
    for (const auto& slot : slotState_) slots.appendChild(slot.createCopy(), nullptr);
    stateCopy.appendChild(slots, nullptr);
    juce::MemoryOutputStream mo(destData, true);
    mo.writeString(stateCopy.toXmlString());
}

void PermadiceAudioProcessor::setStateInformation(const void* data, int sizeInBytes) {
    juce::MemoryInputStream mi(data, (std::size_t)sizeInBytes, false);
    const juce::String xml = mi.readString();
    if (auto e = juce::parseXML(xml)) {
        if (e->hasTagName(apvts.state.getType())) {
            auto vt = juce::ValueTree::fromXml(*e);
            const auto slots = vt.getChildWithName("AB_SLOTS");
            vt.removeChild(slots, nullptr);
            const auto draw = vt.getChildWithName("DRAW");
            vt.removeChild(draw, nullptr);
            // Sessions saved before draw/seed persistence keep the instance's own.
            if (const auto seed = (uint64_t)vt.getProperty("seed", "").toString().getHexValue64(); seed != 0)
                seed_.store(seed);
            const int mask = (int)vt.getProperty("moduleLockMask", 0);
            moduleLockMask_.store((uint8_t)mask, std::memory_order_relaxed);

            const juce::ScopedLock lock(slotLock_);
            activeSlot_.store(juce::jlimit(0, 1, (int)vt.getProperty("activeSlot", 0)));
            currentPreset_.store(juce::jlimit(0, kNumPresets - 1, (int)vt.getProperty("currentPreset", 0)));
            replaceStateExactly(vt);
            // Sessions saved before A/B persistence have no AB_SLOTS: both start as the restored state.
            for (int i = 0; i < 2; ++i) {
                const auto saved = slots.getChild(i);
                slotState_[i] = saved.hasType(apvts.state.getType()) ? saved.createCopy() : apvts.copyState();
            }
            if (const auto restored = drawFromTree(draw)) queueDraw(*restored);
            saveCurrentToSlot(activeSlot_.load());
        }
    }
}

juce::AudioProcessorEditor* PermadiceAudioProcessor::createEditor() {
    return new PermadiceAudioProcessorEditor(*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new PermadiceAudioProcessor(); }
