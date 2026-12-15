#include "vitadaw/platform/juce/AudioSettingsComponent.h"

#include <algorithm>

namespace vitadaw::platform::juce_adapter {
namespace {
template <typename Value>
void selectValue(juce::ComboBox& box, const std::vector<Value>& values, Value desired,
                 bool fallback, const juce::String& suffix) {
    const auto found = std::find(values.begin(), values.end(), desired);
    if (found != values.end())
        box.setSelectedId(static_cast<int>(found - values.begin()) + 1, juce::dontSendNotification);
    else if (fallback && !values.empty()) box.setSelectedId(1, juce::dontSendNotification);
    else if (desired > 0) box.setText(juce::String(desired) + suffix + " (effective)", juce::dontSendNotification);
}
} // namespace

AudioSettingsComponent::AudioSettingsComponent(commands::ICommandDispatcher& dispatcher,
    application::DawApplication& application) : dispatcher_(dispatcher), application_(application) {
    for (auto* component : std::initializer_list<juce::Component*>{&inputLabel_, &outputLabel_,
             &rateLabel_, &bufferLabel_, &effectiveLabel_, &resultLabel_, &optionsLabel_,
             &input_, &output_, &rate_, &buffer_, &apply_, &refresh_}) addAndMakeVisible(*component);
    inputLabel_.setText("INPUT DEVICE", juce::dontSendNotification);
    outputLabel_.setText("OUTPUT DEVICE", juce::dontSendNotification);
    rateLabel_.setText("SAMPLE RATE", juce::dontSendNotification);
    bufferLabel_.setText("BUFFER SIZE", juce::dontSendNotification);
    input_.setTitle("INPUT DEVICE"); output_.setTitle("OUTPUT DEVICE");
    rate_.setTitle("SAMPLE RATE"); buffer_.setTitle("BUFFER SIZE");
    effectiveLabel_.setJustificationType(juce::Justification::topLeft);
    resultLabel_.setJustificationType(juce::Justification::topLeft);
    optionsLabel_.setText("Options are device-reported. Effective rate/buffer are confirmed after Apply.", juce::dontSendNotification);
    input_.onChange = output_.onChange = [this] { updateCapabilities(true); };
    rate_.onChange = [this] {
        // Re-query announced buffers; some drivers refine their list only
        // after opening at the new rate. Apply always reads back the result.
        updateCapabilities(true);
    };
    buffer_.onChange = [this] { updateAvailability(); };
    refresh_.onClick = [this] {
        if (application_.audioDeviceConfiguration().canRetry) {
            audio::AudioDeviceConfiguration retry;
            retry.retryDisconnectedRoute = true;
            const auto result = dispatcher_.dispatch(commands::ApplyAudioDeviceConfiguration{retry});
            resultLabel_.setText(result.message, juce::dontSendNotification);
        }
        reload();
    };
    apply_.onClick = [this] {
        const auto r = rate_.getSelectedItemIndex();
        const auto b = buffer_.getSelectedItemIndex();
        if (r < 0 || b < 0) return;
        audio::AudioDeviceConfiguration request;
        request.inputDeviceName = input_.getText().toStdString();
        request.outputDeviceName = output_.getText().toStdString();
        request.sampleRate = capabilities_.sampleRates.at(static_cast<std::size_t>(r));
        request.bufferSize = capabilities_.bufferSizes.at(static_cast<std::size_t>(b));
        const auto result = dispatcher_.dispatch(commands::ApplyAudioDeviceConfiguration{request});
        resultLabel_.setText(result.message, juce::dontSendNotification);
        reload(); // Success and failure both show observed, never requested, values.
    };
    setSize(780, 300);
    reload();
}

void AudioSettingsComponent::reload() {
    const auto model = application_.audioDeviceConfiguration();
    input_.clear(juce::dontSendNotification);
    output_.clear(juce::dontSendNotification);
    for (const auto& name : model.inputDevices) input_.addItem(name, input_.getNumItems() + 1);
    for (const auto& name : model.outputDevices) output_.addItem(name, output_.getNumItems() + 1);
    const auto choose = [](juce::ComboBox& box, const std::string& name) {
        for (int i = 0; i < box.getNumItems(); ++i)
            if (box.getItemText(i).toStdString() == name) { box.setSelectedItemIndex(i, juce::dontSendNotification); return; }
        if (box.getNumItems() > 0) box.setSelectedItemIndex(0, juce::dontSendNotification);
    };
    choose(input_, model.effective.inputDeviceName);
    choose(output_, model.effective.outputDeviceName);
    rate_.clear(juce::dontSendNotification);
    buffer_.clear(juce::dontSendNotification);
    capabilities_ = application_.audioDeviceCapabilities(input_.getText().toStdString(), output_.getText().toStdString());
    for (const auto value : capabilities_.sampleRates) rate_.addItem(juce::String(value, 0) + " Hz", rate_.getNumItems() + 1);
    for (const auto value : capabilities_.bufferSizes) buffer_.addItem(juce::String(value) + " frames", buffer_.getNumItems() + 1);
    selectValue(rate_, capabilities_.sampleRates, model.effective.sampleRate, false, " Hz");
    selectValue(buffer_, capabilities_.bufferSizes, model.effective.bufferSize, false, " frames");
    if (!capabilities_.errorMessage.empty()) resultLabel_.setText(capabilities_.errorMessage, juce::dontSendNotification);
    updateAvailability();
}

void AudioSettingsComponent::updateCapabilities(bool chooseFallback) {
    const auto oldRateIndex = rate_.getSelectedItemIndex();
    const auto oldBufferIndex = buffer_.getSelectedItemIndex();
    const auto current = application_.audioDeviceConfiguration();
    const auto oldRate = oldRateIndex >= 0 ? capabilities_.sampleRates.at(static_cast<std::size_t>(oldRateIndex)) : current.effective.sampleRate;
    const auto oldBuffer = oldBufferIndex >= 0 ? capabilities_.bufferSizes.at(static_cast<std::size_t>(oldBufferIndex)) : current.effective.bufferSize;
    capabilities_ = application_.audioDeviceCapabilities(input_.getText().toStdString(), output_.getText().toStdString());
    rate_.clear(juce::dontSendNotification); buffer_.clear(juce::dontSendNotification);
    for (const auto value : capabilities_.sampleRates) rate_.addItem(juce::String(value, 0) + " Hz", rate_.getNumItems() + 1);
    for (const auto value : capabilities_.bufferSizes) buffer_.addItem(juce::String(value) + " frames", buffer_.getNumItems() + 1);
    selectValue(rate_, capabilities_.sampleRates, oldRate, chooseFallback, " Hz");
    selectValue(buffer_, capabilities_.bufferSizes, oldBuffer, chooseFallback, " frames");
    resultLabel_.setText(capabilities_.errorMessage, juce::dontSendNotification);
    updateAvailability();
}

void AudioSettingsComponent::updateEffective(const audio::AudioDeviceConfigurationReadModel& model) {
    if (!model.configurationAvailable) {
        effectiveLabel_.setText("Effective audio configuration unavailable\n" + juce::String(model.diagnostic),
                                juce::dontSendNotification);
        return;
    }
    const auto& c = model.effective;
    juce::String text{"EFFECTIVE — Input: "};
    text << (c.inputDeviceName.empty() ? "None" : c.inputDeviceName) << " (" << static_cast<int>(c.activeInputChannels)
         << " active)\nOutput: " << c.outputDeviceName << " (" << static_cast<int>(c.activeOutputChannels)
         << " active) | " << juce::String(c.sampleRate, 0) << " Hz | " << static_cast<int>(c.bufferSize) << " frames";
    if (!model.diagnostic.empty()) text << "\n" << model.diagnostic;
    effectiveLabel_.setText(text, juce::dontSendNotification);
}

void AudioSettingsComponent::updateAvailability() {
    const auto model = application_.audioDeviceConfiguration();
    updateEffective(model);
    refresh_.setButtonText(model.canRetry ? "Retry device" : "Refresh");
    for (auto* box : {&input_, &output_, &rate_, &buffer_}) box->setEnabled(model.canApply);
    apply_.setEnabled(model.canApply && capabilities_.errorMessage.empty() &&
        input_.getSelectedId() > 0 && output_.getSelectedId() > 0 &&
        rate_.getSelectedId() > 0 && buffer_.getSelectedId() > 0);
}

void AudioSettingsComponent::resized() {
    auto bounds = getLocalBounds().reduced(14);
    auto row = bounds.removeFromTop(52);
    auto column = row.removeFromLeft(row.getWidth() / 2).reduced(0, 2);
    inputLabel_.setBounds(column.removeFromTop(20)); input_.setBounds(column.reduced(0, 1));
    column = row.reduced(8, 2);
    outputLabel_.setBounds(column.removeFromTop(20)); output_.setBounds(column.reduced(0, 1));
    row = bounds.removeFromTop(52);
    column = row.removeFromLeft(row.getWidth() / 2).reduced(0, 2);
    rateLabel_.setBounds(column.removeFromTop(20)); rate_.setBounds(column.reduced(0, 1));
    column = row.reduced(8, 2);
    bufferLabel_.setBounds(column.removeFromTop(20)); buffer_.setBounds(column.reduced(0, 1));
    optionsLabel_.setBounds(bounds.removeFromTop(24));
    row = bounds.removeFromTop(30);
    apply_.setBounds(row.removeFromLeft(100)); row.removeFromLeft(8); refresh_.setBounds(row.removeFromLeft(100));
    effectiveLabel_.setBounds(bounds.removeFromTop(65));
    resultLabel_.setBounds(bounds);
}

AudioSettingsWindow::AudioSettingsWindow(commands::ICommandDispatcher& dispatcher,
    application::DawApplication& application)
    : DialogWindow("Audio Settings", juce::Colour{0xff25282d}, true) {
    setUsingNativeTitleBar(true);
    setContentOwned(new AudioSettingsComponent(dispatcher, application), true);
    if (juce::Desktop::getInstance().getDisplays().getPrimaryDisplay()) centreWithSize(780, 300);
    else setBounds(0,0,780,300);
    setVisible(true);
}

void AudioSettingsWindow::updateAvailability() {
    if (auto* content = dynamic_cast<AudioSettingsComponent*>(getContentComponent())) content->updateAvailability();
}
} // namespace vitadaw::platform::juce_adapter
