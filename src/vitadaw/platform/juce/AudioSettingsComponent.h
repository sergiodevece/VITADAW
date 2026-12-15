#pragma once

#include "vitadaw/application/DawApplication.h"
#include "vitadaw/commands/CommandDispatcher.h"
#include <juce_gui_basics/juce_gui_basics.h>

namespace vitadaw::platform::juce_adapter {

class AudioSettingsComponent final : public juce::Component {
public:
    AudioSettingsComponent(commands::ICommandDispatcher&, application::DawApplication&);
    void paint(juce::Graphics& g) override { g.fillAll(juce::Colour{0xff171e26}); }
    void resized() override;
    void updateAvailability();

private:
    void reload();
    void updateCapabilities(bool chooseFallback);
    void updateEffective(const audio::AudioDeviceConfigurationReadModel&);
    commands::ICommandDispatcher& dispatcher_;
    application::DawApplication& application_;
    juce::Label inputLabel_, outputLabel_, rateLabel_, bufferLabel_;
    juce::Label effectiveLabel_, resultLabel_, optionsLabel_;
    juce::ComboBox input_, output_, rate_, buffer_;
    juce::TextButton apply_{"Apply"}, refresh_{"Refresh"};
    audio::AudioDeviceCapabilities capabilities_;
};

class AudioSettingsWindow final : public juce::DialogWindow {
public:
    AudioSettingsWindow(commands::ICommandDispatcher&, application::DawApplication&);
    void closeButtonPressed() override { setVisible(false); }
    void updateAvailability();
};

} // namespace vitadaw::platform::juce_adapter
