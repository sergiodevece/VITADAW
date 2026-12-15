#pragma once

// Included with the existing opt-in JUCE smoke. FakeControl accepts
// processor edits but deliberately refuses track and send mix publication.
void studioChannelSmoke() {
    using namespace platform::juce_adapter;
    juce::ScopedJuceInitialiser_GUI gui;
    FakeControl engine;
    application::DawApplication app{engine,timeline::SampleRate{48000.0}};
    app.enableStudioMixHistory();
    commands::CommandDispatcher dispatcher{app};
    auto commit=[&](const commands::Command& c) {
        check(accepted(dispatcher.dispatch(c)),"channel fixture command failed");
    };
    commit(commands::AddAudioTrack{"Channel"});
    const auto track=app.project().tracks().front().id;

    // Look up actual JUCE children, including buttons in the scrollable list.
    auto button=[](juce::Component& parent,const juce::String& text)->juce::Button* {
        auto find=[&](auto&& self,juce::Component& p)->juce::Button* {
            for (auto* child:p.getChildren()) if (child->isVisible()) {
                auto* b=dynamic_cast<juce::Button*>(child);
                if (b && (b->getButtonText()==text || b->getTitle()==text)) return b;
                if (auto* nested=self(self,*child)) return nested;
            }
            return nullptr;
        };
        return find(find,parent);
    };
    auto click=[&](juce::Component& parent,const juce::String& text) {
        auto* b=button(parent,text);
        check(b && b->isEnabled() && b->onClick && b->getWantsKeyboardFocus(),
              "channel button must be visible, functional and focusable");
        b->onClick();
    };
    console::InsertStrip inserts{app};
    inserts.setSize(180,96);
    processors::ProcessorInstanceId opened;
    inserts.editInstance=[&](auto target,auto id) {
        check(target==processors::InsertTarget{track},"editor must receive this track");
        opened=id;
    };
    inserts.issue=commit;
    for (int n=0; n<=8; ++n) {
        if(n) commit(commands::AddProcessor{track,{processors::internalGainProcessorType}});
        inserts.refresh(track);
        check((button(inserts,"+ Insert")!=nullptr)==(n<8),"ordinary add button threshold");
        check(inserts.preferredHeight(4)==24*std::min(n+1,4),"inserts grow to a scrollable viewport");
    }
    const auto original=app.project().findTrack(track)->inserts;
    click(inserts,"2  Gain");
    check(opened==original.processors[1].id,"name opens second of eight identical types");
    InsertPanel rack{dispatcher,app,track,opened};
    check(!button(rack,"+ Gain"),"rack obeys same add threshold");
    juce::Slider* control{};
    for(auto* child:rack.getChildren())
        if(auto* s=dynamic_cast<juce::Slider*>(child);s && s->isVisible() && s->getName()=="Gain")
            control=s;
    check(control,"direct editor exposes gain parameter");
    control->setValue(-6.,juce::sendNotificationSync);
    check(app.project().findProcessor(opened)->parameters.front().value==-6.f &&
          app.project().findProcessor(original.processors[0].id)->parameters.front().value==0.f,
          "editing by ID must leave the other instance untouched");
    click(rack,"Up");
    inserts.refresh(track);
    click(inserts,"1  Gain");
    check(opened==original.processors[1].id,"editor follows the moved instance");
    click(inserts,"Bypass 1  Gain");
    check(app.project().findProcessor(opened)->bypassed,"strip bypass targets the moved instance");
    click(inserts,"Enable 1  Gain");
    check(!app.project().findProcessor(opened)->bypassed,"strip re-enable");
    click(rack,"Remove");
    click(rack,"Confirm");
    inserts.refresh(track);
    check(!app.project().findProcessor(opened) && button(inserts,"+ Insert"),"add returns after removal");

    for(int i=1;i<=9;++i) {
        commit(commands::AddBus{"Aux "+std::to_string(i)});
        const auto bus=app.project().routing().buses().back().id;
        commit(commands::AddTrackSend{track,bus,i%2 ? routing::SendTapPoint::preFaderPrePan
            : routing::SendTapPoint::postFaderPostPan,{-float(i)}});
    }
    const auto before=app.project().routing().sends();
    const auto revision=app.timelineRevision();
    console::DialLook dials;
    console::SendStrip sends{app,dials};
    sends.setSize(180,156);
    std::optional<commands::SetSendLevel> requested;
    sends.issue=[&](const commands::Command& command) {
        const auto* change=std::get_if<commands::SetSendLevel>(&command);
        check(change && !accepted(dispatcher.dispatch(command)),"fake rejects a real send level edit");
        requested=*change;
    };
    sends.refresh(track);
    click(sends,">"); click(sends,">");
    check(button(sends,"Aux 9") && !button(sends,"Aux 1") && !requested &&
          app.timelineRevision()==revision && before==app.project().routing().sends(),
          "navigation alone leaves all nine sends and history intact");
    juce::Slider* level{};
    for (auto* child:sends.getChildren())
        if (auto* s=dynamic_cast<juce::Slider*>(child);s && s->isVisible()) level=s;
    check(level && level->getSliderStyle()==juce::Slider::RotaryHorizontalVerticalDrag &&
          std::abs(level->getValue()+9.)<0.0001,"ninth send has its own rotary dial");
    level->setValue(-12.5,juce::sendNotificationSync);
    check(requested && requested->send==before[8].id && requested->level.value==-12.5f &&
          std::abs(level->getValue()+9.)<0.0001 && before==app.project().routing().sends(),
          "failed publication rolls back the correct send");
    click(sends,"<");
    check(button(sends,"Aux 5") && button(sends,"Aux 8"),"second bank shows sends five to eight");
    console::ChannelSwitches switches{app};
    switches.setSize(180,25);
    bool inverted{};
    switches.issue=[&](const commands::Command& command) {
        if (const auto* c=std::get_if<commands::SetTrackPolarity>(&command)) {
            inverted=c->track==track && c->inverted;
            check(!accepted(dispatcher.dispatch(command)),"fake refuses polarity publication");
        } else commit(command);
        switches.refresh(track);
    };
    switches.refresh(track);
    click(switches,juce::String::fromUTF8("Ø+"));
    check(inverted && button(switches,juce::String::fromUTF8("Ø+")) &&
          !app.project().findTrack(track)->mix.polarityInverted,"polarity rollback reflects the model");
    click(switches,"REC");
    check(app.armedTrack()==track,"per-track record arm");
    click(switches,"Arm");
    check(!app.armedTrack(),"per-track disarm");
    std::cout << "PASS direct insert, channel switches and stable-ID send controls\n";
}
