#include "vitadaw/platform/juce/MidiEditor.h"
#include "vitadaw/platform/juce/JuceAudioDeviceAdapter.h"
#include <iostream>
#include <stdexcept>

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

void run(const std::filesystem::path& dir) {
    JuceAudioDeviceAdapter adapter;
    application::DawApplication app{adapter, timeline::SampleRate{48000}};
    commands::CommandDispatcher dispatcher{app};
    expect(dispatcher.dispatch(commands::SaveProjectAs{dir / "ui.vitadaw"}).status ==
           commands::CommandStatus::accepted, "save synthetic project");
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
        click(*panel, "Undo");
        expect(!dialog.hasPendingEdits(), "undo clean");
        click(*panel, "Redo");
        expect(dialog.hasPendingEdits(), "redo dirty");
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
        run(dir);
        std::filesystem::remove_all(dir);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "MIDI editor smoke failed: " << e.what() << '\n';
        return 1;
    }
}
