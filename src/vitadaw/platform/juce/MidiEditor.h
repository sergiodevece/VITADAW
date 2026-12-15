#pragma once

#include "vitadaw/application/DawApplication.h"
#include "vitadaw/commands/CommandDispatcher.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <functional>

namespace vitadaw::platform::juce_adapter {

class MidiEditorWindow final : public juce::DialogWindow {
public:
    MidiEditorWindow(commands::ICommandDispatcher&, application::DawApplication&,
                     std::optional<tracks::TrackId> = {});
    void closeButtonPressed() override;
    bool canModalEventBeSentToComponent(const juce::Component*) override;
    [[nodiscard]] bool hasPendingEdits() const;
    std::function<void()> trackPrinted;
    [[nodiscard]] static juce::Image diagnosticView(commands::ICommandDispatcher&,
                                                    application::DawApplication&);
private:
    class Editor;
    Editor* editor_{}; // owned as dialog content
};
} // namespace vitadaw::platform::juce_adapter
