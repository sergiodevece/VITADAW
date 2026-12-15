#pragma once

#include "vitadaw/processors/IAudioProcessor.h"

#include <span>
#include <string_view>

namespace vitadaw::processors {

// IDs are part of the project format. Never reorder or reuse an ID within a type.
inline constexpr std::size_t maximumAudioProParameters = 10;
inline constexpr const char* gainer80Type = "vitalab.g80.v1";
inline constexpr const char* labTType = "vitalab.lab-t.v1";

struct AudioProParameter {
    ParameterId id;
    const char* label;
    const char* suffix;
    float minimum, maximum, initial;
    bool toggle{};
    [[nodiscard]] bool accepts(float value) const noexcept;
};

[[nodiscard]] std::span<const AudioProParameter> audioProParameters(
    std::string_view type) noexcept;
[[nodiscard]] bool validAudioProParameter(std::string_view type, ParameterId id,
                                         float value) noexcept;
[[nodiscard]] bool validAudioProState(const ProcessorState& state) noexcept;
[[nodiscard]] std::unique_ptr<IAudioProcessor> createAudioPro(const ProcessorState& state);

} // namespace vitadaw::processors
