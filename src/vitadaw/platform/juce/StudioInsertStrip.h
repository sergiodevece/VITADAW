#pragma once

#include "vitadaw/application/DawApplication.h"
#include "vitadaw/application/ProjectSafety.h"
#include "vitadaw/platform/juce/StudioChannelModel.h"
#include "vitadaw/platform/juce/StudioConsoleControls.h"
#include "vitadaw/processors/AudioPro.h"

namespace vitadaw::platform::juce_adapter::console {

inline bool captureBusy(const application::DawApplication& app) {
    return application::closeAction(app.recordingPhase(),false)==application::CloseAction::waitForRecording;
}

inline bool topologyEditable(const application::DawApplication& app) {
    return !captureBusy(app) && (app.transport().playback!=transport::PlaybackState::playing
                                || app.liveEditingSupported());
}

inline const processors::InsertChain* chainFor(const application::DawApplication& app,
                                               processors::InsertTarget target) {
    if (const auto* id=std::get_if<tracks::TrackId>(&target)) {
        const auto* t=app.project().findTrack(*id);
        return t ? &t->inserts : nullptr;
    }
    if (const auto* id=std::get_if<routing::BusId>(&target)) {
        const auto* b=app.project().routing().findBus(*id);
        return b ? &b->inserts : nullptr;
    }
    return &app.project().masterInserts();
}

inline juce::String insertName(const processors::ProcessorState& state) {
    if (state.type.identifier==processors::gainer80Type) return "G80";
    if (state.type.identifier==processors::labTType) return "LAB-T";
    if (state.type.identifier==processors::internalGainProcessorType) return "Gain";
    if (state.type.identifier==processors::externalEffectType) {
        const auto title=processors::externalEffectName(state);
        return juce::String{state.externalPermit ? "" : "[offline] "} +
               (title.empty() ? juce::String{"External"} : juce::String{title});
    }
    return juce::String{state.type.identifier};
}

// The list only owns controls for real processors. The add button stays
// reachable while a long chain scrolls independently of the fader.
class InsertStrip final : public juce::Component {
    using Target=processors::InsertTarget;
    using Id=processors::ProcessorInstanceId;
    // Tab can arrive at an off-screen row, including a strip outside the
    // horizontal mixer viewport. Reveal it before Return opens the editor.
    class RowButton final : public juce::TextButton {
    public:
        using juce::TextButton::TextButton;
        void focusGained(FocusChangeType cause) override {
            juce::TextButton::focusGained(cause);
            for (auto* parent=getParentComponent();parent;parent=parent->getParentComponent()) {
                auto* viewport=dynamic_cast<juce::Viewport*>(parent);
                if (!viewport || !viewport->getViewedComponent()) continue;
                const auto clip=viewport->getViewArea();
                const auto rect=viewport->getViewedComponent()->getLocalArea(this,getLocalBounds());
                if (clip.isEmpty() || clip.contains(rect)) continue;
                const auto x=std::min(rect.getX(),std::max(clip.getX(),rect.getRight()-clip.getWidth()));
                const auto y=std::min(rect.getY(),std::max(clip.getY(),rect.getBottom()-clip.getHeight()));
                viewport->setViewPosition(x,y);
            }
        }
    };
    struct Row {
        explicit Row(Id instance):id(instance) {}
        const Id id;
        RowButton edit, power, menu{"..."};
    };
    static constexpr int rowHeight=24;
public:
    using OpenInstance=std::function<void(Target,Id)>;
    OpenInstance editInstance;
    std::function<void(Target)> rack;
    std::function<void(const commands::Command&)> issue;
    explicit InsertStrip(application::DawApplication& a) : app(a) {
        addAndMakeVisible(view);
        view.setViewedComponent(&list,false);
        view.setScrollBarsShown(true,false);
        view.setScrollBarThickness(9);
        addAndMakeVisible(add);
        add.setTooltip("Choose a processor to add to the end of this chain");
        add.onClick=[this]{addMenu();};
    }

    int preferredHeight(int capacity) const {
        return rowHeight*std::min(capacity,static_cast<int>(rows.size())+(add.isVisible()?1:0));
    }
    void refresh(Target target) {
        const auto* chain=chainFor(app,target);
        const auto count=chain ? chain->processors.size() : 0U;
        const bool changed=node!=target;
        node=target;
        if(changed) view.setViewPosition(0,0);
        const bool editable=topologyEditable(app) && mayChangeHistory();
        add.setVisible(chain && canAddInsert(count));
        add.setEnabled(editable);
        // Destroying displaced controls cancels their pending clicks.
        // A button keeps its original instance until destruction.
        rows.resize(count);
        for (std::size_t i=0; i<count; ++i) {
            const auto& state=chain->processors[i];
            if (changed || !rows[i] || rows[i]->id!=state.id) {
                rows[i]=std::make_unique<Row>(state.id);
                configure(*rows[i]);
            }
            auto& row=*rows[i];
            const auto label=juce::String(static_cast<int>(i+1))+"  "+insertName(state);
            row.edit.setButtonText(label);
            const auto offline=state.type.identifier==processors::externalEffectType && !state.externalPermit;
            row.edit.setTooltip(offline ? label+"  /  Unavailable or awaiting authorisation" :
                "Open "+label+"  /  ID "+juce::String(static_cast<juce::int64>(row.id.value)));
            row.edit.setColour(juce::TextButton::textColourOffId,state.bypassed ? muted : mint);
            row.edit.setEnabled(!captureBusy(app) && static_cast<bool>(editInstance));
            row.power.setToggleState(!state.bypassed,juce::dontSendNotification);
            row.power.setButtonText(state.bypassed ? "Off" : "On");
            row.power.setTitle((state.bypassed?"Enable ":"Bypass ")+label);
            row.power.setEnabled(!captureBusy(app) && mayChangeHistory());
            row.menu.setEnabled(editable);
            row.menu.setTitle("Actions for "+label);
        }
        resized();
    }

    void resized() override {
        auto r=getLocalBounds();
        if (add.isVisible()) add.setBounds(r.removeFromBottom(rowHeight).reduced(0,1));
        view.setBounds(r);
        const auto h=rowHeight*static_cast<int>(rows.size());
        const auto w=std::max(0,r.getWidth()-(h>r.getHeight()?view.getScrollBarThickness():0));
        list.setSize(w,h);
        int y=0;
        for (auto& row:rows) {
            juce::Rectangle<int> b{0,y+1,w,rowHeight-2};
            row->menu.setBounds(b.removeFromRight(23));
            b.removeFromRight(2);
            row->power.setBounds(b.removeFromRight(34));
            row->edit.setBounds(b.withTrimmedRight(2));
            y+=rowHeight;
        }
    }

private:
    bool mayChangeHistory() const {
        return app.studioMixHistoryEnabled() || (!app.canUndo() && !app.canRedo());
    }
    void configure(Row& row) {
        for (auto* b:{&row.edit,&row.power,&row.menu}) {
            list.addAndMakeVisible(*b);
            b->setColour(juce::TextButton::buttonColourId,ink);
            b->setColour(juce::TextButton::textColourOffId,pale);
        }
        row.menu.setTooltip("Move, copy or remove this processor");
        row.power.setTooltip("Bypass or enable this processor");
        row.power.setColour(juce::TextButton::buttonOnColourId,juce::Colour{0xff135538});
        row.edit.onClick=[this,&row] {
            const auto* chain=chainFor(app,node);
            if (chain && insertIndex(*chain,row.id) && editInstance) editInstance(node,row.id);
        };
        row.power.onClick=[this,&row] {
            const auto* chain=chainFor(app,node);
            if (!chain || !mayChangeHistory()) return;
            if (const auto i=insertIndex(*chain,row.id))
                send(commands::SetProcessorBypass{row.id,!chain->processors[*i].bypassed});
        };
        row.menu.onClick=[this,&row]{actionMenu(row);};
    }
    void send(const commands::Command& command) {
        juce::Component::SafePointer<InsertStrip> safe{this};
        if (issue) issue(command);
        if (safe) safe->refresh(safe->node);
    }

    // Menu callbacks can outlive a channel, an inspector selection or a
    // reorder. Revalidate against the original revision before dispatching.
    auto commandAction(commands::Command command) {
        return [safe=juce::Component::SafePointer<InsertStrip>{this}, target=node,
                revision=app.timelineRevision(),command=std::move(command)] {
            if (safe && safe->node==target && safe->app.timelineRevision()==revision &&
                topologyEditable(safe->app) && safe->mayChangeHistory()) safe->send(command);
        };
    }
    void addMenu() {
        const auto* chain=chainFor(app,node);
        if (!chain || !canAddInsert(chain->processors.size())) return;
        juce::PopupMenu menu;
        menu.addItem("Gain",commandAction(commands::AddProcessor{node,{processors::internalGainProcessorType}}));
        menu.addItem("G80",commandAction(commands::AddProcessor{node,{processors::gainer80Type}}));
        menu.addItem("LAB-T",commandAction(commands::AddProcessor{node,{processors::labTType}}));
        if (editInstance) {
            menu.addItem("Scan external effect…",[safe=juce::Component::SafePointer<InsertStrip>{this},
                target=node,revision=app.timelineRevision()]{
                if (safe && safe->node==target && safe->app.timelineRevision()==revision &&
                    safe->editInstance && topologyEditable(safe->app)) safe->editInstance(target,{});
            });
        }
        if (rack) {
            menu.addSeparator();
            menu.addItem("Open native rack",[safe=juce::Component::SafePointer<InsertStrip>{this},target=node]{
                if (safe && safe->node==target && safe->rack) safe->rack(target);
            });
        }
        menu.showMenuAsync(juce::PopupMenu::Options{}.withTargetComponent(&add));
    }
    void actionMenu(Row& row) {
        const auto* chain=chainFor(app,node);
        if (!chain) return;
        const auto slot=insertIndex(*chain,row.id);
        if (!slot) return;
        const auto& state=chain->processors[*slot];
        juce::PopupMenu menu;
        for (const int step:{-1,1}) {
            if (const auto index=moveIndex(*chain,row.id,step))
                menu.addItem(step<0 ? "Move up" : "Move down",
                             commandAction(commands::MoveProcessor{row.id,*index}));
        }
        // A live external permit belongs to one instance only.
        if (state.type.identifier!=processors::externalEffectType) {
            juce::PopupMenu copies;
            const auto copy=[&](juce::String name,Target destination) {
                const auto* dest=chainFor(app,destination);
                if (dest && canAddInsert(dest->processors.size()))
                    copies.addItem(name,commandAction(commands::CopyProcessor{row.id,destination}));
            };
            int n=0;
            for (const auto& t:app.project().tracks())
                copy("Track "+juce::String(++n)+"  /  "+juce::String(t.name),t.id);
            n=0;
            for (const auto& b:app.project().routing().buses())
                copy("Bus "+juce::String(++n)+"  /  "+juce::String(b.name),b.id);
            copy("Master",processors::MasterTarget{});
            if (copies.getNumItems()) menu.addSubMenu("Copy to",copies);
        }
        menu.addSeparator();
        menu.addItem("Remove "+insertName(state),
                     commandAction(commands::RemoveProcessor{row.id}));
        menu.showMenuAsync(juce::PopupMenu::Options{}.withTargetComponent(&row.menu));
    }

    application::DawApplication& app;
    Target node;
    juce::Component list;
    juce::Viewport view;
    juce::TextButton add{"+ Insert"};
    std::vector<std::unique_ptr<Row>> rows;
};

} // namespace vitadaw::platform::juce_adapter::console
