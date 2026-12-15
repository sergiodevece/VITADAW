#pragma once
#include "vitadaw/application/DawApplication.h"
#include "vitadaw/commands/CommandDispatcher.h"
#include "vitadaw/platform/juce/StudioChannelSwitches.h"
#include "vitadaw/platform/juce/StudioSendStrip.h"
#if __has_include("vitadaw/platform/juce/StudioTrackColour.h")
#include "vitadaw/platform/juce/StudioTrackColour.h"
#endif
#include "vitadaw/processors/AudioPro.h"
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
    class Strip final : public juce::Component, public juce::SettableTooltipClient {
    public:
        Strip(MixerPanel& owner, Target target) : mixer(owner), node(target), fx(owner.app),
            sends(owner.app,owner.dials), switches(owner.app) {
            for (auto* c : std::initializer_list<juce::Component*>{
                    &name, &gain, &pan, &switches, &route, &fx, &sends, &meter})
                addAndMakeVisible(*c);
            if (const auto* t=std::get_if<tracks::TrackId>(&node)) {
                addAndMakeVisible(switches.input);
                addAndMakeVisible(automation);
                automation.setTooltip("Edit channel automation");
                automation.onClick=[this,id=*t] {
                    const auto* track=mixer.app.project().findTrack(id);
                    if (!track) return;
                    if (mixer.editAutomation) { mixer.editAutomation(id); return; }
                    if (hasCurve(*track)) return;
                    const auto revision=mixer.app.timelineRevision();
                    juce::Component::SafePointer<Strip> safe{this};
                    auto editor=std::make_unique<AutomationEditor>(*track,
                        mixer.app.project().loopRange().has_value(),[safe,revision](const auto& cmd){
                            if(safe && safe->mixer.app.timelineRevision()==revision) safe->apply(cmd);
                        });
                    juce::CallOutBox::launchAsynchronously(std::move(editor),automation.getScreenBounds(),nullptr);
                };
            }
            for(auto* b:{&route,&switches.input,&automation,&allPeaks,&monitorFx}) {
                b->setColour(juce::TextButton::buttonColourId,console::ink);
                b->setColour(juce::TextButton::textColourOffId,console::pale);
                b->setColour(juce::TextButton::textColourOnId,console::pale);
            }
            name.setJustificationType(juce::Justification::centredLeft);
            name.setFont(juce::FontOptions{13.0F, juce::Font::bold});
            name.setInterceptsMouseClicks(false, false);
            if (isTrack()) setMouseCursor(juce::MouseCursor::PointingHandCursor);
            const auto master = isMaster();
            if(master) {
                addAndMakeVisible(allPeaks);
                addChildComponent(monitorFx);
                allPeaks.setTooltip("Clear peak hold and overload indicators on all strips");
                allPeaks.onClick=[this]{ mixer.resetAllPeaks(); };
                monitorFx.setTooltip("Open the external effects browser for monitor processing");
                monitorFx.onClick=[this]{ if(mixer.editMonitorFX) mixer.editMonitorFX(); };
            }
            route.setTooltip("Choose the output bus");
            gain.setTooltip("Channel gain in dB. Double-click to return to unity.");
            pan.setTooltip("Drag left or right, or enter -1 to +1. Double-click to centre.");
            automation.setColour(juce::TextButton::buttonOnColourId,juce::Colour{0xff24635f});
            gain.setLookAndFeel(&mixer.dials);
            for (auto* c : std::initializer_list<juce::Component*>{&pan,&switches,&route,&sends})
                c->setVisible(!master);
            gain.setRange(-100, 12, 0.1);
            gain.setSkewFactorFromMidPoint(-15);
            gain.setDoubleClickReturnValue(true, 0);
            gain.setTextValueSuffix(" dB");
            gain.setScrollWheelEnabled(false);
            for(auto* s:{&gain,&pan}) {
                s->onDragStart=[this]{
                    if(!dragging) {
                        dragging=true;
                        gesture(mixer.app,true);
                    }
                };
                s->onDragEnd=[this]{ finishGesture(); };
            }
            gain.setTitle("Channel gain");
            gain.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 74, 20);
            pan.setTitle("Pan / balance");
            pan.setRange(-1, 1, 0.01);
            pan.setDoubleClickReturnValue(true, 0);
            pan.setScrollWheelEnabled(false);
            console::configureDial(pan,mixer.dials,console::mint,44,false);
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
            route.onClick = [this] { routingMenu(); };
            switches.issue = [this](const auto& c){apply(c);};
            sends.issue = [this](const auto& c){apply(c);};
            fx.issue = [this](const auto& c){apply(c);};
            fx.rack = [this](Target id){if(mixer.editInserts) mixer.editInserts(id);};
            fx.editInstance = [this](Target id,processors::ProcessorInstanceId instance){
                if(mixer.editInstance) mixer.editInstance(id,instance);
            };
        }

        ~Strip() override {
            finishGesture();
            for (auto* s:{&gain,&pan}) s->setLookAndFeel(nullptr);
        }

        Target nodeId() const { return node; }
        void resetPeak() { meter.reset(); }
        void setNumber(int n) { number=n; }
        bool isMaster() const { return std::holds_alternative<processors::MasterTarget>(node); }
        bool isTrack() const { return std::holds_alternative<tracks::TrackId>(node); }
        void mouseDown(const juce::MouseEvent&) override {
            if (const auto* t=std::get_if<tracks::TrackId>(&node); t && mixer.focusTrack)
                mixer.focusTrack(*t);
        }
        void setSelected(bool next) {
            if (highlighted!=next) { highlighted=next; repaint(); }
        }
        void refreshArm() { if (isTrack()) switches.refreshArm(); }
        int insertHeight() const { return fx.preferredHeight(4); }
        int sendHeight() const { return sends.preferredHeight(); }
        template<class Track>
        static bool hasCurve(const Track& track) {
            if constexpr (requires{track.automation->hasPoints();})
                return track.automation && track.automation->hasPoints();
            return false;
        }
        template<class Track>
        static bool isReading(const Track& track) {
            if constexpr (requires{track.automation->enabled;})
                return track.automation && track.automation->enabled;
            return track.automation.has_value();
        }
        void refresh() {
            const auto& project = mixer.app.project();
            const auto& graph = project.routing();
            routing::OutputDestination output;
            auto mix = [&](const std::string& n, mixer::GainDb g, mixer::Pan p) {
                name.setText(n, juce::dontSendNotification);
                setTooltipForName(n);
                if (!gain.isMouseButtonDown()) gain.setValue(g.value, juce::dontSendNotification);
                if (!pan.isMouseButtonDown()) pan.setValue(p.value, juce::dontSendNotification);
            };
            if (auto* t = std::get_if<tracks::TrackId>(&node)) {
                const auto* track = project.findTrack(*t);
                if (!track) return;
                mix(track->name, track->mix.gain, track->mix.pan);
                stereo=track->layout==media::AudioChannelLayout::stereo;
#if __has_include("vitadaw/platform/juce/StudioTrackColour.h")
                accent=trackColour(*track);
#else
                accent=(number%2==1) ? console::mint : console::iris;
#endif
                automation.setToggleState(isReading(*track),juce::dontSendNotification);
                automation.setEnabled(mixer.editAutomation || !hasCurve(*track));
                automation.setButtonText(!track->automation ? "Automation" :
                    isReading(*track) ? "Read" : "Auto off");
                if (const auto* r = graph.findTrackRoute(*t)) output = r->destination;
            } else if (auto* b = std::get_if<routing::BusId>(&node)) {
                const auto* bus = graph.findBus(*b);
                if (!bus) return;
                mix(bus->name, bus->mix.gain, bus->mix.balance);
                accent=console::iris;
                output = bus->outputDestination;
            } else {
                mix("MASTER", project.masterMix().gain, {});
                accent=console::gold;
                monitorFx.setVisible(static_cast<bool>(mixer.editMonitorFX));
            }
            fx.refresh(node);
            if (!isMaster()) {
                sends.refresh(node);
                switches.refresh(node);
                route.setEnabled(console::topologyEditable(mixer.app));
            }
            pan.setColour(juce::Slider::trackColourId,accent);
            gain.setColour(juce::Slider::trackColourId,accent);
            repaint();
            const auto* dest = graph.findBus(output.bus);
            route.setButtonText(dest ? dest->name : "Master");
            route.setTooltip("Output to " + route.getButtonText() + " (click to change)");
        }
        void peak(mixer::StereoPeak value) { meter.push(value); }

        void resized() override {
            auto r = getLocalBounds().reduced(8, 8);
            auto header=r.removeFromTop(25);
            name.setBounds(header.withTrimmedLeft(isMaster()?0:25));
            r.removeFromTop(4);
            auto io=r.removeFromTop(23);
            if (isTrack()) { switches.input.setBounds(io.removeFromLeft(io.getWidth()*43/100)); io.removeFromLeft(2); }
            route.setBounds(io);
            r.removeFromTop(4);
            auto toggles=r.removeFromTop(26);
            if (isMaster()) allPeaks.setBounds(toggles);
            else switches.setBounds(toggles);
            r.removeFromTop(4);
            fx.setBounds(r.removeFromTop(mixer.insertArea).withHeight(insertHeight()));
            r.removeFromTop(4);
            auto sendArea=r.removeFromTop(mixer.sendArea);
            if (isMaster()) monitorFx.setBounds(sendArea.removeFromTop(23));
            else sends.setBounds(sendArea);
            r.removeFromTop(2);
            pan.setBounds(r.removeFromTop(39).withTrimmedLeft(27));
            automation.setBounds(r.removeFromTop(22));
            r.removeFromTop(6);
            const auto meterWidth=isMaster()?48:35;
            meter.setBounds(r.removeFromRight(meterWidth));
            r.removeFromRight(2);
            gain.setBounds(r);
        }

        void paint(juce::Graphics& g) override {
            const auto b=getLocalBounds().toFloat().reduced(1,1);
            g.setColour(isMaster()?juce::Colour{0xff19261e}:console::panel);
            g.fillRoundedRectangle(b,5);
            g.setColour(highlighted?accent:console::edge);
            g.drawRoundedRectangle(b,5,highlighted?1.5f:.8f);
            g.setColour(accent);
            g.fillRect(6,1,getWidth()-12,3);
            if (highlighted) {
                g.setColour(accent.withAlpha(.12f));
                g.fillRect(2,4,getWidth()-4,30);
            }
            g.setFont(console::font(11.f,true));
            if (!isMaster()) {
                g.setColour(accent);
                g.drawText((isTrack() ? juce::String(number).paddedLeft('0',2) : "A"+juce::String(number)),
                            6,8,24,25,juce::Justification::centred);
                g.setColour(console::muted);
                g.drawText(isTrack()&&!stereo?"PAN":"BAL",8,pan.getY(),23,pan.getHeight(),juce::Justification::centred);
                if (!isTrack()) g.drawText("AUX RETURN",automation.getBounds(),juce::Justification::centred);
            } else {
                g.setColour(console::muted);
                g.drawText("STEREO OUT",route.getBounds(),juce::Justification::centred);
                g.drawText("SAMPLE PEAK",0,pan.getY(),getWidth(),19,juce::Justification::centred);
                g.setFont(console::font(12.f));
                g.drawText("0 dBFS clip hold",0,pan.getY()+19,getWidth(),19,juce::Justification::centred);
                g.drawText("Click meter to clear",0,pan.getBottom(),getWidth(),22,juce::Justification::centred);
            }
        }
    private:
        template<class App>
        static void gesture(App& app,bool begin) {
            if constexpr (requires{app.beginMixGesture();app.endMixGesture();}) {
                if (begin) app.beginMixGesture();
                else app.endMixGesture();
            }
        }
        void finishGesture() {
            if (dragging) {
                dragging=false;
                gesture(mixer.app,false);
            }
        }
        void setTooltipForName(const juce::String& text) {
            if (isTrack()) setTooltip(text+" (click to select track in arrangement)");
            else setTooltip(text);
        }
        void apply(const commands::Command& c) {
            mixer.issue(c);
            refresh();
        }
        void routingMenu() {
            juce::PopupMenu menu;
            juce::Component::SafePointer<Strip> safe{this};
            menu.addItem("Master", [safe]{ if(safe) safe->routeTo({}); });
            for (const auto& b:mixer.app.project().routing().buses())
                if (node!=Target{b.id})
                    menu.addItem(b.name,[safe,id=b.id]{ if(safe) safe->routeTo(id); });
            menu.showMenuAsync(juce::PopupMenu::Options{}.withTargetComponent(route));
        }
        void routeTo(routing::BusId id) {
            const auto dest = id.isValid() ? routing::OutputDestination::toBus(id) : routing::OutputDestination::master();
            if (auto* t = std::get_if<tracks::TrackId>(&node)) apply(commands::SetTrackOutputDestination{*t,dest});
            if (auto* b = std::get_if<routing::BusId>(&node)) apply(commands::SetBusOutputDestination{*b,dest});
        }
        MixerPanel& mixer;
        Target node;
        juce::Label name;
        console::InsertStrip fx;
        console::SendStrip sends;
        console::ChannelSwitches switches;
        juce::TextButton route, automation;
        juce::Slider gain{juce::Slider::LinearVertical,juce::Slider::TextBoxBelow}, pan;
        console::PeakMeter meter;
        juce::TextButton allPeaks{"Reset all peaks"}, monitorFx{"Monitor FX"};
        juce::Colour accent=console::mint;
        int number{};
        bool highlighted{},stereo{},dragging{};
    };
public:
    explicit MixerPanel(application::DawApplication& a) : app(a), master(*this, processors::MasterTarget{}) {
        addAndMakeVisible(outer);
        outer.setViewedComponent(&desk,false);
        outer.setScrollBarsShown(true,false);
        outer.setScrollBarThickness(11);
        desk.addAndMakeVisible(view);
        desk.addAndMakeVisible(master);
        view.setViewedComponent(&channels,false);
        view.setScrollBarsShown(false,true);
        view.setScrollBarThickness(14);
    }
    std::function<void(const commands::Command&)> issue;
    std::function<void(Target)> editInserts;
    console::InsertStrip::OpenInstance editInstance;
    std::function<void(tracks::TrackId)> focusTrack,editAutomation;
    std::function<std::optional<tracks::TrackId>()> selectedTrack;
    std::function<void()> editMonitorFX;
    void resetForProject() {
        revision=std::numeric_limits<std::uint64_t>::max();
        firstArm={}; secondArm={}; previousSelection={};
        strips.clear();
        master.resetPeak();
        view.setViewPosition(0,0);
        outer.setViewPosition(0,0);
    }
    void paint(juce::Graphics& g) override { g.fillAll(console::ink); }
    void resized() override {
        outer.setBounds(getLocalBounds());
        // Keep fader scales aligned while inserts grow row by row.
        insertArea=master.insertHeight();
        sendArea=24;
        for (const auto& strip:strips) {
            insertArea=std::max(insertArea,strip->insertHeight());
            sendArea=std::max(sendArea,strip->sendHeight());
        }
        const int minH=std::max(405,336+insertArea+sendArea);
        desk.setSize(std::max(0,getWidth()-(getHeight()<minH ? 11 : 0)),std::max(minH,getHeight()));
        auto r=desk.getLocalBounds().reduced(3);
        master.setBounds(r.removeFromRight(159).withTrimmedBottom(16));
        r.removeFromRight(6);
        view.setBounds(r);
        const int h=std::max(0,r.getHeight()-16);
        const auto count=static_cast<int>(strips.size());
        const int width=std::clamp(r.getWidth()/std::max(1,count),178,192);
        channels.setSize(width*count,h);
        int x=0;
        master.resized();
        for(auto& c:strips) {
            c->setBounds(x,0,width-2,h);
            c->resized();
            x+=width;
        }
    }
    void update(const mixer::MeterSnapshot& m) {
        if (!isVisible()) return;
        const auto& project = app.project();
        if (revision!=app.timelineRevision() || topology!=console::topologyEditable(app)
                || busy!=console::captureBusy(app)) {
            revision=app.timelineRevision();
            topology=console::topologyEditable(app);
            busy=console::captureBusy(app);
            std::size_t n=0;
            auto add = [&](Target node) {
                if(n>=strips.size()) strips.emplace_back();
                if(!strips[n] || strips[n]->nodeId()!=node) {
                    strips[n]=std::make_unique<Strip>(*this,node);
                    channels.addAndMakeVisible(*strips[n]);
                }
                strips[n]->setNumber(static_cast<int>(n)+1-
                    (std::holds_alternative<routing::BusId>(node)?static_cast<int>(project.tracks().size()):0));
                strips[n++]->refresh();
            };
            for(const auto& t:project.tracks()) add(t.id);
            for(const auto& b:project.routing().buses()) add(b.id);
            strips.resize(n);
            master.refresh();
            resized();
        }
        const auto blink=juce::Time::getMillisecondCounter()/500;
        if (firstArm!=app.armedTrack() || secondArm!=app.secondArmedTrack() ||
            lastPhase!=app.recordingPhase() || lastPlayback!=app.transport().playback ||
            (firstArm && lastBlink!=blink)) {
            lastBlink=blink;
            lastPhase=app.recordingPhase();
            lastPlayback=app.transport().playback;
            refreshArming();
        }
        const auto selection=selectedTrack ? selectedTrack() : std::optional<tracks::TrackId>{};
        master.peak(m.master);
        for(auto& strip:strips) {
            const auto id=strip->nodeId();
            mixer::StereoPeak peak{};
            if(const auto* t=std::get_if<tracks::TrackId>(&id)) {
                strip->setSelected(selection==*t);
                if(selection==*t && previousSelection!=selection) {
                    const auto x=view.getViewPositionX();
                    if (strip->getX()<x) view.setViewPosition(strip->getX(),0);
                    else if (strip->getRight()>x+view.getWidth())
                        view.setViewPosition(strip->getRight()-view.getWidth(),0);
                }
                for(std::size_t i=0;i<m.trackCount && i<m.tracks.size();++i)
                    if(m.tracks[i].track==*t) {peak=m.tracks[i].peak; break;}
            } else if(const auto* b=std::get_if<routing::BusId>(&id)) {
                for(std::size_t i=0;i<m.busCount && i<m.buses.size();++i)
                    if(m.buses[i].bus==*b) {peak=m.buses[i].peak; break;}
            }
            strip->peak(peak);
        }
        previousSelection=selection;
    }
private:
    void resetAllPeaks() {
        master.resetPeak();
        for (auto& s:strips) s->resetPeak();
    }
    void refreshArming() {
        firstArm=app.armedTrack();
        secondArm=app.secondArmedTrack();
        for (auto& s:strips) s->refreshArm();
    }
    application::DawApplication& app;
    console::DialLook dials;
    std::optional<tracks::TrackId> previousSelection, firstArm, secondArm;
    juce::Component desk;
    juce::Viewport outer;
    juce::Component channels;
    juce::Viewport view;
    int insertArea{24},sendArea{24};
    audio::RecordingPhase lastPhase{};
    transport::PlaybackState lastPlayback{};
    juce::uint32 lastBlink{};
    Strip master;
    std::vector<std::unique_ptr<Strip>> strips;
    bool topology{},busy{};
    std::uint64_t revision{std::numeric_limits<std::uint64_t>::max()};
};
} // namespace vitadaw::platform::juce_adapter
