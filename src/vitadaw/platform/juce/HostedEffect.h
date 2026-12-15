#pragma once

#include "vitadaw/processors/ProcessorState.h"
#include <juce_core/juce_core.h>

namespace vitadaw::platform::juce_adapter::hosted {

// Called only after the user has selected and separately approved a scanned
// bundle. Builds a capability; the first native instance is created by prepare.
[[nodiscard]] processors::ProcessorState authorize(
    const juce::File& bundle, const juce::var& scan, const juce::var& settings,
    const processors::ProcessorState* reconnect = nullptr);
[[nodiscard]] bool live(processors::ProcessorInstanceId id);
[[nodiscard]] bool showEditor(processors::ProcessorInstanceId id);

} // namespace vitadaw::platform::juce_adapter::hosted
