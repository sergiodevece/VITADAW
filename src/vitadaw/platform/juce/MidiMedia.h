#pragma once

#include "vitadaw/musical/MusicalTime.h"

#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace vitadaw::platform::juce_adapter::midi {

// One document of notes, in absolute project ticks. Track boundaries and
// controllers are intentionally not represented in this first notes-only editor.
using Tick = std::int64_t;
inline constexpr Tick quarter = musical::ppq;
inline constexpr Tick lastTick = 0x0fffffff; // bound every SMF variable-length delta
inline constexpr std::size_t maxNotes = 8192;
struct Note {
    Tick start{}, end{};
    int key{}, velocity{}, channel{};
    bool operator==(const Note&) const = default;
};
using Notes = std::vector<Note>;
struct Event {
    Tick tick{};
    int key{}, velocity{}, channel{}; // velocity 0 means off
};
struct Arrival {
    double seconds{}; // project time
    int key{}, velocity{}, channel{};
};

// Empty error string means success. Inputs are never changed on rejection.
[[nodiscard]] std::string validate(const Notes&);
[[nodiscard]] std::string edit(Notes&, int semitones, Tick snap);
[[nodiscard]] std::vector<Event> orderedEvents(const Notes&);
[[nodiscard]] std::string capture(std::span<const Arrival>, double stopSeconds,
                                  const musical::PreparedMusicalTimeMap&, Notes&);
[[nodiscard]] std::string load(const std::filesystem::path&, Notes&);
[[nodiscard]] std::string exportSmf(const std::filesystem::path&, const Notes&,
                                    const musical::MusicalTimeMap&);
[[nodiscard]] std::string print(const std::filesystem::path&, const Notes&,
                                const musical::MusicalTimeMap&,
                                const musical::PreparedMusicalTimeMap&);
} // namespace vitadaw::platform::juce_adapter::midi
