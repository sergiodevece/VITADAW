#pragma once
#include "vitadaw/tracks/AudioTrack.h"
#include <juce_graphics/juce_graphics.h>
#include <array>

namespace vitadaw::platform::juce_adapter {
// Store compact palette IDs, never JUCE or display-dependent RGB in the model.
inline constexpr std::array<juce::uint32,8> studioTrackPalette{
    0xff52daca, 0xffa99bee, 0xff69b6ec, 0xffe7b66f,
    0xff91d19a, 0xffdf93b5, 0xff67ccde, 0xffb3bcce
};
inline juce::Colour trackColour(const tracks::AudioTrack& track) noexcept {
    const auto id = track.colour ? track.colour : track.id.value;
    return juce::Colour{studioTrackPalette[(id - 1) % studioTrackPalette.size()]};
}
} // namespace vitadaw::platform::juce_adapter
