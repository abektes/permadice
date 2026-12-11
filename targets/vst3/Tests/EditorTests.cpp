/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "PluginEditor.h"

#include <cmath>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

#if JUCE_MAC
#include <CoreFoundation/CoreFoundation.h>
#endif

struct PermadiceEditorTestAccess {
    static void stopClock(PermadiceAudioProcessorEditor& editor) { editor.stopTimer(); }
    static void tick(PermadiceAudioProcessorEditor& editor) { editor.timerCallback(); }
    static float triggerFlash(const PermadiceAudioProcessorEditor& editor) { return editor.triggerFlash_; }
};

namespace {
int checks = 0;

void expect(bool condition, const juce::String& message) {
    if (!condition) throw std::runtime_error(message.toStdString());
    ++checks;
}

void pump(int milliseconds = 45) {
   #if JUCE_MAC
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, (double)milliseconds / 1000.0, false);
   #elif JUCE_MODAL_LOOPS_PERMITTED
    juce::MessageManager::getInstance()->runDispatchLoopUntil(milliseconds);
   #else
    juce::ignoreUnused(milliseconds);
    throw std::runtime_error("Editor tests need a native event pump on this platform");
   #endif
}

juce::Component* find(juce::Component& root, const juce::String& id) {
    if (root.getComponentID() == id) return &root;
    for (auto* child : root.getChildren())
        if (auto* result = find(*child, id)) return result;
    return nullptr;
}

template <typename T>
T& control(juce::Component& root, const juce::String& id) {
    auto* result = dynamic_cast<T*>(find(root, id));
    expect(result != nullptr, "Missing control: " + id);
    return *result;
}

void click(juce::Component& root, const char* id) {
    control<juce::TextButton>(root, id).triggerClick();
    pump(80);
}

void parameter(PermadiceAudioProcessor& processor, const char* id, float value) {
    auto* p = processor.state().getParameter(id);
    expect(p != nullptr, juce::String("Missing parameter: ") + id);
    p->setValueNotifyingHost(value);
    pump();
}

void checkButtonFeedback(juce::TextButton& button) {
    auto fill = [&](bool over, bool down) {
        juce::Image image(juce::Image::ARGB, button.getWidth(), button.getHeight(), true);
        juce::Graphics g(image);
        button.getLookAndFeel().drawButtonBackground(g, button,
            button.findColour(button.getToggleState() ? juce::TextButton::buttonOnColourId
                                                      : juce::TextButton::buttonColourId),
            over, down);
        return image.getPixelAt(button.getWidth() / 2, button.getHeight() / 2);
    };
    const auto normal = fill(false, false);
    const auto hover = fill(true, false);
    const auto pressed = fill(true, true);
    const auto contrast = button.findColour(button.getToggleState()
        ? juce::TextButton::textColourOnId : juce::TextButton::textColourOffId);
    expect(hover != normal, "Missing hover feedback: " + button.getComponentID());
    expect(pressed != hover && pressed != normal, "Missing press feedback: " + button.getComponentID());
    expect(hover == normal.interpolatedWith(contrast, 0.05f),
           "Incorrect hover intensity: " + button.getComponentID());
    expect(pressed == normal.interpolatedWith(contrast, 0.12f),
           "Incorrect press intensity: " + button.getComponentID());
}

void checkPowerIcon(juce::TextButton& button) {
    juce::Image image(juce::Image::ARGB, button.getWidth(), button.getHeight(), true);
    juce::Graphics g(image);
    button.getLookAndFeel().drawButtonText(g, button, false, false);
    const int cy = button.getHeight() / 2;
    expect(image.getPixelAt(19, cy - 8).getAlpha() > 128, "Power icon is missing its vertical bar");
    expect(image.getPixelAt(16, cy - 7).getAlpha() == 0
           && image.getPixelAt(22, cy - 7).getAlpha() == 0,
           "Power icon gap must straddle the bar at 12 o'clock");
    expect(image.getPixelAt(12, cy).getAlpha() > 128
           && image.getPixelAt(26, cy).getAlpha() > 128
           && image.getPixelAt(19, cy + 7).getAlpha() > 128,
           "Power icon ring must continue around both sides and the bottom");
}

void checkSensitivityTooltip(juce::Slider& slider, int mode) {
    const char* names[] = {"Sensitivity", "Sensitivity", "Sensitivity",
                          "Drift rate", "Gate threshold", "Probability"};
    expect(slider.getName() == names[mode], "Sensitivity accessible name does not match its mode");
    const auto tooltip = slider.getTooltip();
    if (mode == 1 || mode == 2) {
        expect(tooltip.containsIgnoreCase("not used"), "Disabled sensitivity tooltip must explain its state");
        expect(tooltip.contains(mode == 1 ? "Sync" : "MIDI"), "Disabled tooltip must name the trigger mode");
    } else {
        expect(tooltip.startsWith(juce::String(names[mode]) + ":"),
               "Sensitivity tooltip does not match its mode");
        expect(tooltip.contains("Shift-drag") && tooltip.contains("Double-click"),
               "Sensitivity tooltip lost its adjustment instructions");
    }
}

void checkTriggerFlashDecay() {
    PermadiceAudioProcessor processor;
    processor.prepareToPlay(48000.0, 512);
    auto editor = std::make_unique<PermadiceAudioProcessorEditor>(processor);
    // Drive exact timer ticks, without sleeps or native-event-loop timing.
    PermadiceEditorTestAccess::stopClock(*editor);
    for (const auto* id : {"roll", "randomize"}) {
        control<juce::TextButton>(*editor, id).onClick();
        expect(PermadiceEditorTestAccess::triggerFlash(*editor) == 1.0f,
               juce::String("Manual action did not light the trigger indicator: ") + id);
        PermadiceEditorTestAccess::tick(*editor);
        expect(std::abs(PermadiceEditorTestAccess::triggerFlash(*editor) - 0.84f) < 0.00001f,
               "Trigger flash skipped decay on the arrival tick");
        PermadiceEditorTestAccess::tick(*editor);
        expect(std::abs(PermadiceEditorTestAccess::triggerFlash(*editor) - 0.84f * 0.84f) < 0.00001f,
               "Trigger flash did not decay once per timer tick");
        for (int tick = 2; tick < 30; ++tick)
            PermadiceEditorTestAccess::tick(*editor);
        expect(PermadiceEditorTestAccess::triggerFlash(*editor) == 0.0f,
               "Trigger flash did not clear below its cutoff");
    }
    processor.triggerManualRoll();
    PermadiceEditorTestAccess::tick(*editor);
    expect(std::abs(PermadiceEditorTestAccess::triggerFlash(*editor) - 0.84f) < 0.00001f,
           "A processor trigger must light and decay the indicator on the same timer tick");
    editor.reset();
    processor.releaseResources();
}

void checkProcessorState() {
    PermadiceAudioProcessor processor;
    processor.prepareToPlay(48000.0, 512);
    auto* pitch = processor.state().getParameter("pitch");
    pitch->setValueNotifyingHost(0.31f);
    processor.setActiveSlot(1);
    pitch->setValueNotifyingHost(0.74f);
    juce::MemoryBlock saved;
    processor.getStateInformation(saved);

    PermadiceAudioProcessor restored;
    restored.setStateInformation(saved.getData(), (int)saved.getSize());
    expect(restored.getActiveSlot() == 1, "Active A/B slot was not restored");
    expect(std::abs(restored.state().getParameter("pitch")->getValue() - 0.74f) < 0.001f,
           "Active slot values were not restored");
    restored.setActiveSlot(0);
    expect(std::abs(restored.state().getParameter("pitch")->getValue() - 0.31f) < 0.001f,
           "Inactive A/B slot was lost on save/restore");

    expect(processor.getBypassParameter() == processor.state().getParameter("bypass"),
           "Bypass is not exposed to the host");
    juce::AudioProcessor::BusesLayout layout;
    layout.outputBuses.add(juce::AudioChannelSet::stereo());
    layout.inputBuses.add(juce::AudioChannelSet::mono());
    expect(processor.isBusesLayoutSupported(layout), "Mono-in/stereo-out rejected");
    layout.inputBuses.getReference(0) = juce::AudioChannelSet::create5point1();
    expect(!processor.isBusesLayoutSupported(layout), "Surround input accepted");

    // Bypass ramps, then settles on the exact dry signal.
    processor.state().getParameter("ambience")->setValueNotifyingHost(1.0f);
    processor.state().getParameter("bypass")->setValueNotifyingHost(1.0f);
    juce::AudioBuffer<float> audio(2, 512);
    juce::MidiBuffer midi;
    for (int block = 0; block < 4; ++block) {
        for (int ch = 0; ch < 2; ++ch)
            for (int i = 0; i < 512; ++i)
                audio.setSample(ch, i, 0.3f * std::sin(0.05f * (float)(block * 512 + i)));
        processor.processBlock(audio, midi);
        // Output is the dry signal, delayed by the reported latency.
        const int latency = processor.getLatencySamples();
        if (block == 3)
            for (int i = 0; i < 512; ++i)
                expect(audio.getSample(0, i) == 0.3f * std::sin(0.05f * (float)(block * 512 + i - latency)),
                       "Bypass did not settle on the delayed dry signal");
    }
}

// ---- processor checks for draw persistence, tails, latency, host sync, repeatability

struct FakePlayHead : juce::AudioPlayHead {
    double ppq = 0.0, bpm = 120.0;
    bool playing = true;
    juce::Optional<PositionInfo> getPosition() const override {
        PositionInfo info;
        info.setBpm(bpm);
        info.setPpqPosition(ppq);
        info.setIsPlaying(playing);
        return info;
    }
};

void prepare(PermadiceAudioProcessor& p, int blockSize = 512) {
    p.setPlayConfigDetails(2, 2, 48000, blockSize);
    p.prepareToPlay(48000, blockSize);
}

void setParam(PermadiceAudioProcessor& p, const char* id, float value) {
    p.state().getParameter(id)->setValueNotifyingHost(value);
}

// Percussive test input: a decaying 173 Hz hit every 0.31 s, deterministic in the sample index.
float hit(int64_t n) {
    const float t = (float)n / 48000.0f;
    const float phase = std::fmod(t, 0.31f);
    return 0.45f * std::exp(-phase * 24.0f) * std::sin(juce::MathConstants<float>::twoPi * 173.0f * t);
}

// Runs `samples` of input through the processor in blocks; returns the left output.
std::vector<float> run(PermadiceAudioProcessor& p, int64_t& clock, int samples, int blockSize,
                       const std::function<float(int64_t)>& input, FakePlayHead* head = nullptr) {
    std::vector<float> out;
    juce::AudioBuffer<float> buffer(2, blockSize);
    juce::MidiBuffer midi;
    for (int done = 0; done < samples; done += blockSize) {
        const int n = std::min(blockSize, samples - done);
        buffer.setSize(2, n, false, false, true);
        for (int i = 0; i < n; ++i)
            for (int ch = 0; ch < 2; ++ch) buffer.setSample(ch, i, input(clock + i));
        p.processBlock(buffer, midi);
        for (int i = 0; i < n; ++i) out.push_back(buffer.getSample(0, i));
        clock += n;
        if (head != nullptr) head->ppq += n * head->bpm / 60.0 / 48000.0;
    }
    return out;
}

void checkExactStateRestore() {
    // pluginval: save, set every parameter to a raw random value, restore, compare.
    // An on/off parameter holding a fractional value must come back exactly too.
    PermadiceAudioProcessor p;
    juce::MemoryBlock saved;
    p.getStateInformation(saved);
    juce::Random random(7);
    for (auto* parameter : p.getParameters()) parameter->setValue(random.nextFloat());
    p.state().getParameter("freeze_draw")->setValue(0.145f);
    p.setStateInformation(saved.getData(), (int)saved.getSize());
    for (auto* parameter : p.getParameters())
        expect(std::abs(parameter->getValue() - parameter->getDefaultValue()) < 1e-6f,
               parameter->getName(64) + " not restored exactly on setStateInformation");
}

void checkTypedValues() {
    PermadiceAudioProcessor p;
    auto* pitch = p.state().getParameter("pitch");
    expect(std::abs(pitch->getValueForText("62") - 0.62f) < 1e-4f, "Typing 62 must set 62%");
    expect(std::abs(pitch->getValueForText("62%") - 0.62f) < 1e-4f, "Typing 62% must set 62%");
    expect(pitch->getValueForText("250") == 1.0f && pitch->getValueForText("-5") == 0.0f,
           "Typed values must clamp to 0..100%");
}

bool sameDraw(const randomize::Telemetry& a, const randomize::Telemetry& b) {
    return std::abs(a.pitchCents - b.pitchCents) < 0.01f && std::abs(a.formantOctaves - b.formantOctaves) < 1e-4f
        && std::abs(a.panOffset - b.panOffset) < 1e-4f && std::abs(a.delayMs - b.delayMs) < 0.01f
        && std::abs(a.volumeDb - b.volumeDb) < 0.01f && std::abs(a.ambWetPct - b.ambWetPct) < 0.01f;
}

void checkDrawPersistence() {
    int64_t clock = 0;
    PermadiceAudioProcessor a;
    prepare(a);
    for (auto id : {"pitch", "formant", "panorama", "time", "volume", "ambience"}) setParam(a, id, 0.7f);
    a.triggerManualRoll();
    run(a, clock, 9600, 512, hit);
    setParam(a, "freeze_draw", 1.0f);
    run(a, clock, 9600, 512, hit);
    const auto kept = a.getTelemetry();
    juce::MemoryBlock saved;
    a.getStateInformation(saved);

    // Hosts restore state before prepareToPlay.
    PermadiceAudioProcessor b;
    b.setStateInformation(saved.getData(), (int)saved.getSize());
    prepare(b);
    run(b, clock, 9600, 512, hit);
    expect(sameDraw(kept, b.getTelemetry()), "Frozen draw was not restored with the project");

    // A/B compares draws: B gets its own draw, switching back restores A's.
    b.setActiveSlot(1);
    setParam(b, "freeze_draw", 0.0f);
    for (auto id : {"pitch", "panorama", "time"}) setParam(b, id, 0.6f);
    b.triggerManualRoll();
    run(b, clock, 4800, 512, hit);
    setParam(b, "freeze_draw", 1.0f);
    run(b, clock, 4800, 512, hit);
    const auto drawB = b.getTelemetry();
    expect(!sameDraw(kept, drawB), "Slot B should hold a different draw");
    b.setActiveSlot(0);
    run(b, clock, 4800, 512, hit);
    expect(sameDraw(kept, b.getTelemetry()), "Switching to A did not restore A's draw");
    b.setActiveSlot(1);
    run(b, clock, 4800, 512, hit);
    expect(sameDraw(drawB, b.getTelemetry()), "Switching to B did not restore B's draw");

    // Sessions saved before draw and seed persistence still load.
    auto tree = juce::ValueTree::fromXml(juce::MemoryInputStream(saved, false).readString());
    tree.removeChild(tree.getChildWithName("DRAW"), nullptr);
    tree.removeChild(tree.getChildWithName("AB_SLOTS"), nullptr);
    tree.removeProperty("seed", nullptr);
    juce::MemoryBlock old;
    juce::MemoryOutputStream(old, false).writeString(tree.toXmlString());
    PermadiceAudioProcessor c;
    c.setStateInformation(old.getData(), (int)old.getSize());
    prepare(c);
    run(c, clock, 4800, 512, hit);
    expect(std::abs(c.state().getParameter("pitch")->getValue() - 0.7f) < 1e-4f, "Older session lost its amounts");

    // Pressing play after a reload keeps a frozen draw...
    PermadiceAudioProcessor d;
    d.setStateInformation(saved.getData(), (int)saved.getSize());
    prepare(d);
    FakePlayHead head;
    d.setPlayHead(&head);
    run(d, clock, 9600, 512, hit, &head);
    expect(sameDraw(kept, d.getTelemetry()), "Pressing play after a reload replaced the frozen draw");

    // ...and a held module's value, even without freeze.
    PermadiceAudioProcessor e;
    prepare(e);
    for (auto id : {"pitch", "panorama", "time"}) setParam(e, id, 0.7f);
    e.triggerManualRoll();
    run(e, clock, 9600, 512, hit);
    e.toggleModuleLock(randomize::kLockPanorama);
    run(e, clock, 9600, 512, hit);
    const float heldPan = e.getTelemetry().panOffset;
    juce::MemoryBlock heldState;
    e.getStateInformation(heldState);
    PermadiceAudioProcessor f;
    f.setStateInformation(heldState.getData(), (int)heldState.getSize());
    prepare(f);
    FakePlayHead head2;
    f.setPlayHead(&head2);
    run(f, clock, 48000, 512, hit, &head2);
    expect(std::abs(f.getTelemetry().panOffset - heldPan) < 1e-4f, "Pressing play after a reload changed a held module");
}

void checkStaleTails() {
    auto silence = [](int64_t) { return 0.0f; };
    auto burst = [](int64_t n) { return 0.8f * std::sin(0.3f * (float)n); };
    auto peak = [](const std::vector<float>& v) {
        float m = 0.0f;
        for (float x : v) m = std::max(m, std::abs(x));
        return m;
    };
    for (const juce::String off : {"bypass", "ambience"}) {
        int64_t clock = 0;
        PermadiceAudioProcessor p;
        prepare(p);
        setParam(p, "ambience", 1.0f);
        setParam(p, "time", 0.8f);
        p.triggerManualRoll();
        run(p, clock, 9600, 512, burst);
        setParam(p, off.toRawUTF8(), off == "bypass" ? 1.0f : 0.0f);
        run(p, clock, 96000, 512, silence);
        setParam(p, off.toRawUTF8(), off == "bypass" ? 0.0f : 1.0f);
        expect(peak(run(p, clock, 24000, 512, silence)) < 1e-6f,
               "Re-enabling after " + off + " replayed a stale tail");
    }
}

void checkNoDropouts() {
    // A steady harmonic tone at 100% wet must not click or dip while a delayed path
    // switches in. Each 64-sample window after the switch is compared with the same setup's
    // steady level (a quiet random draw is not a gap), and the largest sample-to-sample
    // jump with the largest jump the dry tone or the steady wet signal makes on its own
    // (a click is one huge step; the window after the switch still carries the dry tone,
    // which is steeper than a wet draw that darkens it).
    auto tone = [](int64_t n) {
        float x = 0.0f;
        for (int h = 1; h <= 8; ++h) x += std::sin(0.03f * (float)(h * n)) / (float)h;
        return 0.25f * x;
    };
    auto rms = [](const std::vector<float>& v, size_t from, size_t count) {
        double sum = 0.0;
        for (size_t i = from; i < from + count; ++i) sum += (double)v[i] * v[i];
        return (float)std::sqrt(sum / (double)count);
    };
    auto maxStep = [](const std::vector<float>& v, size_t from, size_t to) {
        float m = 0.0f;
        for (size_t i = from + 1; i < to; ++i) m = std::max(m, std::abs(v[i] - v[i - 1]));
        return m;
    };
    struct Step { const char* name; float pitch, formant, pan; const char* id; float off, on; float minLevel; };
    for (const Step& k : {Step{"un-bypass (pitch)", 0.5f, 0.0f, 0.3f, "bypass", 1.0f, 0.0f, 0.5f},
                          Step{"un-bypass (pitch + formant)", 0.5f, 0.5f, 0.3f, "bypass", 1.0f, 0.0f, 0.1f},
                          Step{"pitch on", 0.0f, 0.0f, 0.3f, "pitch", 0.0f, 0.5f, 0.5f},
                          Step{"formant on", 0.5f, 0.0f, 0.3f, "formant", 0.0f, 0.5f, 0.5f},
                          Step{"pitch on from init", 0.0f, 0.0f, 0.0f, "pitch", 0.0f, 0.5f, 0.5f},
                          Step{"formant on from init", 0.0f, 0.0f, 0.0f, "formant", 0.0f, 0.5f, 0.5f},
                          Step{"pitch off", 0.5f, 0.0f, 0.3f, "pitch", 0.5f, 0.0f, 0.5f},
                          Step{"formant off", 0.5f, 0.5f, 0.3f, "formant", 0.5f, 0.0f, 0.5f}}) {
        int64_t clock = 0;
        PermadiceAudioProcessor p;
        prepare(p);
        setParam(p, "pitch", k.pitch);
        setParam(p, "formant", k.formant);
        setParam(p, "panorama", k.pan);
        setParam(p, "freeze_draw", 1.0f);
        setParam(p, k.id, k.off);
        run(p, clock, 24000, 512, tone);
        setParam(p, k.id, k.on);
        const auto out = run(p, clock, 24000, 512, tone);
        // The pitch shifter's two read heads partly cancel on a steady tone, so short windows
        // dip in steady state too: compare the weakest window after the switch with the
        // weakest steady-state window.
        auto weakestWindow = [&](size_t from, size_t to) {
            float w = 1e9f;
            for (size_t i = from; i + 64 <= to; i += 32) w = std::min(w, rms(out, i, 64));
            return w;
        };
        const float after = weakestWindow(0, 4800), steady = weakestWindow(14400, 24000);
        expect(after > k.minLevel * steady, juce::String("Dip after ") + k.name + ": weakest window "
               + juce::String(after, 4) + " vs steady " + juce::String(steady, 4));
        float dryStep = 0.0f;
        for (int64_t n = 1; n < 24000; ++n) dryStep = std::max(dryStep, std::abs(tone(n) - tone(n - 1)));
        const float jump = maxStep(out, 0, 4800), normal = std::max(maxStep(out, 14400, 24000), dryStep);
        expect(jump < 1.5f * normal + 1e-3f, juce::String("Click after ") + k.name + ": step "
               + juce::String(jump, 4) + " vs steady " + juce::String(normal, 4));
    }
}

void checkLatencyAlignment() {
    struct Case { const char* name; float pitch, formant, dist, pan, mix; int expected; };
    for (const Case& k : {
             Case{"dry only",              0.0f,  0.0f,  0.0f, 0.0f, 1.0f, 0},
             Case{"zero-latency modules",  0.0f,  0.0f,  0.0f, 0.4f, 0.5f, 0},
             Case{"distortion, 50% mix",   0.0f,  0.0f,  0.5f, 0.4f, 0.5f, randomize::distortionLatencySamples(48000.0)},
             Case{"pitch, 50% mix",        0.01f, 0.0f,  0.0f, 0.0f, 0.5f, randomize::pitchLatencySamples(48000.0)},
             Case{"formant, 50% mix",      0.0f,  0.01f, 0.0f, 0.0f, 0.5f, randomize::formantLatencySamples(48000.0)},
             Case{"all three, 50% mix",    0.01f, 0.01f, 0.5f, 0.0f, 0.5f,
                  randomize::pitchLatencySamples(48000.0)
                + randomize::formantLatencySamples(48000.0)
                + randomize::distortionLatencySamples(48000.0)}}) {
        int64_t clock = 0;
        PermadiceAudioProcessor p;
        prepare(p);
        expect(p.getLatencySamples() == 0, "Default Init latency must be 0 samples");
        setParam(p, "pitch", k.pitch);
        setParam(p, "formant", k.formant);
        setParam(p, "distortion", k.dist);
        setParam(p, "panorama", k.pan);
        setParam(p, "mix", k.mix);
        expect(p.getLatencySamples() == k.expected,
               juce::String("Unexpected reported latency for ") + k.name + ": got "
               + juce::String(p.getLatencySamples()) + ", expected " + juce::String(k.expected));
        run(p, clock, 9600, 512, [](int64_t) { return 0.0f; });
        const int64_t at = clock;
        const auto out = run(p, clock, 4096, 512, [at](int64_t n) { return n == at ? 1.0f : 0.0f; });
        int peakAt = 0;
        float early = 0.0f;
        for (int i = 0; i < (int)out.size(); ++i) {
            if (std::abs(out[(size_t)i]) > std::abs(out[(size_t)peakAt])) peakAt = i;
            if (i < k.expected - 20) early = std::max(early, std::abs(out[(size_t)i]));
        }
        // A granular pitch shifter's read head drifts by design, so pitch cases get a window.
        expect(std::abs(peakAt - k.expected) <= (k.pitch > 0.0f ? 48 : 0),
               juce::String("Output not aligned to the reported latency: ") + k.name
               + " (peak at " + juce::String(peakAt) + ", expected " + juce::String(k.expected) + ")");
        expect(early < 0.02f, juce::String("Dry and wet arrive apart (flam): ") + k.name);

        // Bypass must preserve reported latency so toggling bypass never triggers a PDC glitch.
        setParam(p, "bypass", 1.0f);
        expect(p.getLatencySamples() == k.expected,
               juce::String("Bypass changed reported latency for ") + k.name);
    }

    // Factory presets report only the latency of active Pitch/Formant/Distortion modules.
    PermadiceAudioProcessor presetProc;
    prepare(presetProc);
    for (int i = 0; i < PermadiceAudioProcessor::kNumPresets; ++i) {
        presetProc.setCurrentProgram(i);
        const auto& pr = PermadiceAudioProcessor::kFactoryPresets[i];
        randomize::Params prP{};
        prP.pitch = pr.pitch;
        prP.formant = pr.formant;
        prP.distortion = pr.distortion;
        const int expected = randomize::activeLatencySamples(prP, 48000.0);
        expect(presetProc.getLatencySamples() == expected,
               juce::String("Preset latency mismatch for ") + pr.name + ": got "
               + juce::String(presetProc.getLatencySamples()) + ", expected " + juce::String(expected));
    }

    // A/B slot switching and project state restore keep reported latency in sync.
    PermadiceAudioProcessor ab;
    prepare(ab);
    expect(ab.getLatencySamples() == 0, "Slot A initial latency must be 0");
    ab.setActiveSlot(1);
    setParam(ab, "pitch", 0.5f);
    setParam(ab, "formant", 0.5f);
    expect(ab.getLatencySamples() == randomize::kPitchLatencySamples + randomize::kFormantLatencySamples,
           "Slot B latency must reflect pitch + formant");
    juce::MemoryBlock saved;
    ab.getStateInformation(saved);
    ab.setActiveSlot(0);
    expect(ab.getLatencySamples() == 0, "Switching back to Slot A must restore 0 latency");

    PermadiceAudioProcessor restored;
    restored.setStateInformation(saved.getData(), (int)saved.getSize());
    expect(restored.getLatencySamples() == randomize::kPitchLatencySamples + randomize::kFormantLatencySamples,
           "Restored state must report latency immediately before prepareToPlay");
    prepare(restored);
    expect(restored.getLatencySamples() == randomize::kPitchLatencySamples + randomize::kFormantLatencySamples,
           "Restored state must preserve latency across prepareToPlay");

    // Off-message-thread automation (VST3 audio thread) updates latency asynchronously on the message thread.
    std::thread([&] {
        restored.state().getParameter("pitch")->setValueNotifyingHost(0.0f);
        restored.state().getParameter("formant")->setValueNotifyingHost(0.0f);
    }).join();
    pump(45);
    expect(restored.getLatencySamples() == 0,
           "Off-message-thread parameter automation did not update reported latency");

    // Raw setValue() without listener notification is also picked up on the next processBlock().
    std::thread([&] {
        restored.state().getParameter("pitch")->setValue(0.5f);
        juce::AudioBuffer<float> b(2, 64);
        b.clear();
        juce::MidiBuffer m;
        restored.processBlock(b, m);
    }).join();
    pump(45);
    expect(restored.getLatencySamples() == randomize::kPitchLatencySamples,
           "processBlock fallback did not update reported latency after raw setValue()");
}

void checkHostSync() {
    // Sync, 1/8 at 120 BPM = one step per 0.5 beat (12000 samples).
    auto draws = [](double startPpq, double jumpTo) {
        int64_t clock = 0;
        PermadiceAudioProcessor p;
        prepare(p);
        setParam(p, "pitch", 0.5f);
        setParam(p, "trigger", 0.2f); // Sync
        setParam(p, "length", 3.0f / 23.0f); // Straight 1/8
        FakePlayHead head;
        head.ppq = startPpq;
        p.setPlayHead(&head);
        const auto before = p.getTelemetry().triggerCount;
        run(p, clock, 512, 512, hit, &head);
        const auto afterStart = p.getTelemetry().triggerCount;
        if (jumpTo >= 0.0) head.ppq = jumpTo;
        run(p, clock, 48000 - 512, 512, hit, &head);
        return std::pair<uint32_t, uint32_t>{afterStart - before, p.getTelemetry().triggerCount - afterStart};
    };
    // From a step boundary: restart draw + step at beat 0, then steps at 0.5, 1.0, 1.5.
    auto [s0, r0] = draws(0.0, -1.0);
    expect(s0 == 2 && r0 == 3, "Sync did not step on the host grid from a boundary: "
           + juce::String(s0) + "+" + juce::String(r0));
    // Mid-step start (beat 0.3): only the restart draw, then steps at 0.5, 1.0, 1.5, 2.0.
    auto [s1, r1] = draws(0.3, -1.0);
    expect(s1 == 1 && r1 == 4, "Sync fired mid-step: " + juce::String(s1) + "+" + juce::String(r1));
    // Jump to beat 10.25 after the first block: no draw for the jump, steps at 10.5 .. 12.0.
    auto [s2, r2] = draws(0.0, 10.25);
    expect(s2 == 2 && r2 == 4, "Sync drew on a transport jump: " + juce::String(s2) + "+" + juce::String(r2));
    // Count-in from beat -0.25: the restart draw, then steps at 0, 0.5, 1.0, 1.5.
    auto [s3, r3] = draws(-0.25, -1.0);
    expect(s3 == 1 && r3 == 4, "Sync missed the downbeat after a count-in: " + juce::String(s3) + "+" + juce::String(r3));
}

void checkRepeatableRenders() {
    // Three instances restored from one project render the same output from a transport start,
    // whatever the block size.
    PermadiceAudioProcessor source;
    for (auto id : {"pitch", "formant", "panorama", "time", "distortion", "ambience"}) setParam(source, id, 0.6f);
    juce::MemoryBlock saved;
    source.getStateInformation(saved);
    std::vector<std::vector<float>> renders;
    for (int blockSize : {64, 512, 1024, 4096, 8192}) {
        PermadiceAudioProcessor p;
        p.setStateInformation(saved.getData(), (int)saved.getSize());
        prepare(p, blockSize);
        FakePlayHead head;
        p.setPlayHead(&head);
        int64_t clock = 0;
        renders.push_back(run(p, clock, 96000, blockSize, hit, &head));
        // Stop, then play again from the same position: playback must match too.
        head.playing = false;
        run(p, clock, 4096, blockSize, hit, &head);
        head.playing = true;
        head.ppq = 0.0;
        int64_t replay = 0;
        expect(run(p, replay, 96000, blockSize, hit, &head) == renders.back(),
               "Replaying from the same position rendered different output");
    }
    auto firstDiff = [&](size_t x, size_t y) {
        for (size_t i = 0; i < renders[x].size(); ++i)
            if (renders[x][i] != renders[y][i]) return juce::String((int)i) + " (" + juce::String(renders[x][i], 7)
                + " vs " + juce::String(renders[y][i], 7) + ")";
        return juce::String("none");
    };
    for (size_t k = 1; k < renders.size(); ++k)
        expect(renders[k] == renders[0], "Render depends on block size, render " + juce::String((int)k)
               + " first differs at " + firstDiff(0, k));
}

void checkHostEdgeCases() {
    // 1. 0-channel and 0-sample probe blocks must never crash.
    {
        PermadiceAudioProcessor p;
        prepare(p);
        setParam(p, "pitch", 0.5f);
        setParam(p, "distortion", 0.6f);
        juce::AudioBuffer<float> zeroCh(0, 64);
        juce::AudioBuffer<float> zeroSmp(2, 0);
        juce::MidiBuffer midi;
        p.processBlock(zeroCh, midi);
        p.processBlock(zeroSmp, midi);
        // Null/empty state restore must not crash.
        p.setStateInformation(nullptr, 0);
    }

    // 2. Mono-in/mono-out AND stereo-in/mono-out must downmix cleanly (never alias R = L or drop R).
    {
        PermadiceAudioProcessor p;
        juce::AudioProcessor::BusesLayout monoLayout;
        monoLayout.inputBuses.add(juce::AudioChannelSet::mono());
        monoLayout.outputBuses.add(juce::AudioChannelSet::mono());
        expect(p.isBusesLayoutSupported(monoLayout), "Mono-in/mono-out rejected");
        p.setPlayConfigDetails(1, 1, 48000, 256);
        p.prepareToPlay(48000, 256);
        setParam(p, "panorama", 1.0f);
        setParam(p, "distortion", 0.5f);
        setParam(p, "ambience", 0.4f);
        juce::AudioBuffer<float> mono(1, 256);
        juce::MidiBuffer midi;
        for (int b = 0; b < 8; ++b) {
            for (int i = 0; i < 256; ++i) mono.setSample(0, i, 0.4f * std::sin(0.08f * (float)(b * 256 + i)));
            p.processBlock(mono, midi);
            for (int i = 0; i < 256; ++i)
                expect(std::isfinite(mono.getSample(0, i)), "Non-finite sample on mono-out bus");
        }

        // Stereo-in / mono-out: feed audio ONLY into R (channel 1) and verify output 0 carries 0.5 * R.
        PermadiceAudioProcessor s2m;
        juce::AudioProcessor::BusesLayout s2mLayout;
        s2mLayout.inputBuses.add(juce::AudioChannelSet::stereo());
        s2mLayout.outputBuses.add(juce::AudioChannelSet::mono());
        expect(s2m.isBusesLayoutSupported(s2mLayout), "Stereo-in/mono-out rejected");
        s2m.setBusesLayout(s2mLayout);
        s2m.prepareToPlay(48000, 256);
        juce::AudioBuffer<float> buf(2, 256);
        buf.clear();
        for (int i = 0; i < 256; ++i) buf.setSample(1, i, 0.8f * std::sin(0.1f * (float)i));
        s2m.processBlock(buf, midi);
        float outPeak = 0.0f;
        for (int i = 0; i < 256; ++i) outPeak = std::max(outPeak, std::abs(buf.getSample(0, i)));
        expect(std::abs(outPeak - 0.4f) < 0.02f,
               "Stereo-in/mono-out dropped R channel: peak=" + juce::String(outPeak, 4));
    }

    // 3. Unsorted / out-of-range MIDI timestamps must stay monotonic and finite.
    {
        PermadiceAudioProcessor p;
        prepare(p);
        setParam(p, "trigger", 2.0f / 5.0f); // MIDI
        setParam(p, "pitch", 0.6f);
        juce::AudioBuffer<float> buf(2, 128);
        for (int ch = 0; ch < 2; ++ch)
            for (int i = 0; i < 128; ++i) buf.setSample(ch, i, 0.3f * std::sin(0.05f * (float)i));
        juce::MidiBuffer midi;
        midi.addEvent(juce::MidiMessage::noteOn(1, 60, (juce::uint8)100), 90);
        midi.addEvent(juce::MidiMessage::noteOn(1, 64, (juce::uint8)100), 20);
        midi.addEvent(juce::MidiMessage::noteOn(1, 67, (juce::uint8)100), 200); // >= numSamples
        p.processBlock(buf, midi);
        for (int ch = 0; ch < 2; ++ch)
            for (int i = 0; i < 128; ++i)
                expect(std::isfinite(buf.getSample(ch, i)), "Non-finite sample on unsorted MIDI");
    }

    // 4. Prime block-size invariance across bypass ramp & state schemaVersion check.
    {
        PermadiceAudioProcessor a, b;
        for (auto* proc : {&a, &b}) {
            prepare(*proc, 512);
            setParam(*proc, "pitch", 0.5f);
            setParam(*proc, "distortion", 0.5f);
            setParam(*proc, "ambience", 0.5f);
        }
        juce::MemoryBlock state;
        a.getStateInformation(state);
        const auto xml = juce::MemoryInputStream(state, false).readString();
        expect(xml.contains("schemaVersion=\"2\""), "State XML missing schemaVersion=2");
        b.setStateInformation(state.getData(), (int)state.getSize());
        prepare(b, 512);

        FakePlayHead ha, hb;
        a.setPlayHead(&ha);
        b.setPlayHead(&hb);
        // Exercise Sync mode across a mid-block bypass ramp split so PPQ advancement is verified too.
        setParam(a, "trigger", 1.0f / 5.0f);
        setParam(b, "trigger", 1.0f / 5.0f);
        int64_t ca = 0, cb = 0;
        const auto rA1 = run(a, ca, 4096, 512, hit, &ha);
        const auto rB1 = run(b, cb, 4096, 37,  hit, &hb);
        setParam(a, "bypass", 1.0f);
        setParam(b, "bypass", 1.0f);
        const auto rA2 = run(a, ca, 4096, 512, hit, &ha);
        const auto rB2 = run(b, cb, 4096, 37,  hit, &hb);
        float maxDiff = 0.0f;
        for (size_t i = 0; i < rA1.size(); ++i) maxDiff = std::max(maxDiff, std::abs(rA1[i] - rB1[i]));
        for (size_t i = 0; i < rA2.size(); ++i) maxDiff = std::max(maxDiff, std::abs(rA2[i] - rB2[i]));
        expect(maxDiff < 1e-5f, "Bypass ramp broke prime block-size invariance: maxDiff=" + juce::String(maxDiff, 7));
    }

    // 5. High sample-rate (192 kHz) latency scaling & live SR switch.
    {
        PermadiceAudioProcessor p;
        p.setPlayConfigDetails(2, 2, 192000, 512);
        p.prepareToPlay(192000, 512);
        setParam(p, "pitch", 0.5f);
        setParam(p, "formant", 0.5f);
        setParam(p, "distortion", 0.5f);
        expect(p.getLatencySamples() == 1024 + 1024 + 3,
               "192 kHz latency scaling mismatch: got " + juce::String(p.getLatencySamples()));
        expect(p.getTailLengthSeconds() >= 3.9, "Tail length too short for max ambience RT60");
    }
}

void checkGeometry(juce::Component& root, juce::Component& editor) {
    std::vector<juce::Component*> interactive;
    for (auto* child : root.getChildren()) {
        if (!child->isVisible()) continue;
        if (dynamic_cast<juce::Slider*>(child) || dynamic_cast<juce::ComboBox*>(child)
            || dynamic_cast<juce::TextButton*>(child)) {
            const auto bounds = editor.getLocalArea(child, child->getLocalBounds());
            expect(editor.getLocalBounds().contains(bounds), "Control outside editor: " + child->getName());
            interactive.push_back(child);
        }
        checkGeometry(*child, editor);
    }
    for (size_t i = 0; i < interactive.size(); ++i)
        for (size_t j = i + 1; j < interactive.size(); ++j)
            expect(!interactive[i]->getBounds().intersects(interactive[j]->getBounds()),
                   "Overlapping controls: " + interactive[i]->getName() + " / " + interactive[j]->getName());
}

void capture(juce::Component& editor, const juce::File& folder,
             const char* name, int width, int height) {
    editor.setSize(width, height);
    pump();
    checkGeometry(editor, editor);
    auto snapshot = editor.createComponentSnapshot(editor.getLocalBounds(), true, 1.0f);
    expect(snapshot.isValid(), "Invalid editor snapshot");
    expect(snapshot.getWidth() == width && snapshot.getHeight() == height, "Incorrect snapshot size");
    juce::TemporaryFile temporary(folder.getChildFile(name));
    auto output = temporary.getFile().createOutputStream();
    expect(output != nullptr, "Cannot open snapshot output");
    juce::PNGImageFormat format;
    expect(format.writeImageToStream(snapshot, *output), "Cannot write snapshot");
    output.reset();
    expect(temporary.overwriteTargetFileWithTemporary(), "Cannot replace snapshot");
}
}

int main(int argc, char** argv) {
    juce::ScopedJuceInitialiser_GUI gui;
    try {
        const auto folder = argc > 1 ? juce::File(juce::String::fromUTF8(argv[1]))
            : juce::File::getCurrentWorkingDirectory().getChildFile("editor-captures");
        expect(folder.createDirectory().wasOk(), "Cannot create capture directory");
        PermadiceAudioProcessor processor;
        processor.prepareToPlay(48000.0, 512);
        std::unique_ptr<juce::AudioProcessorEditor> editor(processor.createEditor());
        expect(editor->getWidth() == 1120 && editor->getHeight() == 720,
               "Incorrect default editor size: " + juce::String(editor->getWidth()) + "x"
                   + juce::String(editor->getHeight()));
        checkPowerIcon(control<juce::TextButton>(*editor, "bypass"));
        expect(control<juce::HyperlinkButton>(*editor, "support").getURL().toString(false)
                   == "https://buymeacoffee.com/abektes",
               "Support link is missing or points elsewhere");
        for (const auto* id : {"roll", "randomize", "freeze_draw", "slot_a", "slot_b"})
            checkButtonFeedback(control<juce::TextButton>(*editor, id));
        checkTriggerFlashDecay();
        checkProcessorState();
        checkTypedValues();
        checkExactStateRestore();
        checkDrawPersistence();
        checkStaleTails();
        checkNoDropouts();
        checkLatencyAlignment();
        checkHostSync();
        checkRepeatableRenders();
        checkHostEdgeCases();

        const char* amounts[] = {"formant", "pitch", "time", "distortion", "panorama", "ambience", "volume"};
        for (const auto* id : amounts) {
            auto& slider = control<juce::Slider>(*editor, id);
            parameter(processor, id, 0.37f);
            expect(std::abs(slider.getValue() - 0.37) < 0.001, juce::String("Host-to-slider attachment: ") + id);
            slider.setValue(0.63, juce::sendNotificationSync);
            expect(std::abs(processor.state().getParameter(id)->getValue() - 0.63f) < 0.001f,
                   juce::String("Slider-to-host attachment: ") + id);
        }
        auto& pitch = control<juce::Slider>(*editor, "pitch");
        const double beforeKey = pitch.getValue();
        expect(pitch.keyPressed(juce::KeyPress(juce::KeyPress::upKey)), "Slider rejected keyboard adjustment");
        expect(pitch.getValue() > beforeKey, "Keyboard did not adjust slider");

        auto& trigger = control<juce::ComboBox>(*editor, "trigger");
        auto& division = control<juce::ComboBox>(*editor, "length");
        auto& sensitivity = control<juce::Slider>(*editor, "sensitivity");
        for (int mode = 0; mode < 6; ++mode) {
            trigger.setSelectedItemIndex(mode, juce::sendNotificationSync);
            pump();
            expect(division.isEnabled() == (mode == 1 || mode == 5), "Incorrect division enabled state");
            expect(sensitivity.isEnabled() == (mode != 1 && mode != 2), "Incorrect sensitivity enabled state");
            checkSensitivityTooltip(sensitivity, mode);
            expect(std::abs(processor.state().getParameter("trigger")->getValue() - (float)mode / 5.0f) < 0.001f,
                   "Trigger selection did not update host parameter");
        }
        expect(division.getItemText(2) == "1/4", "Straight division label changed");
        expect(division.getItemText(8).contains("Triplet"), "Triplet label lost its rhythm type");
        expect(division.getItemText(14).contains("Dotted"), "Dotted label lost its rhythm type");
        expect(division.getItemText(20).contains("Quintuplet"), "Quintuplet label lost its rhythm type");
        for (int mode = 0; mode < 6; ++mode) {
            parameter(processor, "trigger", (float)mode / 5.0f);
            expect(trigger.getSelectedItemIndex() == mode, "Host trigger automation did not reach selector");
            expect(division.isEnabled() == (mode == 1 || mode == 5), "Host automation left division state stale");
            checkSensitivityTooltip(sensitivity, mode);
        }

        click(*editor, "panorama.lock");
        expect(processor.isModuleLocked(randomize::kLockPanorama), "Module lock did not engage");
        checkButtonFeedback(control<juce::TextButton>(*editor, "panorama.lock"));
        const float heldPan = processor.state().getParameter("panorama")->getValue();
        click(*editor, "randomize");
        expect(std::abs(processor.state().getParameter("panorama")->getValue() - heldPan) < 0.001f,
               "Randomize changed a held amount");
        click(*editor, "panorama.lock");
        expect(!processor.isModuleLocked(randomize::kLockPanorama), "Module lock did not release");
        click(*editor, "freeze_draw");
        expect(processor.state().getParameter("freeze_draw")->getValue() > 0.5f, "Freeze button attachment failed");
        checkButtonFeedback(control<juce::TextButton>(*editor, "freeze_draw"));
        parameter(processor, "freeze_draw", 0.0f);
        expect(!control<juce::TextButton>(*editor, "freeze_draw").getToggleState(), "Host freeze automation failed");

        parameter(processor, "pitch", 0.31f);
        click(*editor, "slot_b");
        parameter(processor, "pitch", 0.74f);
        click(*editor, "slot_a");
        expect(std::abs(pitch.getValue() - 0.31) < 0.001, "A/B did not restore A");
        click(*editor, "copy");
        click(*editor, "slot_b");
        expect(std::abs(pitch.getValue() - 0.31) < 0.001, "Copy A to B failed");
        expect(control<juce::TextButton>(*editor, "copy").getTooltip() == "Copy B to A",
               "Copy tooltip did not follow active slot");
        parameter(processor, "bypass", 1.0f);
        expect(control<juce::TextButton>(*editor, "bypass").getButtonText() == "Bypassed",
               "Host bypass automation left power state stale");
        click(*editor, "bypass");
        expect(processor.state().getParameter("bypass")->getValue() < 0.5f, "Power button did not enable effect");
        click(*editor, "slot_a");

        auto& preset = control<juce::ComboBox>(*editor, "preset");
        expect(preset.getNumItems() == PermadiceAudioProcessor::kNumPresets, "Factory presets are missing");
        juce::AudioBuffer<float> presetCheckBuf(2, 256);
        juce::MidiBuffer presetCheckMidi;
        for (int i = 0; i < PermadiceAudioProcessor::kNumPresets; ++i) {
            preset.setSelectedItemIndex(i, juce::sendNotificationSync);
            expect(processor.getCurrentProgram() == i, "Preset selector did not load program");
            expect(preset.getItemText(i) == processor.getProgramName(i), "Preset item text mismatch");
            for (int ch = 0; ch < 2; ++ch)
                for (int s = 0; s < 256; ++s)
                    presetCheckBuf.setSample(ch, s, 0.35f * std::sin(0.05f * (float)s));
            processor.processBlock(presetCheckBuf, presetCheckMidi);
            for (int ch = 0; ch < 2; ++ch)
                for (int s = 0; s < 256; ++s)
                    expect(std::isfinite(presetCheckBuf.getSample(ch, s)),
                           "Non-finite audio in preset: " + processor.getProgramName(i));
        }
        processor.setCurrentProgram(0);
        pump();
        capture(*editor, folder, "empty.png", 1120, 720);
        processor.setCurrentProgram(13);
        pump();
        processor.toggleModuleLock(randomize::kLockPanorama);

        // Feed synthetic percussion offline, never opening an audio device.
        juce::AudioBuffer<float> audio(2, 512);
        juce::MidiBuffer midi;
        int sample = 0;
        for (int frame = 0; frame < 96; ++frame) {
            for (int block = 0; block < 3; ++block) {
                for (int i = 0; i < 512; ++i, ++sample) {
                    const float t = (float)sample / 48000.0f;
                    const float phase = std::fmod(t, 0.31f);
                    const float signal = 0.45f * std::exp(-phase * 24.0f)
                        * std::sin(juce::MathConstants<float>::twoPi * 173.0f * t);
                    audio.setSample(0, i, signal);
                    audio.setSample(1, i, signal * 0.82f);
                }
                processor.processBlock(audio, midi);
                for (int ch = 0; ch < 2; ++ch)
                    for (int i = 0; i < 512; ++i)
                        expect(std::isfinite(audio.getSample(ch, i)), "Non-finite audio during preview");
            }
            pump(34);
        }
        // Synchronous UI actions must neither shift the plot nor consume the next
        // timer frame. Repeated preset/roll actions used to shorten the 3.2 s window.
        const juce::Rectangle<int> plotBounds(54, 472, 736, 136);
        const auto beforeActions = editor->createComponentSnapshot(plotBounds, true, 1.0f);
        processor.consumePeakScopeFrame();
        for (int ch = 0; ch < 2; ++ch)
            for (int i = 0; i < 512; ++i)
                audio.setSample(ch, i, 0.25f);
        processor.processBlock(audio, midi);
        for (int i = 0; i < 12; ++i) {
            control<juce::TextButton>(*editor, "roll").onClick();
            control<juce::TextButton>(*editor, "randomize").onClick();
            preset.setSelectedItemIndex(i % 2 == 0 ? 12 : 13, juce::sendNotificationSync);
        }
        const auto afterActions = editor->createComponentSnapshot(plotBounds, true, 1.0f);
        for (int y = 0; y < beforeActions.getHeight(); ++y)
            for (int x = 0; x < beforeActions.getWidth(); ++x)
                expect(beforeActions.getPixelAt(x, y) == afterActions.getPixelAt(x, y),
                       "UI action advanced the scope outside the 30 Hz timer");
        expect(processor.consumePeakScopeFrame().inEnv > 0.1f,
               "UI label refresh consumed an audio frame before its timer tick");
        if (!processor.isModuleLocked(randomize::kLockPanorama))
            processor.toggleModuleLock(randomize::kLockPanorama);
        capture(*editor, folder, "default.png", 1120, 720);
        capture(*editor, folder, "minimum.png", 840, 540);
        capture(*editor, folder, "large.png", 1680, 1080);
        capture(*editor, folder, "hero-repro.png", 1564, 1006);
        parameter(processor, "freeze_draw", 1.0f);
        parameter(processor, "bypass", 1.0f);
        capture(*editor, folder, "frozen-bypassed.png", 1120, 720);
        editor.reset();
        std::unique_ptr<juce::AudioProcessorEditor> reopened(processor.createEditor());
        expect(reopened->getWidth() == 1120 && reopened->getHeight() == 720, "Editor did not retain its size");
        reopened.reset();
        processor.releaseResources();
        std::cout << "PASS: " << checks << " editor, attachment, workflow, geometry and finite-audio checks.\n"
                  << "Captures: " << folder.getFullPathName() << "\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
}
