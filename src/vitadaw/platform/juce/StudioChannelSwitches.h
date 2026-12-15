#pragma once
#include "vitadaw/platform/juce/StudioInsertStrip.h"

namespace vitadaw::platform::juce_adapter::console {

// Both views inherit the same arm semantics, colours, labels and blink clock.
// No view owns a second copy of the input assignment or the mix state.
class ChannelSwitches final : public juce::Component {
    using Target=processors::InsertTarget;
    class RecordButton final : public juce::TextButton {
    public:
        void paintButton(juce::Graphics& g,bool over,bool down) override {
            if (capturing) {
                g.setColour(juce::Colour{0xffff4848});
                g.fillRoundedRectangle(getLocalBounds().toFloat().reduced(1),4);
                g.setColour(ink);
                g.setFont(font(11.5f,true));
                g.drawText("REC",getLocalBounds(),juce::Justification::centred);
            } else juce::TextButton::paintButton(g,over,down);
        }
        bool capturing{};
    };

public:
    std::function<void(const commands::Command&)> issue;
    juce::TextButton input{"Input"};

    explicit ChannelSwitches(application::DawApplication& a) : app(a) {
        for(auto* b:std::initializer_list<juce::TextButton*>{&mute,&solo,&polarity,&rec}) {
            addAndMakeVisible(*b);
            b->setColour(juce::TextButton::buttonColourId,juce::Colour{0xff202823});
            b->setColour(juce::TextButton::textColourOffId,juce::Colour{0xffdeebe3});
            b->setColour(juce::TextButton::textColourOnId,juce::Colour{0xff080c0a});
            b->setColour(juce::TextButton::buttonOnColourId,mint);
        }
        solo.setColour(juce::TextButton::buttonOnColourId,juce::Colour{0xffffda62});
        mute.setTooltip("Mute channel");
        solo.setTooltip("Solo channel");
        polarity.setTooltip("Invert audio polarity before inserts. Both channels are linked.");
        input.onClick=[this]{inputMenu();};
        rec.onClick=[this]{
            const auto* t=std::get_if<tracks::TrackId>(&node);
            if(!t) return;
            const auto second=app.secondArmedTrack()==*t;
            if (second || app.armedTrack()==*t) issue(commands::SetTrackRecordArmed{*t,false,second});
            else if (app.armedTrack()) inputMenu();
            else issue(commands::SetTrackRecordArmed{*t,true,false});
        };
        mute.onClick=[this]{
            if (const auto* t=std::get_if<tracks::TrackId>(&node)) issue(commands::SetTrackMute{*t,!mute.getToggleState()});
            else if (const auto* b=std::get_if<routing::BusId>(&node)) issue(commands::SetBusMute{*b,!mute.getToggleState()});
        };
        solo.onClick=[this]{
            if (const auto* t=std::get_if<tracks::TrackId>(&node)) issue(commands::SetTrackSolo{*t,!solo.getToggleState()});
            else if (const auto* b=std::get_if<routing::BusId>(&node)) issue(commands::SetBusSolo{*b,!solo.getToggleState()});
        };
        polarity.onClick=[this]{
            if (const auto* t=std::get_if<tracks::TrackId>(&node))
                issue(commands::SetTrackPolarity{*t,!polarity.getToggleState()});
        };
    }

    void refresh(Target target) {
        const auto track=std::holds_alternative<tracks::TrackId>(target);
        node=target;
        rec.setVisible(track);
        polarity.setVisible(track);
        mute.setEnabled(!captureBusy(app));
        solo.setEnabled(!captureBusy(app));
        if (const auto* id=std::get_if<tracks::TrackId>(&node)) {
            const auto* t=app.project().findTrack(*id);
            if (!t) return;
            setMix(t->mix.muted,t->mix.solo);
            const auto inverted=t->mix.polarityInverted;
            polarity.setToggleState(inverted,juce::dontSendNotification);
            polarity.setButtonText(juce::String::fromUTF8(inverted ? "Ø−" : "Ø+"));
            polarity.setTitle(inverted ? "Polarity inverted" : "Normal polarity");
            stereo=t->layout==media::AudioChannelLayout::stereo;
            instrument=t->midiRegion.has_value();
            refreshArm();
        } else if (const auto* id=std::get_if<routing::BusId>(&node)) {
            if (const auto* b=app.project().routing().findBus(*id)) setMix(b->mix.muted,b->mix.solo);
        }
        resized();
    }

    void refreshArm() {
        const auto* t=std::get_if<tracks::TrackId>(&node);
        if (!t) return;
        const bool first=app.armedTrack()==*t, second=app.secondArmedTrack()==*t;
        const bool armed=first||second;
        const bool editable=!instrument && app.transport().playback==transport::PlaybackState::stopped &&
                            !captureBusy(app);
        const bool recording=armed && app.recordingPhase()==audio::RecordingPhase::capturing;
        const auto blink=juce::Time::getMillisecondCounter()/500%2==0;
        rec.capturing=recording;
        rec.setEnabled(editable);
        input.setEnabled(editable);
        rec.setButtonText(!armed || recording ? "REC" : "Arm");
        rec.setTitle(recording ? "Recording" : armed ? "Record armed" : "Arm recording");
        rec.setToggleState(armed,juce::dontSendNotification);
        rec.setColour(juce::TextButton::buttonOnColourId,juce::Colour{recording?0xffff4848u:blink?0xffff7976u:0xffde5555u});
        input.setButtonText(instrument ? "MIDI" : first ? (stereo?"In 1+2":"In 1") : second?"In 2":"Input");
        input.setTooltip(instrument ? "Physical audio input unavailable on an instrument track" :
                                     "Assign and arm an input for this track");
        rec.setTooltip(instrument ? "Physical audio recording unavailable on an instrument track" :
                                   "Arm or disarm this track for recording");
    }

    void resized() override {
        auto r=getLocalBounds();
        const int w=r.getWidth()/(rec.isVisible()?4:2);
        if (rec.isVisible()) rec.setBounds(r.removeFromLeft(w).reduced(1,0));
        mute.setBounds(r.removeFromLeft(w).reduced(1,0));
        if (polarity.isVisible()) polarity.setBounds(r.removeFromRight(w).reduced(1,0));
        solo.setBounds(r.reduced(1,0));
    }

private:
    void setMix(bool m,bool s) {
        mute.setToggleState(m,juce::dontSendNotification);
        solo.setToggleState(s,juce::dontSendNotification);
        mute.setButtonText(m?"M+":"M");
        solo.setButtonText(s?"S+":"S");
        mute.setTitle(m?"Muted":"Mute");
        solo.setTitle(s?"Solo enabled":"Solo");
    }
    void inputMenu() {
        const auto* t=std::get_if<tracks::TrackId>(&node);
        if (!t) return;
        const auto first=app.armedTrack(),second=app.secondArmedTrack();
        const auto* other=first ? app.project().findTrack(*first) : nullptr;
        const auto assign=[safe=juce::Component::SafePointer<ChannelSwitches>{this},id=*t,first,second]
                (bool arm,bool secondary) {
            return [safe,id,first,second,arm,secondary]{
                if(safe && !safe->instrument && safe->node==Target{id} && safe->app.armedTrack()==first &&
                   safe->app.secondArmedTrack()==second)
                    safe->issue(commands::SetTrackRecordArmed{id,arm,secondary});
            };
        };
        juce::PopupMenu menu;
        const auto primary=juce::String(stereo?"Arm stereo inputs 1 + 2":"Arm input 1");
        menu.addItem(primary+(first && first!=*t ? " (replace armed inputs)" : ""),
                     first!=*t,first==*t,assign(true,false));
        if (!stereo)
            menu.addItem("Arm input 2 alongside input 1",
                first!=*t && second!=*t && other && other->layout==media::AudioChannelLayout::mono,
                second==*t,assign(true,true));
        menu.addItem("Disarm",first==*t||second==*t,false,assign(false,second==*t));
        menu.showMenuAsync(juce::PopupMenu::Options{}.withTargetComponent(&input));
    }
    application::DawApplication& app;
    Target node;
    bool stereo{},instrument{};
    juce::TextButton mute{"M"}, solo{"S"}, polarity;
    RecordButton rec;
};

} // namespace vitadaw::platform::juce_adapter::console
