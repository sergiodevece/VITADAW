#pragma once

#include "vitadaw/application/DawApplication.h"
#include "vitadaw/commands/CommandDispatcher.h"
#include "vitadaw/processors/AudioPro.h"
#include "vitadaw/platform/juce/StudioInsertStrip.h"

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
                processors::InsertTarget target, processors::ProcessorInstanceId initial = {})
        : dispatcher_(dispatcher), app_(app), target_(target), current_(initial) {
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
        g80_.setColour(juce::TextButton::buttonColourId,juce::Colour{0xff5d472d});
        labT_.setColour(juce::TextButton::buttonColourId,juce::Colour{0xff423962});
        gain_.setColour(juce::TextButton::buttonColourId,console::edge);
        g80_.setTooltip("Add G80 gain and bass shelf");
        labT_.setTooltip("Add LAB-T transient shaper");
        gain_.setTooltip("Add a utility gain stage");
        up_.setTooltip("Move the selected insert earlier in the chain");
        down_.setTooltip("Move the selected insert later in the chain");
        bypass_.setTooltip("Compare the selected processor with the dry signal");
        allow_.setColour(juce::TextButton::buttonColourId, juce::Colour{0xff784623});
        allow_.onClick = [this] {
            approvedRevision_ = app_.timelineRevision();
            updateHistoryWarning();
            status("Ready for one edit that clears Undo and Redo.", true);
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
                status(app_.studioMixHistoryEnabled()?"Press Confirm to remove this insert. Undo restores its settings.":"Press Confirm to remove this insert. This clears edit history.", true);
                return;
            }
            if (send(commands::RemoveProcessor{current_})) current_={};
            refresh();
        };
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            auto& slot = slots_[i];
            addChildComponent(slot);
            slot.setColour(juce::TextButton::buttonColourId, juce::Colour{0xff2a3540});
            slot.setColour(juce::TextButton::buttonOnColourId, juce::Colour{0xff286553});
            auto& power=power_[i];
            addChildComponent(power);
            power.setTooltip("Enable or bypass this processor");
            power.setColour(juce::TextButton::buttonColourId,console::ink);
            power.setColour(juce::TextButton::buttonOnColourId,juce::Colour{0xff24635f});
            power.onClick = [this,i] {
                if(i>=snapshot_.processors.size()) return;
                const auto& item=snapshot_.processors[i];
                send(commands::SetProcessorBypass{item.id,!item.bypassed});
                refresh();
            };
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
            c.label.setJustificationType(juce::Justification::centred);
            c.label.setFont(console::font(13.5f,true));
            console::configureDial(c.slider,dials_,accent(),85);
            c.slider.onDragStart=[this]{
                if(!dragging_) { dragging_=true; gesture(app_,true); }
            };
            c.slider.onDragEnd=[this]{finishGesture();};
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
        if (chain() && chain()->processors.empty()) status("Choose a processor above to begin.");
        refresh();
        startTimerHz(5);
    }

    ~InsertPanel() override {
        stopTimer();
        finishGesture();
        for(auto& c:controls_) c.slider.setLookAndFeel(nullptr);
    }

    void paint(juce::Graphics& g) override {
        const auto tone=processorColour();
        g.fillAll(juce::Colour{0xff14191f});
        g.setColour(console::panel);
        g.fillRoundedRectangle(14.f,54.f,204.f,470.f,7.f);
        g.fillRoundedRectangle(228.f,54.f,getWidth()-242.f,470.f,7.f);
        g.setColour(tone);
        g.fillRect(240,54,getWidth()-267,3);
        g.setColour(console::muted);
        g.setFont(console::font(11.5f,true));
        g.drawText("SIGNAL CHAIN",27,59,126,24,juce::Justification::centredLeft);
        g.drawText(juce::String(static_cast<int>(snapshot_.processors.size()))+" FX",
                   146,59,60,24,juce::Justification::centredRight);
        if (snapshot_.processors.empty()) {
            g.setColour(console::muted);
            g.drawText("Empty chain", 17, 103, 198, 28, juce::Justification::centred);
            g.setFont(console::font(23,true));
            g.drawText("VITALAB   /   Audio Pro",234,211,getWidth()-255,42,juce::Justification::centred);
            g.setFont(console::font(14));
            g.drawText("Choose a processor above to start the chain.",234,253,getWidth()-255,36,juce::Justification::centred);
            return;
        }
        if (index_<0 || (type()!=processors::internalGainProcessorType && processors::audioProParameters(type()).empty())) {
            g.setFont(console::font(15.f,true));
            g.drawText(index_<0 ? "Instance unavailable. Select another insert." : "No native editor for this processor.",
                       234,211,getWidth()-255,42,juce::Justification::centred);
            return;
        }
        const auto kind=type();
        const auto isG=kind==processors::gainer80Type;
        const auto isT=kind==processors::labTType;
        g.setColour(console::ink);
        g.fillRoundedRectangle(241.f,105.f,getWidth()-268.f,377.f,6);
        g.setColour(tone);
        g.setFont(console::font(12.5f,true));
        g.drawText(isG?"G80    /    LOW SHELF":isT?"LAB-T    /    TRANSIENT SHAPER":"UTILITY    /    GAIN",
            258,110,260,23,juce::Justification::centredLeft);
        g.setColour(console::muted);
        g.drawText("VITALAB  AUDIO PRO",getWidth()-199,110,153,23,juce::Justification::centredRight);
        g.setColour(console::edge);
        g.drawHorizontalLine(137,256.f,getWidth()-42.f);
        if (!isT) {
            g.setColour(console::muted);
            g.setFont(console::font(13.f));
            g.drawText(isG?"80 Hz shelf     /     Switch on for 160 Hz":"Adjust the channel level before the next stage.",
                        245,424,getWidth()-277,25,juce::Justification::centred);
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
        status_.setBounds(body.removeFromBottom(31));
        for (std::size_t i=0;i<slots_.size();++i) {
            auto row=juce::Rectangle<int>(22,86+static_cast<int>(i)*27,188,25);
            power_[i].setBounds(row.removeFromRight(42));
            slots_[i].setBounds(row.withTrimmedRight(3));
        }
        auto row=juce::Rectangle<int>(242,66,getWidth()-273,29);
        remove_.setBounds(row.removeFromRight(81));
        row.removeFromRight(5);
        down_.setBounds(row.removeFromRight(58));
        row.removeFromRight(4);
        up_.setBounds(row.removeFromRight(47));
        row.removeFromRight(6);
        bypass_.setBounds(row.removeFromRight(80));
        selected_.setBounds(row);
        const auto kind=type();
        const bool transient=kind==processors::labTType;
        const bool shelf=kind==processors::gainer80Type;
        const int cols=transient ? 3 : shelf ? 2 : 1;
        const int cellWidth=(getWidth()-282)/cols;
        for (std::size_t i=0;i<controls_.size();++i) {
            auto& c=controls_[i];
            const int k=static_cast<int>(i);
            if(i>=static_cast<std::size_t>(transient?10:shelf?3:1)) continue;
            auto cell=juce::Rectangle<int>(252+cellWidth*(k%cols),
                  transient?142+(k/cols)*101:171,cellWidth,transient?100:193);
            c.label.setBounds(cell.removeFromTop(19));
            c.slider.setBounds(cell.reduced(3,1));
            c.toggle.setBounds((getWidth()+214)/2-72,transient?449:380,146,26);
        }
        tip_.setBounds(243,489,getWidth()-273,27);
        allow_.setBounds(tip_.getBounds());
    }

private:
    template<class App>
    static void gesture(App& app,bool begin) {
        if constexpr (requires{app.beginMixGesture();app.endMixGesture();}) {
            if(begin) app.beginMixGesture();
            else app.endMixGesture();
        }
    }

    void finishGesture() {
        if(!dragging_) return;
        dragging_=false;
        gesture(app_,false);
    }

    template<class App>
    static bool hasMixUndo(App& app) {
        if constexpr (requires{app.studioMixHistoryEnabled();})
            return app.studioMixHistoryEnabled();
        return false;
    }

    std::string_view type() const {
        return index_>=0 ? std::string_view{snapshot_.processors[static_cast<std::size_t>(index_)].type.identifier}
                         : std::string_view{};
    }

    juce::Colour processorColour() const {
        return type()==processors::gainer80Type ? console::gold :
               type()==processors::labTType ? console::iris : console::mint;
    }

    struct Control {
        juce::Label label;
        juce::Slider slider;
        juce::ToggleButton toggle;
    };
    static juce::Colour accent() { return juce::Colour{0xff75e0bd}; }
    const processors::InsertChain* chain() const { return console::chainFor(app_,target_); }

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
        return !app_.studioMixHistoryEnabled() && (app_.canUndo() || app_.canRedo()) && approvedRevision_ != app_.timelineRevision();
    }
    void updateHistoryWarning() {
        allow_.setVisible(targetValid_ && requiresApproval());
        tip_.setVisible(index_>=0 && (type()==processors::internalGainProcessorType ||
                        !processors::audioProParameters(type()).empty()) && !allow_.isVisible());
    }
    bool send(const commands::Command& command) {
        const bool reversible=hasMixUndo(app_) &&
            (std::holds_alternative<commands::SetProcessorParameter>(command) ||
             std::holds_alternative<commands::SetProcessorBypass>(command));
        if (!reversible && requiresApproval()) {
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
        if (!console::canAddInsert(snapshot_.processors.size())) return;
        if (send(commands::AddProcessor{target_, {type}})) {
            if (const auto* actual = chain(); actual && !actual->processors.empty())
                current_ = actual->processors.back().id;
        }
        refresh();
    }
    void move(int delta) {
        const auto position=console::moveIndex(snapshot_,current_,delta);
        if (!position) return;
        send(commands::MoveProcessor{current_,*position});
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
        // A removed direct target must never silently open its neighbour.
        if (!current_.isValid() && !list.empty()) current_=list.back().id;
        const auto selected=console::insertIndex(snapshot_,current_);
        index_ = selected ? static_cast<int>(*selected) : -1;
        const auto* state = selected ? &list[*selected] : nullptr;
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            auto& button = slots_[i];
            button.setVisible(i < list.size());
            power_[i].setVisible(i < list.size());
            if (i >= list.size()) continue;
            const auto& item = list[i];
            auto& power=power_[i];
            power.setToggleState(!item.bypassed,juce::dontSendNotification);
            power.setButtonText(item.bypassed?"Off":"On");
            button.setButtonText(juce::String(static_cast<int>(i + 1)) + "   " +
                                 console::insertName(item) + (item.bypassed ? "   [off]" : ""));
            button.setToggleState(item.id == current_, juce::dontSendNotification);
        }
        for (auto* button : {&gain_, &labT_, &g80_})
            button->setVisible(targetValid_ && console::canAddInsert(list.size()));
        updateAvailability();
        bypass_.setToggleState(state && state->bypassed, juce::dontSendNotification);
        selected_.setText(state ? console::insertName(*state) : juce::String("Inserts"), juce::dontSendNotification);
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
                c.toggle.setButtonText(type()==processors::gainer80Type?"160 Hz shelf":p.label);
                c.toggle.setTooltip(p.label);
                c.toggle.setToggleState(value == 1.f, juce::dontSendNotification);
            } else {
                c.label.setText(p.label, juce::dontSendNotification);
                c.slider.setColour(juce::Slider::trackColourId,processorColour());
                c.slider.setTooltip(juce::String(p.label)+"  /  Drag or enter a value. Double-click to reset.");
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
        else tip_.setText("Drag a dial or type a value. Double-click the dial to reset.", juce::dontSendNotification);
        selected_.setColour(juce::Label::textColourId,processorColour());
        resized();
        if (!actual) status("Target unavailable. Reopen the rack on a valid channel.", true);
        else if (!state && current_.isValid()) status("Insert unavailable. Choose a processor in the chain.",true);
        repaint();
    }

    void updateAvailability() {
        const auto editable=targetValid_ && console::topologyEditable(app_);
        for (auto* button:{&gain_,&labT_,&g80_}) button->setEnabled(editable);
        remove_.setEnabled(editable && index_>=0);
        up_.setEnabled(editable && index_>0);
        down_.setEnabled(editable && index_>=0 && index_+1<static_cast<int>(snapshot_.processors.size()));
        const auto busy=console::captureBusy(app_);
        for (auto& b:power_) b.setEnabled(!busy);
        bypass_.setEnabled(!busy && index_>=0);
        for (auto& c:controls_) {
            c.slider.setEnabled(!busy);
            c.toggle.setEnabled(!busy);
        }
    }

    void timerCallback() override {
        if (!isShowing()) return;
        updateAvailability();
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
    bool dragging_{};
    console::DialLook dials_;
    std::array<juce::TextButton, audio::maximumPreparedProcessorsPerChain> slots_, power_;
    std::array<Control, processors::maximumAudioProParameters> controls_;
};

class InsertWindow final : public juce::DialogWindow {
public:
    InsertWindow(commands::ICommandDispatcher& dispatcher, application::DawApplication& app,
                 processors::InsertTarget target, processors::ProcessorInstanceId initial = {})
        : DialogWindow("VITALAB Audio Pro  /  Native inserts", juce::Colour{0xff161b22}, true) {
        setUsingNativeTitleBar(true);
        setContentOwned(new InsertPanel(dispatcher, app, target, initial), true);
        if (juce::Desktop::getInstance().getDisplays().getPrimaryDisplay()) centreWithSize(750, 572);
        else setBounds(0, 0, 750, 572);
        setVisible(true);
    }
    void closeButtonPressed() override { setVisible(false); }
};

} // namespace vitadaw::platform::juce_adapter
