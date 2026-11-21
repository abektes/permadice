/* SPDX-License-Identifier: AGPL-3.0-or-later */
// PluginEditor.cpp — Monochrome control deck and live signal display.
#include "PluginEditor.h"

#include <algorithm>
#include <cmath>

namespace {
namespace palette {
const juce::Colour paper{0xfff3f4f3};
const juce::Colour white{0xffffffff};
const juce::Colour ink{0xff191c1a};
const juce::Colour secondary{0xff626963};
const juce::Colour rule{0xffd5d9d5};
const juce::Colour track{0xffc6ccc7};
const juce::Colour display{0xff191c1a};
const juce::Colour displayRule{0xff343b36};
const juce::Colour displayText{0xfff3f5f3};
const juce::Colour displaySecondary{0xffb1bab3};
}

constexpr float kMargin = 30.0f;
constexpr float kHeaderBottom = 68.0f;
constexpr float kUtilityTop = 334.0f;
constexpr float kDisplayTop = 422.0f;
constexpr float kColumnWidth = (1120.0f - 2.0f * kMargin) / 7.0f;

juce::Font uiFont(float height, bool bold = false) {
   #if JUCE_MAC
    return juce::Font(juce::FontOptions("Helvetica Neue", height,
                                       bold ? juce::Font::bold : juce::Font::plain));
   #else
    return juce::Font(juce::FontOptions(height, bold ? juce::Font::bold : juce::Font::plain));
   #endif
}

juce::Font valueFont(float height) {
   #if JUCE_MAC
    return juce::Font(juce::FontOptions("Menlo", height, juce::Font::plain));
   #else
    return juce::Font(juce::FontOptions(juce::Font::getDefaultMonospacedFontName(),
                                       height, juce::Font::plain));
   #endif
}

void drawLock(juce::Graphics& g, juce::Rectangle<float> r, bool locked) {
    const float cx = r.getCentreX();
    const float cy = r.getCentreY();
    juce::Path shackle;
    shackle.addCentredArc(cx + (locked ? 0.0f : 2.0f), cy - 3.0f,
                          3.5f, 4.0f, 0.0f,
                          -juce::MathConstants<float>::halfPi,
                          juce::MathConstants<float>::halfPi, true);
    shackle.lineTo(cx + (locked ? 3.5f : 5.5f), cy);
    g.strokePath(shackle, juce::PathStrokeType(1.4f));
    g.drawRoundedRectangle(cx - 5.5f, cy - 0.5f, 11.0f, 9.0f, 1.7f, 1.4f);
    g.fillEllipse(cx - 0.8f, cy + 3.0f, 1.6f, 1.6f);
}

void drawDice(juce::Graphics& g, juce::Rectangle<float> r) {
    const auto die = r.withSizeKeepingCentre(19.0f, 19.0f);
    g.drawRoundedRectangle(die, 3.0f, 1.5f);
    for (auto p : {juce::Point<float>{-4.5f, -4.5f}, {4.5f, -4.5f},
                   {0.0f, 0.0f}, {-4.5f, 4.5f}, {4.5f, 4.5f}}) {
        const auto c = die.getCentre() + p;
        g.fillEllipse(c.x - 1.1f, c.y - 1.1f, 2.2f, 2.2f);
    }
}

void drawCoffeeCup(juce::Graphics& g, juce::Rectangle<float> r) {
    const auto c = r.getCentre();
    juce::Path cup;
    cup.startNewSubPath(c.x - 6.0f, c.y - 2.0f);
    cup.lineTo(c.x - 5.0f, c.y + 5.0f);
    cup.lineTo(c.x + 3.0f, c.y + 5.0f);
    cup.lineTo(c.x + 4.0f, c.y - 2.0f);
    cup.closeSubPath();
    cup.addCentredArc(c.x + 4.5f, c.y + 1.0f, 2.5f, 2.5f, 0.0f,
                      0.0f, juce::MathConstants<float>::pi, true);
    for (float dx : {-3.0f, 1.0f}) {
        cup.startNewSubPath(c.x + dx, c.y - 8.0f);
        cup.quadraticTo(c.x + dx + 1.5f, c.y - 6.5f, c.x + dx, c.y - 4.5f);
    }
    g.strokePath(cup, juce::PathStrokeType(1.3f, juce::PathStrokeType::curved,
                                           juce::PathStrokeType::rounded));
}

void setupLabel(juce::Label& label, const juce::String& text) {
    label.setText(text, juce::dontSendNotification);
    label.setFont(uiFont(13.5f));
    label.setColour(juce::Label::textColourId, palette::secondary);
    label.setJustificationType(juce::Justification::centredLeft);
    label.setBorderSize({});
    label.setInterceptsMouseClicks(false, false);
}

void styleDisplayButton(juce::TextButton& button, bool primary = false) {
    button.getProperties().set("darkSurface", true);
    button.setColour(juce::TextButton::buttonColourId,
                     primary ? palette::displayText : palette::display);
    button.setColour(juce::TextButton::buttonOnColourId, palette::displayText);
    button.setColour(juce::TextButton::textColourOffId,
                     primary ? palette::ink : palette::displayText);
    button.setColour(juce::TextButton::textColourOnId, palette::ink);
}
}

PermadiceLookAndFeel::PermadiceLookAndFeel() {
   #if JUCE_MAC
    setDefaultSansSerifTypefaceName("Helvetica Neue");
   #endif
    setColour(juce::ComboBox::backgroundColourId, palette::paper);
    setColour(juce::ComboBox::textColourId, palette::ink);
    setColour(juce::ComboBox::outlineColourId, palette::rule);
    setColour(juce::PopupMenu::backgroundColourId, palette::white);
    setColour(juce::PopupMenu::textColourId, palette::ink);
    setColour(juce::PopupMenu::highlightedBackgroundColourId, palette::ink);
    setColour(juce::PopupMenu::highlightedTextColourId, palette::white);
    setColour(juce::TextButton::buttonColourId, palette::paper);
    setColour(juce::TextButton::buttonOnColourId, palette::ink);
    setColour(juce::TextButton::textColourOffId, palette::ink);
    setColour(juce::TextButton::textColourOnId, palette::white);
    setColour(juce::TooltipWindow::backgroundColourId, palette::ink);
    setColour(juce::TooltipWindow::textColourId, palette::white);
    setColour(juce::TooltipWindow::outlineColourId, palette::displayRule);
}

void PermadiceLookAndFeel::drawRotarySlider(juce::Graphics& g,
                                            int x, int y, int width, int height,
                                            float position, float start, float end,
                                            juce::Slider& slider) {
    const auto bounds = juce::Rectangle<float>((float)x, (float)y,
                                              (float)width, (float)height);
    const auto centre = bounds.getCentre();
    const bool compact = (bool)slider.getProperties().getWithDefault("compact", false);
    const float radius = juce::jmin(bounds.getWidth(), bounds.getHeight()) * 0.5f - 7.0f;
    const float angle = start + position * (end - start);
    const auto stroke = juce::PathStrokeType(compact ? 2.0f : 3.0f,
                                             juce::PathStrokeType::curved,
                                             juce::PathStrokeType::rounded);
    juce::Path track;
    track.addCentredArc(centre.x, centre.y, radius, radius, 0.0f, start, end, true);
    g.setColour(palette::track);
    g.strokePath(track, stroke);
    if (position > 0.001f) {
        juce::Path amount;
        amount.addCentredArc(centre.x, centre.y, radius, radius, 0.0f, start, angle, true);
        g.setColour(palette::ink);
        g.strokePath(amount, stroke);
    }

    if (!compact && (bool)slider.getProperties().getWithDefault("modActive", false)) {
        const float magnitude = juce::jlimit(0.0f, position,
            (float)slider.getProperties().getWithDefault("modNorm", 0.0f));
        const float liveAngle = start + magnitude * (end - start);
        juce::Path live;
        live.addCentredArc(centre.x, centre.y, radius - 7.0f, radius - 7.0f,
                           0.0f, start, liveAngle, true);
        g.setColour(palette::secondary);
        g.strokePath(live, juce::PathStrokeType(1.4f));
        const auto dot = centre.getPointOnCircumference(radius - 7.0f, liveAngle);
        g.fillEllipse(dot.x - 2.0f, dot.y - 2.0f, 4.0f, 4.0f);
    }

    g.setColour(palette::ink);
    const auto tip = centre.getPointOnCircumference(radius - 6.0f, angle);
    const auto tail = centre.getPointOnCircumference(radius - (compact ? 12.0f : 17.0f), angle);
    g.drawLine({tail, tip}, compact ? 1.5f : 1.8f);

    if (!compact) {
        g.setFont(valueFont(23.0f));
        const auto textBounds = bounds.withSizeKeepingCentre(bounds.getWidth(), 32.0f);
        g.drawText(juce::String((int)std::round(position * 100.0f)),
                   textBounds.translated(-5.0f, 0.0f), juce::Justification::centred, false);
        g.setFont(uiFont(11.0f));
        g.drawText("%", (int)centre.x + 20, (int)centre.y - 5, 16, 16,
                   juce::Justification::centredLeft, false);
    }
    if (slider.hasKeyboardFocus(false)) {
        g.setColour(palette::secondary);
        g.drawRoundedRectangle(bounds.reduced(1.5f), 4.0f, 1.2f);
    }
}

void PermadiceLookAndFeel::drawComboBox(juce::Graphics& g, int width, int height,
                                        bool isButtonDown, int, int, int, int,
                                        juce::ComboBox& box) {
    const auto bounds = juce::Rectangle<float>(0.5f, 0.5f,
                                               (float)width - 1.0f, (float)height - 1.0f);
    g.setColour(isButtonDown ? palette::rule : box.findColour(juce::ComboBox::backgroundColourId));
    g.fillRoundedRectangle(bounds, 3.0f);
    g.setColour(box.hasKeyboardFocus(true) ? palette::ink
                                          : box.findColour(juce::ComboBox::outlineColourId));
    g.drawRoundedRectangle(bounds, 3.0f, box.hasKeyboardFocus(true) ? 1.5f : 1.0f);
    const float cx = (float)width - 15.0f;
    const float cy = (float)height * 0.5f;
    juce::Path arrow;
    arrow.startNewSubPath(cx - 3.5f, cy - 1.5f);
    arrow.lineTo(cx, cy + 2.0f);
    arrow.lineTo(cx + 3.5f, cy - 1.5f);
    g.setColour(palette::secondary);
    g.strokePath(arrow, juce::PathStrokeType(1.3f));
}

juce::Font PermadiceLookAndFeel::getComboBoxFont(juce::ComboBox&) {
    return uiFont(14.0f);
}

juce::Font PermadiceLookAndFeel::getPopupMenuFont() {
    return uiFont(14.0f);
}

void PermadiceLookAndFeel::positionComboBoxText(juce::ComboBox& box, juce::Label& label) {
    label.setBounds(10, 1, juce::jmax(0, box.getWidth() - 34), box.getHeight() - 2);
    label.setFont(getComboBoxFont(box));
    label.setMinimumHorizontalScale(0.9f);
}

void PermadiceLookAndFeel::drawButtonBackground(juce::Graphics& g, juce::Button& button,
                                                const juce::Colour& backgroundColour,
                                                bool over, bool down) {
    const bool dark = (bool)button.getProperties().getWithDefault("darkSurface", false);
    const bool icon = (bool)button.getProperties().getWithDefault("moduleLock", false);
    const auto bounds = button.getLocalBounds().toFloat().reduced(0.5f);
    auto fill = button.getToggleState()
        ? button.findColour(juce::TextButton::buttonOnColourId) : backgroundColour;
    if (over || down) {
        const auto contrast = button.findColour(button.getToggleState()
            ? juce::TextButton::textColourOnId : juce::TextButton::textColourOffId);
        fill = fill.interpolatedWith(contrast, down ? 0.12f : 0.05f);
    }
    if (!icon || button.getToggleState() || over || button.hasKeyboardFocus(true)) {
        g.setColour(fill);
        g.fillRoundedRectangle(bounds, 3.0f);
    }
    if (!icon || over || button.hasKeyboardFocus(true)) {
        g.setColour(button.hasKeyboardFocus(true)
            ? (dark ? palette::displayText : palette::ink)
            : (dark ? palette::displaySecondary : palette::rule));
        g.drawRoundedRectangle(bounds, 3.0f, button.hasKeyboardFocus(true) ? 1.5f : 1.0f);
    }
}

void PermadiceLookAndFeel::drawButtonText(juce::Graphics& g, juce::TextButton& button,
                                          bool, bool) {
    const auto text = button.getButtonText();
    g.setColour(button.findColour(button.getToggleState()
        ? juce::TextButton::textColourOnId : juce::TextButton::textColourOffId)
        .withMultipliedAlpha(button.isEnabled() ? 1.0f : 0.45f));
    const auto bounds = button.getLocalBounds().toFloat();
    if ((bool)button.getProperties().getWithDefault("moduleLock", false)) {
        drawLock(g, bounds, button.getToggleState());
        return;
    }
    if (text == "<" || text == ">") {
        const auto c = bounds.getCentre();
        const float d = text == "<" ? -1.0f : 1.0f;
        juce::Path chevron;
        chevron.startNewSubPath(c.x - d * 2.5f, c.y - 4.0f);
        chevron.lineTo(c.x + d * 2.0f, c.y);
        chevron.lineTo(c.x - d * 2.5f, c.y + 4.0f);
        g.strokePath(chevron, juce::PathStrokeType(1.5f));
        return;
    }
    auto textBounds = bounds.reduced(8.0f, 1.0f);
    if ((bool)button.getProperties().getWithDefault("dice", false)) {
        drawDice(g, {bounds.getCentreX() - 36.0f, bounds.getCentreY() - 10.0f, 20.0f, 20.0f});
        textBounds = bounds.withTrimmedLeft(30.0f);
    } else if ((bool)button.getProperties().getWithDefault("freeze", false)) {
        drawLock(g, {12.0f, bounds.getCentreY() - 10.0f, 20.0f, 20.0f}, true);
        textBounds = bounds.withTrimmedLeft(25.0f);
    } else if ((bool)button.getProperties().getWithDefault("power", false)) {
        const float cx = 19.0f;
        const float cy = bounds.getCentreY();
        juce::Path power;
        power.addCentredArc(cx, cy, 7.0f, 7.0f, 0.0f, 0.65f,
                            juce::MathConstants<float>::twoPi - 0.65f, true);
        g.strokePath(power, juce::PathStrokeType(1.6f));
        g.drawLine(cx, cy - 9.0f, cx, cy - 1.5f, 1.6f);
        textBounds = bounds.withTrimmedLeft(32.0f);
    }
    g.setFont(uiFont((bool)button.getProperties().getWithDefault("dice", false) ? 17.0f : 13.5f,
                     (bool)button.getProperties().getWithDefault("dice", false)));
    g.drawFittedText(text, textBounds.toNearestInt(), juce::Justification::centred, 1, 0.9f);
}

PermadiceAudioProcessorEditor::RotaryKnob::RotaryKnob(
    juce::AudioProcessorValueTreeState& state, const char* paramId,
    const char* title, uint8_t moduleLockBit)
    : slider(juce::Slider::RotaryHorizontalVerticalDrag, juce::Slider::NoTextBox),
      lockBit(moduleLockBit) {
    slider.setComponentID(paramId);
    slider.setName(title);
    slider.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f,
                               juce::MathConstants<float>::pi * 2.75f, true);
    slider.setMouseDragSensitivity(180);
    slider.setVelocityModeParameters(0.2, 1, 0.0, true, juce::ModifierKeys::shiftModifier);
    slider.setWantsKeyboardFocus(true);
    slider.setTooltip(juce::String(title) + ": drag to adjust. Shift-drag for fine control. Double-click to reset.");
    setupLabel(caption, title);
    caption.setFont(uiFont(15.0f, true));
    caption.setColour(juce::Label::textColourId, palette::ink);
    setupLabel(liveBadge, "--");
    liveBadge.setJustificationType(juce::Justification::centred);
    liveBadge.setFont(valueFont(13.5f));
    lockPin.setComponentID(juce::String(paramId) + ".lock");
    lockPin.setName(juce::String("Hold ") + title);
    lockPin.getProperties().set("moduleLock", true);
    lockPin.setTooltip(juce::String("Hold the current ") + title + " draw and exclude its amount from randomization.");
    attachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(state, paramId, slider);
    if (const auto* parameter = state.getParameter(paramId))
        slider.setDoubleClickReturnValue(true, parameter->convertFrom0to1(parameter->getDefaultValue()));
}

PermadiceAudioProcessorEditor::SupportLink::SupportLink()
    : juce::HyperlinkButton("Buy me a coffee", juce::URL("https://buymeacoffee.com/abektes")) {
    setComponentID("support");
    setTooltip("Support Permadice: opens buymeacoffee.com/abektes in your browser.");
    setWantsKeyboardFocus(true);
}

void PermadiceAudioProcessorEditor::SupportLink::paintButton(juce::Graphics& g, bool over, bool down) {
    const auto bounds = getLocalBounds().toFloat();
    if (hasKeyboardFocus(true)) {
        g.setColour(palette::displayText);
        g.drawRoundedRectangle(bounds.reduced(0.75f), 3.0f, 1.5f);
    }
    g.setColour(down ? palette::displaySecondary : over ? palette::displayText : palette::displaySecondary);
    const auto font = uiFont(13.5f);
    const float textWidth = juce::GlyphArrangement::getStringWidth(font, getButtonText());
    const float left = bounds.getCentreX() - (textWidth + 26.0f) * 0.5f;
    drawCoffeeCup(g, {left, bounds.getY(), 18.0f, bounds.getHeight()});
    const juce::Rectangle<float> textBounds(left + 26.0f, bounds.getY(), textWidth + 2.0f, bounds.getHeight());
    g.setFont(font);
    g.drawText(getButtonText(), textBounds, juce::Justification::centredLeft, false);
    if (over) {
        const float baseline = bounds.getCentreY() + font.getAscent() * 0.5f + 2.0f;
        g.drawHorizontalLine((int)baseline, textBounds.getX(), textBounds.getX() + textWidth);
    }
}

PermadiceAudioProcessorEditor::PermadiceAudioProcessorEditor(PermadiceAudioProcessor& p)
    : AudioProcessorEditor(&p), proc_(p),
      formantKnob_(p.state(), "formant", "Formant", randomize::kLockFormant),
      pitchKnob_(p.state(), "pitch", "Pitch", randomize::kLockPitch),
      timeKnob_(p.state(), "time", "Time", randomize::kLockTiming),
      distortKnob_(p.state(), "distortion", "Distortion", randomize::kLockDistortion),
      panKnob_(p.state(), "panorama", "Pan", randomize::kLockPanorama),
      ambienceKnob_(p.state(), "ambience", "Ambience", randomize::kLockAmbience),
      volumeKnob_(p.state(), "volume", "Volume", randomize::kLockVolume),
      sensitivityKnob_(p.state(), "sensitivity", "Sensitivity"),
      smoothKnob_(p.state(), "smooth", "Smoothing"),
      mixKnob_(p.state(), "mix", "Dry/wet") {
    const int initialWidth = proc_.getUiWidth();
    const int initialHeight = proc_.getUiHeight();
    setLookAndFeel(&lnf_);
    setOpaque(true);
    addAndMakeVisible(canvas_);
    canvas_.setOpaque(true);
    canvas_.setBounds(0, 0, kBaseWidth, kBaseHeight);

    RotaryKnob* allKnobs[] = {&formantKnob_, &pitchKnob_, &timeKnob_, &distortKnob_,
        &panKnob_, &ambienceKnob_, &volumeKnob_, &sensitivityKnob_, &smoothKnob_, &mixKnob_};
    for (auto* knob : allKnobs) {
        canvas_.addAndMakeVisible(knob->slider);
        canvas_.addAndMakeVisible(knob->caption);
        canvas_.addAndMakeVisible(knob->liveBadge);
        if (knob->lockBit != 0) {
            const auto bit = knob->lockBit;
            knob->lockPin.onClick = [this, bit] {
                proc_.toggleModuleLock(bit);
                updateModuleLockButtons();
            };
            canvas_.addAndMakeVisible(knob->lockPin);
        } else {
            knob->slider.getProperties().set("compact", true);
            knob->caption.setFont(uiFont(13.5f));
            knob->caption.setColour(juce::Label::textColourId, palette::secondary);
            knob->liveBadge.setJustificationType(juce::Justification::centredLeft);
        }
    }

    juce::String lastCategory;
    for (int i = 0; i < PermadiceAudioProcessor::kNumPresets; ++i) {
        const auto name = proc_.getProgramName(i);
        const auto category = name.contains(":") ? name.upToFirstOccurrenceOf(":", false, false) : juce::String();
        if (i > 0 && category != lastCategory)
            presetBox_.addSeparator();
        lastCategory = category;
        presetBox_.addItem(name, i + 1);
    }
    presetBox_.setComponentID("preset");
    presetBox_.setName("Preset");
    presetBox_.setTooltip("Factory preset. Use the arrows to browse.");
    presetBox_.setSelectedId(proc_.getCurrentProgram() + 1, juce::dontSendNotification);
    presetBox_.onChange = [this] {
        const int index = presetBox_.getSelectedId() - 1;
        if (index >= 0 && index < PermadiceAudioProcessor::kNumPresets) {
            proc_.setCurrentProgram(index);
            updateSyncVisibility();
            updateModuleLockButtons();
            updateTelemetryLabels();
        }
    };
    presetPrevBtn_.onClick = [this] { stepComboBox(presetBox_, -1); };
    presetNextBtn_.onClick = [this] { stepComboBox(presetBox_, 1); };
    presetPrevBtn_.setName("Previous preset");
    presetNextBtn_.setName("Next preset");
    presetPrevBtn_.setTooltip("Previous preset");
    presetNextBtn_.setTooltip("Next preset");

    setupLabel(triggerLabel_, "Trigger");
    triggerBox_.setComponentID("trigger");
    triggerBox_.setName("Trigger mode");
    triggerBox_.setTooltip("What creates a new random draw: audio, clock, MIDI, or continuous drift.");
    const char* triggerNames[] = {"Transient", "Sync", "MIDI", "Drift LFO", "Phrase gate", "Prob. sync"};
    for (int i = 0; i < randomize::kNumTriggerModes; ++i)
        triggerBox_.addItem(triggerNames[i], i + 1);
    triggerAttachment_ = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment>(
        proc_.state(), "trigger", triggerBox_);
    triggerBox_.onChange = [this] { updateSyncVisibility(); };

    setupLabel(lengthLabel_, "Division");
    lengthBox_.setComponentID("length");
    lengthBox_.setName("Clock division");
    for (int i = 0; i < randomize::kNumLengthDivisions; ++i)
        lengthBox_.addItem(randomize::kLengthDivisionNames[i], i + 1);
    lengthAttachment_ = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment>(
        proc_.state(), "length", lengthBox_);

    setupLabel(pitchQuantLabel_, "Pitch scale");
    pitchQuantBox_.setComponentID("pitch_quant");
    pitchQuantBox_.setName("Pitch scale");
    pitchQuantBox_.setTooltip("Constrain random pitch offsets to a musical scale.");
    const char* pitchNames[] = {"Free", "Semitones", "Fifths & octaves", "Pentatonic", "Minor"};
    for (int i = 0; i < randomize::kNumPitchQuantModes; ++i)
        pitchQuantBox_.addItem(pitchNames[i], i + 1);
    pitchQuantAttachment_ = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment>(
        proc_.state(), "pitch_quant", pitchQuantBox_);

    chaosKnobsBtn_.setComponentID("randomize");
    chaosKnobsBtn_.setTooltip("Choose new effect amounts and roll a new draw. Held modules stay unchanged.");
    chaosKnobsBtn_.onClick = [this] {
        proc_.randomizeUnlockedKnobs();
        triggerFlash_ = 1.0f;
        updateTelemetryLabels();
    };
    rollBtn_.setComponentID("roll");
    rollBtn_.getProperties().set("dice", true);
    rollBtn_.setTooltip("Roll a new draw within the current amounts. Held modules stay unchanged.");
    rollBtn_.onClick = [this] {
        proc_.triggerManualRoll();
        triggerFlash_ = 1.0f;
        updateTelemetryLabels();
    };
    lockBtn_.setComponentID("freeze_draw");
    lockBtn_.getProperties().set("freeze", true);
    lockBtn_.setClickingTogglesState(true);
    lockBtn_.setTooltip("Freeze automatic draws. You can still choose a new draw with Roll.");
    lockAttachment_ = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment>(
        proc_.state(), "freeze_draw", lockBtn_);
    styleDisplayButton(chaosKnobsBtn_);
    styleDisplayButton(lockBtn_);
    styleDisplayButton(rollBtn_, true);

    slotABtn_.setComponentID("slot_a");
    slotBBtn_.setComponentID("slot_b");
    copyBtn_.setComponentID("copy");
    slotABtn_.setTooltip("Compare state A");
    slotBBtn_.setTooltip("Compare state B");
    slotABtn_.onClick = [this] { proc_.setActiveSlot(0); updateSlotButtons(); updateSyncVisibility(); };
    slotBBtn_.onClick = [this] { proc_.setActiveSlot(1); updateSlotButtons(); updateSyncVisibility(); };
    copyBtn_.onClick = [this] { proc_.copyActiveSlotToOther(); };

    powerBtn_.setComponentID("bypass");
    powerBtn_.getProperties().set("power", true);
    powerBtn_.setClickingTogglesState(true);
    powerBtn_.setColour(juce::TextButton::buttonOnColourId, palette::paper);
    powerBtn_.setColour(juce::TextButton::textColourOnId, palette::ink);
    powerBtn_.setTooltip("Enable or bypass the effect.");
    const auto* bypass = proc_.state().getParameter("bypass");
    const bool isOn = bypass == nullptr || bypass->getValue() < 0.5f;
    powerBtn_.setToggleState(isOn, juce::dontSendNotification);
    powerBtn_.setButtonText(isOn ? "Active" : "Bypassed");
    powerBtn_.onClick = [this] {
        if (auto* parameter = proc_.state().getParameter("bypass")) {
            const bool on = powerBtn_.getToggleState();
            parameter->beginChangeGesture();
            parameter->setValueNotifyingHost(on ? 0.0f : 1.0f);
            parameter->endChangeGesture();
            powerBtn_.setButtonText(on ? "Active" : "Bypassed");
        }
    };

    juce::Component* controls[] = {&presetBox_,
        &presetPrevBtn_, &presetNextBtn_, &triggerLabel_, &triggerBox_, &lengthLabel_, &lengthBox_,
        &pitchQuantLabel_, &pitchQuantBox_, &chaosKnobsBtn_, &rollBtn_, &lockBtn_,
        &slotABtn_, &slotBBtn_, &copyBtn_, &powerBtn_, &supportLink_};
    for (auto* component : controls)
        canvas_.addAndMakeVisible(component);

    int focusOrder = 1;
    juce::Component* leadingControls[] = {&presetPrevBtn_, &presetBox_, &presetNextBtn_,
        &slotABtn_, &slotBBtn_, &copyBtn_, &powerBtn_};
    for (auto* component : leadingControls)
        component->setExplicitFocusOrder(focusOrder++);
    for (auto* knob : allKnobs) {
        if (knob->lockBit == 0) continue;
        knob->slider.setExplicitFocusOrder(focusOrder++);
        knob->lockPin.setExplicitFocusOrder(focusOrder++);
    }
    juce::Component* trailingControls[] = {&triggerBox_, &lengthBox_, &pitchQuantBox_,
        &sensitivityKnob_.slider, &smoothKnob_.slider, &mixKnob_.slider,
        &lockBtn_, &chaosKnobsBtn_, &rollBtn_, &supportLink_};
    for (auto* component : trailingControls)
        component->setExplicitFocusOrder(focusOrder++);

    layoutCanvas();
    updateSlotButtons();
    updateModuleLockButtons();
    updateSyncVisibility();
    updateTelemetryLabels();
    setResizable(true, true);
    setResizeLimits(840, 540, 1960, 1260);
    if (auto* constrainer = getConstrainer())
        constrainer->setFixedAspectRatio((double)kBaseWidth / (double)kBaseHeight);
    setSize(initialWidth, initialHeight);
    startTimerHz(30);
}

PermadiceAudioProcessorEditor::~PermadiceAudioProcessorEditor() {
    stopTimer();
    setLookAndFeel(nullptr);
}

void PermadiceAudioProcessorEditor::stepComboBox(juce::ComboBox& box, int delta) {
    const int count = box.getNumItems();
    if (count == 0) return;
    box.setSelectedItemIndex((juce::jmax(0, box.getSelectedItemIndex()) + delta + count) % count,
                             juce::sendNotificationSync);
}

void PermadiceAudioProcessorEditor::updateSlotButtons() {
    const bool a = proc_.getActiveSlot() == 0;
    slotABtn_.setToggleState(a, juce::dontSendNotification);
    slotBBtn_.setToggleState(!a, juce::dontSendNotification);
    copyBtn_.setTooltip(a ? "Copy A to B" : "Copy B to A");
}

void PermadiceAudioProcessorEditor::updateModuleLockButtons() {
    for (auto* knob : {&formantKnob_, &pitchKnob_, &timeKnob_, &distortKnob_,
                       &panKnob_, &ambienceKnob_, &volumeKnob_}) {
        const bool held = proc_.isModuleLocked(knob->lockBit);
        knob->lockPin.setToggleState(held, juce::dontSendNotification);
        knob->lockPin.setName((held ? "Release " : "Hold ") + knob->slider.getName());
    }
}

void PermadiceAudioProcessorEditor::updateSyncVisibility() {
    const int mode = triggerBox_.getSelectedItemIndex();
    const bool sync = mode == 1 || mode == 5;
    const bool sensitivity = mode == 0 || mode == 3 || mode == 4 || mode == 5;
    lengthBox_.setEnabled(sync);
    lengthBox_.setAlpha(sync ? 1.0f : 0.5f);
    lengthBox_.setTooltip(sync ? "Clock division for synchronized draws."
                               : "Available in Sync and Prob. sync trigger modes.");
    sensitivityKnob_.slider.setEnabled(sensitivity);
    sensitivityKnob_.slider.setAlpha(sensitivity ? 1.0f : 0.45f);
    sensitivityKnob_.caption.setText(mode == 3 ? "Drift rate" : mode == 5 ? "Probability"
        : mode == 4 ? "Gate threshold" : "Sensitivity", juce::dontSendNotification);
    sensitivityKnob_.slider.setName(sensitivityKnob_.caption.getText());
    sensitivityKnob_.slider.setTooltip(sensitivity
        ? sensitivityKnob_.caption.getText()
            + ": drag to adjust. Shift-drag for fine control. Double-click to reset."
        : "Sensitivity is not used in " + triggerBox_.getText() + " trigger mode.");
    sensitivityKnob_.liveBadge.setAlpha(sensitivity ? 1.0f : 0.5f);
}

void PermadiceAudioProcessorEditor::advanceScopeHistory() {
    // Only the 30 Hz timer advances time. UI actions may refresh labels at any rate.
    const auto frame = proc_.consumePeakScopeFrame();
    for (int i = 0; i < kScopePoints - 1; ++i)
        scopeHistory_[(size_t)i] = scopeHistory_[(size_t)i + 1];
    scopeHistory_.back() = frame;
    if (frame.trig || telem_.triggerCount != prevTriggerCount_) {
        prevTriggerCount_ = telem_.triggerCount;
        triggerFlash_ = 1.0f;
    }
    triggerFlash_ *= 0.84f;
    if (triggerFlash_ < 0.01f) triggerFlash_ = 0.0f;
    animPan_ += 0.25f * (telem_.panOffset - animPan_);
}

void PermadiceAudioProcessorEditor::updateTelemetryLabels() {
    telem_ = proc_.getTelemetry();
    auto setDraw = [](RotaryKnob& knob, float magnitude, const juce::String& text) {
        const float ceiling = (float)knob.slider.getValue();
        const bool active = ceiling > 0.005f;
        const float norm = juce::jlimit(0.0f, ceiling, magnitude);
        auto& props = knob.slider.getProperties();
        if ((bool)props.getWithDefault("modActive", false) != active
            || std::abs((float)props.getWithDefault("modNorm", -1.0f) - norm) > 0.0005f) {
            props.set("modActive", active);
            props.set("modNorm", norm);
            knob.slider.repaint();
        }
        knob.liveBadge.setText(active ? text : "Off", juce::dontSendNotification);
    };
    setDraw(formantKnob_, std::fabs(telem_.formantOctaves) / randomize::kFormantMaxOctaves,
             juce::String::formatted("%+.2f oct", telem_.formantOctaves));
    setDraw(pitchKnob_, std::fabs(telem_.pitchCents) / -randomize::kPitchMinCents,
             pitchQuantBox_.getSelectedItemIndex() > 0
                ? juce::String::formatted("%+.1f st", telem_.pitchCents * 0.01f)
                : juce::String::formatted("%+.0f c", telem_.pitchCents));
    setDraw(timeKnob_, std::sqrt(juce::jlimit(0.0f, 1.0f, telem_.delayMs / randomize::kTimingMaxMs)),
             juce::String::formatted("+%.1f ms", telem_.delayMs));
    setDraw(distortKnob_, telem_.driveDb / randomize::kDriveMaxDb,
             juce::String::formatted("+%.1f dB", telem_.driveDb) + (telem_.distHot ? " hot" : ""));
    const int pan = (int)std::round(std::fabs(telem_.panOffset) * 100.0f);
    setDraw(panKnob_, std::fabs(telem_.panOffset), pan < 2 ? "Center"
        : (telem_.panOffset < 0.0f ? "L " : "R ") + juce::String(pan) + "%");
    setDraw(ambienceKnob_, telem_.ambWetPct / (randomize::kAmbienceMaxWet * 100.0f),
             juce::String::formatted("%.0f%% room", telem_.ambRoomPct));
    setDraw(volumeKnob_, std::fabs(telem_.volumeDb) / randomize::kVolumeMaxDropDb,
             juce::String::formatted("%.1f dB", telem_.volumeDb));

    const float sensitivity = (float)sensitivityKnob_.slider.getValue();
    const int mode = triggerBox_.getSelectedItemIndex();
    juce::String sensitivityText;
    if (mode == 3) {
        sensitivityText = juce::String::formatted("%.2f Hz", 1.0f / randomize::driftPeriodSeconds(sensitivity));
    } else if (mode == 5) {
        sensitivityText = juce::String((int)std::round(randomize::syncProbability(sensitivity) * 100.0f)) + "%";
    } else if (mode == 1 || mode == 2) {
        sensitivityText = "Not used";
    } else {
        sensitivityText = sensitivity < 0.005f && mode == 0 ? "Off"
            : juce::String::formatted("%.0f dB",
                  juce::Decibels::gainToDecibels(randomize::transientFloorGain(sensitivity)));
    }
    sensitivityKnob_.liveBadge.setText(sensitivityText, juce::dontSendNotification);
    const float smooth = (float)smoothKnob_.slider.getValue();
    smoothKnob_.liveBadge.setText(juce::String::formatted("%.0f ms",
                                      1000.0f * randomize::smoothingSeconds(smooth, mode == 3)),
                                  juce::dontSendNotification);
    mixKnob_.liveBadge.setText(juce::String((int)std::round(mixKnob_.slider.getValue() * 100.0)) + "%",
                               juce::dontSendNotification);
}

void PermadiceAudioProcessorEditor::timerCallback() {
    const int preset = proc_.getCurrentProgram() + 1;
    if (presetBox_.getSelectedId() != preset)
        presetBox_.setSelectedId(preset, juce::dontSendNotification);
    if (auto* bypass = proc_.state().getParameter("bypass")) {
        const bool on = bypass->getValue() < 0.5f;
        powerBtn_.setToggleState(on, juce::dontSendNotification);
        powerBtn_.setButtonText(on ? "Active" : "Bypassed");
    }
    // Host automation and state restores land here; refresh only what changed.
    if (const int slot = proc_.getActiveSlot(); slot != shownSlot_) {
        shownSlot_ = slot;
        updateSlotButtons();
    }
    if (const int mask = proc_.getModuleLockMask(); mask != shownLockMask_) {
        shownLockMask_ = mask;
        updateModuleLockButtons();
    }
    if (const int mode = triggerBox_.getSelectedItemIndex(); mode != shownMode_) {
        shownMode_ = mode;
        updateSyncVisibility();
    }
    updateTelemetryLabels();
    advanceScopeHistory();
    // Only the black display animates; knobs repaint themselves when their draw changes.
    canvas_.repaint(0, (int)kDisplayTop, kBaseWidth, kBaseHeight - (int)kDisplayTop);
}

void PermadiceAudioProcessorEditor::paint(juce::Graphics& g) {
    g.fillAll(palette::paper);
}

void PermadiceAudioProcessorEditor::paintCanvas(juce::Graphics& g) {
    if (!g.clipRegionIntersects({0, 0, kBaseWidth, (int)kDisplayTop})) {
        drawVisualizerDock(g, {0.0f, kDisplayTop, (float)kBaseWidth, (float)kBaseHeight - kDisplayTop});
        return;
    }
    g.fillAll(palette::paper);
    g.setColour(palette::rule);
    g.drawHorizontalLine((int)kHeaderBottom, 0.0f, (float)kBaseWidth);
    g.drawHorizontalLine((int)kUtilityTop, 0.0f, (float)kBaseWidth);
    g.setColour(palette::ink);
    g.setFont(uiFont(35.0f, true));
    g.drawText("PERMADICE", 30, 15, 224, 38, juce::Justification::centredLeft, false);
    g.setFont(uiFont(16.0f, true));
    g.drawText("Effect amounts", 30, 83, 230, 25, juce::Justification::centredLeft, false);
    g.setColour(palette::secondary);
    g.setFont(uiFont(12.5f));
    g.drawText("Set the range. Keep what works.", 730, 85, 360, 22,
               juce::Justification::centredRight, false);
    for (int i = 0; i < 7; ++i) {
        const float left = kMargin + (float)i * kColumnWidth;
        g.setFont(valueFont(10.0f));
        g.setColour(palette::secondary);
        g.drawText(juce::String(i + 1).paddedLeft('0', 2),
                   (int)left + 5, 121, 30, 16, juce::Justification::centredLeft, false);
        if (i > 0) {
            g.setColour(palette::rule);
            g.drawVerticalLine((int)left - 8, 119.0f, 316.0f);
        }
    }
    g.setColour(palette::rule);
    // Dividers sit midway between neighbouring utility groups, so they follow layoutCanvas.
    const juce::Rectangle<int> groups[] = {triggerBox_.getBounds(), lengthBox_.getBounds(),
        pitchQuantBox_.getBounds(), sensitivityKnob_.caption.getBounds(),
        smoothKnob_.caption.getBounds(), mixKnob_.caption.getBounds()};
    for (size_t i = 1; i < std::size(groups); ++i)
        g.drawVerticalLine((groups[i - 1].getRight() + groups[i].getX()) / 2, 352.0f, 405.0f);
    drawVisualizerDock(g, {0.0f, kDisplayTop, (float)kBaseWidth, (float)kBaseHeight - kDisplayTop});
}

void PermadiceAudioProcessorEditor::drawVisualizerDock(juce::Graphics& g,
                                                        juce::Rectangle<float> bounds) {
    g.setColour(palette::display);
    g.fillRect(bounds);
    drawWaveformScope(g, {30.0f, 440.0f, 760.0f, 178.0f});
    drawStereoFieldRadar(g, {822.0f, 440.0f, 268.0f, 178.0f});
    g.setColour(palette::displayRule);
    g.drawHorizontalLine(629, 30.0f, 1090.0f);
}

void PermadiceAudioProcessorEditor::drawWaveformScope(juce::Graphics& g, juce::Rectangle<float> r) {
    g.setColour(palette::displayText);
    g.setFont(uiFont(14.0f, true));
    g.drawText("Signal", (int)r.getX() + 18, (int)r.getY(), 68, 22,
               juce::Justification::centredLeft, false);
    g.setColour(palette::displaySecondary);
    g.setFont(uiFont(12.0f));
    g.drawText("3.2 s", (int)r.getX() + 80, (int)r.getY(), 45, 22,
               juce::Justification::centredLeft, false);
    g.setColour(palette::displaySecondary.interpolatedWith(palette::white, triggerFlash_));
    g.fillEllipse(r.getX(), r.getY() + 7.0f, 8.0f, 8.0f);

    const char* names[] = {"Input", "Output", "Detector"};
    const float inputDash[] = {5.0f, 4.0f};
    const float detectorDash[] = {1.0f, 3.0f};
    for (int i = 0; i < 3; ++i) {
        const float x = r.getRight() - 280.0f + (float)i * 94.0f;
        const auto line = juce::Line<float>(x, r.getY() + 11.0f, x + 23.0f, r.getY() + 11.0f);
        g.setColour(i == 1 ? palette::displayText : palette::displaySecondary);
        if (i == 1) g.drawLine(line, 1.5f);
        else g.drawDashedLine(line, i == 0 ? inputDash : detectorDash, 2, 1.0f);
        g.setFont(uiFont(11.0f));
        g.drawText(names[i], (int)x + 29, (int)r.getY(), 58, 22,
                   juce::Justification::centredLeft, false);
    }

    const auto plot = r.withTrimmedTop(32.0f).withTrimmedLeft(24.0f).withTrimmedBottom(10.0f);
    auto toY = [&](float amplitude) {
        const float db = juce::Decibels::gainToDecibels(juce::jmax(amplitude, 0.001f), -60.0f);
        return plot.getBottom() - juce::jlimit(0.0f, 1.0f, (db + 60.0f) / 60.0f) * plot.getHeight();
    };
    g.setFont(valueFont(9.0f));
    for (int i = 0; i <= 5; ++i) {
        const float y = plot.getY() + (float)i * plot.getHeight() / 5.0f;
        g.setColour(palette::displayRule);
        g.drawHorizontalLine((int)y, plot.getX(), plot.getRight());
        g.setColour(palette::displaySecondary);
        g.drawText(juce::String(-12 * i), (int)r.getX() - 4, (int)y - 6, 24, 12,
                   juce::Justification::centredRight, false);
    }
    for (int i = 0; i <= 8; ++i) {
        const float x = plot.getX() + (float)i * plot.getWidth() / 8.0f;
        g.setColour(palette::displayRule.withAlpha(0.65f));
        g.drawVerticalLine((int)x, plot.getY(), plot.getBottom());
    }

    juce::Path input, output, detector;
    for (int i = 0; i < kScopePoints; ++i) {
        const auto& frame = scopeHistory_[(size_t)i];
        const float x = plot.getX() + (float)i * plot.getWidth() / (float)(kScopePoints - 1);
        const float detectorY = plot.getBottom() - juce::jlimit(0.0f, 1.0f, frame.det) * plot.getHeight();
        if (i == 0) {
            input.startNewSubPath(x, toY(frame.inEnv));
            output.startNewSubPath(x, toY(frame.outEnv));
            detector.startNewSubPath(x, detectorY);
        } else {
            input.lineTo(x, toY(frame.inEnv));
            output.lineTo(x, toY(frame.outEnv));
            detector.lineTo(x, detectorY);
        }
        if (frame.trig) {
            g.setColour(palette::displaySecondary.withAlpha(0.35f));
            g.drawVerticalLine((int)x, plot.getY(), plot.getBottom());
        }
    }
    juce::Path dashedInput, dottedDetector;
    juce::PathStrokeType(1.0f).createDashedStroke(dashedInput, input, inputDash, 2);
    juce::PathStrokeType(1.0f).createDashedStroke(dottedDetector, detector, detectorDash, 2);
    g.setColour(palette::displaySecondary.withAlpha(0.85f));
    g.fillPath(dashedInput);
    g.setColour(palette::displaySecondary.withAlpha(0.6f));
    g.fillPath(dottedDetector);
    g.setColour(palette::displayText);
    g.strokePath(output, juce::PathStrokeType(1.5f, juce::PathStrokeType::curved));

    const int mode = triggerBox_.getSelectedItemIndex();
    if (mode == 0 || mode == 4) {
        const float threshold = plot.getBottom()
            - juce::jlimit(0.0f, 1.0f, telem_.thresholdNorm) * plot.getHeight();
        const float thresholdDash[] = {8.0f, 5.0f};
        g.setColour(palette::displaySecondary.withAlpha(0.45f));
        g.drawDashedLine({plot.getX(), threshold, plot.getRight(), threshold}, thresholdDash, 2);
    }
    const bool hasAudio = std::any_of(scopeHistory_.begin(), scopeHistory_.end(),
        [](const auto& frame) { return frame.inEnv >= 0.0001f; });
    if (!hasAudio) {
        g.setColour(palette::displaySecondary);
        g.setFont(uiFont(12.0f));
        g.drawText("Waiting for audio", plot.reduced(12.0f).toNearestInt(),
                   juce::Justification::centred, false);
    }
}

void PermadiceAudioProcessorEditor::drawStereoFieldRadar(juce::Graphics& g,
                                                         juce::Rectangle<float> r) {
    g.setColour(palette::displaySecondary);
    g.setFont(uiFont(12.0f));
    g.drawText("Stereo pan", (int)r.getX(), (int)r.getY(), (int)r.getWidth(), 22,
               juce::Justification::centredLeft, false);
    const float y = r.getY() + 37.0f;
    const float left = r.getX() + 20.0f;
    const float right = r.getRight() - 20.0f;
    g.drawText("L", (int)r.getX(), (int)y - 8, 15, 16, juce::Justification::centredLeft, false);
    g.drawText("R", (int)r.getRight() - 12, (int)y - 8, 12, 16, juce::Justification::centredRight, false);
    g.setColour(palette::displaySecondary.withAlpha(0.6f));
    g.drawLine(left, y, right, y, 1.0f);
    g.drawVerticalLine((int)((left + right) * 0.5f), y - 3.0f, y + 3.0f);
    const float panX = left + (juce::jlimit(-1.0f, 1.0f, animPan_) + 1.0f) * 0.5f * (right - left);
    g.setColour(palette::displayText);
    g.fillEllipse(panX - 3.5f, y - 3.5f, 7.0f, 7.0f);

    const float levels[] = {telem_.inPeakL, telem_.inPeakR, telem_.outPeakL, telem_.outPeakR};
    const char* names[] = {"Input L", "Input R", "Output L", "Output R"};
    for (int i = 0; i < 4; ++i) {
        const float rowY = r.getY() + 65.0f + (float)i * 25.0f;
        const float db = juce::Decibels::gainToDecibels(juce::jmax(levels[i], 0.001f), -60.0f);
        const float normalized = juce::jlimit(0.0f, 1.0f, (db + 60.0f) / 60.0f);
        g.setFont(uiFont(11.5f));
        g.setColour(palette::displaySecondary);
        g.drawText(names[i], (int)r.getX(), (int)rowY, 57, 18,
                   juce::Justification::centredLeft, false);
        const juce::Rectangle<float> track(r.getX() + 65.0f, rowY + 4.0f, 112.0f, 10.0f);
        g.setColour(palette::displayRule);
        g.fillRect(track);
        g.setColour(i < 2 ? palette::displaySecondary : palette::displayText);
        g.fillRect(track.withWidth(track.getWidth() * normalized));
        g.setFont(valueFont(10.5f));
        g.setColour(palette::displaySecondary);
        g.drawText(levels[i] < 0.001f ? "-inf dB" : juce::String(db, 1) + " dB",
                   (int)r.getRight() - 82, (int)rowY, 82, 18,
                   juce::Justification::centredRight, false);
    }
}

void PermadiceAudioProcessorEditor::layoutCanvas() {
    presetPrevBtn_.setBounds(306, 17, 30, 34);
    presetBox_.setBounds(340, 17, 300, 34);
    presetNextBtn_.setBounds(644, 17, 30, 34);
    slotABtn_.setBounds(790, 17, 42, 34);
    slotBBtn_.setBounds(832, 17, 42, 34);
    copyBtn_.setBounds(886, 17, 62, 34);
    powerBtn_.setBounds(968, 17, 122, 34);

    int index = 0;
    for (auto* knob : {&formantKnob_, &pitchKnob_, &timeKnob_, &distortKnob_,
                       &panKnob_, &ambienceKnob_, &volumeKnob_}) {
        const int left = (int)std::round(kMargin + (float)index * kColumnWidth);
        const int centre = left + (int)(kColumnWidth * 0.5f);
        knob->caption.setBounds(left + 5, 141, 106, 23);
        knob->lockPin.setBounds(left + 112, 136, 28, 30);
        knob->slider.setBounds(centre - 59, 171, 118, 118);
        knob->liveBadge.setBounds(left, 296, (int)kColumnWidth - 8, 24);
        ++index;
    }
    triggerLabel_.setBounds(30, 349, 145, 18);
    triggerBox_.setBounds(30, 374, 145, 32);
    lengthLabel_.setBounds(210, 349, 112, 18);
    lengthBox_.setBounds(210, 374, 112, 32);
    pitchQuantLabel_.setBounds(356, 349, 138, 18);
    pitchQuantBox_.setBounds(356, 374, 138, 32);
    auto utility = [](RotaryKnob& knob, int left, int width) {
        knob.caption.setBounds(left, 349, width, 18);
        knob.slider.setBounds(left, 369, 46, 46);
        knob.liveBadge.setBounds(left + 54, 374, width - 54, 32);
    };
    utility(sensitivityKnob_, 534, 170);
    utility(smoothKnob_, 746, 154);
    utility(mixKnob_, 942, 148);
    lockBtn_.setBounds(30, 647, 148, 42);
    chaosKnobsBtn_.setBounds(196, 647, 174, 42);
    rollBtn_.setBounds(878, 641, 212, 48);
    supportLink_.setBounds(534, 650, 180, 34); // centred between Randomize and Roll
}

void PermadiceAudioProcessorEditor::resized() {
    if (getWidth() > 0 && getHeight() > 0) {
        proc_.setUiSize(getWidth(), getHeight());
        const float scale = juce::jmin((float)getWidth() / (float)kBaseWidth,
                                       (float)getHeight() / (float)kBaseHeight);
        const float x = ((float)getWidth() - (float)kBaseWidth * scale) * 0.5f;
        const float y = ((float)getHeight() - (float)kBaseHeight * scale) * 0.5f;
        canvas_.setBounds(0, 0, kBaseWidth, kBaseHeight);
        canvas_.setTransform(juce::AffineTransform::scale(scale).translated(x, y));
    }
    if (resizableCorner != nullptr)
        resizableCorner->toFront(false);
}
