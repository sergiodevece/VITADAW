#pragma once

#include "vitadaw/mixer/MixerState.h"
#include "vitadaw/timeline/Time.h"

namespace vitadaw::mixer {

// A single absolute target. The track fader and pan define the starting
// values. The saved end frame stays fixed after locator or tempo edits.
struct TrackAutomation {
    timeline::ProjectFramePosition end;
    GainDb gain;
    Pan pan;
    [[nodiscard]] bool isValid() const noexcept {
        return end.value > 0 && timeline::isSupportedProjectFramePosition(end) &&
               gain.isValid() && pan.isValid();
    }
    bool operator==(const TrackAutomation&) const = default;
};

struct PreparedTrackAutomation {
    double reciprocalEnd{}; // zero disables automation
    PreparedTrackMixState target;

    [[nodiscard]] PreparedTrackMixState apply(PreparedTrackMixState mix, double frame) const noexcept {
        if (reciprocalEnd <= 0.0 || frame <= 0.0) return mix;
        const auto t = static_cast<float>(std::min(1.0, frame * reciprocalEnd));
        if (t >= 1.0F) {
            auto result = target;
            result.muted = mix.muted;
            result.solo = mix.solo;
            return result;
        }
        // Interpolate linear amplitude. Normalize the interpolated mono pan
        // coefficients for equal power. Stereo balance follows the same angle
        // via sin(2a) = 2 sin(a) cos(a), keeping the near side at unity.
        const auto blend = [t](float a, float b) { return a * (1.0F - t) + b * t; };
        mix.linearGain = blend(mix.linearGain, target.linearGain);
        const auto left = blend(mix.monoLeft, target.monoLeft);
        const auto right = blend(mix.monoRight, target.monoRight);
        const auto norm = std::sqrt(left * left + right * right);
        if (norm > 0.0F) {
            mix.monoLeft = left / norm;
            mix.monoRight = right / norm;
            const auto balance = std::min(1.0F, 2.0F * mix.monoLeft * mix.monoRight);
            mix.stereoLeft = left >= right ? 1.0F : balance;
            mix.stereoRight = right >= left ? 1.0F : balance;
        }
        return mix;
    }
};
} // namespace vitadaw::mixer
