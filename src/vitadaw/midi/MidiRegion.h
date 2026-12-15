#pragma once

#include "vitadaw/musical/MusicalTime.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

namespace vitadaw::midi {
using Tick = std::int64_t;
inline constexpr Tick quarter = musical::ppq;
inline constexpr Tick lastTick = 0x0fffffff;
inline constexpr std::size_t maxNotes = 8192;
inline constexpr std::size_t maxControls = 8192;
inline constexpr std::size_t maxStateBytes = 1024 * 1024;
inline constexpr int pitchBend = 128; // all other indices are CC numbers

struct Note {
    Tick start{}, end{}; // source interval in ticks, [start, end)
    int key{}, velocity{}, channel{};
    bool operator==(const Note&) const = default;
};
struct Control {
    Tick tick{};
    int number{}, value{}, channel{};
    bool operator==(const Control&) const = default;
    [[nodiscard]] bool valid() const noexcept {
        return tick >= 0 && tick <= lastTick && number >= 0 && number <= pitchBend &&
               value >= 0 && value <= (number == pitchBend ? 16383 : 127) &&
               channel >= 1 && channel <= 16;
    }
};
using Notes = std::vector<Note>;
using Controls = std::vector<Control>;

enum class Sound { sine, heritage };

// One editable region per instrument track. Source ticks and velocities survive
// quantisation, transposition and playback. No executable path or permission
// to instantiate a plugin follows from these fields.
struct Region {
    Notes notes;
    Controls controls;
    Tick delay{};
    Tick grid{}; // zero disables quantisation
    int strength{100}, swing{}, transpose{}, velocity{}, gate{100};
    int inputChannel{}; // zero accepts all input channels
    std::string inputId;
    bool muted{};
    Sound sound{Sound::sine};
    std::vector<std::uint8_t> state;

    // Transient activation, never written to JSON. A reopened document always
    // needs an explicit trust action before audio can reach external code.
    std::uint64_t liveGrant{};

    bool operator==(const Region&) const = default;

    // Called with validated source notes and bounded transform settings.
    [[nodiscard]] Note playback(Note n) const noexcept {
        auto start = n.start;
        if (grid > 0) {
            const auto index = (start + grid / 2) / grid;
            const auto target = index * grid + (index % 2) * grid * swing / 100;
            start += std::llround(static_cast<double>(target - start) * strength / 100.);
        }
        const auto length = std::max<Tick>(1, ((n.end - n.start) * gate + 50) / 100);
        n.start = start + delay;
        n.end = n.start + length;
        n.key += transpose;
        n.velocity = std::clamp(n.velocity + velocity, 1, 127);
        return n;
    }

    [[nodiscard]] bool valid() const {
        if (notes.size() > maxNotes || controls.size() > maxControls ||
            delay < -lastTick || delay > lastTick || grid < 0 || grid > lastTick ||
            strength < 0 || strength > 100 || swing < 0 || swing > 75 ||
            transpose < -127 || transpose > 127 || velocity < -126 || velocity > 126 ||
            gate < 1 || gate > 400 || inputChannel < 0 || inputChannel > 16 ||
            inputId.size() > 1024 || inputId.find('\0') != std::string::npos ||
            (sound != Sound::sine && sound != Sound::heritage) ||
            state.size() > maxStateBytes || (sound == Sound::sine && !state.empty()))
            return false;
        for (auto c : controls)
            if (!c.valid() || c.tick + delay < 0 || c.tick + delay > lastTick) return false;
        auto sorted = notes;
        const auto disjoint = [](Notes& data) {
            for (const auto& n : data)
                if (n.key < 0 || n.key > 127 || n.channel < 1 || n.channel > 16 ||
                    n.velocity < 1 || n.velocity > 127 || n.start < 0 ||
                    n.start >= n.end || n.end > lastTick) return false;
            std::sort(data.begin(), data.end(), [](const Note& a, const Note& b) {
                return std::tie(a.channel, a.key, a.start) < std::tie(b.channel, b.key, b.start);
            });
            for (std::size_t i = 1; i < data.size(); ++i)
                if (data[i].channel == data[i-1].channel && data[i].key == data[i-1].key &&
                    data[i].start < data[i-1].end) return false;
            return true;
        };
        if (!disjoint(sorted)) return false;
        for (auto& n : sorted) n = playback(n);
        return disjoint(sorted);
    }

    [[nodiscard]] Tick endTick() const noexcept {
        Tick end{};
        for (const auto& n : notes) end = std::max(end, playback(n).end);
        for (const auto& c : controls) end = std::max(end, c.tick + delay);
        return end;
    }

    // noexcept for ProjectState::duration. Document edits validate the region
    // and map first. Keep a release allowance after the last scheduled edge.
    [[nodiscard]] timeline::ProjectFrameCount duration(
        const musical::MusicalTimeMap& map, timeline::SampleRate rate) const noexcept {
        if (notes.empty() && controls.empty()) return {};
        const auto end = endTick();
        double seconds{};
        for (std::size_t i = 0; i < map.tempo.events.size(); ++i) {
            const auto& segment = map.tempo.events[i];
            if (segment.tick.value >= end) break;
            const auto to = i + 1 == map.tempo.events.size()
                ? end : std::min(end, map.tempo.events[i+1].tick.value);
            seconds += static_cast<double>(to - segment.tick.value) / quarter * (60. / segment.bpm.value);
        }
        const auto frames = std::ceil((seconds + (sound == Sound::heritage ? 2. : .01)) * rate.hertz());
        return frames > 0 && frames <= timeline::maximumSupportedProjectFrame().value
            ? timeline::ProjectFrameCount{static_cast<std::int64_t>(frames)}
            : timeline::ProjectFrameCount{};
    }
};
} // namespace vitadaw::midi
