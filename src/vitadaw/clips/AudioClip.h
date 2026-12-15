#pragma once

#include "vitadaw/media/AudioSource.h"
#include "vitadaw/timeline/Time.h"

#include <compare>
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace vitadaw::clips {

struct ClipId {
    std::uint64_t value{};

    [[nodiscard]] constexpr bool isValid() const noexcept { return value != 0; }
    auto operator<=>(const ClipId&) const = default;
};

// Region gains are linear amplitudes. Preserve the original frame domain
// through trims and splits so neither operation restarts a fade.
struct Envelope {
    double length{}, offset{}, fadeIn{}, fadeOut{};
    float startGain{1}, endGain{1};
    bool operator==(const Envelope&) const = default;
    [[nodiscard]] bool valid(double duration) const noexcept {
        if (*this == Envelope{}) return true;
        return std::isfinite(length) && length > 0 && length <= 0x1p53 &&
            std::isfinite(offset) && offset >= 0 && offset < length &&
            offset + duration <= length + std::max(1.0, length) * 1.0e-12 &&
            fadeIn >= 0 && fadeOut >= 0 && fadeIn + fadeOut <= length &&
            startGain >= 0 && startGain <= 4 && endGain >= 0 && endGain <= 4;
    }
    [[nodiscard]] float at(double frame) const noexcept {
        if (length == 0) return 1;
        const double x = std::clamp(offset + frame, 0.0, length);
        const double gain = startGain + (endGain - startGain) * (x / length);
        if (x < fadeIn) return static_cast<float>(gain * (x / fadeIn));
        if (length - x < fadeOut) return static_cast<float>(gain * ((length - x) / fadeOut));
        return static_cast<float>(gain);
    }
};

// Editable project data. This object must never be read directly by the RT thread.
struct AudioClip {
    ClipId id;
    media::SourceId source;
    timeline::ProjectFramePosition projectStart;
    timeline::ProjectFrameDuration duration;
    timeline::SourceFramePosition sourceOffset;
    Envelope envelope{};

    bool operator==(const AudioClip&) const = default;
};

} // namespace vitadaw::clips
