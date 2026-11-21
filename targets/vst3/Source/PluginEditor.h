/* SPDX-License-Identifier: AGPL-3.0-or-later */
// PluginEditor.h — Monochrome control deck and live signal display.
#pragma once

#include <array>
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_utils/juce_audio_utils.h>

#include "PluginProcessor.h"

class PermadiceLookAndFeel : public juce::LookAndFeel_V4 {
public:
    PermadiceLookAndFeel();

    void drawRotarySlider(juce::Graphics& g,
                          int x, int y, int width, int height,
                          float sliderPosProportional,
                          float rotaryStartAngle,
                          float rotaryEndAngle,
                          juce::Slider& slider) override;

    void drawComboBox(juce::Graphics& g, int width, int height,
                      bool isButtonDown,
                      int buttonX, int buttonY, int buttonW, int buttonH,
                      juce::ComboBox& box) override;

    juce::Font getComboBoxFont(juce::ComboBox& box) override;
    void positionComboBoxText(juce::ComboBox& box, juce::Label& label) override;
    juce::Font getPopupMenuFont() override;

    void drawButtonBackground(juce::Graphics& g, juce::Button& button,
                              const juce::Colour& backgroundColour,
                              bool isMouseOverButton, bool isButtonDown) override;

    void drawButtonText(juce::Graphics& g,
                        juce::TextButton& button,
                        bool isMouseOverButton,
                        bool isButtonDown) override;
};

class PermadiceAudioProcessorEditor : public juce::AudioProcessorEditor,
                                      private juce::Timer {
public:
    static constexpr int kScopePoints = 96;
    static constexpr int kBaseWidth   = 1120;
    static constexpr int kBaseHeight  = 720;

    explicit PermadiceAudioProcessorEditor(PermadiceAudioProcessor&);
    ~PermadiceAudioProcessorEditor() override;

    void paint(juce::Graphics&) override;
    void resized() override;

private:
    friend struct PermadiceEditorTestAccess;

    struct CanvasComponent : public juce::Component {
        PermadiceAudioProcessorEditor& owner;
        explicit CanvasComponent(PermadiceAudioProcessorEditor& o) : owner(o) {}
        void paint(juce::Graphics& g) override { owner.paintCanvas(g); }
    };

    void paintCanvas(juce::Graphics& g);
    void layoutCanvas();
    void timerCallback() override;
    void updateSyncVisibility();
    void updateSlotButtons();
    void updateModuleLockButtons();
    void updateTelemetryLabels();
    void advanceScopeHistory();
    void stepComboBox(juce::ComboBox& box, int delta);

    void drawVisualizerDock(juce::Graphics& g, juce::Rectangle<float> dockBounds);
    void drawWaveformScope(juce::Graphics& g, juce::Rectangle<float> r);
    void drawStereoFieldRadar(juce::Graphics& g, juce::Rectangle<float> r);

    struct RotaryKnob {
        RotaryKnob(juce::AudioProcessorValueTreeState& state,
                   const char* paramId,
                   const char* title,
                   uint8_t moduleLockBit = 0);

        juce::Slider slider;
        juce::Label caption;
        juce::Label liveBadge;
        juce::TextButton lockPin;
        uint8_t lockBit = 0;
        std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> attachment;
    };

    PermadiceAudioProcessor& proc_;
    PermadiceLookAndFeel lnf_;
    CanvasComponent canvas_{*this};
    juce::TooltipWindow tooltips_{this, 650};

    // Seven effect amounts, followed by the three compact utility controls.
    RotaryKnob formantKnob_;
    RotaryKnob pitchKnob_;
    RotaryKnob timeKnob_;
    RotaryKnob distortKnob_;
    RotaryKnob panKnob_;
    RotaryKnob ambienceKnob_;
    RotaryKnob volumeKnob_;
    RotaryKnob sensitivityKnob_;
    RotaryKnob smoothKnob_;
    RotaryKnob mixKnob_;

    // Top-bar Preset selector (32 presets)
    juce::TextButton presetPrevBtn_{"<"};
    juce::ComboBox presetBox_;
    juce::TextButton presetNextBtn_{">"};

    // Trigger mode selector (6 modes)
    juce::Label triggerLabel_;
    juce::ComboBox triggerBox_;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment> triggerAttachment_;

    // Sync note-length division selector (24 divisions)
    juce::Label lengthLabel_;
    juce::ComboBox lengthBox_;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment> lengthAttachment_;

    // Musical pitch quantizer selector
    juce::Label pitchQuantLabel_;
    juce::ComboBox pitchQuantBox_;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment> pitchQuantAttachment_;

    // Exploration controls on the black display's action strip.
    juce::TextButton chaosKnobsBtn_{"Randomize amounts"};
    juce::TextButton rollBtn_{"Roll"};
    juce::TextButton lockBtn_{"Freeze draw"};
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> lockAttachment_;

    // Top-bar A/B & COPY buttons
    juce::TextButton slotABtn_{"A"};
    juce::TextButton slotBBtn_{"B"};
    juce::TextButton copyBtn_{"Copy"};

    // Power switch, an inverted view of the host's bypass parameter.
    juce::TextButton powerBtn_{"Active"};

    // Quiet support link on the display's action strip.
    struct SupportLink : public juce::HyperlinkButton {
        SupportLink();
        void paintButton(juce::Graphics&, bool isMouseOver, bool isButtonDown) override;
    };
    SupportLink supportLink_;

    // Live telemetry & 3.2-second scrolling scope history (96 frames @ 30 Hz)
    randomize::Telemetry telem_{};
    std::array<PermadiceAudioProcessor::ScopeFrame, kScopePoints> scopeHistory_{};
    uint32_t prevTriggerCount_ = 0;
    float triggerFlash_        = 0.0f;
    float animPan_             = 0.0f;

    // Last state the timer pushed into the controls (-1 = not yet shown).
    int shownSlot_     = -1;
    int shownLockMask_ = -1;
    int shownMode_     = -1;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PermadiceAudioProcessorEditor)
};
