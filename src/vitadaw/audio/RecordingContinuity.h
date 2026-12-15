#pragma once

#include "vitadaw/audio/RecordingTypes.h"

#include <algorithm>
#include <cmath>
#include <optional>

namespace vitadaw::audio {

// Callback-owned evidence only. No control-thread reset/read, wall clock,
// allocation or PCM repair. A new session never inherits an old timestamp.
class RecordingContinuity final {
public:
    static constexpr double intervalFloorNs = 2000000.0;
    static constexpr double intervalPeriodTolerance = 0.5;
    static constexpr double windowNs = 1000000000.0;
    static constexpr double windowRelativeTolerance = 0.005;

    void reset() noexcept { *this = {}; }

    // host time describes the first frame of this callback. Frame count may
    // vary: the elapsed interval belongs to the PREVIOUS callback's frames.
    // False means detected inconsistent timing, not a measured hardware rate.
    [[nodiscard]] bool observe(RecordingSessionId session, timeline::SampleRate rate,
        std::size_t frames, std::optional<std::uint64_t> hostTimeNs) noexcept {
        if (session != session_) {
            reset();
            session_ = session;
        }
        if (frames == 0) return true; // no audio/time evidence
        if (!hostTimeNs || !rate.isValid()) {
            anchored_ = false; // never bridge an interval without timestamps
            return true;
        }
        const auto host = *hostTimeNs;
        if (!anchored_) {
            anchored_ = true;
            previousHost_ = windowHost_ = host;
            previousFrames_ = frames;
            expectedWindowNs_ = 0.0;
            return true;
        }
        if (host <= previousHost_) return false;
        const auto expected = static_cast<double>(previousFrames_) * 1000000000.0 / rate.hertz();
        const auto actual = static_cast<double>(host - previousHost_);
        if (std::abs(actual - expected) >
            std::max(intervalFloorNs, expected * intervalPeriodTolerance)) return false;

        expectedWindowNs_ += expected;
        // Check partial windows too: an early Stop must not hide timing
        // evidence already outside tolerance. Renew the anchor every nominal
        // second to bound accumulation error and accepted clock skew.
        const auto elapsed = static_cast<double>(host - windowHost_);
        if (std::abs(elapsed - expectedWindowNs_) >
            std::max(intervalFloorNs, expectedWindowNs_ * windowRelativeTolerance)) return false;
        if (expectedWindowNs_ >= windowNs) {
            windowHost_ = host;
            expectedWindowNs_ = 0.0;
        }
        previousHost_ = host;
        previousFrames_ = frames;
        return true;
    }

private:
    RecordingSessionId session_{};
    bool anchored_{};
    std::uint64_t previousHost_{};
    std::uint64_t windowHost_{};
    std::size_t previousFrames_{};
    double expectedWindowNs_{};
};

} // namespace vitadaw::audio
