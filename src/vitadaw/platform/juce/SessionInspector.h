#pragma once
#include "vitadaw/application/DawApplication.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <sstream>
#include <iomanip>

namespace vitadaw::platform::juce_adapter {
// Local, read-only view. No absolute file paths, device identifiers or uploaded metadata.
class SessionInspector final : public juce::Component {
public:
    SessionInspector() {
        addAndMakeVisible(body);
        body.setMultiLine(true);
        body.setReadOnly(true);
        body.setScrollbarsShown(true);
        body.setTitle("Session inspector and technical report");
        body.setFont(juce::FontOptions{juce::Font::getDefaultMonospacedFontName(),14.0F,juce::Font::plain});
        body.setColour(juce::TextEditor::backgroundColourId,juce::Colour{0xff1a212c});
        body.setColour(juce::TextEditor::textColourId,juce::Colour{0xffd6e5f3});
        body.setIndents(18,14);
    }
    void resized() override { body.setBounds(getLocalBounds()); }
    void refresh(const application::DawApplication& app, std::optional<tracks::TrackId> selection) {
        if (!isVisible() || (app.timelineRevision()==revision && selected==selection)) return;
        revision=app.timelineRevision();
        selected=selection;
        const auto& p=app.project();
        const auto& graph=p.routing();
        std::ostringstream s;
        s<<std::fixed<<std::setprecision(2);
        s<<"VITALAB   /   SESSION INSPECTOR                                          Select text to copy\n\n"
         <<p.sampleRate().hertz()<<" Hz     "<<p.duration().value<<" frames     "
         <<p.duration().value/p.sampleRate().hertz()<<" s     "<<p.tracks().size()<<" tracks     "
         <<graph.buses().size()<<" aux     "<<p.sources().size()<<" sources     "
         <<app.activeMediaBytes()/1048576.0<<" MiB PCM\n\n";
        auto inserts=[&](const processors::InsertChain& chain) {
            for (const auto& i:chain.processors) {
                s<<"    "<<(i.bypassed?"BYPASS":"INSERT")<<"   "<<i.type.identifier;
                for (const auto& param:i.parameters) s<<"   P"<<param.id.value<<"="<<param.value;
                s<<"\n";
            }
        };
        auto channel=[&](routing::SendSource id,const std::string& name,auto mix,auto dest) {
            s<<name<<"     "<<mix.gain.value<<" dB"<<(mix.muted?"    MUTE":"")<<(mix.solo?"    SOLO":"")
             <<"   >   "<<(dest.bus.isValid() ? "Aux "+std::to_string(dest.bus.value) : "Master")<<"\n";
            for(const auto& send:graph.sends()) if(send.source==id)
                s<<"    "<<(send.tapPoint==routing::SendTapPoint::preFaderPrePan?"PRE":"POST")<<"   Aux "
                 <<send.destination.value<<"    "<<send.mix.level.value<<" dB"<<(send.mix.muted?"    OFF":"")<<"\n";
        };
        auto lane=[&](const tracks::AudioTrack& t) {
            const auto* route=graph.findTrackRoute(t.id);
            if(!route) return;
            s<<"T"<<t.id.value<<"   "<<(t.layout==media::AudioChannelLayout::mono?"MONO":"STEREO")
             <<"   pan "<<t.mix.pan.value<<"   ";
            channel(t.id,t.name,t.mix,route->destination);
            inserts(t.inserts);
            if(t.automation) s<<"    AUTOMATION   end frame "<<t.automation->end.value
                <<"    target "<<t.automation->gain.value<<" dB    pan "<<t.automation->pan.value<<"\n";
            for (const auto& clip:t.clips) {
                s<<"    Region "<<clip.id.value<<"   source "<<clip.source.value<<"    at "<<clip.projectStart.value
                 <<"    duration "<<clip.duration.value<<"    offset "<<clip.sourceOffset.value;
                if(clip.envelope.length>0)
                    s<<"    fade "<<clip.envelope.fadeIn<<" / "<<clip.envelope.fadeOut<<"    gain "
                     <<clip.envelope.startGain<<" > "<<clip.envelope.endGain;
                s<<"\n";
            }
            s<<"\n";
        };
        if (selection) if(const auto* chosen=p.findTrack(*selection)) {s<<"SELECTED TRACK\n";lane(*chosen);}
        s<<"ARRANGEMENT   /   positions in frames\n";
        for(const auto& t:p.tracks()) if(t.id!=selection) lane(t);
        for(const auto& b:graph.buses()) {
            s<<"Aux "<<b.id.value<<"    balance "<<b.mix.balance.value<<"   ";
            channel(b.id,b.name,b.mix,b.outputDestination); inserts(b.inserts);
        }
        s<<"Master    "<<p.masterMix().gain.value<<" dB\n";
        inserts(p.masterInserts());
        s<<"\nTEMPO AND METER\n";
        for(const auto& e:p.musicalTime().tempo.events)
            s<<"Quarter "<<1+static_cast<double>(e.tick.value)/musical::ppq<<"   "<<e.bpm.value<<" BPM\n";
        for(const auto& e:p.musicalTime().signatures.events)
            s<<"Bar "<<1+e.bar.value<<"   "<<e.signature.numerator<<"/"<<e.signature.denominator<<"\n";
        s<<"\nMARKERS   /   frames\n";
        for(const auto& m : p.markers()) s<<m.frame.value<<"    "<<m.name<<"\n";
        body.setText(juce::String{s.str()},false);
        body.setCaretPosition(0);
    }
private:
    juce::TextEditor body;
    std::uint64_t revision{UINT64_MAX};
    std::optional<tracks::TrackId> selected;
};
} // namespace vitadaw::platform::juce_adapter
