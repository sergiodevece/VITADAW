#pragma once
#include "vitadaw/application/DawApplication.h"
#include "vitadaw/commands/CommandDispatcher.h"
#include <juce_gui_basics/juce_gui_basics.h>

namespace vitadaw::platform::juce_adapter {

// All controls use the same commands as the timeline. No widget or retained
// route pointer crosses into the audio thread, even while the graph changes.
class MixerPanel final : public juce::Component {
    using Target = processors::InsertTarget;
    class AutomationEditor final : public juce::Component {
    public:
        AutomationEditor(const tracks::AudioTrack& track, bool hasRange,
                         std::function<void(commands::SetTrackAutomation)> action) {
            for (auto* c : std::initializer_list<juce::Component*>{&hint,&gain,&pan,&apply,&clear})
                addAndMakeVisible(*c);
            hint.setText(hasRange ? "Ramp from frame 0 to the applied end locator" :
                                   "Use Set loop to define the end locator first",juce::dontSendNotification);
            gain.setRange(-100,12,0.1);
            gain.setSkewFactorFromMidPoint(-15);
            gain.setTextValueSuffix(" dB");
            gain.setTitle("End gain");
            pan.setRange(-1,1,0.01);
            pan.setTextValueSuffix(" pan");
            pan.setTitle("End pan");
            gain.setValue(track.automation ? track.automation->gain.value : track.mix.gain.value,juce::dontSendNotification);
            pan.setValue(track.automation ? track.automation->pan.value : track.mix.pan.value,juce::dontSendNotification);
            apply.setEnabled(hasRange);
            clear.setEnabled(track.automation.has_value());
            apply.onClick=[this,action,id=track.id] {
                action({id,{static_cast<float>(gain.getValue())},{static_cast<float>(pan.getValue())},false});
                dismiss();
            };
            clear.onClick=[this,action,id=track.id] {action({id,{},{},true});dismiss();};
            setSize(350,146);
        }
        void resized() override {
            auto r=getLocalBounds().reduced(8);
            hint.setBounds(r.removeFromTop(30));
            gain.setBounds(r.removeFromTop(35));
            pan.setBounds(r.removeFromTop(35));
            clear.setBounds(r.removeFromRight(100).reduced(2));
            apply.setBounds(r.reduced(2));
        }
    private:
        void dismiss() {
            if (auto* box=findParentComponentOfClass<juce::CallOutBox>()) box->dismiss();
        }
        juce::Label hint;
        juce::Slider gain,pan;
        juce::TextButton apply{"Apply target"},clear{"Clear"};
    };
    class Strip final : public juce::Component {
    public:
        Strip(MixerPanel& owner, Target target) : mixer(owner), node(target) {
            for (auto* c : std::initializer_list<juce::Component*>{
                    &name, &gain, &pan, &mute, &solo, &route, &fx, &send, &level})
                addAndMakeVisible(*c);
            if (const auto* t=std::get_if<tracks::TrackId>(&node)) {
                addAndMakeVisible(automation);
                automation.onClick=[this,id=*t] {
                    const auto* track=mixer.app.project().findTrack(id);
                    if (!track) return;
                    const auto revision=mixer.app.timelineRevision();
                    juce::Component::SafePointer<Strip> safe{this};
                    auto editor=std::make_unique<AutomationEditor>(*track,
                        mixer.app.project().loopRange().has_value(),[safe,revision](const auto& cmd){
                            if(safe && safe->mixer.app.timelineRevision()==revision) safe->apply(cmd);
                        });
                    juce::CallOutBox::launchAsynchronously(std::move(editor),automation.getScreenBounds(),nullptr);
                };
            }
            name.setJustificationType(juce::Justification::centred);
            name.setFont(juce::FontOptions{13.0F, juce::Font::bold});
            name.setInterceptsMouseClicks(false, false);
            const auto master = std::holds_alternative<processors::MasterTarget>(node);
            for (auto* c : std::initializer_list<juce::Component*>{
                    &pan, &mute, &solo, &route, &send, &level})
                c->setVisible(!master);
            for (auto* slider : {&gain, &level}) {
                slider->setRange(-100, 12, 0.1);
                slider->setSkewFactorFromMidPoint(-15);
                slider->setDoubleClickReturnValue(true, 0);
                slider->setTextValueSuffix(" dB");
                slider->setScrollWheelEnabled(false);
            }
            gain.setTitle("Channel gain");
            gain.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 82, 20);
            level.setTitle("Selected send level");
            level.setTextBoxStyle(juce::Slider::TextBoxRight, false, 66, 20);
            pan.setTitle("Pan / balance");
            pan.setRange(-1, 1, 0.01);
            pan.setDoubleClickReturnValue(true, 0);
            pan.setScrollWheelEnabled(false);
            pan.setTextBoxStyle(juce::Slider::TextBoxRight, false, 49, 20);
            mute.setColour(juce::TextButton::buttonOnColourId, juce::Colour{0xffb03f52});
            solo.setColour(juce::TextButton::buttonOnColourId, juce::Colour{0xff986524});
            gain.onValueChange = [this] {
                const mixer::GainDb g{static_cast<float>(gain.getValue())};
                if (auto* t = std::get_if<tracks::TrackId>(&node)) apply(commands::SetTrackGain{*t, g});
                else if (auto* b = std::get_if<routing::BusId>(&node)) apply(commands::SetBusGain{*b, g});
                else apply(commands::SetMasterGain{g});
            };
            pan.onValueChange = [this] {
                const mixer::Pan p{static_cast<float>(pan.getValue())};
                if (auto* t = std::get_if<tracks::TrackId>(&node)) apply(commands::SetTrackPan{*t, p});
                if (auto* b = std::get_if<routing::BusId>(&node)) apply(commands::SetBusPan{*b, p});
            };
            mute.onClick = [this] {
                if (auto* t = std::get_if<tracks::TrackId>(&node)) apply(commands::SetTrackMute{*t, !mute.getToggleState()});
                if (auto* b = std::get_if<routing::BusId>(&node)) apply(commands::SetBusMute{*b, !mute.getToggleState()});
            };
            solo.onClick = [this] {
                if (auto* t = std::get_if<tracks::TrackId>(&node)) apply(commands::SetTrackSolo{*t, !solo.getToggleState()});
                if (auto* b = std::get_if<routing::BusId>(&node)) apply(commands::SetBusSolo{*b, !solo.getToggleState()});
            };
            route.onClick = [this] { routingMenu(false); };
            send.onClick = [this] { routingMenu(true); };
            level.onValueChange = [this] {
                if (selected.isValid())
                    apply(commands::SetSendLevel{selected, {static_cast<float>(level.getValue())}});
            };
            fx.onClick = [this] { if (mixer.editInserts) mixer.editInserts(node); };
        }

        Target nodeId() const { return node; }
        void refresh() {
            const auto& project = mixer.app.project();
            const auto& graph = project.routing();
            routing::OutputDestination output;
            const processors::InsertChain* chain{};
            auto mix = [&](const std::string& n, mixer::GainDb g, mixer::Pan p, bool m, bool s) {
                name.setText(n, juce::dontSendNotification);
                if (!gain.isMouseButtonDown()) gain.setValue(g.value, juce::dontSendNotification);
                if (!pan.isMouseButtonDown()) pan.setValue(p.value, juce::dontSendNotification);
                mute.setToggleState(m, juce::dontSendNotification);
                solo.setToggleState(s, juce::dontSendNotification);
            };
            if (auto* t = std::get_if<tracks::TrackId>(&node)) {
                const auto* track = project.findTrack(*t);
                if (!track) return;
                mix(track->name, track->mix.gain, track->mix.pan, track->mix.muted, track->mix.solo);
                automation.setToggleState(track->automation.has_value(),juce::dontSendNotification);
                automation.setButtonText(track->automation ? "Automation on" : "Automation");
                chain = &track->inserts;
                if (const auto* r = graph.findTrackRoute(*t)) output = r->destination;
            } else if (auto* b = std::get_if<routing::BusId>(&node)) {
                const auto* bus = graph.findBus(*b);
                if (!bus) return;
                mix(bus->name, bus->mix.gain, bus->mix.balance, bus->mix.muted, bus->mix.solo);
                chain = &bus->inserts;
                output = bus->outputDestination;
            } else {
                mix("MASTER", project.masterMix().gain, {}, false, false);
                chain = &project.masterInserts();
            }
            fx.setButtonText("Inserts    " + juce::String(static_cast<int>(chain->processors.size())));
            const auto* dest = graph.findBus(output.bus);
            route.setButtonText("Out   /   " + juce::String(dest ? dest->name : "Master"));
            const routing::SendRoute* current{};
            for (const auto& s : graph.sends()) {
                if (!isSource(s)) continue;
                if (!current || s.id == selected) current = &s;
            }
            selected = current ? current->id : routing::SendId{};
            level.setEnabled(current != nullptr);
            if (!level.isMouseButtonDown())
                level.setValue(current ? current->mix.level.value : -100, juce::dontSendNotification);
            const auto* bus = current ? graph.findBus(current->destination) : nullptr;
            send.setButtonText(bus ? juce::String(current->mix.muted ? "Off   /   " :
                current->tapPoint == routing::SendTapPoint::preFaderPrePan ? "Pre   /   " : "Post   /   ") + bus->name
                : juce::String{"+ Send"});
        }
        void peak(mixer::StereoPeak value) {
            left = std::max(value.left, left * 0.90F);
            right = std::max(value.right, right * 0.90F);
            repaint(meter);
        }
        void resized() override {
            auto r = getLocalBounds().reduced(6, 6);
            name.setBounds(r.removeFromTop(23));
            route.setBounds(r.removeFromTop(24));
            r.removeFromTop(3);
            fx.setBounds(r.removeFromTop(24));
            r.removeFromTop(3);
            send.setBounds(r.removeFromTop(23));
            level.setBounds(r.removeFromTop(24));
            pan.setBounds(r.removeFromTop(25));
            auto buttons = r.removeFromTop(25);
            mute.setBounds(buttons.removeFromLeft(buttons.getWidth()/2).reduced(1,0));
            solo.setBounds(buttons.reduced(1,0));
            automation.setBounds(r.removeFromTop(23).reduced(0,1));
            meter = r.removeFromRight(19).withTrimmedBottom(23).reduced(1,7);
            gain.setBounds(r);
        }
        void paint(juce::Graphics& g) override {
            const auto accent = std::holds_alternative<tracks::TrackId>(node) ? 0xff61d4bf :
                                std::holds_alternative<routing::BusId>(node) ? 0xffaf9dfc : 0xffffbc73;
            g.setColour(juce::Colour{0xff232831});
            g.fillRoundedRectangle(getLocalBounds().toFloat().reduced(1,1), 5);
            g.setColour(juce::Colour{accent});
            g.fillRect(4,1,getWidth()-8,3);
            auto bar = [&](int x, float p) {
                const auto db = 20.0F * std::log10(std::max(p, 0.001F));
                const auto h = juce::roundToInt(meter.getHeight()*std::clamp((db+60.0F)/60.0F,0.0F,1.0F));
                g.setColour(juce::Colour{0xff10151c});
                g.fillRect(x,meter.getY(),7,meter.getHeight());
                g.setColour(juce::Colour{p >= 1 ? 0xffff645f : p > 0.7F ? 0xfff9c267 : 0xff57d7af});
                g.fillRect(x,meter.getBottom()-h,7,h);
            };
            bar(meter.getX(),left);
            bar(meter.getX()+9,right);
        }
    private:
        bool isSource(const routing::SendRoute& s) const {
            return std::visit([&](auto id){return node == Target{id};}, s.source);
        }
        void apply(const commands::Command& c) {
            mixer.issue(c);
            refresh();
        }
        void routingMenu(bool sends) {
            const auto& graph = mixer.app.project().routing();
            juce::PopupMenu menu;
            juce::Component::SafePointer<Strip> safe{this};
            if (!sends) {
                menu.addItem("Master", [safe]{ if(safe) safe->routeTo({}); });
            } else {
                for (const auto& s : graph.sends()) if (isSource(s)) {
                    const auto* bus = graph.findBus(s.destination);
                    if (bus) menu.addItem(juce::String{bus->name} +
                        (s.tapPoint == routing::SendTapPoint::preFaderPrePan ? " / pre" : " / post"),
                        true, s.id == selected, [safe,id=s.id]{
                            if (safe) { safe->selected = id; safe->refresh(); }
                        });
                }
                if (auto* current = graph.findSend(selected)) {
                    menu.addItem(current->mix.muted ? "Enable send" : "Mute send",
                        [safe,id=selected,m=current->mix.muted]{ if(safe) safe->apply(commands::SetSendMute{id,!m}); });
                    menu.addItem("Remove send", [safe,id=selected]{ if(safe) safe->apply(commands::RemoveSend{id}); });
                }
                menu.addSeparator();
            }
            for (const auto& b : graph.buses()) {
                if (node == Target{b.id}) continue;
                if (!sends) menu.addItem(b.name,[safe,id=b.id]{ if(safe) safe->routeTo(id); });
                else for (bool pre : {false,true})
                    menu.addItem(juce::String(pre ? "Add pre  /  " : "Add post  /  ") + b.name,
                        [safe,id=b.id,pre]{ if(safe) safe->addSend(id,pre); });
            }
            if (menu.getNumItems() == 0) menu.addItem(1,"Create an aux first",false);
            menu.showMenuAsync(juce::PopupMenu::Options{}.withTargetComponent(sends ? send : route));
        }
        void routeTo(routing::BusId id) {
            const auto dest = id.isValid() ? routing::OutputDestination::toBus(id) : routing::OutputDestination::master();
            if (auto* t = std::get_if<tracks::TrackId>(&node)) apply(commands::SetTrackOutputDestination{*t,dest});
            if (auto* b = std::get_if<routing::BusId>(&node)) apply(commands::SetBusOutputDestination{*b,dest});
        }
        void addSend(routing::BusId id, bool pre) {
            const auto tap = pre ? routing::SendTapPoint::preFaderPrePan : routing::SendTapPoint::postFaderPostPan;
            if (auto* t = std::get_if<tracks::TrackId>(&node)) apply(commands::AddTrackSend{*t,id,tap,{-12}});
            if (auto* b = std::get_if<routing::BusId>(&node)) apply(commands::AddBusSend{*b,id,tap,{-12}});
            for (const auto& s : mixer.app.project().routing().sends())
                if (isSource(s) && s.destination==id && s.tapPoint==tap) selected=s.id;
            refresh();
        }
        MixerPanel& mixer;
        Target node;
        routing::SendId selected{};
        juce::Label name;
        juce::TextButton mute{"Mute"}, solo{"Solo"}, fx, route, send, automation;
        juce::Slider gain{juce::Slider::LinearVertical,juce::Slider::TextBoxBelow}, pan, level;
        juce::Rectangle<int> meter;
        float left{},right{};
    };
public:
    explicit MixerPanel(application::DawApplication& a) : app(a), master(*this, processors::MasterTarget{}) {
        addAndMakeVisible(view);
        addAndMakeVisible(master);
        view.setViewedComponent(&channels,false);
        view.setScrollBarsShown(false,true);
        view.setScrollBarThickness(14);
    }
    std::function<void(const commands::Command&)> issue;
    std::function<void(Target)> editInserts;
    void resized() override {
        auto r=getLocalBounds();
        master.setBounds(r.removeFromRight(136).withTrimmedBottom(16));
        view.setBounds(r);
        const int h=std::max(0,r.getHeight()-16);
        channels.setSize(138*static_cast<int>(strips.size()),h);
        int x=0;
        for(auto& c:strips) { c->setBounds(x,0,136,h); x+=138; }
    }
    void update(const mixer::MeterSnapshot& m) {
        if (!isVisible()) return;
        const auto& project = app.project();
        if (revision!=app.timelineRevision()) {
            revision=app.timelineRevision();
            std::size_t n=0;
            auto add = [&](Target node) {
                if(n>=strips.size()) strips.emplace_back();
                if(!strips[n] || strips[n]->nodeId()!=node) {
                    strips[n]=std::make_unique<Strip>(*this,node);
                    channels.addAndMakeVisible(*strips[n]);
                }
                strips[n++]->refresh();
            };
            for(const auto& t:project.tracks()) add(t.id);
            for(const auto& b:project.routing().buses()) add(b.id);
            strips.resize(n);
            master.refresh();
            resized();
        }
        master.peak(m.master);
        for(auto& strip:strips) {
            const auto id=strip->nodeId();
            mixer::StereoPeak peak{};
            if(const auto* t=std::get_if<tracks::TrackId>(&id)) {
                for(std::size_t i=0;i<m.trackCount && i<m.tracks.size();++i)
                    if(m.tracks[i].track==*t) {peak=m.tracks[i].peak; break;}
            } else if(const auto* b=std::get_if<routing::BusId>(&id)) {
                for(std::size_t i=0;i<m.busCount && i<m.buses.size();++i)
                    if(m.buses[i].bus==*b) {peak=m.buses[i].peak; break;}
            }
            strip->peak(peak);
        }
    }
private:
    application::DawApplication& app;
    juce::Component channels;
    juce::Viewport view;
    Strip master;
    std::vector<std::unique_ptr<Strip>> strips;
    std::uint64_t revision{std::numeric_limits<std::uint64_t>::max()};
};
} // namespace vitadaw::platform::juce_adapter
