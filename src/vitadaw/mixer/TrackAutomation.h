#pragma once

#include "vitadaw/mixer/MixerState.h"
#include "vitadaw/timeline/Time.h"
#include <utility>
#include <vector>

namespace vitadaw::mixer {

// A point is stored at an absolute project frame. Never quantise to device
// blocks, local export offsets or the current tempo when seeking.
struct AutomationPoint {
    timeline::ProjectFramePosition frame;
    float value{}; // dB on gainPoints, [-1, 1] on panPoints
    bool operator==(const AutomationPoint&) const = default;
};
using AutomationPoints = std::vector<AutomationPoint>;
inline constexpr std::size_t maximumPointsPerLane = 512;

struct TrackAutomation {
    // When both lanes are empty, this is the 0.8.4 two-parameter ramp. In
    // point mode the first three fields are a derived summary for inspectors.
    timeline::ProjectFramePosition end;
    GainDb gain;
    Pan pan;
    AutomationPoints gainPoints{}, panPoints{};
    bool enabled{true};

    [[nodiscard]] bool hasPoints() const noexcept {
        return !gainPoints.empty() || !panPoints.empty();
    }
    [[nodiscard]] static TrackAutomation curves(AutomationPoints volume,
                                                AutomationPoints balance,
                                                bool read = true) noexcept {
        TrackAutomation result{};
        if (!volume.empty()) {
            result.end = volume.back().frame;
            result.gain = {volume.back().value};
        }
        if (!balance.empty()) {
            result.end.value = std::max(result.end.value, balance.back().frame.value);
            result.pan = {balance.back().value};
        }
        result.gainPoints = std::move(volume);
        result.panPoints = std::move(balance);
        result.enabled = read;
        return result;
    }

    [[nodiscard]] bool isValid() const noexcept {
        if (!hasPoints())
            return enabled && end.value > 0 && timeline::isSupportedProjectFramePosition(end) &&
                   gain.isValid() && pan.isValid();
        const auto validLane = [](const AutomationPoints& lane, bool isPan) {
            if (lane.size() > maximumPointsPerLane) return false;
            std::int64_t last = -1;
            for (const auto& p : lane) {
                if (!timeline::isSupportedProjectFramePosition(p.frame) || p.frame.value <= last ||
                    !(isPan ? Pan{p.value}.isValid() : GainDb{p.value}.isValid())) return false;
                last = p.frame.value;
            }
            return true;
        };
        return validLane(gainPoints, false) && validLane(panPoints, true) &&
            end.value == std::max(gainPoints.empty() ? 0 : gainPoints.back().frame.value,
                                  panPoints.empty() ? 0 : panPoints.back().frame.value) &&
            gain.value == (gainPoints.empty() ? 0.0F : gainPoints.back().value) &&
            pan.value == (panPoints.empty() ? 0.0F : panPoints.back().value);
    }
    [[nodiscard]] std::size_t pointBytes() const noexcept {
        return (gainPoints.capacity() + panPoints.capacity()) * sizeof(AutomationPoint);
    }
    bool operator==(const TrackAutomation&) const = default;
};

struct PreparedTrackAutomation {
    struct Node {
        double frame{};
        double reciprocalLength{};
        PreparedTrackMixState target;
    };
    std::vector<Node> gainNodes, panNodes;
    // Control thread only. Convert the legacy ramp into one node per lane.
    void prepare(const TrackAutomation& model) {
        const auto compile = [](const AutomationPoints& lane, bool pan, std::vector<Node>& out) {
            out.reserve(lane.size());
            double previous{};
            for (const auto& p : lane) {
                const auto frame = static_cast<double>(p.frame.value);
                out.push_back({frame, frame > previous ? 1.0 / (frame - previous) : 0.0,
                    pan ? prepareLinear(1.0F, {p.value}) : prepareLinear(GainDb{p.value}.linear(), {})});
                previous = frame;
            }
        };
        gainNodes.clear();
        panNodes.clear();
        if (!model.enabled) return;
        if (model.hasPoints()) {
            compile(model.gainPoints, false, gainNodes);
            compile(model.panPoints, true, panNodes);
        } else {
            const auto frame = static_cast<double>(model.end.value);
            const Node node{frame, 1.0 / frame, prepareLinear(model.gain.linear(), model.pan)};
            gainNodes.push_back(node);
            panNodes.push_back(node);
        }
    }

    [[nodiscard]] bool active() const noexcept { return !gainNodes.empty() || !panNodes.empty(); }

    // Stateless bounded lookup handles loop wraps, seeks and fractional
    // positions alike. An empty lane follows the live, smoothed control.
    struct Segment {
        const PreparedTrackMixState& from;
        const PreparedTrackMixState& to;
        float t;
    };
    [[nodiscard]] static Segment segment(const std::vector<Node>& lane, double frame,
                                         const PreparedTrackMixState& initial) noexcept {
        const auto next = std::upper_bound(lane.begin(), lane.end(), frame,
            [](double pos, const Node& n) { return pos < n.frame; });
        if (next == lane.end()) return {lane.back().target, lane.back().target, 1.0F};
        const bool start = next == lane.begin();
        const auto offset = frame - (start ? 0.0 : (next - 1)->frame);
        return {start ? initial : (next - 1)->target, next->target,
                static_cast<float>(std::clamp(offset * next->reciprocalLength, 0.0, 1.0))};
    }

    [[nodiscard]] PreparedTrackMixState apply(PreparedTrackMixState mix, double frame) const noexcept {
        const auto blend = [](float a, float b, float t) { return a * (1.0F - t) + b * t; };
        if (!gainNodes.empty()) {
            const auto s = segment(gainNodes, frame, mix);
            mix.linearGain = blend(s.from.linearGain, s.to.linearGain, s.t);
        }
        if (panNodes.empty()) return mix;
        const auto s = segment(panNodes, frame, mix);
        if (s.t >= 1.0F || s.t <= 0.0F) {
            const auto& pan = s.t >= 1.0F ? s.to : s.from;
            mix.monoLeft = pan.monoLeft;
            mix.monoRight = pan.monoRight;
            mix.stereoLeft = pan.stereoLeft;
            mix.stereoRight = pan.stereoRight;
            return mix;
        }
        // Normalize the interpolated mono coefficients for equal power.
        // Stereo balance follows the same angle and keeps the near side at unity.
        const auto left = blend(s.from.monoLeft, s.to.monoLeft, s.t);
        const auto right = blend(s.from.monoRight, s.to.monoRight, s.t);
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
