#pragma once
#include "vitadaw/audio/RecordingTypes.h"
#include "vitadaw/transport/TransportState.h"
#include <chrono>
#include <cstdint>
#include <optional>

namespace vitadaw::application {
enum class CloseAction { waitForRecording, confirmDiscard, quit };

[[nodiscard]] constexpr CloseAction closeAction(audio::RecordingPhase phase, bool dirty) noexcept {
    using Phase = audio::RecordingPhase;
    if (phase == Phase::prepared || phase == Phase::capturing || phase == Phase::finalizing)
        return CloseAction::waitForRecording;
    return dirty ? CloseAction::confirmDiscard : CloseAction::quit;
}

// Driven on the message thread. Delay for one interval from the first dirty
// observation, not the last keypress. Never service I/O during active capture.
class AutosaveSchedule {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto interval = std::chrono::seconds{60};

    [[nodiscard]] bool due(Clock::time_point now, bool dirty, std::uint64_t revision,
                           audio::RecordingPhase phase, transport::PlaybackState playback,
                           std::uint64_t nativeRevision = 0) noexcept {
        if (!dirty || (lastSaved_ == revision && lastNative_ == nativeRevision)) {
            deadline_.reset();
            return false;
        }
        if (!deadline_) deadline_ = now + interval;
        if (now < *deadline_ || playback != transport::PlaybackState::stopped ||
            closeAction(phase, dirty) == CloseAction::waitForRecording)
            return false;
        deadline_ = now + interval; // Bound retries even on permission or disk failures.
        return true;
    }

    void saved(std::uint64_t revision, std::uint64_t nativeRevision = 0) noexcept {
        lastSaved_ = revision;
        lastNative_ = nativeRevision;
        deadline_.reset();
    }

private:
    std::optional<Clock::time_point> deadline_;
    std::optional<std::uint64_t> lastSaved_;
    std::uint64_t lastNative_{};
};
} // namespace vitadaw::application
