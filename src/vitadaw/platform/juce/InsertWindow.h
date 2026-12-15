#pragma once

#include "vitadaw/application/DawApplication.h"
#include "vitadaw/commands/CommandDispatcher.h"
#include "vitadaw/processors/AudioPro.h"

#include <juce_gui_basics/juce_gui_basics.h>
#include <array>
#include <algorithm>
#include <optional>

namespace vitadaw::platform::juce_adapter {

// Never hold model references across a dispatch. Structural commands replace
// the project and may invalidate the entire chain, even at another target.
class InsertPanel final : public juce::Component, private juce::Timer {
public:
    InsertPanel(commands::ICommandDispatcher& dispatcher, application::DawApplication& app,
                processors::InsertTarget target)
        : dispatcher_(dispatcher), app_(app), target_(target) {
        for (auto* component : std::initializer_list<juce::Component*>{
                 &title_, &selected_, &status_, &g80_, &labT_, &gain_, &up_, &down_,
                 &remove_, &bypass_, &tip_, &allow_})
            addAndMakeVisible(component);
        title_.setFont(juce::FontOptions{18.f, juce::Font::bold});
        title_.setColour(juce::Label::textColourId, accent());
        selected_.setFont(juce::FontOptions{18.f, juce::Font::bold});
        tip_.setColour(juce::Label::textColourId, juce::Colour{0xffb7c8d6});
        for (auto* button : {&g80_, &labT_, &gain_}) {
            button->setColour(juce::TextButton::buttonColourId, juce::Colour{0xff24574f});
            button->setColour(juce::TextButton::textColourOffId, juce::Colours::white);
        }
        allow_.setColour(juce::TextButton::buttonColourId, juce::Colour{0xff784623});
        allow_.onClick = [this] {
            approvedRevision_ = app_.timelineRevision();
            updateHistoryWarning();
            status("Repeat your edit. It will clear the current Undo and Redo history.", true);
        };
        g80_.onClick = [this] { add(processors::gainer80Type); };
        labT_.onClick = [this] { add(processors::labTType); };
        gain_.onClick = [this] { add(processors::internalGainProcessorType); };
        up_.onClick = [this] { move(-1); };
        down_.onClick = [this] { move(1); };
        bypass_.onClick = [this] {
            send(commands::SetProcessorBypass{current_, bypass_.getToggleState()});
            refresh();
        };
        remove_.onClick = [this] {
            if (confirm_ != current_) {
                confirm_ = current_;
                remove_.setButtonText("Confirm");
                status("Press Confirm to remove this insert. This clears edit history.", true);
                return;
            }
            send(commands::RemoveProcessor{current_});
            refresh();
        };
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            auto& slot = slots_[i];
            addChildComponent(slot);
            slot.setColour(juce::TextButton::buttonColourId, juce::Colour{0xff2a3540});
            slot.setColour(juce::TextButton::buttonOnColourId, juce::Colour{0xff286553});
            slot.onClick = [this, i] {
                if (i >= snapshot_.processors.size()) return;
                current_ = snapshot_.processors[i].id;
                status({});
                refresh();
            };
        }
        for (std::size_t i = 0; i < controls_.size(); ++i) {
            auto& c = controls_[i];
            addChildComponent(c.label);
            addChildComponent(c.slider);
            addChildComponent(c.toggle);
            c.slider.setScrollWheelEnabled(false);
            c.slider.setSliderStyle(juce::Slider::LinearHorizontal);
            c.slider.setTextBoxStyle(juce::Slider::TextBoxRight, false, 92, 24);
            c.slider.setColour(juce::Slider::thumbColourId, accent());
            c.slider.setColour(juce::Slider::trackColourId, juce::Colour{0xff41b697});
            c.slider.onValueChange = [this, i] {
                change(i, static_cast<float>(controls_[i].slider.getValue()));
            };
            c.toggle.onClick = [this, i] {
                change(i, controls_[i].toggle.getToggleState() ? 1.f : 0.f);
            };
        }
        setSize(750, 572);
        if (chain() && chain()->processors.empty()) status("Stop playback and add a processor above to begin.");
        refresh();
        startTimerHz(5);
    }

    void paint(juce::Graphics& g) override {
        g.fillAll(juce::Colour{0xff161b22});
        g.setColour(juce::Colour{0xff202932});
        g.fillRoundedRectangle(14.f, 56.f, 211.f, 458.f, 8.f);
        g.fillRoundedRectangle(237.f, 56.f, getWidth()-251.f, 458.f, 8.f);
        if (snapshot_.processors.empty()) {
            g.setColour(juce::Colour{0xffaebccc});
            g.drawText("Empty chain", 15, 75, 208, 28, juce::Justification::centred);
        }
    }

    void resized() override {
        auto body = getLocalBounds().reduced(18, 12);
        auto top = body.removeFromTop(32);
        for (auto* button : {&gain_, &labT_, &g80_}) {
            button->setBounds(top.removeFromRight(92));
            top.removeFromRight(6);
        }
        title_.setBounds(top);
        status_.setBounds(body.removeFromBottom(36));
        body.removeFromTop(22);
        auto slots = body.removeFromLeft(203);
        for (auto& button : slots_) button.setBounds(slots.removeFromTop(27).reduced(5, 1));
        body.removeFromLeft(28); body.removeFromRight(10);
        auto row = body.removeFromTop(30);
        remove_.setBounds(row.removeFromRight(86));
        row.removeFromRight(6);
        down_.setBounds(row.removeFromRight(63));
        row.removeFromRight(6);
        up_.setBounds(row.removeFromRight(54));
        row.removeFromRight(6);
        bypass_.setBounds(row.removeFromRight(86));
        selected_.setBounds(row);
        body.removeFromTop(12);
        for (auto& control : controls_) {
            auto strip = body.removeFromTop(37).reduced(0, 3);
            control.toggle.setBounds(strip);
            control.label.setBounds(strip.removeFromLeft(132));
            control.slider.setBounds(strip);
        }
        tip_.setBounds(body.removeFromTop(26));
        allow_.setBounds(tip_.getBounds());
    }

private:
    struct Control {
        juce::Label label;
        juce::Slider slider;
        juce::ToggleButton toggle;
    };
    static juce::Colour accent() { return juce::Colour{0xff75e0bd}; }
    static juce::String name(const processors::ProcessorState& state) {
        if (state.type.identifier == processors::gainer80Type) return "G80";
        if (state.type.identifier == processors::labTType) return "LAB-T";
        if (state.type.identifier == processors::internalGainProcessorType) return "Gain";
        return juce::String{state.type.identifier};
    }

    const processors::InsertChain* chain() const {
        const auto& project = app_.project();
        if (const auto* id = std::get_if<tracks::TrackId>(&target_)) {
            const auto* t = project.findTrack(*id);
            return t ? &t->inserts : nullptr;
        }
        if (const auto* id = std::get_if<routing::BusId>(&target_)) {
            const auto* b = project.findBus(*id);
            return b ? &b->inserts : nullptr;
        }
        return &project.masterInserts();
    }

    juce::String targetName() const {
        if (const auto* id = std::get_if<tracks::TrackId>(&target_)) {
            if (auto* t = app_.project().findTrack(*id)) return "Track  /  " + juce::String(t->name);
            return "Track unavailable";
        }
        if (const auto* id = std::get_if<routing::BusId>(&target_)) {
            if (auto* b = app_.project().findBus(*id)) return "Bus  /  " + juce::String(b->name);
            return "Bus unavailable";
        }
        return "Master";
    }

    void status(const juce::String& text, bool warn = false) {
        status_.setColour(juce::Label::textColourId, warn ? juce::Colour{0xffffb38b} : accent());
        status_.setText(text, juce::dontSendNotification);
    }
    bool requiresApproval() const {
        return (app_.canUndo() || app_.canRedo()) && approvedRevision_ != app_.timelineRevision();
    }
    void updateHistoryWarning() {
        allow_.setVisible(targetValid_ && requiresApproval());
        tip_.setVisible(current_.isValid() && !allow_.isVisible());
    }
    bool send(const commands::Command& command) {
        if (requiresApproval()) {
            updateHistoryWarning();
            status("Edit paused. Allow the history change first or return to the timeline.", true);
            return false;
        }
        if (!chain() || *chain() != snapshot_) {
            status("The insert chain changed. Check the current selection.", true);
            return false;
        }
        const auto result = dispatcher_.dispatch(command);
        const bool ok = result.status == commands::CommandStatus::accepted;
        status(juce::String(result.message), !ok);
        return ok;
    }

    void add(const char* type) {
        if (send(commands::AddProcessor{target_, {type}})) {
            if (const auto* actual = chain(); actual && !actual->processors.empty())
                current_ = actual->processors.back().id;
        }
        refresh();
    }
    void move(int delta) {
        const int position = index_ + delta;
        if (position < 0 || position >= static_cast<int>(snapshot_.processors.size())) return;
        send(commands::MoveProcessor{current_, static_cast<std::size_t>(position)});
        refresh();
    }
    void change(std::size_t slot, float value) {
        if (index_ < 0) return;
        auto& params = snapshot_.processors[static_cast<std::size_t>(index_)].parameters;
        if (slot >= params.size() || value == params[slot].value) return;
        if (send(commands::SetProcessorParameter{current_, params[slot].id, value})) {
            params[slot].value = value;
            confirm_ = {};
            remove_.setButtonText("Remove");
        } else refresh();
    }

    void refresh() {
        const auto* actual = chain();
        snapshot_ = actual ? *actual : processors::InsertChain{};
        targetValid_ = actual != nullptr;
        const auto& list = snapshot_.processors;
        title_.setText(targetName(), juce::dontSendNotification);
        confirm_ = {};
        remove_.setButtonText("Remove");
        index_ = list.empty() ? -1 : 0;
        for (std::size_t i = 0; i < list.size(); ++i)
            if (list[i].id == current_) index_ = static_cast<int>(i);
        const auto* state = index_ < 0 ? nullptr : &list[static_cast<std::size_t>(index_)];
        current_ = state ? state->id : processors::ProcessorInstanceId{};
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            auto& button = slots_[i];
            button.setVisible(i < list.size());
            if (i >= list.size()) continue;
            const auto& item = list[i];
            button.setButtonText(juce::String(static_cast<int>(i + 1)) + "   " +
                                 name(item) + (item.bypassed ? "   [off]" : ""));
            button.setToggleState(item.id == current_, juce::dontSendNotification);
        }
        for (auto* button : {&gain_, &labT_, &g80_})
            button->setEnabled(targetValid_ && list.size() < slots_.size());
        bypass_.setEnabled(state);
        bypass_.setToggleState(state && state->bypassed, juce::dontSendNotification);
        remove_.setEnabled(state);
        up_.setEnabled(index_ > 0);
        down_.setEnabled(index_ >= 0 && index_ + 1 < static_cast<int>(list.size()));
        selected_.setText(state ? name(*state) : juce::String("Inserts"), juce::dontSendNotification);
        static constexpr processors::AudioProParameter gainParam{{1}, "Gain", " dB", -100, 12, 0};
        std::span<const processors::AudioProParameter> schema;
        if (state) {
            if (state->type.identifier == processors::internalGainProcessorType)
                schema = {&gainParam, 1};
            else schema = processors::audioProParameters(state->type.identifier);
        }
        for (std::size_t i = 0; i < controls_.size(); ++i) {
            auto& c = controls_[i];
            const bool show = state && i < schema.size() && i < state->parameters.size();
            c.label.setVisible(show && !schema[i].toggle);
            c.slider.setVisible(show && !schema[i].toggle);
            c.toggle.setVisible(show && schema[i].toggle);
            if (!show) continue;
            const auto& p = schema[i];
            const auto value = state->parameters[i].value;
            if (p.toggle) {
                c.toggle.setButtonText(p.label);
                c.toggle.setToggleState(value == 1.f, juce::dontSendNotification);
            } else {
                c.label.setText(p.label, juce::dontSendNotification);
                c.slider.setTitle(p.label);
                c.slider.setName(p.label);
                c.slider.setRange(p.minimum, p.maximum, 0.1);
                c.slider.setDoubleClickReturnValue(true, p.initial);
                const bool hpf = state->type.identifier == processors::labTType && p.id.value == 7;
                c.slider.textFromValueFunction = {};
                if (hpf) c.slider.textFromValueFunction = [](double hz) {
                    return hz < 20.0 ? juce::String{"Off"} : juce::String(hz, 1) + " Hz";
                };
                c.slider.setTextValueSuffix(hpf ? "" : p.suffix);
                c.slider.setValue(value, juce::dontSendNotification);
                c.slider.updateText();
            }
        }
        updateHistoryWarning();
        if (state && state->type.identifier == processors::gainer80Type)
            tip_.setText("Bass lifts the lows. Choose the shelf corner at 80 or 160 Hz.", juce::dontSendNotification);
        else tip_.setText("Double-click a slider to restore its default.", juce::dontSendNotification);
        if (!actual) status("Target unavailable. Reopen the rack on a valid channel.", true);
        repaint();
    }

    void timerCallback() override {
        if (!isShowing()) return;
        updateHistoryWarning();
        const auto* actual = chain();
        if (targetValid_ != (actual != nullptr) || (actual && *actual != snapshot_)) refresh();
    }

    commands::ICommandDispatcher& dispatcher_;
    application::DawApplication& app_;
    processors::InsertTarget target_;
    processors::InsertChain snapshot_;
    processors::ProcessorInstanceId current_, confirm_;
    int index_{-1};
    bool targetValid_{};
    std::optional<std::uint64_t> approvedRevision_;
    juce::TextButton allow_{"Allow next insert edit to clear Undo and Redo"};
    juce::Label title_, selected_, status_, tip_;
    juce::TextButton g80_{"+ G80"}, labT_{"+ LAB-T"}, gain_{"+ Gain"};
    juce::TextButton up_{"Up"}, down_{"Down"}, remove_{"Remove"};
    juce::ToggleButton bypass_{"Bypass"};
    std::array<juce::TextButton, audio::maximumPreparedProcessorsPerChain> slots_;
    std::array<Control, processors::maximumAudioProParameters> controls_;
};

class InsertWindow final : public juce::DialogWindow {
public:
    InsertWindow(commands::ICommandDispatcher& dispatcher, application::DawApplication& app,
                 processors::InsertTarget target)
        : DialogWindow("VITALAB Audio Pro  /  Native inserts", juce::Colour{0xff161b22}, true) {
        setUsingNativeTitleBar(true);
        setContentOwned(new InsertPanel(dispatcher, app, target), true);
        if (juce::Desktop::getInstance().getDisplays().getPrimaryDisplay()) centreWithSize(750, 572);
        else setBounds(0, 0, 750, 572);
        setVisible(true);
    }
    void closeButtonPressed() override { setVisible(false); }
};

} // namespace vitadaw::platform::juce_adapter
