#pragma once
#include "vitadaw/platform/juce/StudioControls.h"
#include "vitadaw/platform/juce/StudioChannelSwitches.h"
#include "vitadaw/platform/juce/StudioSendStrip.h"
#include "vitadaw/platform/juce/StudioTrackColour.h"
#include "vitadaw/platform/juce/TimelineComponent.h"
#include "vitadaw/processors/AudioPro.h"
#include <charconv>
namespace vitadaw::platform::juce_adapter {
// A view of the current selection. Each callback resolves an ID against the
// current project. Never keep a pointer across a transactional command.
class ChannelInspector final : public juce::Component {
public:
    std::function<void(const commands::Command&)> issue;
    std::function<void(tracks::TrackId)> openRack;
    console::InsertStrip::OpenInstance editInstance;
    std::function<void(juce::String)> warn;
    ChannelInspector(application::DawApplication& a,TimelineComponent& t):app(a),timelineView(t),rack(a),sends(a,dials),switches(a) {
        for(auto* c:std::initializer_list<juce::Component*>{&name,&out,&sends,&rack,&gain,&pan,&position,&length,&fadeIn,&fadeOut,
                &switches,&switches.input,&fxTab,&sendTab})
            addAndMakeVisible(c);
        name.setEditable(false,true,false);name.setFont(juce::FontOptions{16.f,juce::Font::bold});
        name.setTooltip("Double-click to rename track");
        name.onTextChange=[this]{
            if(auto* t=track())issue(commands::SetTrackIdentity{t->id,name.getText().trim().toStdString(),t->colour});
        };
        auto slider=[](juce::Slider& s,double lo,double hi,double step,juce::String unit){
            s.setSliderStyle(juce::Slider::LinearHorizontal);s.setTextBoxStyle(juce::Slider::TextBoxRight,false,71,22);
            s.setRange(lo,hi,step);s.setTextValueSuffix(unit);s.setDoubleClickReturnValue(true,0);
            s.setScrollWheelEnabled(false);
        };
        slider(gain,-100,12,.1," dB");gain.setSkewFactorFromMidPoint(-12);
        slider(pan,-1,1,.01,"");
        for(auto* s:{&gain,&pan}){
            s->onDragStart=[this]{app.beginMixGesture();};
            s->onDragEnd=[this]{app.endMixGesture();};
        }
        gain.setTitle("Channel level");pan.setTitle("Pan or balance");
        gain.onValueChange=[this]{if(auto* t=track())issue(commands::SetTrackGain{t->id,{float(gain.getValue())}});};
        pan.onValueChange=[this]{if(auto* t=track())issue(commands::SetTrackPan{t->id,{float(pan.getValue())}});};
        rack.rack=[this](auto target){
            if (const auto* id=std::get_if<tracks::TrackId>(&target);id && openRack) openRack(*id);
        };
        rack.issue=[this](const auto& c){issue(c);};
        rack.editInstance=[this](auto target,auto id){if(editInstance) editInstance(target,id);};
        switches.issue=[this](const auto& c){issue(c);refresh();};
        sends.issue=[this](const auto& c){issue(c);};
        out.onClick=[this]{route();};
        fxTab.onClick=[this]{preferSends=false;wantFx=!rack.isVisible();resized();};
        sendTab.onClick=[this]{preferSends=true;wantSends=!sends.isVisible();resized();};
        fxTab.setTooltip("Show or hide inserts");
        sendTab.setTooltip("Show or hide sends");
        int n=0;
        for(auto* c:{&position,&length,&fadeIn,&fadeOut}){
            c->setJustification(juce::Justification::centred);c->setInputRestrictions(13,"0123456789.");
            c->setSelectAllWhenFocused(true);
            c->setFont(juce::FontOptions{12.3f});
            c->setTitle(juce::StringArray{"Start (seconds)","Duration (seconds)","Fade in (ms)","Fade out (ms)"}[n]);
            c->setTooltip(c->getTitle()+"   /   Return to apply");
            c->onFocusLost=[this]{refresh();};
            c->onEscapeKey=[this,c]{c->giveAwayKeyboardFocus();refresh();};
            c->onReturnKey=[this,c,n]{
                const auto* clip=timelineView.selectedRegion();
                if(!clip||clip->id!=selectedClip) return;
                // An unchanged rounded field must not shift an edit or create history.
                if(c->getText().trim()==displayed[static_cast<std::size_t>(n)]){
                    c->giveAwayKeyboardFocus();refresh();return;
                }
                const auto raw=c->getText().trim().toStdString();
                if(raw.empty()||raw=="."||raw.find('.')!=raw.rfind('.'))return warn("Enter a number with one decimal point at most.");
                const auto frames=c->getText().getDoubleValue()*app.project().sampleRate().hertz()/(n<2?1.:1000.);
                if(!std::isfinite(frames)||frames>1.e13) return warn("Time is outside the editable range.");
                auto rounded=std::llround(frames);
                if(n==0)issue(commands::MoveClip{clip->id,{rounded}});
                if(n==1)issue(commands::TrimClipRight{clip->id,{clip->projectStart.value+rounded}});
                using E=commands::EditRegionGain;
                if(n>=2)issue(E{{clip->id},n==2?E::Mode::fadeIn:E::Mode::fadeOut,frames});
                c->giveAwayKeyboardFocus(); refresh();
            };++n;
        }
    }
    void refresh(){
        if(!isVisible())return;
        auto* t=track();
        const auto* c=timelineView.selectedRegion();
        bool current=t!=nullptr,hasClip=current&&c!=nullptr;
        if(c&&t) hasClip=std::any_of(t->clips.begin(),t->clips.end(),[&](auto& region){return region.id==c->id;});
        const bool structure=current!=hasTrack||hasClip!=region;
        hasTrack=current;region=hasClip;
        if(structure)resized();
        if(!t)return;
        if(!name.isBeingEdited())name.setText(t->name,juce::dontSendNotification);
        auto colour=trackColour(*t);
        if(colour!=accent){accent=colour;repaint();}
        switches.refresh(t->id);
        const auto& graph=app.project().routing();
        const auto* r=graph.findTrackRoute(t->id);
        const auto* bus=r?graph.findBus(r->destination.bus):nullptr;
        out.setButtonText(bus?juce::String(bus->name):juce::String("Master"));
        out.setEnabled(console::topologyEditable(app));
        rack.refresh(t->id);
        sends.refresh(t->id);
        if (rackHeight!=rack.preferredHeight(4) || sendHeight!=sends.preferredHeight()) resized();
        if(!gain.isMouseButtonDown()&&!gain.hasKeyboardFocus(true))gain.setValue(t->mix.gain.value,juce::dontSendNotification);
        if(!pan.isMouseButtonDown()&&!pan.hasKeyboardFocus(true))pan.setValue(t->mix.pan.value,juce::dontSendNotification);
        if(hasClip) {
            const auto hz=app.project().sampleRate().hertz();
            auto set=[&](std::size_t index,juce::TextEditor& e,double v,int places){
                if(c->id!=selectedClip||!e.hasKeyboardFocus(true)){
                    const auto text=juce::String(v,places);
                    displayed[index]=text;
                    if(text!=e.getText())e.setText(text,false);
                }
            };
            set(0,position,c->projectStart.value/hz,6);set(1,length,c->duration.value/hz,6);
            set(2,fadeIn,1000.*c->envelope.fadeIn/hz,3);set(3,fadeOut,1000.*c->envelope.fadeOut/hz,3);
            selectedClip=c->id;
        }
    }
    void resized() override {
        const int w=getWidth()-20,h=(w-6)/2;
        for(auto* c:std::initializer_list<juce::Component*>{&name,&out,&gain,&pan,&switches,&switches.input,&fxTab,&sendTab})
            c->setVisible(hasTrack);
        for(auto* c:{&position,&length,&fadeIn,&fadeOut}) c->setVisible(region);
        name.setBounds(9,4,w,26);
        switches.input.setBounds(10,46,h,23);
        out.setBounds(16+h,46,h,23);
        switches.setBounds(9,72,w+2,24);
        gain.setBounds(46,98,w-36,23);
        pan.setBounds(46,122,w-36,23);
        fxTab.setBounds(10,150,h,23);
        sendTab.setBounds(16+h,150,h,23);
        rackHeight=rack.preferredHeight(4);
        sendHeight=sends.preferredHeight();
        const int available=getHeight()-177-(region ? 106 : 44);
        // Keep access to the four precise region fields on compact displays.
        // When the sections cannot coexist, the last requested one wins.
        const bool tabs=wantFx && wantSends && available<rack.preferredHeight(2)+sendHeight+4;
        const bool fxOpen=hasTrack && wantFx && (!tabs || !preferSends);
        const bool sendsOpen=hasTrack && wantSends && (!tabs || preferSends);
        rack.setVisible(fxOpen);
        sends.setVisible(sendsOpen);
        fxTab.setToggleState(fxOpen,juce::dontSendNotification);
        sendTab.setToggleState(sendsOpen,juce::dontSendNotification);
        int y=177;
        if(fxOpen) {
            const auto used=std::max(0,std::min(rackHeight,available-(sendsOpen?sendHeight+4:0)));
            rack.setBounds(10,y,w,used); y+=used+4;
        }
        if(sendsOpen) {
            sends.setBounds(10,y,w,sendHeight); y+=sendHeight+4;
        }
        regionY=y;
        position.setBounds(10,y+34,h,22);
        length.setBounds(16+h,y+34,h,22);
        fadeIn.setBounds(10,y+76,h,22);
        fadeOut.setBounds(16+h,y+76,h,22);
        repaint();
    }

    void paint(juce::Graphics& g) override {
        g.fillAll(console::panel);
        g.setColour(console::edge);g.drawVerticalLine(getWidth()-1,0,getHeight());
        auto label=[&](juce::String text,int y,int x=11){
            studio::caption(g,text,{x,y,getWidth()-x-8,16},11.f);
        };
        g.setColour(accent);g.fillRect(0,0,getWidth()-1,2);
        if(!hasTrack){label("Select a track to edit",40);return;}
        label("INPUT",29);label("OUTPUT",29,getWidth()/2+4);
        label("VOL",101);label("PAN",125);
        g.setColour(console::edge);g.drawHorizontalLine(regionY,0,getWidth()-1);
        label("REGION",regionY+1);
        if(!region){
            studio::caption(g,"Select a region on the timeline",{11,regionY+17,getWidth()-18,22},12,studio::soft,false);
            return;
        }
        label("START  /  s",regionY+17);label("LENGTH  /  s",regionY+17,getWidth()/2+4);
        label("FADE IN  /  ms",regionY+59);label("FADE OUT  /  ms",regionY+59,getWidth()/2+4);
    }
private:
    const tracks::AudioTrack* track() const {
        auto id=timelineView.selectedTrackId();
        return id?app.project().findTrack(*id):nullptr;
    }
    void route() {
        const auto* t=track();if(!t)return;
        auto id=t->id;juce::PopupMenu m;
        juce::Component::SafePointer<ChannelInspector> safe{this};
        const auto action=[safe,id](routing::OutputDestination output) {
            return [safe,id,output] {
                if(safe && safe->timelineView.selectedTrackId()==id)
                    safe->issue(commands::SetTrackOutputDestination{id,output});
            };
        };
        m.addItem("Master output",action(routing::OutputDestination::master()));
        for(const auto& b:app.project().routing().buses())
            m.addItem(b.name,action(routing::OutputDestination::toBus(b.id)));
        m.showMenuAsync(juce::PopupMenu::Options{}.withTargetComponent(out));
    }
    application::DawApplication& app;
    TimelineComponent& timelineView;
    console::DialLook dials;
    console::InsertStrip rack;
    console::SendStrip sends;
    console::ChannelSwitches switches;
    juce::Label name;juce::TextButton out,fxTab{"Inserts"},sendTab{"Sends"};
    int rackHeight{},sendHeight{},regionY{};
    bool wantFx{true},wantSends{true},preferSends{};
    juce::Slider gain,pan;juce::TextEditor position,length,fadeIn,fadeOut;
    std::array<juce::String,4> displayed;
    clips::ClipId selectedClip{};
    bool hasTrack{},region{};
    juce::Colour accent{studio::teal};
};
}
