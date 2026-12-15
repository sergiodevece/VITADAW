#include "vitadaw/platform/juce/AutomationLane.h"
#include "vitadaw/platform/juce/MidiEditor.h"
#include "vitadaw/platform/juce/JuceAudioDeviceAdapter.h"
#include <iostream>
#include <stdexcept>

namespace vitadaw::platform::juce_adapter {
// Deliberately no AudioDeviceManager initialisation, permissions or playback.
class MidiEditorPreviewAccess {
public:
    static void enableVirtualOutput(JuceAudioDeviceAdapter& adapter) {
        adapter.deviceSampleRate_=timeline::SampleRate{48000};
        adapter.deviceLatencyReadModel_.configurationAvailable=true;
        adapter.deviceLatencyReadModel_.sampleRateHz=48000;
        adapter.deviceLatencyReadModel_.confirmedBufferSizeFrames=256;
    }
    static void startSyntheticDevice(JuceAudioDeviceAdapter& adapter) {
        enableVirtualOutput(adapter);
        adapter.realtimeEngine_.deviceInitialising();
        static_cast<void>(signal(adapter, 1));
    }
    static bool signal(JuceAudioDeviceAdapter& adapter, int blocks) {
        std::array<float,256> left{},right{};
        float* output[]{left.data(),right.data()};
        bool active=false;
        for(int i=0;i<blocks;++i) {
            left.fill(0.f);
            right.fill(0.f);
            adapter.audioDeviceIOCallbackWithContext(nullptr,0,output,2,256,{});
            for(float x:left) if(std::abs(x)>.00001f) active=true;
        }
        return active;
    }
};
}

namespace {
using namespace vitadaw;
using namespace platform::juce_adapter;

void expect(bool pass, const char* name) {
    if (!pass) throw std::runtime_error(name);
    std::cout << "PASS " << name << std::endl;
}

juce::TextButton& button(juce::Component& editor, const char* name) {
    for (auto* child : editor.getChildren())
        if (auto* b = dynamic_cast<juce::TextButton*>(child); b && b->getButtonText() == name)
            return *b;
    throw std::runtime_error(name);
}
void click(juce::Component& editor, const char* name) {
    auto& b = button(editor, name);
    expect(b.isEnabled(), name);
    b.onClick();
}

void automationGestures() {
    JuceAudioDeviceAdapter adapter;
    application::DawApplication app{adapter, timeline::SampleRate{48000}};
    commands::CommandDispatcher dispatcher{app};
    expect(dispatcher.dispatch(commands::AddAudioTrack{"Automation"}).status ==
           commands::CommandStatus::accepted, "automation track");
    AutomationLane lane{dispatcher, app};
    lane.setSize(979, 198);
    lane.refresh(tracks::TrackId{1});
    auto point = [&](float x, float y, int extra=0) {
        const juce::Point<float> pt{x,y};
        const auto time = juce::Time::getCurrentTime();
        return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),
            pt, juce::ModifierKeys::leftButtonModifier | extra, 1, 0, 0, 0, 0,
            &lane, &lane, time, pt, time, 1, false);
    };
    auto add = [&](float x, float y) {
        const auto e = point(x,y);
        lane.mouseDown(e);
        lane.mouseUp(e);
    };
    const auto model = [&] { return app.project().tracks()[0].automation; };
    add(143,78);
    add(503,108);
    expect(model() && model()->gainPoints.size()==2 && model()->panPoints.empty(),
           "two independent volume points");
    const auto before = *model();
    const auto history = app.history().size();
    lane.mouseDown(point(143,78,juce::ModifierKeys::shiftModifier));
    lane.mouseDrag(point(233,98));
    expect(*model()==before && app.history().size()==history, "group drag is preview only");
    lane.mouseUp(point(233,98));
    const auto after = *model();
    expect(before.gainPoints[0].frame.value < after.gainPoints[0].frame.value &&
           before.gainPoints[1].frame.value < after.gainPoints[1].frame.value &&
           app.history().size()==history+1, "both points moved in one edit");
    expect(lane.keyPressed(juce::KeyPress{juce::KeyPress::deleteKey}) && !model(),
           "delete group restores static controls");
    expect(dispatcher.dispatch(commands::Undo{}).status == commands::CommandStatus::accepted &&
           *model()==after, "undo point group");
    lane.refresh(tracks::TrackId{1});
    click(lane,"Pan");
    add(728,48);
    expect(model()->gainPoints==after.gainPoints && model()->panPoints.size()==1 &&
           model()->panPoints.front().value==1.f, "pan gesture preserved volume");
    click(lane,"Read");
    expect(!model()->enabled, "bypass keeps both point lanes");
    click(lane,"Off");
    expect(model()->enabled, "read restored");
    lane.mouseDown(point(427,87));
    expect(lane.keyPressed(juce::KeyPress{juce::KeyPress::escapeKey}), "escape cancels preview");
    lane.mouseUp(point(427,87));
    expect(model()->panPoints.size()==1, "cancel retained previous points");
    expect(lane.createComponentSnapshot(lane.getLocalBounds()).isValid(), "render automation editor");
}

void instrumentWorkflow(const std::filesystem::path& dir) {
    JuceAudioDeviceAdapter adapter;
    application::DawApplication app{adapter, timeline::SampleRate{48000}};
    app.enableStudioMixHistory();
    commands::CommandDispatcher dispatcher{app};
    {
        MidiEditorWindow dialog{dispatcher, app};
        auto& panel = *dialog.getContentComponent();
        // One isolated UI strike within the first grid cell.
        const juce::Point<float> pt{80, 177};
        const auto time = juce::Time::getCurrentTime();
        const auto e = juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),
            pt, juce::ModifierKeys::leftButtonModifier, 1, 0, 0, 0, 0,
            &panel, &panel, time, pt, time, 1, false);
        panel.mouseDown(e);
        panel.mouseUp(e);
        click(panel, "Create MIDI");
        expect(!dialog.hasPendingEdits() && app.project().tracks().size()==1 &&
            app.project().tracks().front().midiRegion && app.project().sources().empty() &&
            app.project().tracks().front().clips.empty(), "create instrument without a WAV");
        const auto original = app.project().tracks().front().midiRegion->notes.front();
        expect(original.start == 0 && app.project().duration().value > 0, "region sets song duration");
        MidiEditorPreviewAccess::startSyntheticDevice(adapter);
        click(panel, "Play project");
        expect(MidiEditorPreviewAccess::signal(adapter, 3), "applied track reaches main output");
        click(panel, "Panic");
        expect(!MidiEditorPreviewAccess::signal(adapter, 2), "panic releases active instrument");
        click(panel, "Stop project");
        static_cast<void>(MidiEditorPreviewAccess::signal(adapter, 1));
        click(panel, "Sel. +1");
        click(panel, "Apply MIDI");
        expect(!dialog.hasPendingEdits() && app.project().tracks().size()==1 &&
            app.project().tracks().front().midiRegion->notes.front().key == original.key+1,
            "apply edits in place");
        dialog.closeButtonPressed();
    }
    const auto file = dir / "instrument.vitadaw";
    expect(dispatcher.dispatch(commands::SaveProjectAs{file}).status == commands::CommandStatus::accepted,
           "save MIDI-only project");
    {
        MidiEditorWindow dialog{dispatcher, app, app.project().tracks().front().id};
        auto& panel = *dialog.getContentComponent();
        expect(!dialog.hasPendingEdits() && button(panel, "Delete").isEnabled(),
               "reopen instrument editor with notes selected");
        click(panel, "Clear");
        click(panel, "Remove MIDI");
        expect(!app.project().tracks().front().midiRegion && app.project().sources().empty(),
               "remove region without changing media");
        dialog.closeButtonPressed();
    }
    expect(dispatcher.dispatch(commands::Undo{}).status == commands::CommandStatus::accepted &&
           app.project().tracks().front().midiRegion.has_value(), "undo region removal");
}

void run(const std::filesystem::path& dir) {
    JuceAudioDeviceAdapter adapter;
    application::DawApplication app{adapter, timeline::SampleRate{48000}};
    commands::CommandDispatcher dispatcher{app};
    expect(dispatcher.dispatch(commands::SaveProjectAs{dir / "ui.vitadaw"}).status ==
           commands::CommandStatus::accepted, "save synthetic project");
    expect(MidiEditorWindow::diagnosticView(dispatcher,app).isValid(),"offscreen view");
    {
        MidiEditorWindow dialog{dispatcher, app};
        auto* panel = dialog.getContentComponent();
        bool callback = false;
        dialog.trackPrinted = [&]{ callback = true; };
        expect(panel && dialog.isCurrentlyModal() && !dialog.hasPendingEdits(), "modal clean");
        juce::Point<float> pt{115, 181};
        auto time = juce::Time::getCurrentTime();
        auto event = juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),
            pt, juce::ModifierKeys::leftButtonModifier, 1, 0, 0, 0, 0,
            panel, panel, time, pt, time, 1, false);
        panel->mouseDown(event);
        panel->mouseUp(event);
        expect(dialog.hasPendingEdits(), "grid creates note");
        click(*panel,"Play draft");
        expect(!button(*panel,"Stop").isEnabled(),"no audio device refuses preview");
        MidiEditorPreviewAccess::enableVirtualOutput(adapter);
        click(*panel,"Play draft");
        expect(button(*panel,"Stop").isEnabled(),"virtual output accepts preview");
        expect(MidiEditorPreviewAccess::signal(adapter,60),"instrument reaches output callback");
        click(*panel,"Stop");
        expect(!MidiEditorPreviewAccess::signal(adapter,4) && app.project().tracks().empty() &&
               dialog.hasPendingEdits(),"Stop silences audition without printing a track");
        click(*panel, "Undo");
        expect(!dialog.hasPendingEdits(), "undo clean");
        click(*panel, "Redo");
        expect(dialog.hasPendingEdits(), "redo dirty");
        // The second event is another isolated probe on the same key,
        // separated by more than one quarter. Modifier click joins the first.
        auto hit=[&](juce::Point<float> point,int mods) {
            auto mouse=juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),
                point,juce::ModifierKeys{juce::ModifierKeys::leftButtonModifier|mods},
                1,0,0,0,0,panel,panel,time,point,time,1,false);
            panel->mouseDown(mouse);
            panel->mouseUp(mouse);
        };
        hit({415,306},0);
        hit({115,306},juce::ModifierKeys::commandModifier);
        click(*panel,"Delete");
        expect(!button(*panel,"Play draft").isEnabled() && !dialog.hasPendingEdits(),
               "Cmd-click deletes both selected notes only");
        click(*panel,"Undo");
        expect(dialog.hasPendingEdits(),"undo group deletion");
        click(*panel,"H+");
        click(*panel,"H+");
        expect(!button(*panel,"H+").isEnabled(),"two-beat zoom cap");
        click(*panel,"H-");
        click(*panel,"H-");
        click(*panel,"Undo"); // restore the original one-note fixture
        expect(dialog.hasPendingEdits(),"zoom does not mutate notes");
        click(*panel, "Open MIDI / WAV");
        expect(dialog.hasPendingEdits(), "dirty draft blocks source replacement");
        click(*panel, "Record MIDI");
        expect(dialog.hasPendingEdits(), "dirty draft blocks recording replacement");
        dialog.closeButtonPressed();
        expect(dialog.isVisible() && dialog.hasPendingEdits(), "pending draft blocks close");
        click(*panel, "Cancel");
        expect(dialog.isVisible() && dialog.hasPendingEdits(), "cancel preserves draft");
        click(*panel, "Freeze to new track");
        expect(callback && !dialog.hasPendingEdits() && app.project().tracks().size() == 1 &&
               app.session().dirty(), "freeze updates session");
        dialog.closeButtonPressed();
        expect(!dialog.isVisible(), "clean dialog closes");
    }
    {
        MidiEditorWindow dialog{dispatcher, app, app.project().tracks().front().id};
        auto& editor = *dialog.getContentComponent();
        expect(button(editor, "Delete").isEnabled() && !dialog.hasPendingEdits(),
               "printed source restores editable note");
        click(editor, "Delete");
        expect(dialog.hasPendingEdits(), "deletion marks draft dirty");
        click(editor, "Undo");
        expect(!dialog.hasPendingEdits(), "undo restores printed draft");
        click(editor, "Redo");
        dialog.closeButtonPressed();
        click(editor, "Discard draft");
        expect(!dialog.isVisible() && app.project().tracks().size() == 1, "discard keeps frozen track");
    }
}
} // namespace

int main() {
    try {
        juce::ScopedJuceInitialiser_GUI gui;
        const auto dir = std::filesystem::temp_directory_path() /
            ("monolith-midi-ui-" + juce::Uuid{}.toString().toStdString());
        expect(std::filesystem::create_directory(dir), "synthetic directory");
        automationGestures();
        run(dir);
        instrumentWorkflow(dir);
        std::filesystem::remove_all(dir);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "MIDI editor smoke failed: " << e.what() << '\n';
        return 1;
    }
}
