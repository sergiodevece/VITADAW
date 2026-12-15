#pragma once
#include "vitadaw/application/DawApplication.h"
#include "vitadaw/commands/CommandDispatcher.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <functional>

namespace vitadaw::platform::juce_adapter {
class ExternalPluginWindow final : public juce::DialogWindow {
public:
    ExternalPluginWindow(commands::ICommandDispatcher&, application::DawApplication&);
    void closeButtonPressed() override;
    // Selection only. Explicit Scan and an additional approval are required
    // before native code from the chosen bundle can run in this process.
    bool selectBundle(const juce::File&);
    // A disconnected insert cannot select a bundle. The operator must choose,
    // scan and confirm a match. onInsert receives a fresh capability, with
    // id == 0 for an add and the original id for an explicit reconnection.
    bool restoreInsert(const processors::ProcessorState&);
    [[nodiscard]] static bool showInsertEditor(processors::ProcessorInstanceId);
    [[nodiscard]] static bool insertIsLive(processors::ProcessorInstanceId);
    std::function<bool(processors::ProcessorState)> onInsert;
    [[nodiscard]] static juce::Image diagnosticView();
    [[nodiscard]] bool isBusy() const;
    std::function<void()> onImported;
};
} // namespace vitadaw::platform::juce_adapter
