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
    [[nodiscard]] bool isBusy() const;
    std::function<void()> onImported;
};
} // namespace vitadaw::platform::juce_adapter
