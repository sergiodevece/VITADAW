#pragma once

#include "vitadaw/midi/MidiRegion.h"

#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace vitadaw::platform::juce_adapter::midi {

using ::vitadaw::midi::Tick;
using ::vitadaw::midi::quarter;
using ::vitadaw::midi::lastTick;
using ::vitadaw::midi::maxNotes;
using ::vitadaw::midi::Note;
using ::vitadaw::midi::Notes;
using ::vitadaw::midi::Controls;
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
[[nodiscard]] std::string load(const std::filesystem::path&, Notes&, Controls* = nullptr);
[[nodiscard]] std::string exportSmf(const std::filesystem::path&, const Notes&,
                                    const musical::MusicalTimeMap&, const Controls& = {});
[[nodiscard]] std::string print(const std::filesystem::path&, const Notes&,
                                const musical::MusicalTimeMap&,
                                const musical::PreparedMusicalTimeMap&);
} // namespace vitadaw::platform::juce_adapter::midi
