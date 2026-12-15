#pragma once
#include "vitadaw/midi/MidiRegion.h"
#include <limits>
#include <optional>
#include <stdexcept>

namespace vitadaw::midi {
// Use the caller's allocator and preserve its 4096-byte string guard. Opaque
// controller state is split into bounded hexadecimal chunks with a canonical
// spelling. Decoding the document never talks to a plugin or opens a device.
template<class J>
[[nodiscard]] J encodeRegion(const Region& r) {
    if (!r.valid()) throw std::invalid_argument("Invalid MIDI region");
    auto notes = J::array(), controls = J::array(), state = J::array();
    for (const auto& n : r.notes)
        notes.push_back(J::array({n.start, n.end, n.key, n.velocity, n.channel}));
    for (const auto& c : r.controls)
        controls.push_back(J::array({c.tick, c.number, c.value, c.channel}));
    constexpr auto digits = "0123456789abcdef";
    for (std::size_t at = 0; at < r.state.size();) {
        std::string text;
        text.reserve(4096);
        for (; at < r.state.size() && text.size() < 4096; ++at) {
            text += digits[r.state[at] >> 4];
            text += digits[r.state[at] & 15];
        }
        state.push_back(std::move(text));
    }
    return J{{"notes", std::move(notes)}, {"controls", std::move(controls)},
             {"delay", r.delay}, {"grid", r.grid}, {"strength", r.strength},
             {"swing", r.swing}, {"transpose", r.transpose}, {"velocity", r.velocity},
             {"gate", r.gate}, {"inputChannel", r.inputChannel}, {"inputId", r.inputId},
             {"muted", r.muted}, {"instrument", r.sound == Sound::sine ? "sine" : "LAB-S1-0.1.3"},
             {"state", std::move(state)}};
}

template<class J>
[[nodiscard]] std::optional<Region> decodeRegion(const J& j) {
    if (!j.is_object() || j.size() != 14) return {};
    for (const auto* key : {"notes", "controls", "delay", "grid", "strength", "swing",
            "transpose", "velocity", "gate", "inputChannel", "inputId", "muted", "instrument", "state"})
        if (!j.contains(key)) return {};
    const auto& notes = j.at("notes");
    const auto& controls = j.at("controls");
    const auto& state = j.at("state");
    if (!notes.is_array() || notes.size() > maxNotes || !controls.is_array() ||
        controls.size() > maxControls || !state.is_array() || state.size() > maxStateBytes / 2048 ||
        !j.at("muted").is_boolean() || !j.at("inputId").is_string()) return {};
    bool ok = true;
    const auto number = [&](const J& n) -> int {
        // All supported signed and unsigned MIDI fields fit the SMF tick bound.
        if (n.is_number_integer() && n.template get<double>() >= -lastTick &&
            n.template get<double>() <= lastTick) return n.template get<int>();
        ok = false;
        return 0;
    };
    Region r;
    r.delay = number(j.at("delay"));
    r.grid = number(j.at("grid"));
    r.strength = number(j.at("strength"));
    r.swing = number(j.at("swing"));
    r.transpose = number(j.at("transpose"));
    r.velocity = number(j.at("velocity"));
    r.gate = number(j.at("gate"));
    r.inputChannel = number(j.at("inputChannel"));
    r.inputId = j.at("inputId").template get<std::string>();
    r.muted = j.at("muted").template get<bool>();
    if (j.at("instrument") == "LAB-S1-0.1.3") r.sound = Sound::heritage;
    else if (j.at("instrument") != "sine") return {};
    r.notes.reserve(notes.size());
    for (const auto& n : notes) {
        if (!n.is_array() || n.size() != 5) return {};
        r.notes.push_back({number(n.at(0)), number(n.at(1)), number(n.at(2)),
                           number(n.at(3)), number(n.at(4))});
    }
    r.controls.reserve(controls.size());
    for (const auto& c : controls) {
        if (!c.is_array() || c.size() != 4) return {};
        r.controls.push_back({number(c.at(0)), number(c.at(1)), number(c.at(2)), number(c.at(3))});
    }
    for (std::size_t i = 0; i < state.size(); ++i) {
        if (!state.at(i).is_string()) return {};
        const auto& text = state.at(i).template get_ref<const std::string&>();
        if (text.empty() || text.size() > 4096 || text.size() % 2 != 0 ||
            (i + 1 < state.size() && text.size() != 4096)) return {};
        const auto hex = [&](char ch) {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
            ok = false;
            return 0;
        };
        for (std::size_t k = 0; k < text.size(); k += 2) {
            const auto high = hex(text[k]);
            r.state.push_back(static_cast<std::uint8_t>((high << 4) | hex(text[k+1])));
        }
    }
    if (!ok || !r.valid()) return {};
    return r;
}
} // namespace vitadaw::midi
