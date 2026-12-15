#pragma once
#include "vitadaw/timeline/Time.h"
#include <cstddef>
#include <string>
#include <string_view>

namespace vitadaw::timeline {

[[nodiscard]] bool validDisplayName(std::string_view, std::size_t maximumBytes) noexcept;

// Absolute project frames. The frame itself is the unique key. Markers do not
// extend the audible range or follow re-tempo operations.
inline constexpr std::size_t maximumMarkers = 128;
struct Marker {
    ProjectFramePosition frame;
    std::string name;
    bool operator==(const Marker&) const = default;
    [[nodiscard]] bool isValid() const noexcept;
};
} // namespace vitadaw::timeline
