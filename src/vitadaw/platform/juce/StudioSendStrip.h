#pragma once
#include "vitadaw/platform/juce/StudioInsertStrip.h"

namespace vitadaw::platform::juce_adapter::console {

// A page change is local to this view. The sliders themselves belong to a
// SendId, so a delayed value/text event cannot edit a newly visible route.
class SendStrip final : public juce::Component {
    using Target=processors::InsertTarget;
    using Tap=routing::SendTapPoint;
    class Destination final : public juce::TextButton {
    public:
        void update(juce::String name, const routing::SendRoute& route) {
            setButtonText(name);
            const auto next=juce::String(route.tapPoint==Tap::preFaderPrePan ? "PRE" : "POST") +
                (route.mix.muted ? "  OFF" : "  ON");
            if (next!=detail) {detail=next; repaint();}
            setTitle(name+"  /  "+detail);
            setTooltip(getTitle()+"  /  Change destination, tap point or activation");
            setToggleState(!route.mix.muted,juce::dontSendNotification);
        }
        void paintButton(juce::Graphics& g,bool over,bool down) override {
            const auto rect=getLocalBounds().toFloat().reduced(.6f);
            g.setColour(over||down ? edge : ink);
            g.fillRoundedRectangle(rect,3);
            g.setColour(hasKeyboardFocus(false) ? mint : edge);
            g.drawRoundedRectangle(rect,3,1);
            auto text=getLocalBounds().reduced(3,1);
            g.setColour(isEnabled() ? pale : muted);
            g.setFont(font(12.f,true));
            g.drawText(getButtonText(),text.removeFromTop(15),juce::Justification::centred);
            g.setColour(isEnabled() && getToggleState() ? mint : muted);
            g.setFont(font(10.f,true));
            g.drawText(detail,text,juce::Justification::centred);
        }
    private:
        juce::String detail;
    };
    struct Row {
        explicit Row(routing::SendId key):id(key) {}
        ~Row() { level.setLookAndFeel(nullptr); }
        const routing::SendId id;
        Destination destination;
        juce::Slider level;
    };
    static constexpr int rowHeight=33, header=24;

public:
    std::function<void(const commands::Command&)> issue;
    SendStrip(application::DawApplication& a,DialLook& look) : app(a),dials(look) {
        for(auto* b:{&prev,&next,&add}) addAndMakeVisible(*b);
        prev.onClick=[this]{ if(bank.page>0) showPage(bank.page-1); };
        next.onClick=[this]{ if(bank.page+1<bank.pages()) showPage(bank.page+1); };
        prev.setTooltip("Previous four sends");
        next.setTooltip("Next four sends");
        prev.setTitle("Previous four sends");
        next.setTitle("Next four sends");
        add.onClick=[this]{addMenu();};
        add.setTooltip("Add a send to an auxiliary bus");
    }
    ~SendStrip() override {finishGesture();}
    int preferredHeight() const {
        return header+rowHeight*static_cast<int>(std::min(SendBank::width,bank.count));
    }

    void refresh(Target target) {
        if (target!=node) {
            finishGesture();
            node=target;
            bank={};
        }
        showPage(bank.page);
    }

    void resized() override {
        auto body=getLocalBounds();
        auto head=body.removeFromTop(header).reduced(0,1);
        prev.setBounds(head.removeFromLeft(25));
        next.setBounds(head.removeFromRight(25));
        add.setBounds(head.reduced(2,0));
        for (auto& row:rows) if (row) {
            auto r=body.removeFromTop(rowHeight).reduced(0,1);
            row->level.setBounds(r.removeFromRight(94));
            row->destination.setBounds(r);
        }
    }

private:
    void finishGesture() {
        if (dragging.isValid()) {
            dragging={};
            app.endMixGesture();
        }
    }
    void showPage(std::size_t page) {
        const auto& graph=app.project().routing();
        bank=sendBank(graph.sends(),node,page);
        const auto k=static_cast<int>(bank.page*SendBank::width);
        prev.setEnabled(bank.page>0);
        next.setEnabled(bank.page+1<bank.pages());
        add.setButtonText(bank.count==0 ? juce::String{"+ Send"} :
            "+ Send  "+juce::String(k+1)+"-"+juce::String(k+4));
        const auto limit=std::holds_alternative<tracks::TrackId>(node)
            ? audio::maximumPreparedSendsPerTrack : audio::maximumPreparedSendsPerBus;
        add.setEnabled(topologyEditable(app) && bank.count<limit && graph.sends().size()<audio::maximumPreparedSends);
        for(std::size_t i=0;i<rows.size();++i) {
            auto& row=rows[i];
            if(row && row->id!=bank.ids[i]) {
                if(dragging==row->id) finishGesture();
                row.reset();
            }
            if (!bank.ids[i].isValid()) continue;
            const auto* route=graph.findSend(bank.ids[i]);
            if (!route) continue;
            const auto* dest=graph.findBus(route->destination);
            if (!row) {
                row=std::make_unique<Row>(route->id);
                configure(*row);
            }
            row->destination.update(dest ? juce::String{dest->name} : juce::String{"Unavailable"},*route);
            row->destination.setEnabled(!captureBusy(app));
            auto& level=row->level;
            level.setTitle("Send "+juce::String(k+static_cast<int>(i)+1)+" to "+row->destination.getButtonText());
            level.setEnabled(!captureBusy(app));
            level.setColour(juce::Slider::trackColourId,route->mix.muted ? muted : mint);
            if (dragging!=route->id)
                level.setValue(route->mix.level.value,juce::dontSendNotification);
        }
        resized();
    }

    void configure(Row& row) {
        addAndMakeVisible(row.level);
        addAndMakeVisible(row.destination);
        configureDial(row.level,dials,mint,62,false);
        row.level.setRange(-100,12,.1);
        row.level.setSkewFactorFromMidPoint(-15);
        row.level.setDoubleClickReturnValue(true,0);
        row.level.setTextValueSuffix(" dB");
        row.level.setTooltip("Drag or enter a value in dB. Double-click to return to unity.");
        row.level.onDragStart=[this,id=row.id] {
            finishGesture();
            dragging=id;
            app.beginMixGesture();
        };
        row.level.onDragEnd=[this]{finishGesture();refresh(node);};
        row.level.onValueChange=[this,&row] {
            const auto* current=app.project().routing().findSend(row.id);
            if (current && isSourceOf(node,*current))
                send(commands::SetSendLevel{row.id,{static_cast<float>(row.level.getValue())}});
        };
        row.destination.onClick=[this,&row]{routeMenu(row);};
    }
    void send(const commands::Command& command) {
        const auto before=bank.count;
        const auto original=node;
        juce::Component::SafePointer<SendStrip> safe{this};
        if (issue) issue(command);
        if (!safe || safe->node!=original) return;
        safe->refresh(original);
        if (safe->bank.count>before) safe->showPage(safe->bank.pages()-1);
    }
    auto action(commands::Command command) {
        return [safe=juce::Component::SafePointer<SendStrip>{this},source=node,revision=app.timelineRevision(),
                command=std::move(command)] {
            if(safe && safe->node==source && safe->app.timelineRevision()==revision) safe->send(command);
        };
    }

    void addMenu() {
        juce::PopupMenu menu;
        for (const auto tap:{Tap::postFaderPostPan,Tap::preFaderPrePan}) {
            juce::PopupMenu choices;
            for (const auto& bus:app.project().routing().buses()) {
                if (node==Target{bus.id}) continue;
                if (const auto* t=std::get_if<tracks::TrackId>(&node))
                    choices.addItem(bus.name,action(commands::AddTrackSend{*t,bus.id,tap,{-12}}));
                if (const auto* b=std::get_if<routing::BusId>(&node))
                    choices.addItem(bus.name,action(commands::AddBusSend{*b,bus.id,tap,{-12}}));
            }
            if (choices.getNumItems()) menu.addSubMenu(tap==Tap::preFaderPrePan ? "Pre-fader" : "Post-fader",choices);
        }
        if (!menu.getNumItems()) menu.addItem(1,"Create an auxiliary bus first",false);
        menu.showMenuAsync(juce::PopupMenu::Options{}.withTargetComponent(&add));
    }
    void routeMenu(Row& row) {
        const auto& graph=app.project().routing();
        const auto* s=graph.findSend(row.id);
        if (!s || !isSourceOf(node,*s)) return;
        const bool editable=topologyEditable(app);
        juce::PopupMenu menu,choices;
        menu.addItem(s->mix.muted?"Enable send":"Mute send",action(commands::SetSendMute{s->id,!s->mix.muted}));
        menu.addSeparator();
        for (const auto tap:{Tap::preFaderPrePan,Tap::postFaderPostPan})
            menu.addItem(tap==Tap::preFaderPrePan ? "Pre-fader / pre-pan" : "Post-fader / post-pan",
                         editable && tap!=s->tapPoint,tap==s->tapPoint,
                         action(commands::SetSendRoute{s->id,s->destination,tap}));
        for (const auto& bus:graph.buses()) if(node!=Target{bus.id})
            choices.addItem(bus.name,editable && bus.id!=s->destination,bus.id==s->destination,
                            action(commands::SetSendRoute{s->id,bus.id,s->tapPoint}));
        menu.addSubMenu("Destination",choices,editable);
        menu.addSeparator();
        menu.addItem("Remove send",editable,false,action(commands::RemoveSend{s->id}));
        menu.showMenuAsync(juce::PopupMenu::Options{}.withTargetComponent(&row.destination));
    }

    application::DawApplication& app;
    DialLook& dials;
    Target node;
    SendBank bank;
    routing::SendId dragging;
    juce::TextButton add{"+ Send"}, prev{"<"}, next{">"};
    std::array<std::unique_ptr<Row>,SendBank::width> rows;
};

} // namespace vitadaw::platform::juce_adapter::console
