#include "vitadaw/application/DawApplication.h"
#include "vitadaw/processors/GainProcessor.h"
#include "vitadaw/midi/MidiInstrument.h"
#include "vitadaw/audio/MidiPreviewBus.h"
#include "vitadaw/processors/AudioPro.h"

#include <exception>
#include <algorithm>
#include <array>
#include <cmath>
#include <iomanip>
#include <new>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace vitadaw::application {

namespace {

const char* clipEditError(project::ProjectState::ClipEditStatus status) noexcept {
    using Status = project::ProjectState::ClipEditStatus;
    switch (status) {
    case Status::clipNotFound:
        return "Clip not found";
    case Status::invalidPosition:
        return "Invalid timeline position";
    case Status::zeroLengthClip:
        return "Edit would create a zero-length clip";
    case Status::sourceBoundsExceeded:
        return "Edit exceeds source bounds";
    case Status::capacityExceeded:
        return "Clip capacity exceeded";
    case Status::trackNotFound:
        return "Target track not found";
    case Status::layoutMismatch:
        return "Clip and target track layouts do not match";
    case Status::success:
        return "";
    }
    return "Clip edit failed";
}

commands::CommandError clipCommandError(
    project::ProjectState::ClipEditStatus status) noexcept {
    using Edit = project::ProjectState::ClipEditStatus;
    using Error = commands::CommandError;
    switch (status) {
    case Edit::clipNotFound:
        return Error::clipNotFound;
    case Edit::invalidPosition:
        return Error::invalidPosition;
    case Edit::zeroLengthClip:
        return Error::zeroLengthClip;
    case Edit::sourceBoundsExceeded:
        return Error::sourceBoundsExceeded;
    case Edit::capacityExceeded:
        return Error::capacityExceeded;
    case Edit::trackNotFound:
        return Error::trackNotFound;
    case Edit::layoutMismatch:
        return Error::layoutMismatch;
    case Edit::success:
        return Error::none;
    }
    return Error::preparationFailed;
}

commands::CommandError importCommandError(
    audio::AudioFilePreparationFailure failure) noexcept {
    using Failure = audio::AudioFilePreparationFailure;
    using Error = commands::CommandError;
    switch (failure) {
    case Failure::fileNotFound:
        return Error::fileNotFound;
    case Failure::permissionDenied:
        return Error::permissionDenied;
    case Failure::unsupportedFormat:
        return Error::unsupportedFormat;
    case Failure::decodeFailed:
        return Error::decodeFailed;
    case Failure::capacityExceeded:
        return Error::capacityExceeded;
    case Failure::none:
    case Failure::preparationFailed:
    case Failure::ioError:
        return Error::preparationFailed;
    }
    return Error::preparationFailed;
}

const char* recordingFailureMessage(audio::RecordingFailure failure) noexcept {
    using Failure = audio::RecordingFailure;
    switch (failure) {
    case Failure::overflow:
        return "Recording stopped because the capture buffer overflowed";
    case Failure::missingInput:
        return "Recording stopped because the requested input channels disappeared";
    case Failure::deviceLost:
        return "Recording stopped because the audio device was lost";
    case Failure::sampleRateChanged:
        return "Recording stopped because the device sample rate changed";
    case Failure::cancelled:
        return "Recording cancelled";
    case Failure::writerFailed:
        return "Recording stopped because the WAV writer failed";
    case Failure::finalizationFailed:
        return "Recording could not be finalized";
    case Failure::shutdown:
        return "Recording cancelled during application shutdown";
    case Failure::deviceStalled:
        return "Recording stopped because the audio device stopped delivering audio";
    case Failure::timingDiscontinuity:
        return "Recording stopped because the audio input timing was discontinuous";
    case Failure::none:
        return "Recording failed";
    }
    return "Recording failed";
}

const char* importFailureMessage(
    audio::AudioFilePreparationFailure failure) noexcept {
    using Failure = audio::AudioFilePreparationFailure;
    switch (failure) {
    case Failure::fileNotFound:
        return "The selected WAV file no longer exists";
    case Failure::permissionDenied:
        return "Permission to read the selected WAV file was denied";
    case Failure::unsupportedFormat:
        return "Only WAV PCM or float files are supported";
    case Failure::decodeFailed:
        return "The selected WAV file could not be decoded";
    case Failure::capacityExceeded:
        return "The selected WAV exceeds the preparation limits";
    case Failure::ioError:
        return "The selected WAV file could not be read";
    case Failure::none:
    case Failure::preparationFailed:
        return "The selected WAV could not be prepared";
    }
    return "The selected WAV could not be prepared";
}

} // namespace

DawApplication::DawApplication(audio::IAudioEngineControl& audioEngine,
                               timeline::SampleRate projectSampleRate,
                               platform::files::IProjectFileIO& files)
    : audioEngine_(audioEngine), session_(projectSampleRate), files_(files) {
    auto map = musical::PreparedMusicalTimeMap::compile(session_.project.musicalTime(), projectSampleRate);
    if (!map) throw std::invalid_argument("Invalid musical time context");
    musicalTime_ = std::move(map.value);
    auto temporal = audioEngine_.prepareTemporalContext(
        session_.project.musicalTime(), session_.project.loopRange(),
        projectSampleRate, musicalRevision_);
    if (!temporal.success()) throw std::invalid_argument("Invalid prepared temporal context");
    const auto loopView = temporal.prepared->loopView;
    int marker{};
    const audio::AudioFileCommitAction commit{&marker, [](void*) noexcept {}};
    if (!audioEngine_.commitPreparedTemporalContext(std::move(temporal.prepared), commit))
        throw std::runtime_error("Temporal context could not be committed");
    preparedLoopView_ = loopView;
}

commands::CommandResult DawApplication::handle(const commands::Command& command) {
    using namespace commands;
    // Serialized application-thread entry point; RT never reads the history.
    try {
        const auto loopback = audioEngine_.loopbackLatencyReadModel();
        if (loopback.busy() &&
            !std::holds_alternative<CancelLoopbackLatencyTest>(command)) {
            return {CommandStatus::rejected,
                    "Physical loopback latency test is running",
                    CommandError::invalidState};
        }
        if (recordingBusy() &&
            !std::holds_alternative<SetTrackPolarity>(command) &&
            !std::holds_alternative<Stop>(command) &&
            !std::holds_alternative<Record>(command) &&
            !std::holds_alternative<CancelRecording>(command) &&
            !std::holds_alternative<SetMetronomeEnabled>(command) &&
            !std::holds_alternative<EnableInputMonitoring>(command) &&
            !std::holds_alternative<DisableInputMonitoring>(command) &&
            !std::holds_alternative<ToggleInputMonitoring>(command) &&
            !std::holds_alternative<SetMonitorGain>(command) &&
            !std::holds_alternative<SetRecordingOffset>(command)) {
            return {CommandStatus::rejected,
                    "Recording is capturing or finalizing",
                    CommandError::invalidState};
        }
        return std::visit([&](const auto& value) -> CommandResult {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, SetTrackRecordArmed>) {
                if (transport_.playback != transport::PlaybackState::stopped)
                    return {CommandStatus::rejected, "Stop before changing record arm",
                            CommandError::transportMustBeStopped};
                const auto* source = session_.project.findTrack(value.track);
                if (value.armed && source && source->midiRegion)
                    return {CommandStatus::rejected, "Use MIDI Record on an instrument", CommandError::invalidState};
                if (value.secondary) {
                    if (!value.armed) {
                        if (session_.secondArmedTrack == value.track) session_.secondArmedTrack.reset();
                        return {CommandStatus::accepted, "Input 2 disarmed"};
                    }
                    const auto* first = session_.armedTrack
                        ? session_.project.findTrack(*session_.armedTrack) : nullptr;
                    const auto* second = session_.project.findTrack(value.track);
                    if (!first || !second || first == second ||
                        first->layout != media::AudioChannelLayout::mono ||
                        second->layout != media::AudioChannelLayout::mono)
                        return {CommandStatus::rejected, "Arm two different mono tracks for inputs 1 and 2",
                                CommandError::layoutMismatch};
                    session_.secondArmedTrack = value.track;
                    return {CommandStatus::accepted, "Inputs 1 and 2 armed on separate mono tracks"};
                }
                if (value.armed) {
                    if (session_.project.findTrack(value.track) == nullptr)
                        return {CommandStatus::rejected, "Audio track not found",
                                CommandError::trackNotFound};
                    session_.secondArmedTrack.reset();
                    session_.armedTrack = value.track;
                    return {CommandStatus::accepted, "Track armed"};
                }
                if (session_.armedTrack == value.track) session_.armedTrack.reset();
                if (!session_.armedTrack || session_.secondArmedTrack == value.track)
                    session_.secondArmedTrack.reset();
                return {CommandStatus::accepted, "Track disarmed"};
            } else if constexpr (std::is_same_v<T, Record>) {
                // Record is the serialized toggle authority. A second Record
                // request terminalizes capture through the same RT Stop command
                // as the transport control; it must never become an implicit
                // Play request after the take has finished.
                if (recordingBusy()) {
                    if (recordingPhase_ == audio::RecordingPhase::finalizing)
                        return {CommandStatus::rejected,
                                "Recording is finalizing",
                                CommandError::invalidState};
                    if (transport_.playback == transport::PlaybackState::stopped)
                        return {CommandStatus::accepted,
                                "Recording stop already scheduled"};
                    const auto request = audioEngine_.tryRequestStop();
                    if (!request.accepted) {
                        return {CommandStatus::rejected,
                                "Recording could not be stopped",
                                CommandError::transportUnavailable};
                    }
                    pendingAudioCommandSequence_ = request.sequence;
                    transport_.playback = request.projectedPlayback;
                    transport_.position = request.projectedPosition;
                    return {CommandStatus::accepted,
                            "Recording stop scheduled"};
                }
                if (transport_.playback != transport::PlaybackState::stopped)
                    return {CommandStatus::rejected, "Record requires Stopped",
                            CommandError::transportMustBeStopped};
                // Preparing physical inputs may cancel queued commands when
                // detaching the callback. Reject an already queued Loop before
                // opening files, even if the UI timer has not observed it yet.
                if (session_.loopEnabled || audioEngine_.projectedTransportSnapshot().loopEnabled)
                    return {CommandStatus::rejected, "Disable Loop before recording",
                            CommandError::invalidState};
                if (!session_.armedTrack)
                    return {CommandStatus::rejected, "Arm an audio track before recording",
                            CommandError::selectTargetTrack};
                if (session_.projectFilePath.empty())
                    return {CommandStatus::rejected, "Save the project before recording",
                            CommandError::invalidState};
                const auto* track = session_.project.findTrack(*session_.armedTrack);
                if (track == nullptr) {
                    session_.reconcileArming();
                    return {CommandStatus::rejected, "Armed audio track no longer exists",
                            CommandError::trackNotFound};
                }
                auto captureLayout = track->layout;
                if (session_.secondArmedTrack) {
                    const auto* second = session_.project.findTrack(*session_.secondArmedTrack);
                    if (!second || second == track || track->layout != media::AudioChannelLayout::mono ||
                        second->layout != media::AudioChannelLayout::mono)
                        return {CommandStatus::rejected, "The armed audio pair is no longer available",
                                CommandError::layoutMismatch};
                    captureLayout = media::AudioChannelLayout::stereo;
                }
                std::optional<PunchRange> punch;
                if (value.punchRange) {
                    if (!preparedLoopView_ || !session_.project.loopRange() ||
                        preparedLoopView_->musical() != *session_.project.loopRange())
                        return {CommandStatus::rejected, "Apply a locator range before recording a punch",
                                CommandError::invalidState};
                    // Integer project samples belonging to [in, out) are
                    // [ceil(in), ceil(out)). Never round an absolute double.
                    const auto boundary = [](audio::DspFramePosition point) {
                        const auto exact = audio::exact::floorPosition(point.exactPosition());
                        return timeline::ProjectFramePosition{exact.frame +
                            (audio::exact::zero(audio::exact::wide(exact.remainder)) ? 0 : 1)};
                    };
                    punch = PunchRange{boundary(preparedLoopView_->exactStart()),
                                       boundary(preparedLoopView_->exactEnd())};
                    if (punch->in.value >= punch->out.value ||
                        !timeline::isSupportedProjectFramePosition(punch->in) ||
                        !timeline::isSupportedProjectFramePosition(punch->out) ||
                        transport_.position.value > punch->in.value)
                        return {CommandStatus::rejected, "Start at or before punch-in",
                                CommandError::invalidState};
                    for (auto target : {session_.armedTrack, session_.secondArmedTrack}) {
                        if (target && !session_.project.clipsIntersectingRange(*target, punch->in, punch->out).empty())
                            return {CommandStatus::rejected, "Punch needs an empty range on each armed track",
                                    CommandError::invalidState};
                    }
                }
                std::string recordingStatus = punch
                    ? "Punch recording. Stop after the end locator." : "Recording";
                auto preparation = audioEngine_.prepareRecording(
                    {*session_.armedTrack, captureLayout, session_.projectFilePath,
                     session_.project.sampleRate(), manualRecordingOffset_});
                if (!preparation.success()) {
                    recordingPhase_ = audio::RecordingPhase::failed;
                    recordingError_ = std::move(preparation.errorMessage);
                    return {CommandStatus::rejected, recordingError_,
                            CommandError::preparationFailed};
                }
                const auto request = audioEngine_.tryRequestRecord(preparation.request);
                if (!request.accepted) {
                    const auto cleanup = audioEngine_.discardRecordingWithDiagnostics(
                        true, "Realtime Record request was rejected");
                    recordingPhase_ = audio::RecordingPhase::failed;
                    recordingError_ = cleanup.primaryError.empty()
                        ? "Realtime Record request was rejected" : cleanup.primaryError;
                    if (!cleanup.clean())
                        recordingError_ += "; recording media retained for recovery";
                    return {CommandStatus::rejected, recordingError_,
                            CommandError::transportUnavailable};
                }
                activePunch_ = punch;
                activeRecording_ = preparation.request;
                recordingPhase_ = audio::RecordingPhase::capturing;
                recordingError_ = std::move(preparation.warningMessage);
                pendingAudioCommandSequence_ = request.sequence;
                transport_.playback = request.projectedPlayback;
                transport_.position = request.projectedPosition;
                return {CommandStatus::accepted,
                        recordingError_.empty() ? std::move(recordingStatus) : recordingError_};
            } else if constexpr (std::is_same_v<T, CancelRecording>) {
                if (!recordingBusy() || !audioEngine_.tryCancelRecording())
                    return {CommandStatus::rejected, "No active recording to cancel",
                            CommandError::invalidState};
                return {CommandStatus::accepted, "Recording cancellation scheduled"};
            } else if constexpr (std::is_same_v<T, SetMidiRegion>) {
                const auto adding = !value.track.isValid();
                if (adding && !value.region)
                    return {CommandStatus::rejected, "An instrument requires a region", CommandError::validationFailed};
                auto candidate = session_.project;
                const auto id = adding
                    ? candidate.addAudioTrack("Instrument", media::AudioChannelLayout::stereo)
                    : value.track;
                const auto* current = session_.project.findTrack(id);
                if ((!adding && !current) || !candidate.setMidiRegion(id, value.region))
                    return {CommandStatus::rejected, "Check MIDI data and destination", CommandError::validationFailed};
                history::UndoableOperation operation;
                if (adding) {
                    auto state = candidate.captureTrackHistoryState(id);
                    if (!state) return {CommandStatus::rejected, "Instrument unavailable", CommandError::preparationFailed};
                    operation.payload = history::AddAudioTrack{
                        std::make_shared<const project::ProjectState::TrackHistoryState>(std::move(*state))};
                } else {
                    if (current->midiRegion == value.region)
                        return {CommandStatus::accepted, "MIDI unchanged"};
                    operation.payload = history::MidiEdit{id, current->midiRegion, value.region};
                }
                auto pending = session_.history.stage(std::move(operation));
                if (!pending)
                    return {CommandStatus::rejected, "MIDI history limit reached", CommandError::historyCapacityExceeded};
                auto result = commitStructuralProject(std::move(candidate), "MIDI applied", &*pending);
                if (result.status == CommandStatus::accepted) session_.reconcileArming();
                return result;
            } else if constexpr (std::is_same_v<T, SetTrackAutomation>) {
                if (!liveEditingSupported() && transport_.playback != transport::PlaybackState::stopped)
                    return {CommandStatus::rejected, "Stop before editing automation",
                            CommandError::transportMustBeStopped};
                const auto* track = session_.project.findTrack(value.track);
                if (!track)
                    return {CommandStatus::rejected, "Select a track", CommandError::trackNotFound};
                std::optional<mixer::TrackAutomation> next;
                if (value.envelope) {
                    if (value.clear || !value.envelope->hasPoints() || !value.envelope->isValid())
                        return {CommandStatus::rejected, "Invalid automation points", CommandError::validationFailed};
                    next = value.envelope;
                } else if (!value.clear) {
                    if (track->automation && track->automation->hasPoints())
                        return {CommandStatus::rejected, "Edit the points in Automation", CommandError::invalidState};
                    if (!preparedLoopView_ || !value.gain.isValid() || !value.pan.isValid())
                        return {CommandStatus::rejected, "Apply a locator range and select valid gain and pan",
                                CommandError::validationFailed};
                    const auto end = audio::exact::floorPosition(preparedLoopView_->exactEnd().exactPosition());
                    next = mixer::TrackAutomation{{end.frame + (audio::exact::zero(
                        audio::exact::wide(end.remainder)) ? 0 : 1)}, value.gain, value.pan};
                }
                if (next == track->automation)
                    return {CommandStatus::accepted, "Track automation unchanged"};
                history::UndoableOperation operation{history::AutomationEdit{value.track, track->automation, next}};
                auto candidate = session_.project;
                if (!operation.apply(candidate, true))
                    return {CommandStatus::rejected, "Invalid automation", CommandError::validationFailed};
                auto pending = session_.history.stage(std::move(operation));
                if (!pending)
                    return {CommandStatus::rejected, "History capacity exceeded", CommandError::historyCapacityExceeded};
                return commitStructuralProject(std::move(candidate),
                    value.clear ? "Track automation cleared" : "Track automation applied", &*pending);
            } else if constexpr (std::is_same_v<T, EditMarker>) {
                if (!liveEditingSupported() && transport_.playback != transport::PlaybackState::stopped)
                    return {CommandStatus::rejected, "Stop before changing markers",
                            CommandError::transportMustBeStopped};
                if (!value.remove && session_.project.markers().size() >= timeline::maximumMarkers)
                    return {CommandStatus::rejected, "Marker limit reached", CommandError::capacityExceeded};
                auto candidate = session_.project;
                history::UndoableOperation operation{history::MarkerEdit{value.marker, value.remove}};
                if (!operation.apply(candidate, true))
                    return {CommandStatus::rejected, "Invalid marker, occupied frame or stale selection",
                            CommandError::validationFailed};
                auto pending = session_.history.stage(std::move(operation));
                if (!pending)
                    return {CommandStatus::rejected, "History capacity exceeded",
                            CommandError::historyCapacityExceeded};
                CommandResult result{CommandStatus::accepted, value.remove ? "Marker deleted" : "Marker added"};
                // No prepared DSP, transport or tempo state depends on markers.
                session_.project.swap(candidate);
                session_.history.commit(std::move(*pending));
                return result;
            } else if constexpr (commands::isMusicalCommand<T>) {
                return musicalCommand(command);
            } else if constexpr (std::is_same_v<T, SaveProject> || std::is_same_v<T, SaveProjectAs> ||
                          std::is_same_v<T, LoadProject>) {
                return persistenceCommand(command);
            } else if constexpr (std::is_same_v<T, Undo> || std::is_same_v<T, Redo>) {
                return traverseHistory(std::is_same_v<T, Redo>);
            } else if constexpr (std::is_same_v<T, SetTrackIdentity>) {
                const auto* track = session_.project.findTrack(value.track);
                if (!track) return {CommandStatus::rejected, "Track no longer available",
                                    CommandError::trackNotFound};
                if (value.colour > 8 || (track->name != value.name &&
                    !timeline::validDisplayName(value.name, 4096)))
                    return {CommandStatus::rejected, "Choose a name and a valid track colour",
                            CommandError::validationFailed};
                if (track->name == value.name && track->colour == value.colour)
                    return {CommandStatus::accepted, "Track unchanged"};
                history::UndoableOperation op{history::TrackIdentityEdit{
                    value.track, track->name, value.name, track->colour, value.colour}};
                auto candidate = session_.project;
                if (!op.apply(candidate, true))
                    return {CommandStatus::rejected, "Track identity mismatch", CommandError::historyInvalid};
                auto pending = session_.history.stage(std::move(op));
                if (!pending) return {CommandStatus::rejected, "History capacity exceeded",
                                      CommandError::historyCapacityExceeded};
                CommandResult result{CommandStatus::accepted, "Track updated"};
                // Metadata is never consumed by the callback or the prepared plan.
                session_.project.swap(candidate);
                session_.history.commit(std::move(*pending));
                return result;
            } else if constexpr (std::is_same_v<T, ReorderAudioTrack>) {
                if (!liveEditingSupported() && transport_.playback != transport::PlaybackState::stopped)
                    return {CommandStatus::rejected, "Stop before reordering tracks",
                            CommandError::transportMustBeStopped};
                auto candidate = session_.project;
                const auto edit = candidate.reorderAudioTrack(
                    value.track, value.anchor,
                    value.placement == TrackPlacement::after);
                if (!edit) {
                    return {CommandStatus::rejected, "Audio track not found",
                            CommandError::trackNotFound};
                }
                if (!edit.changed) {
                    return {CommandStatus::accepted, "Track order unchanged"};
                }
                history::UndoableOperation operation;
                operation.payload = history::ReorderAudioTrack{
                    value.track, edit.beforeIndex, edit.afterIndex};
                auto pending = session_.history.stage(std::move(operation));
                if (!pending)
                    return {CommandStatus::rejected, "History capacity exceeded",
                            CommandError::historyCapacityExceeded};
                return commitStructuralProject(
                    std::move(candidate), "Audio track reordered", &*pending);
            } else if constexpr (std::is_same_v<T, AddAudioTrack> ||
                                 std::is_same_v<T, DeleteAudioTrack>) {
                if (!liveEditingSupported() && transport_.playback != transport::PlaybackState::stopped)
                    return {CommandStatus::rejected, "Stop before changing tracks",
                            CommandError::transportMustBeStopped};
                if (!session_.history.canCreateState())
                    return {CommandStatus::rejected, "History token capacity exceeded",
                            CommandError::historyCapacityExceeded};
                auto candidate = session_.project;
                std::optional<project::ProjectState::TrackHistoryState> state;
                if constexpr (std::is_same_v<T, AddAudioTrack>) {
                    if (candidate.tracks().size() >= project::ProjectState::maximumTracks)
                        return {CommandStatus::rejected, "Audio track capacity exceeded",
                                CommandError::capacityExceeded};
                    if (value.layout != media::AudioChannelLayout::mono &&
                        value.layout != media::AudioChannelLayout::stereo)
                        return {CommandStatus::rejected, "Invalid audio track layout",
                                CommandError::layoutMismatch};
                    if (value.duplicateSource && !candidate.findTrack(*value.duplicateSource))
                        return {CommandStatus::rejected, "Select a track to duplicate",
                                CommandError::trackNotFound};
                    const auto id = value.duplicateSource
                        ? candidate.duplicateAudioTrack(*value.duplicateSource)
                        : candidate.addAudioTrack(value.name, value.layout);
                    if (!id.isValid())
                        return {CommandStatus::rejected, "Track copy exceeds project capacity",
                                CommandError::capacityExceeded};
                    state = candidate.captureTrackHistoryState(id);
                } else {
                    if (session_.project.findTrack(value.track) == nullptr)
                        return {CommandStatus::rejected, "Audio track not found",
                                CommandError::trackNotFound};
                    state = candidate.removeAudioTrack(value.track);
                }
                if (!state)
                    return {CommandStatus::rejected, "Track operation could not be staged",
                            CommandError::preparationFailed};
                auto owned = std::make_shared<const project::ProjectState::TrackHistoryState>(
                    std::move(*state));
                history::UndoableOperation operation;
                if constexpr (std::is_same_v<T, AddAudioTrack>)
                    operation.payload = history::AddAudioTrack{std::move(owned)};
                else
                    operation.payload = history::DeleteAudioTrack{std::move(owned)};
                auto pending = session_.history.stage(std::move(operation));
                if (!pending)
                    return {CommandStatus::rejected, "History capacity exceeded",
                            CommandError::historyCapacityExceeded};
                auto result = commitStructuralProject(
                    std::move(candidate),
                    std::is_same_v<T, AddAudioTrack> ? "Audio track added"
                                                     : "Audio track deleted",
                    &*pending);
                if (result.status == CommandStatus::accepted) session_.reconcileArming();
                return result;
            } else if constexpr (std::is_same_v<T, EditRegionGain>) {
                if (!liveEditingSupported() && transport_.playback != transport::PlaybackState::stopped)
                    return {CommandStatus::rejected, "Stop before changing fades",CommandError::transportMustBeStopped};
                using Mode = EditRegionGain::Mode;
                const bool pair = value.mode == Mode::crossfade;
                if (value.clips.size() != (pair ? 2u : 1u))
                    return {CommandStatus::rejected, pair ? "Select two overlapping regions" : "Select one region"};
                history::RegionGain edit;
                for (auto id : value.clips) {
                    const auto* clip = session_.project.findClip(id);
                    if (!clip) return {CommandStatus::rejected, "Region missing", CommandError::clipNotFound};
                    edit.before.push_back({session_.project.trackContainingClip(id),*clip});
                }
                if (pair && edit.before[0].clip.projectStart.value > edit.before[1].clip.projectStart.value)
                    std::swap(edit.before[0],edit.before[1]);
                edit.after = edit.before;
                auto& a = edit.after.front().clip;
                auto& b = edit.after.back().clip;
                auto& e = a.envelope;
                if (value.mode == Mode::reset) e = {};
                else if (pair) {
                    const auto distance = b.projectStart.value - a.projectStart.value;
                    const auto overlap = a.duration.value - static_cast<double>(distance);
                    if (distance <= 0 || overlap <= 0 || overlap >= b.duration.value)
                        return {CommandStatus::rejected, "Regions need a partial overlap"};
                    auto& f = b.envelope;
                    // Replacing a cropped envelope would alter the opposite edge.
                    if ((e.length && (e.offset || e.length != a.duration.value)) ||
                        (f.length && (f.offset || f.length != b.duration.value)))
                        return {CommandStatus::rejected, "Reset cropped envelopes before crossfading"};
                    e.length = a.duration.value;
                    e.fadeOut = overlap;
                    f.length = b.duration.value;
                    f.fadeIn = overlap;
                } else {
                    if (e.length && (e.offset || e.length != a.duration.value))
                        return {CommandStatus::rejected, "Reset cropped envelope before editing"};
                    e.length = a.duration.value;
                    if (value.mode == Mode::ramp) {
                        e.startGain=value.startGain;
                        e.endGain=value.endGain;
                    } else if (!(value.frames>0))
                        return {CommandStatus::rejected, "Invalid fade length"};
                    else if (value.mode == Mode::fadeIn) e.fadeIn=value.frames;
                    else if (value.mode == Mode::fadeOut) e.fadeOut=value.frames;
                    else return {CommandStatus::rejected, "Invalid envelope"};
                }
                if (edit.before == edit.after) return {CommandStatus::accepted, "Envelope unchanged"};
                auto candidate = session_.project;
                history::UndoableOperation operation{std::move(edit)};
                if (!operation.apply(candidate,true))
                    return {CommandStatus::rejected,"Check fade lengths and gain limits",CommandError::validationFailed};
                auto pending = session_.history.stage(std::move(operation));
                if (!pending) return {CommandStatus::rejected,"History capacity exceeded",CommandError::historyCapacityExceeded};
                return commitStructuralProject(std::move(candidate),"Region gain committed",&*pending);
            } else if constexpr (std::is_same_v<T, MoveClips> ||
                                 std::is_same_v<T, DeleteClips> ||
                                 std::is_same_v<T, DuplicateClips>) {
                if (!liveEditingSupported() && transport_.playback == transport::PlaybackState::playing)
                    return {CommandStatus::rejected, "Stop before editing history",
                            CommandError::transportMustBeStopped};
                if (value.clips.empty())
                    return {CommandStatus::rejected, "Select at least one clip",
                            CommandError::validationFailed};
                auto candidate = session_.project;
                project::ProjectState::BatchClipEditResult edit;
                if constexpr (std::is_same_v<T, MoveClips>)
                    edit = candidate.moveClips(value.clips, value.deltaFrames);
                else if constexpr (std::is_same_v<T, DeleteClips>)
                    edit = candidate.deleteClips(value.clips);
                else
                    edit = candidate.duplicateClips(value.clips, value.deltaFrames);
                if (!edit)
                    return {CommandStatus::rejected, clipEditError(edit.status),
                            clipCommandError(edit.status)};
                if (!edit.changed)
                    return {CommandStatus::accepted, "Clip batch unchanged"};
                history::UndoableOperation operation;
                if constexpr (std::is_same_v<T, MoveClips>)
                    operation.payload = history::MoveClips{
                        std::move(edit.before), std::move(edit.after)};
                else if constexpr (std::is_same_v<T, DeleteClips>)
                    operation.payload = history::DeleteClips{
                        std::move(edit.before)};
                else
                    operation.payload = history::DuplicateClips{
                        std::move(edit.after)};
                auto pending = session_.history.stage(std::move(operation));
                if (!pending)
                    return {CommandStatus::rejected, "History capacity exceeded",
                            CommandError::historyCapacityExceeded};
                return commitStructuralProject(
                    std::move(candidate), "Clip batch committed", &*pending, 0,
                    std::move(edit.createdClips));
            } else if constexpr (std::is_same_v<T, MoveClip> ||
                                 std::is_same_v<T, DuplicateClip> ||
                                 std::is_same_v<T, SplitClip> ||
                                 std::is_same_v<T, TrimClipLeft> ||
                                 std::is_same_v<T, TrimClipRight> ||
                                 std::is_same_v<T, DeleteClip>) {
                if (!liveEditingSupported() && transport_.playback == transport::PlaybackState::playing)
                    return {CommandStatus::rejected, "Stop before editing history",
                            CommandError::transportMustBeStopped};
                const auto* original = session_.project.findClip(value.clip);
                if (!original)
                    return {CommandStatus::rejected, "Clip not found", CommandError::clipNotFound};
                const auto before = *original;
                const auto trackId = session_.project.trackContainingClip(value.clip);
                tracks::TrackId targetTrack = trackId;
                if constexpr (std::is_same_v<T, MoveClip>) {
                    if (value.targetTrack.isValid()) targetTrack = value.targetTrack;
                    if (targetTrack != trackId &&
                        !liveEditingSupported() && transport_.playback != transport::PlaybackState::stopped)
                        return {CommandStatus::rejected,
                                "Stop before moving a clip between tracks",
                                CommandError::transportMustBeStopped};
                }
                auto candidate = session_.project;
                project::ProjectState::ClipEditResult edit;
                history::UndoableOperation operation;
                if constexpr (std::is_same_v<T, MoveClip>)
                    edit = candidate.moveClip(value.clip, targetTrack,
                                              value.projectStart);
                else if constexpr (std::is_same_v<T, DuplicateClip>)
                    edit = candidate.duplicateClip(value.clip, value.projectStart);
                else if constexpr (std::is_same_v<T, SplitClip>)
                    edit = candidate.splitClip(value.clip, value.splitPosition);
                else if constexpr (std::is_same_v<T, TrimClipLeft>)
                    edit = candidate.trimClipLeft(value.clip, value.projectStart);
                else if constexpr (std::is_same_v<T, TrimClipRight>)
                    edit = candidate.trimClipRight(value.clip, value.projectEnd);
                else edit = candidate.deleteClip(value.clip);
                if (!edit)
                    return {CommandStatus::rejected, clipEditError(edit.status),
                            clipCommandError(edit.status)};
                if constexpr (std::is_same_v<T, DuplicateClip>)
                    operation.payload = history::DuplicateClip{trackId, *candidate.findClip(edit.createdClip)};
                else if constexpr (std::is_same_v<T, SplitClip>)
                    operation.payload = history::SplitClip{trackId, before,
                        *candidate.findClip(value.clip), *candidate.findClip(edit.createdClip)};
                else if constexpr (std::is_same_v<T, DeleteClip>)
                    operation.payload = history::DeleteClip{trackId, before};
                else {
                    const auto after = *candidate.findClip(value.clip);
                    if (before == after && trackId == targetTrack)
                        return {CommandStatus::accepted, "Clip unchanged"};
                    if constexpr (std::is_same_v<T, MoveClip>)
                        operation.payload = history::MoveClip{
                            trackId, targetTrack, before, after};
                    else if constexpr (std::is_same_v<T, TrimClipLeft>)
                        operation.payload = history::TrimClipLeft{trackId, before, after};
                    else operation.payload = history::TrimClipRight{trackId, before, after};
                }
                auto pending = session_.history.stage(std::move(operation));
                if (!pending)
                    return {CommandStatus::rejected, "History capacity exceeded",
                            CommandError::historyCapacityExceeded};
                return commitStructuralProject(std::move(candidate), "Clip edit committed",
                                               &*pending);
            } else {
                constexpr bool persistent =
                    !std::is_same_v<T, Play> && !std::is_same_v<T, Pause> &&
                    !std::is_same_v<T, Stop> &&
                    !std::is_same_v<T, SeekToProjectFrame> &&
                    !std::is_same_v<T, GoToStart> &&
                    !std::is_same_v<T, GoToEnd> &&
                    !std::is_same_v<T, SetLoopEnabled> &&
                    !std::is_same_v<T, SetMetronomeEnabled> &&
                    !std::is_same_v<T, SetMetronomeLevel> &&
                    !std::is_same_v<T, EnableInputMonitoring> &&
                    !std::is_same_v<T, DisableInputMonitoring> &&
                    !std::is_same_v<T, ToggleInputMonitoring> &&
                    !std::is_same_v<T, SetMonitorGain> &&
                    !std::is_same_v<T, SetRecordingOffset> &&
                    !std::is_same_v<T, StartLoopbackLatencyTest> &&
                    !std::is_same_v<T, CancelLoopbackLatencyTest>;
                if constexpr (persistent) {
                    if (!session_.history.canCreateState())
                        return {CommandStatus::rejected, "History token capacity exceeded",
                                CommandError::historyCapacityExceeded};
                }
                return execute(command);
            }
        }, command);
    } catch (const std::bad_alloc&) {
        return {CommandStatus::rejected, {}, CommandError::historyCapacityExceeded};
    } catch (...) {
        return {CommandStatus::rejected, {}, CommandError::preparationFailed};
    }
}

commands::CommandResult DawApplication::traverseHistory(bool forward) {
    using namespace commands;
    // A keyboard undo/redo can arrive before the current slider releases focus.
    endMixGesture();
    if (!liveEditingSupported() && transport_.playback == transport::PlaybackState::playing)
        return {CommandStatus::rejected, "Stop before Undo/Redo", CommandError::transportMustBeStopped};
    const auto* entry = forward ? session_.history.redoEntry() : session_.history.undoEntry();
    if (!entry) return {CommandStatus::rejected, "No history entry",
        forward ? CommandError::nothingToRedo : CommandError::nothingToUndo};
    if (!session_.history.canCreateState())
        return {CommandStatus::rejected, "Revision capacity exceeded", CommandError::historyCapacityExceeded};
    const auto expectedToken = forward ? entry->beforeStateToken : entry->afterStateToken;
    if (session_.history.currentStateToken() != expectedToken)
        return {CommandStatus::rejected, "History state diverged", CommandError::historyInvalid};
    std::array<media::SourceId, 2> retired{};
    if (const auto* recording = std::get_if<history::RecordAudio>(&entry->operation.payload)) {
        if (forward) return redoRecordedAudio(*recording);
        retired[0] = recording->first.source.id;
        if (recording->second) retired[1] = recording->second->source.id;
    }
    auto candidate = session_.project;
    if (!entry->operation.apply(candidate, forward))
        return {CommandStatus::rejected, "History entities diverged", CommandError::historyInvalid};
    const bool identity = std::holds_alternative<history::TrackIdentityEdit>(entry->operation.payload);
    if (identity || std::holds_alternative<history::MarkerEdit>(entry->operation.payload)) {
        CommandResult result{CommandStatus::accepted, identity
            ? (forward ? "Track identity redone" : "Track identity undone")
            : (forward ? "Marker redone" : "Marker undone")};
        session_.project.swap(candidate);
        if (forward) session_.history.commitRedo();
        else session_.history.commitUndo();
        return result;
    }
    if (entry->operation.isMusical())
        return commitMusicalProject(std::move(candidate), nullptr, forward ? 1 : -1);
    auto result = commitStructuralProject(
        std::move(candidate), forward ? "Redo committed" : "Undo committed",
        nullptr, forward ? 1 : -1);
    if (result.status == CommandStatus::accepted) {
        session_.reconcileArming();
        for (auto id : retired) if (id.isValid()) session_.waveforms.erase(id);
    }
    return result;
}

commands::CommandResult DawApplication::execute(const commands::Command& command) {
    // Allocate diagnostics before any lightweight parameter publication.
    commands::CommandResult parameterSuccess{commands::CommandStatus::accepted,
                                               "Parameter updated"};
    // Stage all storage on the control thread before publishing to the RT queue.
    // Failed publication never consumes Undo, Redo or a state token.
    std::optional<history::UndoManager::PendingAppend> pendingMix;
    auto stageMix = [&](auto target, auto before, auto after) {
        if (!studioMixHistory_) return true;
        pendingMix = session_.history.stageMix(
            {mixGesture_, command.index(), history::MixDelta{target, before, after}},
            session_.savedStateToken);
        return pendingMix.has_value();
    };
    auto commitMix = [&]() noexcept {
        if (pendingMix) session_.history.commit(std::move(*pendingMix));
        else session_.history.commitBarrier();
    };
    auto commitMixer = [&](project::ProjectState&& candidate, std::string message, bool inserts = false)
        -> commands::CommandResult {
        if (!studioMixHistory_)
            return commitStructuralProject(std::move(candidate), std::move(message));
        const auto& prior = session_.project;
        history::UndoableOperation operation;
        if (inserts) {
            history::InsertHistory edit;
            const auto compare = [&](processors::InsertTarget target, const auto& before, const auto& after) {
                if (before == after) return;
                if (edit) throw std::logic_error("Expected a single insert chain edit");
                edit = std::make_shared<const history::InsertEdit>(
                    history::InsertEdit{target,before,after});
            };
            for (const auto& track : prior.tracks())
                compare(track.id,track.inserts,candidate.findTrack(track.id)->inserts);
            for (const auto& bus : prior.routing().buses())
                compare(bus.id,bus.inserts,candidate.findBus(bus.id)->inserts);
            compare(processors::MasterTarget{},prior.masterInserts(),candidate.masterInserts());
            if (!edit) return {commands::CommandStatus::accepted,"Insert order unchanged"};
            operation.payload = std::move(edit);
        } else {
            const auto& before = prior.routing();
            const auto& after = candidate.routing();
            if (before.sends() == after.sends() && before.trackRoutes() == after.trackRoutes() &&
                before.buses() == after.buses())
                return {commands::CommandStatus::accepted,"Routing unchanged"};
            operation.payload = std::make_shared<const history::RoutingEdit>(
                history::RoutingEdit{before.documentData(),after.documentData()});
        }
        auto pending = session_.history.stage(std::move(operation));
        if (!pending) return {commands::CommandStatus::rejected, "Mix history capacity exceeded",
                              commands::CommandError::historyCapacityExceeded};
        return commitStructuralProject(std::move(candidate),std::move(message),&*pending);
    };
    return std::visit(
        [this, &parameterSuccess, &stageMix, &commitMix, &commitMixer](const auto& value) -> commands::CommandResult {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, commands::AddBus>) {
                if (!liveEditingSupported() && transport_.playback == transport::PlaybackState::playing) {
                    return {commands::CommandStatus::rejected,
                            "Routing cannot change during playback"};
                }
                try {
                    auto candidate = session_.project;
                    const auto id = candidate.addBus(value.name);
                    return commitMixer(
                        std::move(candidate),
                        "Added stereo bus " + std::to_string(id.value));
                } catch (const std::bad_alloc&) {
                    return {commands::CommandStatus::rejected,
                            "Not enough memory to add bus"};
                } catch (const std::exception&) {
                    return {commands::CommandStatus::rejected,
                            "Stereo bus could not be added"};
                }
            } else if constexpr (std::is_same_v<T, commands::AddTrackSend>) {
                if (!liveEditingSupported() && transport_.playback == transport::PlaybackState::playing) {
                    return {commands::CommandStatus::rejected,
                            "Routing cannot change during playback"};
                }
                if (!value.level.isValid() ||
                    !routing::isValid(value.tapPoint)) {
                    return {commands::CommandStatus::rejected,
                            "Invalid send level or tap point"};
                }
                try {
                    auto candidate = session_.project;
                    const auto id = candidate.addSend(
                        value.track, value.destination, value.tapPoint,
                        mixer::SendMixState{value.level, false});
                    return commitMixer(
                        std::move(candidate),
                        "Added track send " + std::to_string(id.value));
                } catch (const std::bad_alloc&) {
                    return {commands::CommandStatus::rejected,
                            "Not enough memory to add send"};
                } catch (const std::exception&) {
                    return {commands::CommandStatus::rejected,
                            "Track send could not be added"};
                }
            } else if constexpr (std::is_same_v<T, commands::AddBusSend>) {
                if (!liveEditingSupported() && transport_.playback == transport::PlaybackState::playing) {
                    return {commands::CommandStatus::rejected,
                            "Routing cannot change during playback"};
                }
                if (!value.level.isValid() ||
                    !routing::isValid(value.tapPoint)) {
                    return {commands::CommandStatus::rejected,
                            "Invalid send level or tap point"};
                }
                try {
                    auto candidate = session_.project;
                    const auto id = candidate.addSend(
                        value.bus, value.destination, value.tapPoint,
                        mixer::SendMixState{value.level, false});
                    return commitMixer(
                        std::move(candidate),
                        "Added bus send " + std::to_string(id.value));
                } catch (const std::bad_alloc&) {
                    return {commands::CommandStatus::rejected,
                            "Not enough memory to add send"};
                } catch (const std::exception&) {
                    return {commands::CommandStatus::rejected,
                            "Bus send could not be added"};
                }
            } else if constexpr (std::is_same_v<T, commands::SetSendRoute>) {
                if (!liveEditingSupported() && transport_.playback == transport::PlaybackState::playing) {
                    return {commands::CommandStatus::rejected,
                            "Routing cannot change during playback"};
                }
                try {
                    auto candidate = session_.project;
                    if (!candidate.setSendRoute(
                            value.send, value.destination, value.tapPoint)) {
                        return {commands::CommandStatus::rejected,
                                "Invalid send route"};
                    }
                    return commitMixer(std::move(candidate),
                                                   "Updated send route");
                } catch (const std::bad_alloc&) {
                    return {commands::CommandStatus::rejected,
                            "Not enough memory to update send route"};
                } catch (...) {
                    return {commands::CommandStatus::rejected,
                            "Send route could not be updated"};
                }
            } else if constexpr (std::is_same_v<T, commands::RemoveSend>) {
                if (!liveEditingSupported() && transport_.playback == transport::PlaybackState::playing) {
                    return {commands::CommandStatus::rejected,
                            "Routing cannot change during playback"};
                }
                try {
                    auto candidate = session_.project;
                    if (!candidate.removeSend(value.send)) {
                        return {commands::CommandStatus::rejected,
                                "Send does not exist"};
                    }
                    return commitMixer(std::move(candidate),
                                                   "Removed send");
                } catch (const std::bad_alloc&) {
                    return {commands::CommandStatus::rejected,
                            "Not enough memory to remove send"};
                } catch (...) {
                    return {commands::CommandStatus::rejected,
                            "Send could not be removed"};
                }
            } else if constexpr (std::is_same_v<T, commands::LoadAudioFile> ||
                                 std::is_same_v<T, commands::ImportAudioToTrack> ||
                                 std::is_same_v<T, commands::ImportAudioFile>) {
                if (!liveEditingSupported() && transport_.playback == transport::PlaybackState::playing) {
                    return {commands::CommandStatus::rejected,
                            "Clips cannot change during playback",
                            commands::CommandError::transportMustBeStopped};
                }
                if (value.file.empty()) {
                    return {commands::CommandStatus::rejected,
                            "Import cancelled",
                            commands::CommandError::userCancelled};
                }
                audio::AudioFilePreparationResult preparation;
                try {
                    preparation = audioEngine_.prepareWav(value.file);
                } catch (const std::bad_alloc&) {
                    return {commands::CommandStatus::rejected,
                            "Not enough memory to prepare WAV",
                            commands::CommandError::capacityExceeded};
                } catch (const std::exception&) {
                    return {commands::CommandStatus::rejected,
                            "Unexpected error while preparing WAV",
                            commands::CommandError::preparationFailed};
                } catch (...) {
                    return {commands::CommandStatus::rejected,
                            "Unknown error while preparing WAV",
                            commands::CommandError::preparationFailed};
                }
                if (!preparation.success()) {
                    const auto error = importCommandError(preparation.failure);
                    auto message = std::move(preparation.errorMessage);
                    if (message.empty()) message = importFailureMessage(preparation.failure);
                    return {commands::CommandStatus::rejected,
                            std::move(message), error,
                            std::move(preparation.result)};
                }

                std::optional<project::ProjectState> candidate;
                project::ProjectState::ImportedAudio imported;
                std::string successMessage;
                std::optional<history::UndoManager::PendingAppend> historyEdit;
                try {
                    const auto metadata = preparation.prepared->metadata;
                    const auto layout = metadata.channelCount == 1
                                            ? media::AudioChannelLayout::mono
                                            : media::AudioChannelLayout::stereo;
                    candidate.emplace(session_.project);
                    tracks::TrackId target;
                    history::TrackHistoryStatePtr newTrack;
                    if constexpr (std::is_same_v<T, commands::ImportAudioFile>) {
                        if (candidate->tracks().empty() || value.newTrack) {
                            auto name = value.file.stem().string();
                            if (name.empty()) name = "Audio Track";
                            target = candidate->addAudioTrack(std::move(name), layout);
                            if (studioMixHistory_) {
                                auto state = candidate->captureTrackHistoryState(target);
                                if (!state)
                                    return {commands::CommandStatus::rejected, "Cannot retain imported track"};
                                newTrack = std::make_shared<const project::ProjectState::TrackHistoryState>(
                                    std::move(*state));
                            }
                        } else {
                            return {commands::CommandStatus::rejected,
                                    "Choose an existing audio track as the import target",
                                    commands::CommandError::noTargetTrack};
                        }
                    } else {
                        target = value.track;
                        const auto* destination = candidate->findTrack(target);
                        if (destination == nullptr || destination->layout != layout) {
                            return {commands::CommandStatus::rejected,
                                    destination == nullptr
                                        ? "Audio track does not exist"
                                        : "WAV channel layout does not match the target track",
                                    commands::CommandError::noTargetTrack};
                        }
                    }
                    imported = candidate->importAudioToTrack(
                        target, preparation.prepared->media.isValid() ? preparation.prepared->media
                            : media::MediaReference{value.file, {}, {}},
                        metadata.sourceFrameCount, metadata.sourceSampleRate,
                        layout,
                        [&]() {
                            if constexpr (std::is_same_v<T, commands::ImportAudioToTrack> ||
                                          std::is_same_v<T, commands::ImportAudioFile>) {
                                return value.projectStart;
                            }
                            return timeline::ProjectFramePosition{0};
                        }());

                    if (studioMixHistory_) {
                        const auto* source = candidate->findSource(imported.source);
                        const auto* clip = candidate->findClip(imported.clip);
                        if (!source || !clip || !source->media.fingerprint)
                            return {commands::CommandStatus::rejected,
                                    "Cannot import without a verified source", commands::CommandError::preparationFailed};
                        history::RecordAudio edit{{target,*source,*clip}, {}, true, std::move(newTrack)};
                        historyEdit = session_.history.stage(history::UndoableOperation{std::move(edit)});
                        if (!historyEdit) return {commands::CommandStatus::rejected,
                            "Import exceeds history capacity", commands::CommandError::historyCapacityExceeded};
                    }
                    std::ostringstream message;
                    message << "Loaded track " << target.value
                            << ": " << value.file.filename().string() << " | "
                            << std::fixed << std::setprecision(0)
                            << metadata.sourceSampleRate.hertz() << " Hz | "
                            << metadata.channelCount << " ch | "
                            << std::setprecision(3) << metadata.duration.value
                            << " s";
                    successMessage = message.str();
                } catch (const std::bad_alloc&) {
                    return {commands::CommandStatus::rejected,
                            "Not enough memory to prepare project state",
                            commands::CommandError::capacityExceeded};
                } catch (const std::exception&) {
                    return {commands::CommandStatus::rejected,
                            "Project update could not be prepared",
                            commands::CommandError::preparationFailed};
                } catch (...) {
                    return {commands::CommandStatus::rejected,
                            "Unknown error while preparing project state",
                            commands::CommandError::preparationFailed};
                }

                audio::StructuralPlanPreparationResult planPreparation;
                waveform::WaveformCache candidateWaveforms;
                std::string waveformDiagnostic = preparation.prepared->waveformDiagnostic;
                try {
                    candidateWaveforms = session_.waveforms;
                    if (preparation.prepared->waveform) {
                        const auto stored = candidateWaveforms.store(
                            imported.source, preparation.prepared->waveform);
                        if (stored == waveform::WaveformCache::StoreResult::budgetExceeded)
                            waveformDiagnostic = "Waveform cache budget exceeded";
                        else if (stored != waveform::WaveformCache::StoreResult::stored)
                            waveformDiagnostic = "Waveform data was invalid";
                    }
                    if (!waveformDiagnostic.empty())
                        candidateWaveforms.markError(imported.source,
                                                     waveformDiagnostic);
                    else if (!preparation.prepared->waveform)
                        candidateWaveforms.markError(
                            imported.source, "Waveform data was not supplied");
                    planPreparation = audioEngine_.prepareProcessingPlanWithAudio(
                        makePlanSpecification(*candidate), imported.source,
                        std::move(preparation.prepared));
                } catch (const std::bad_alloc&) {
                    return {commands::CommandStatus::rejected,
                            "Not enough memory to prepare imported project",
                            commands::CommandError::capacityExceeded};
                } catch (...) {
                    return {commands::CommandStatus::rejected,
                            "Imported project could not be prepared",
                            commands::CommandError::preparationFailed};
                }
                if (!planPreparation.success()) {
                    return {commands::CommandStatus::rejected,
                            std::move(planPreparation.errorMessage),
                            commands::CommandError::preparationFailed};
                }
                // Construct a possible diagnostic before the final commit so
                // allocation failure can never report rejection after import.
                if (!waveformDiagnostic.empty())
                    successMessage += " | Waveform unavailable: " + waveformDiagnostic;
                struct CommitContext {
                    DawApplication* application;
                    project::ProjectState* candidate;
                    audio::PreparedAudibilityState audibility;
                    waveform::WaveformCache* waveforms;
                    history::UndoManager::PendingAppend* pending;
                    bool preserve;
                } commitContext{this, &*candidate,
                                resolveAudibility(*candidate), &candidateWaveforms,
                                historyEdit ? &*historyEdit : nullptr,
                                liveEditingSupported() && transport_.playback != transport::PlaybackState::stopped};
                const audio::AudioFileCommitAction modelCommit{
                    &commitContext,
                    [](void* rawContext) noexcept {
                        auto& context = *static_cast<CommitContext*>(rawContext);
                        context.application->session_.project.swap(*context.candidate);
                        context.application->session_.waveforms.swap(*context.waveforms);
                        context.application->audibility_ = context.audibility;
                        if (!context.preserve) context.application->transport_.stopAndRewind();
                        context.application->transport_.setDuration(
                            context.application->session_.project.duration());
                        if (context.pending)
                            context.application->session_.history.commit(std::move(*context.pending));
                        else context.application->session_.history.commitBarrier();
                    }};

                const bool published = commitContext.preserve
                    ? audioEngine_.commitPreparedProcessingPlanPreservingTransport(
                          std::move(planPreparation.prepared), modelCommit)
                    : audioEngine_.commitPreparedProcessingPlan(
                          std::move(planPreparation.prepared), modelCommit);
                if (!published) {
                    return {commands::CommandStatus::rejected,
                            "Prepared WAV could not be committed",
                            commands::CommandError::commitFailed};
                }

                pendingAudioCommandSequence_ =
                    audioEngine_.transportSnapshot().lastProcessedCommandSequence;
                return {commands::CommandStatus::accepted,
                        std::move(successMessage)};
            } else if constexpr (std::is_same_v<T, commands::AddClip> ||
                                 std::is_same_v<T, commands::RemoveClip> ||
                                 std::is_same_v<T, commands::RemoveSource>) {
                if (!liveEditingSupported() && transport_.playback == transport::PlaybackState::playing) {
                    return {commands::CommandStatus::rejected,
                            "Clips cannot change during playback",
                            commands::CommandError::transportMustBeStopped};
                }
                try {
                    auto candidate = session_.project;
                    if constexpr (std::is_same_v<T, commands::AddClip>) {
                        static_cast<void>(candidate.addClip(
                            value.track, value.source, value.projectStart,
                            value.duration, value.sourceOffset));
                    } else if constexpr (std::is_same_v<
                                             T, commands::RemoveSource>) {
                        if (!candidate.removeSource(value.source)) {
                            return {commands::CommandStatus::rejected,
                                    "Source does not exist or remains referenced"};
                        }
                    } else {
                        const auto edit = candidate.deleteClip(value.clip);
                        if (!edit) {
                            return {commands::CommandStatus::rejected,
                                    clipEditError(edit.status),
                                    clipCommandError(edit.status)};
                        }
                    }
                    return commitStructuralProject(
                        std::move(candidate), "Clip structure updated");
                } catch (const std::bad_alloc&) {
                    return {commands::CommandStatus::rejected,
                            "Not enough memory to prepare clips"};
                } catch (const std::exception& error) {
                    return {commands::CommandStatus::rejected, error.what()};
                } catch (...) {
                    return {commands::CommandStatus::rejected,
                            "Clip update could not be prepared"};
                }
            } else if constexpr (std::is_same_v<T, commands::SetLoopEnabled>) {
                if (transport_.playback != transport::PlaybackState::stopped)
                    return {commands::CommandStatus::rejected,
                            "Loop enable requires Stopped transport",
                            commands::CommandError::transportMustBeStopped};
                if (value.enabled && !session_.project.loopRange())
                    return {commands::CommandStatus::rejected,
                            "Define a valid loop range first",
                            commands::CommandError::validationFailed};
                const auto request = audioEngine_.trySetLoopEnabled(value.enabled);
                if (!request.accepted)
                    return {commands::CommandStatus::rejected,
                            "Loop command queue is full or transport unavailable",
                            commands::CommandError::transportUnavailable};
                pendingAudioCommandSequence_ = request.sequence;
                return {commands::CommandStatus::accepted,
                        value.enabled ? "Loop enabled" : "Loop disabled"};
            } else if constexpr (std::is_same_v<T, commands::SetMetronomeEnabled>) {
                const auto request = audioEngine_.trySetMetronomeEnabled(value.enabled);
                if (!request.accepted)
                    return {commands::CommandStatus::rejected,
                            "Metronome command queue is full or transport unavailable",
                            commands::CommandError::transportUnavailable};
                pendingAudioCommandSequence_ = request.sequence;
                return {commands::CommandStatus::accepted,
                        value.enabled ? "Metronome enabled" : "Metronome disabled"};
            } else if constexpr (std::is_same_v<T, commands::SetMetronomeLevel>) {
                if (!value.level.isValid())
                    return {commands::CommandStatus::rejected,
                            "Metronome level must be between -100 and 0 dB",
                            commands::CommandError::validationFailed};
                const auto request = audioEngine_.trySetMetronomeLevel(value.level);
                if (!request.accepted)
                    return {commands::CommandStatus::rejected,
                            "Metronome command queue is full or transport unavailable",
                            commands::CommandError::transportUnavailable};
                pendingAudioCommandSequence_ = request.sequence;
                return {commands::CommandStatus::accepted,
                        "Metronome level updated"};
            } else if constexpr (std::is_same_v<T, commands::EnableInputMonitoring> ||
                                 std::is_same_v<T, commands::DisableInputMonitoring> ||
                                 std::is_same_v<T, commands::ToggleInputMonitoring>) {
                const auto enabled = [] (const auto& command, bool requested) noexcept {
                    using MonitoringCommand = std::decay_t<decltype(command)>;
                    if constexpr (std::is_same_v<MonitoringCommand,
                                                 commands::EnableInputMonitoring>) {
                        return true;
                    } else if constexpr (std::is_same_v<MonitoringCommand,
                                                        commands::DisableInputMonitoring>) {
                        return false;
                    } else {
                        return !requested;
                    }
                }(value, requestedInputMonitoringEnabled_);
                if (enabled) {
                    const auto preparation = audioEngine_.prepareInputMonitoring();
                    if (!preparation.success()) {
                        return {commands::CommandStatus::rejected,
                                preparation.errorMessage.empty()
                                    ? "Input monitoring input is unavailable"
                                    : preparation.errorMessage,
                                commands::CommandError::transportUnavailable};
                    }
                }
                const auto request =
                    audioEngine_.trySetInputMonitoringEnabled(enabled);
                if (!request.accepted) {
                    if (enabled) audioEngine_.cancelPreparedInputMonitoring();
                    return {commands::CommandStatus::rejected,
                            "Input monitoring command queue is full or audio is unavailable",
                            commands::CommandError::transportUnavailable};
                }
                requestedInputMonitoringEnabled_ = enabled;
                pendingAudioCommandSequence_ = request.sequence;
                return {commands::CommandStatus::accepted,
                        enabled ? "Input monitoring enabled"
                                : "Input monitoring disabled"};
            } else if constexpr (std::is_same_v<T, commands::SetMonitorGain>) {
                if (!value.gain.isValid())
                    return {commands::CommandStatus::rejected,
                            "Monitor gain must be between -100 and 0 dB",
                            commands::CommandError::validationFailed};
                if (!audioEngine_.trySetMonitorGain(value.gain))
                    return {commands::CommandStatus::rejected,
                            "Monitor gain could not be published",
                            commands::CommandError::transportUnavailable};
                requestedMonitorGain_ = value.gain;
                return {commands::CommandStatus::accepted,
                        "Monitor gain updated"};
            } else if constexpr (std::is_same_v<T, commands::ApplyAudioDeviceConfiguration>) {
                if (transport_.playback != transport::PlaybackState::stopped)
                    return {commands::CommandStatus::rejected,
                            "Stop transport before applying Audio Settings",
                            commands::CommandError::transportMustBeStopped};
                const auto result = audioEngine_.applyAudioDeviceConfiguration(value.configuration);
                return {result.success ? commands::CommandStatus::accepted
                                       : commands::CommandStatus::rejected,
                        result.success ? "Audio configuration applied (effective values shown)"
                                       : result.errorMessage + (result.rolledBack ? "; previous configuration restored" : ""),
                        result.success ? commands::CommandError::none
                                       : commands::CommandError::transportUnavailable};
            } else if constexpr (std::is_same_v<T, commands::SetAudioBufferSize>) {
                if (value.frames == 0)
                    return {commands::CommandStatus::rejected,
                            "Audio buffer size must be positive",
                            commands::CommandError::validationFailed};
                const auto result = audioEngine_.setAudioBufferSize(value.frames);
                if (!result.success)
                    return {commands::CommandStatus::rejected,
                            result.errorMessage.empty()
                                ? "Audio buffer change was rejected"
                                : result.errorMessage,
                            commands::CommandError::transportUnavailable};
                return {commands::CommandStatus::accepted,
                        "Audio buffer configuration updated"};
            } else if constexpr (std::is_same_v<T, commands::SetRecordingOffset>) {
                const auto rate = session_.project.sampleRate();
                const auto maximum = rate.isValid()
                    ? static_cast<std::int64_t>(std::llround(rate.hertz() * 2.0)) : 0;
                if (maximum <= 0 || value.projectFrames < -maximum ||
                    value.projectFrames > maximum) {
                    return {commands::CommandStatus::rejected,
                            "Recording offset must be between -2.0 and +2.0 seconds",
                            commands::CommandError::validationFailed};
                }
                manualRecordingOffset_ = {value.projectFrames};
                return {commands::CommandStatus::accepted, "Recording offset updated"};
            } else if constexpr (std::is_same_v<T, commands::StartLoopbackLatencyTest>) {
                const auto projected = audioEngine_.projectedTransportSnapshot();
                if (projected.playback != transport::PlaybackState::stopped)
                    return {commands::CommandStatus::rejected,
                            "Stop Playback before running the loopback latency test",
                            commands::CommandError::transportMustBeStopped};
                if (recordingBusy())
                    return {commands::CommandStatus::rejected,
                            "Stop Recording before running the loopback latency test",
                            commands::CommandError::invalidState};
                if (inputMonitoringEnabled_ || requestedInputMonitoringEnabled_ ||
                    projected.monitoringEnabled)
                    return {commands::CommandStatus::rejected,
                            "Disable Input Monitoring before running the loopback latency test",
                            commands::CommandError::invalidState};
                const auto result = audioEngine_.startLoopbackLatencyTest(
                    {value.inputChannel, value.outputChannel});
                if (!result.success)
                    return {commands::CommandStatus::rejected,
                            result.errorMessage.empty()
                                ? "Physical loopback latency test could not start"
                                : result.errorMessage,
                            commands::CommandError::preparationFailed};
                return {commands::CommandStatus::accepted,
                        "Physical loopback latency test started"};
            } else if constexpr (std::is_same_v<T, commands::CancelLoopbackLatencyTest>) {
                if (!audioEngine_.cancelLoopbackLatencyTest())
                    return {commands::CommandStatus::rejected,
                            "No loopback latency test is running",
                            commands::CommandError::invalidState};
                return {commands::CommandStatus::accepted,
                        "Physical loopback latency test cancellation requested"};
            } else if constexpr (std::is_same_v<T, commands::Play>) {
                const auto request = audioEngine_.tryRequestPlay();
                if (!request.accepted) {
                    return {commands::CommandStatus::rejected,
                            request.rejection == audio::AudioControlRejection::queueFull
                                ? "Audio command queue or pending registry is full"
                                : "Play requires an operational device and prepared audio, loop, or metronome"};
                }
                pendingAudioCommandSequence_ = request.sequence;
                transport_.playback = request.projectedPlayback;
                transport_.position = request.projectedPosition;
                return {commands::CommandStatus::accepted, "Playing"};
            } else if constexpr (std::is_same_v<T, commands::Pause>) {
                const auto request = audioEngine_.tryRequestPause();
                if (!request.accepted) {
                    return {commands::CommandStatus::rejected,
                            request.rejection == audio::AudioControlRejection::queueFull
                                ? "Audio command queue or pending registry is full"
                                : "Transport is unavailable",
                            commands::CommandError::transportUnavailable};
                }
                pendingAudioCommandSequence_ = request.sequence;
                transport_.playback = request.projectedPlayback;
                transport_.position = request.projectedPosition;
                return {commands::CommandStatus::accepted,
                        request.projectedPlayback == transport::PlaybackState::paused
                            ? "Paused" : "Already stopped"};
            } else if constexpr (std::is_same_v<T, commands::Stop>) {
                const auto request = audioEngine_.tryRequestStop();
                if (!request.accepted) {
                    return {commands::CommandStatus::rejected,
                        request.rejection == audio::AudioControlRejection::queueFull
                            ? "Audio command queue or pending registry is full"
                            : "Stop cannot be executed: audio consumer is not operational"};
                }
                pendingAudioCommandSequence_ = request.sequence;
                const auto rewinding = request.hasProjection &&
                    request.projectedPosition.value == 0;
                transport_.playback = request.projectedPlayback;
                transport_.position = request.projectedPosition;
                return {commands::CommandStatus::accepted,
                        rewinding ? "Stopped at start" : "Stopped"};
            } else if constexpr (
                std::is_same_v<T, commands::SeekToProjectFrame> ||
                std::is_same_v<T, commands::GoToStart> ||
                std::is_same_v<T, commands::GoToEnd>) {
                const auto target = [&] {
                    if constexpr (std::is_same_v<T, commands::GoToStart>)
                        return timeline::ProjectFramePosition{0};
                    else if constexpr (std::is_same_v<T, commands::GoToEnd>)
                        return timeline::ProjectFramePosition{
                            session_.project.projectContentDuration().value};
                    else return value.position;
                }();
                if (!timeline::isSupportedProjectFramePosition(target)) {
                    return {commands::CommandStatus::rejected,
                            "Seek position is outside the supported timeline domain",
                            commands::CommandError::invalidPosition};
                }
                const auto request = audioEngine_.tryRequestSeek(target);
                if (!request.accepted) {
                    if (request.rejection ==
                        audio::AudioControlRejection::disallowedState) {
                        return {commands::CommandStatus::rejected,
                                "Seek while Playing is not supported in 0.6.x",
                                commands::CommandError::seekRejectedWhilePlaying};
                    }
                    return {commands::CommandStatus::rejected,
                            "Transport is unavailable or its queue is full",
                            commands::CommandError::transportUnavailable};
                }
                pendingAudioCommandSequence_ = request.sequence;
                transport_.playback = request.projectedPlayback;
                transport_.position = request.projectedPosition;
                return {commands::CommandStatus::accepted, "Playhead moved"};
            } else if constexpr (
                std::is_same_v<T, commands::SetTrackGain> ||
                std::is_same_v<T, commands::SetTrackPan> ||
                std::is_same_v<T, commands::SetTrackMute> ||
                std::is_same_v<T, commands::SetTrackPolarity> ||
                std::is_same_v<T, commands::SetTrackSolo>) {
                const auto* track = session_.project.findTrack(value.track);
                if (track == nullptr) {
                    return {commands::CommandStatus::rejected,
                            "Audio track does not exist"};
                }
                auto updated = track->mix;
                if constexpr (std::is_same_v<T, commands::SetTrackGain>) {
                    if (!value.gain.isValid()) {
                        return {commands::CommandStatus::rejected,
                                "Track gain must be finite and between -100 and +12 dB"};
                    }
                    updated.gain = value.gain;
                } else if constexpr (std::is_same_v<T, commands::SetTrackPan>) {
                    if (!value.pan.isValid()) {
                        return {commands::CommandStatus::rejected,
                                "Track pan must be finite and between -1 and +1"};
                    }
                    updated.pan = value.pan;
                } else if constexpr (std::is_same_v<T, commands::SetTrackMute>) {
                    updated.muted = value.muted;
                } else if constexpr (std::is_same_v<T,commands::SetTrackPolarity>) {
                    updated.polarityInverted = value.inverted;
                } else {
                    updated.solo = value.solo;
                }
                if (studioMixHistory_ && track->mix == updated) return std::move(parameterSuccess);
                if (!stageMix(value.track, track->mix, updated))
                    return {commands::CommandStatus::rejected, "Mix history capacity exceeded",
                            commands::CommandError::historyCapacityExceeded};
                const auto audibility = resolveAudibility(
                    session_.project, value.track, &updated);
                const auto published = audioEngine_.tryUpdateTrackMix(
                    value.track, mixer::prepare(updated), audibility);
                if (!published) {
                    return {commands::CommandStatus::rejected,
                            "Mixer parameter queue is full"};
                }
                static_cast<void>(session_.project.setTrackMix(value.track, updated));
                audibility_ = audibility;
                commitMix();
                return std::move(parameterSuccess);
            } else if constexpr (std::is_same_v<T, commands::SetMasterGain>) {
                if (!value.gain.isValid()) {
                    return {commands::CommandStatus::rejected,
                            "Master gain must be finite and between -100 and +12 dB"};
                }
                const mixer::MasterMixState updated{value.gain};
                if (studioMixHistory_ && session_.project.masterMix() == updated) return std::move(parameterSuccess);
                if (!stageMix(processors::MasterTarget{}, session_.project.masterMix(), updated))
                    return {commands::CommandStatus::rejected, "Mix history capacity exceeded",
                            commands::CommandError::historyCapacityExceeded};
                if (!audioEngine_.tryUpdateMasterMix(mixer::prepare(updated))) {
                    return {commands::CommandStatus::rejected,
                            "Mixer parameter queue is full"};
                }
                static_cast<void>(session_.project.setMasterMix(updated));
                commitMix();
                return std::move(parameterSuccess);
            } else if constexpr (
                std::is_same_v<T, commands::SetSendLevel> ||
                std::is_same_v<T, commands::SetSendMute>) {
                const auto* send = session_.project.findSend(value.send);
                if (send == nullptr) {
                    return {commands::CommandStatus::rejected,
                            "Send does not exist"};
                }
                auto updated = send->mix;
                if constexpr (std::is_same_v<T, commands::SetSendLevel>) {
                    if (!value.level.isValid()) {
                        return {commands::CommandStatus::rejected,
                                "Send level must be finite and between -100 and +12 dB"};
                    }
                    updated.level = value.level;
                } else {
                    updated.muted = value.muted;
                }
                if (studioMixHistory_ && send->mix == updated) return std::move(parameterSuccess);
                if (!stageMix(value.send, send->mix, updated))
                    return {commands::CommandStatus::rejected, "Mix history capacity exceeded",
                            commands::CommandError::historyCapacityExceeded};
                if (!audioEngine_.tryUpdateSendMix(
                        value.send, mixer::prepare(updated))) {
                    return {commands::CommandStatus::rejected,
                            "Mixer parameter queue is full"};
                }
                static_cast<void>(session_.project.setSendMix(value.send, updated));
                commitMix();
                return std::move(parameterSuccess);
            } else if constexpr (
                std::is_same_v<T, commands::SetBusGain> ||
                std::is_same_v<T, commands::SetBusPan> ||
                std::is_same_v<T, commands::SetBusMute> ||
                std::is_same_v<T, commands::SetBusSolo>) {
                const auto* bus = session_.project.findBus(value.bus);
                if (bus == nullptr) {
                    return {commands::CommandStatus::rejected,
                            "Audio bus does not exist"};
                }
                auto updated = bus->mix;
                if constexpr (std::is_same_v<T, commands::SetBusGain>) {
                    if (!value.gain.isValid()) {
                        return {commands::CommandStatus::rejected,
                                "Bus gain must be finite and between -100 and +12 dB"};
                    }
                    updated.gain = value.gain;
                } else if constexpr (std::is_same_v<T, commands::SetBusPan>) {
                    if (!value.pan.isValid()) {
                        return {commands::CommandStatus::rejected,
                                "Bus balance must be finite and between -1 and +1"};
                    }
                    updated.balance = value.pan;
                } else if constexpr (std::is_same_v<T, commands::SetBusMute>) {
                    updated.muted = value.muted;
                } else {
                    updated.solo = value.solo;
                }
                if (studioMixHistory_ && bus->mix == updated) return std::move(parameterSuccess);
                if (!stageMix(value.bus, bus->mix, updated))
                    return {commands::CommandStatus::rejected, "Mix history capacity exceeded",
                            commands::CommandError::historyCapacityExceeded};
                const auto audibility = resolveAudibility(
                    session_.project, {}, nullptr, value.bus, &updated);
                if (!audioEngine_.tryUpdateBusMix(
                        value.bus, mixer::prepare(updated), audibility)) {
                    return {commands::CommandStatus::rejected,
                            "Mixer parameter queue is full"};
                }
                static_cast<void>(session_.project.setBusMix(value.bus, updated));
                audibility_ = audibility;
                commitMix();
                return std::move(parameterSuccess);
            } else if constexpr (
                std::is_same_v<T, commands::CopyProcessor> ||
                std::is_same_v<T, commands::PutExternalEffect> ||
                std::is_same_v<T, commands::AddProcessor> ||
                std::is_same_v<T, commands::RemoveProcessor> ||
                std::is_same_v<T, commands::MoveProcessor>) {
                if (!liveEditingSupported() && transport_.playback == transport::PlaybackState::playing) {
                    return {commands::CommandStatus::rejected,
                            "Insert structure cannot change during playback"};
                }
                try {
                    auto candidate = session_.project;
                    std::string message;
                    if constexpr (std::is_same_v<T, commands::PutExternalEffect>) {
                        if (!value.state.externalPermit || !processors::validExternalEffectState(value.state))
                            return {commands::CommandStatus::rejected, "Missing plug-in approval"};
                        if (value.state.id.isValid()) {
                            if (!candidate.restoreExternalProcessor(value.state))
                                return {commands::CommandStatus::rejected, "The insert has changed"};
                            return commitMixer(std::move(candidate), "Plug-in reconnected", true);
                        }
                    }
                    if constexpr (std::is_same_v<T, commands::PutExternalEffect> ||
                                  std::is_same_v<T, commands::CopyProcessor> ||
                                  std::is_same_v<T, commands::AddProcessor>) {
                        const auto count = std::visit([&](auto destination) -> std::size_t {
                            using D = decltype(destination);
                            if constexpr (std::is_same_v<D, tracks::TrackId>) {
                                auto* t = candidate.findTrack(destination);
                                return t ? t->inserts.processors.size() : 0;
                            } else if constexpr (std::is_same_v<D, routing::BusId>) {
                                auto* b = candidate.routing().findBus(destination);
                                return b ? b->inserts.processors.size() : 0;
                            } else return candidate.masterInserts().processors.size();
                        }, value.target);
                        if (studioMixHistory_ && count >= 8)
                            return {commands::CommandStatus::rejected, "Studio insert limit reached. Existing chain retained"};
                    }
                    if constexpr (std::is_same_v<T, commands::CopyProcessor>) {
                        const auto* source = session_.project.findProcessor(value.source);
                        if (!source || source->type.identifier == processors::externalEffectType ||
                            !candidate.appendProcessor(value.target, *source).isValid())
                            return {commands::CommandStatus::rejected, "Select a native insert to copy"};
                        message = "Copied native insert";
                    } else if constexpr (std::is_same_v<T, commands::PutExternalEffect>) {
                        if (!candidate.appendProcessor(value.target, value.state).isValid())
                            return {commands::CommandStatus::rejected, "Invalid plug-in state"};
                        message = "Connected external insert";
                    } else if constexpr (std::is_same_v<T, commands::AddProcessor>) {
                        if (value.type.identifier == processors::externalEffectType)
                            return {commands::CommandStatus::rejected, "Scan and approve this plug-in first"};
                        const auto id = candidate.addProcessor(value.target,
                                                               value.type);
                        message = "Added processor " +
                                  std::to_string(id.value);
                    } else if constexpr (std::is_same_v<
                                             T, commands::RemoveProcessor>) {
                        if (!candidate.removeProcessor(value.processor)) {
                            return {commands::CommandStatus::rejected,
                                    "Processor does not exist"};
                        }
                        message = "Removed processor";
                    } else {
                        if (!candidate.moveProcessor(value.processor,
                                                     value.newIndex)) {
                            return {commands::CommandStatus::rejected,
                                    "Processor or destination position is invalid"};
                        }
                        message = "Moved processor";
                    }
                    return commitMixer(std::move(candidate),std::move(message),true);
                } catch (const std::bad_alloc&) {
                    return {commands::CommandStatus::rejected,
                            "Not enough memory to prepare insert structure"};
                } catch (const std::exception&) {
                    return {commands::CommandStatus::rejected,
                            "Insert structure could not be prepared"};
                } catch (...) {
                    return {commands::CommandStatus::rejected,
                            "Unknown error while preparing insert structure"};
                }
            } else if constexpr (
                std::is_same_v<T, commands::SetProcessorBypass>) {
                const auto* processor = session_.project.findProcessor(value.processor);
                if (processor == nullptr) {
                    return {commands::CommandStatus::rejected,
                            "Processor does not exist"};
                }
                if (studioMixHistory_ && processor->bypassed == value.bypassed) return std::move(parameterSuccess);
                if (!stageMix(value.processor, processor->bypassed, value.bypassed))
                    return {commands::CommandStatus::rejected, "Mix history capacity exceeded",
                            commands::CommandError::historyCapacityExceeded};
                if (!audioEngine_.tryUpdateProcessorBypass(
                        value.processor, value.bypassed)) {
                    return {commands::CommandStatus::rejected,
                            "Processor parameter queue is full"};
                }
                static_cast<void>(session_.project.setProcessorBypass(
                    value.processor, value.bypassed));
                commitMix();
                return std::move(parameterSuccess);
            } else if constexpr (
                std::is_same_v<T, commands::SetProcessorParameter>) {
                const auto* processor = session_.project.findProcessor(value.processor);
                if (processor == nullptr) {
                    return {commands::CommandStatus::rejected,
                            "Processor does not exist"};
                }
                // The native editor is authoritative until a host-parameter
                // write has a durable, per-instance acknowledgement.
                if (processor->type.identifier == processors::externalEffectType)
                    return {commands::CommandStatus::rejected, "Edit this effect in its native window"};
                if (processor->type.identifier ==
                        processors::internalGainProcessorType &&
                    (value.parameter != processors::gainParameterId ||
                     !processors::GainProcessor::isValidGainDb(value.value))) {
                    return {commands::CommandStatus::rejected,
                            "Gain parameter must be finite and between -100 and +12 dB"};
                }
                if (!processors::audioProParameters(processor->type.identifier).empty() &&
                    !processors::validAudioProParameter(processor->type.identifier,
                                                        value.parameter, value.value)) {
                    return {commands::CommandStatus::rejected, "Invalid Audio Pro parameter"};
                }
                const auto parameter = std::find_if(processor->parameters.begin(), processor->parameters.end(),
                    [&](auto p) { return p.id == value.parameter; });
                if (parameter == processor->parameters.end() || !std::isfinite(value.value))
                    return {commands::CommandStatus::rejected, "Invalid processor parameter"};
                if (studioMixHistory_ && parameter->value == value.value) return std::move(parameterSuccess);
                if (!stageMix(history::ParameterTarget{value.processor, value.parameter}, parameter->value, value.value))
                    return {commands::CommandStatus::rejected, "Mix history capacity exceeded",
                            commands::CommandError::historyCapacityExceeded};
                const auto preparedValue =
                    processor->type.identifier ==
                            processors::internalGainProcessorType
                        ? processors::GainProcessor::gainDbToLinear(value.value)
                        : value.value;
                if (!audioEngine_.tryUpdateProcessorParameter(
                        value.processor, value.parameter, value.value,
                        preparedValue)) {
                    return {commands::CommandStatus::rejected,
                            "Processor parameter queue is full"};
                }
                static_cast<void>(session_.project.setProcessorParameter(
                    value.processor, value.parameter, value.value));
                commitMix();
                return std::move(parameterSuccess);
            } else if constexpr (
                std::is_same_v<T, commands::SetTrackOutputDestination> ||
                std::is_same_v<T, commands::SetBusOutputDestination>) {
                if (!liveEditingSupported() && transport_.playback == transport::PlaybackState::playing) {
                    return {commands::CommandStatus::rejected,
                            "Routing cannot change during playback"};
                }
                try {
                    auto candidate = session_.project;
                    if constexpr (std::is_same_v<
                                      T, commands::SetTrackOutputDestination>) {
                        if (!candidate.setTrackOutputDestination(
                                value.track, value.destination)) {
                            return {commands::CommandStatus::rejected,
                                    "Invalid track output destination"};
                        }
                    } else {
                        if (!candidate.setBusOutputDestination(
                                value.bus, value.destination)) {
                            return {commands::CommandStatus::rejected,
                                    "Invalid bus output destination"};
                        }
                    }
                    return commitMixer(
                        std::move(candidate), "Output routing updated");
                } catch (const std::bad_alloc&) {
                    return {commands::CommandStatus::rejected,
                            "Not enough memory to prepare routing"};
                } catch (const std::exception&) {
                    return {commands::CommandStatus::rejected,
                            "Routing update could not be prepared"};
                } catch (...) {
                    return {commands::CommandStatus::rejected,
                            "Unknown error while preparing routing"};
                }
            }
            return {commands::CommandStatus::accepted, {}};
        },
        command);
}

audio::ProcessingPlanSpecification DawApplication::makePlanSpecification(
    const project::ProjectState& project) const {
    audio::ProcessingPlanSpecification result;
    result.projectSampleRate = project.sampleRate();
    result.sources.reserve(project.sources().size());
    for (const auto& source : project.sources()) {
        result.sources.push_back({source.id, source.frameCount,
                                  source.sampleRate, source.layout});
    }
    result.buses.reserve(project.routing().buses().size());
    for (const auto& bus : project.routing().buses()) {
        result.buses.push_back(
            {bus.id, mixer::prepare(bus.mix), bus.outputDestination,
             bus.inserts});
    }
    result.masterMix = mixer::prepare(project.masterMix());
    result.masterInserts = project.masterInserts();
    result.tracks.reserve(project.tracks().size());
    for (const auto& track : project.tracks()) {
        const auto* route = project.routing().findTrackRoute(track.id);
        if (route == nullptr) {
            throw std::logic_error{"Audio track has no output routing"};
        }
        audio::ProcessingPlanTrackSpecification specification;
        specification.id = track.id;
        specification.mix = mixer::prepare(track.mix);
        specification.automation = track.automation;
        specification.destination = route->destination;
        specification.inserts = track.inserts;
        specification.layout = track.layout;
        specification.clips = track.clips;
        if (track.midiRegion) {
            auto* bus = audioEngine_.midiPreviewBus();
            specification.midiSchedule = midi::prepare(*track.midiRegion, project.musicalTime(),
                project.sampleRate(), bus ? bus->midiPort(track.id) : nullptr);
        }
        result.tracks.push_back(std::move(specification));
    }
    result.sends.reserve(project.routing().sends().size());
    for (const auto& send : project.routing().sends()) {
        result.sends.push_back({send.id, send.source, send.destination,
                                send.tapPoint, mixer::prepare(send.mix)});
    }
    return result;
}

commands::CommandResult DawApplication::commitStructuralProject(
    project::ProjectState candidate, std::string successMessage,
    history::UndoManager::PendingAppend* pending, int historyDirection,
    std::vector<clips::ClipId> createdClips) {
    if (!liveEditingSupported() && transport_.playback == transport::PlaybackState::playing) {
        return {commands::CommandStatus::rejected,
                "Routing cannot change during playback",
                commands::CommandError::transportMustBeStopped};
    }
    auto preparation = audioEngine_.prepareProcessingPlan(
        makePlanSpecification(candidate));
    if (!preparation.success()) {
        return {commands::CommandStatus::rejected,
                std::move(preparation.errorMessage),
                commands::CommandError::preparationFailed};
    }
    struct CommitContext {
        DawApplication* application;
        project::ProjectState* candidate;
        audio::PreparedAudibilityState audibility;
        history::UndoManager::PendingAppend* pending;
        int historyDirection;
        transport::PlaybackState playback;
        timeline::ProjectFramePosition position;
    } context{this, &candidate, resolveAudibility(candidate), pending,
              historyDirection, transport_.playback, transport_.position};
    const audio::AudioFileCommitAction commit{
        &context,
        [](void* raw) noexcept {
            auto& value = *static_cast<CommitContext*>(raw);
            value.application->session_.project.swap(*value.candidate);
            value.application->audibility_ = value.audibility;
            value.application->transport_.synchronise(
                value.playback, value.position,
                value.application->session_.project.duration());
            if (value.pending)
                value.application->session_.history.commit(std::move(*value.pending));
            else if (value.historyDirection > 0)
                value.application->session_.history.commitRedo();
            else if (value.historyDirection < 0)
                value.application->session_.history.commitUndo();
            else value.application->session_.history.commitBarrier();
        }};
    if (!audioEngine_.commitPreparedProcessingPlanPreservingTransport(
            std::move(preparation.prepared), commit)) {
        return {commands::CommandStatus::rejected,
                "Prepared routing could not be committed",
                commands::CommandError::preparationFailed};
    }
    pendingAudioCommandSequence_ =
        audioEngine_.transportSnapshot().lastProcessedCommandSequence;
    return {commands::CommandStatus::accepted, std::move(successMessage),
            commands::CommandError::none, {}, std::move(createdClips)};
}

commands::CommandResult DawApplication::commitRecordedAudio(
    audio::RecordingFinalizationResult finalized) {
    using namespace commands;
    const auto rejectAndClean = [this](std::string message,
                                       CommandError error) {
        const auto cleanup = audioEngine_.discardRecordingWithDiagnostics(true, message);
        if (!cleanup.primaryError.empty()) message = cleanup.primaryError;
        if (!cleanup.clean()) message += "; recording media retained for recovery";
        return CommandResult{CommandStatus::rejected, std::move(message), error};
    };
    if (!finalized.success() || !finalized.capture.track.isValid() ||
        finalized.capture.acceptedDeviceFrames.value == 0) {
        return rejectAndClean(
            finalized.errorMessage.empty() ? "Recorded WAV could not be finalized"
                                           : std::move(finalized.errorMessage),
            CommandError::preparationFailed);
    }
    if (finalized.capture.track != activeRecording_.track ||
        session_.project.findTrack(finalized.capture.track) == nullptr) {
        return rejectAndClean("Recorded TrackId is no longer valid",
                              CommandError::trackNotFound);
    }
    const auto metadata = finalized.prepared->metadata;
    if (metadata.sourceFrameCount != finalized.capture.acceptedDeviceFrames ||
        metadata.sourceSampleRate != finalized.capture.deviceSampleRate ||
        metadata.channelCount != media::channelCount(finalized.capture.layout)) {
        return rejectAndClean("Recorded WAV metadata does not match capture",
                              CommandError::preparationFailed);
    }
    if (!finalized.prepared->waveform) {
        return rejectAndClean(
            finalized.prepared->waveformDiagnostic.empty()
                ? "Recorded waveform could not be prepared"
                : finalized.prepared->waveformDiagnostic,
            CommandError::preparationFailed);
    }

    const auto placement = audio::computeRecordingPlacement(
        finalized.capture.projectStart, finalized.capture.placement);
    if (placement.upperBoundExceeded) {
        return rejectAndClean("Recording placement exceeds the supported project-frame range",
                              CommandError::invalidState);
    }
    auto trim = activePunch_;
    if (trim) {
        // Placement clamps negative starts to zero. A punch can account for
        // that otherwise-unapplied compensation by skipping more source PCM
        // before restoring the declared project locators.
        const auto room = timeline::maximumSupportedProjectFrame().value - trim->out.value;
        if (placement.unappliedEarlyFrames > static_cast<std::uint64_t>(room))
            return rejectAndClean("Punch compensation exceeds project time", CommandError::invalidState);
        const auto skipped = static_cast<std::int64_t>(placement.unappliedEarlyFrames);
        trim->in.value += skipped;
        trim->out.value += skipped;
        const auto duration = static_cast<double>(metadata.sourceFrameCount.value) *
            session_.project.sampleRate().hertz() / metadata.sourceSampleRate.hertz();
        if (placement.start.value > trim->in.value ||
            duration < static_cast<double>(trim->out.value - placement.start.value))
            return rejectAndClean("Take did not cover the complete compensated punch range",
                                  CommandError::invalidState);
    }
    const auto second = session_.secondArmedTrack;
    const auto layout = second ? media::AudioChannelLayout::mono : finalized.capture.layout;
    std::array<audio::PreparedAudioFilePtr, 2> lanes;
    if (second) {
        if (finalized.capture.layout != media::AudioChannelLayout::stereo)
            return rejectAndClean("Capture did not contain both requested inputs", CommandError::layoutMismatch);
        auto pair = audioEngine_.splitStereoTake(std::move(finalized.prepared));
        if (!pair.first || !pair.second || !pair.errorMessage.empty())
            return rejectAndClean(std::move(pair.errorMessage), CommandError::preparationFailed);
        lanes = {std::move(pair.first), std::move(pair.second)};
    } else {
        lanes[0] = std::move(finalized.prepared);
    }

    auto candidate = session_.project;
    auto candidateWaveforms = session_.waveforms;
    std::vector<audio::PreparedSourceAudio> resources;
    std::vector<clips::ClipId> created;
    history::RecordAudio recording;
    for (std::size_t i = 0; i < (second ? 2U : 1U); ++i) {
        const auto track = i == 0 ? finalized.capture.track : *second;
        auto& lane = lanes[i];
        if (!lane->waveform || lane->metadata.sourceFrameCount != metadata.sourceFrameCount ||
            lane->metadata.sourceSampleRate != metadata.sourceSampleRate ||
            lane->metadata.channelCount != media::channelCount(layout))
            return rejectAndClean("Recorded input could not be verified", CommandError::preparationFailed);
        const auto imported = candidate.importAudioToTrack(track, lane->media, metadata.sourceFrameCount,
            metadata.sourceSampleRate, layout, placement.start);
        if (trim && (!candidate.trimClipRight(imported.clip, trim->out) ||
                     !candidate.trimClipLeft(imported.clip, trim->in) ||
                     (trim->in != activePunch_->in && !candidate.moveClip(imported.clip, activePunch_->in))))
            return rejectAndClean("Could not place the complete punch region", CommandError::preparationFailed);
        const auto* source = candidate.findSource(imported.source);
        const auto* clip = candidate.findClip(imported.clip);
        if (!source || !clip)
            return rejectAndClean("Recorded source or clip was not created", CommandError::preparationFailed);
        history::RecordedLane edit{track, *source, *clip};
        if (i == 0) recording.first = std::move(edit);
        else recording.second = std::make_shared<const history::RecordedLane>(std::move(edit));
        if (candidateWaveforms.store(imported.source, lane->waveform) !=
            waveform::WaveformCache::StoreResult::stored)
            return rejectAndClean("Recorded waveform exceeds the cache budget", CommandError::capacityExceeded);
        resources.push_back({imported.source, std::move(lane)});
        created.push_back(imported.clip);
    }
    history::UndoableOperation operation;
    operation.payload = std::move(recording);
    auto pending = session_.history.stage(std::move(operation));
    if (!pending) return rejectAndClean("History capacity exceeded", CommandError::historyCapacityExceeded);
    auto plan = audioEngine_.prepareProcessingPlanWithSources(
        makePlanSpecification(candidate), std::move(resources));
    if (!plan.success()) {
        return rejectAndClean(std::move(plan.errorMessage),
                              CommandError::preparationFailed);
    }

    struct Context {
        DawApplication* app;
        project::ProjectState* candidate;
        waveform::WaveformCache* waveforms;
        history::UndoManager::PendingAppend* pending;
        audio::PreparedAudibilityState audibility;
        transport::PlaybackState playback;
        timeline::ProjectFramePosition position;
    } context{this, &candidate, &candidateWaveforms, &*pending,
              resolveAudibility(candidate), transport::PlaybackState::stopped,
              audioEngine_.transportSnapshot().position};
    const audio::AudioFileCommitAction commit{&context, [](void* raw) noexcept {
        auto& c = *static_cast<Context*>(raw);
        c.app->session_.project.swap(*c.candidate);
        c.app->session_.waveforms.swap(*c.waveforms);
        c.app->audibility_ = c.audibility;
        c.app->transport_.synchronise(c.playback, c.position,
                                      c.app->session_.project.duration());
        c.app->session_.history.commit(std::move(*c.pending));
    }};
    if (!audioEngine_.commitPreparedProcessingPlanPreservingTransport(
            std::move(plan.prepared), commit)) {
        return rejectAndClean("Recorded processing plan could not be committed",
                              CommandError::commitFailed);
    }
    lastCommittedUnappliedEarlyFrames_ = trim ? 0 : placement.unappliedEarlyFrames;
    audioEngine_.confirmRecordingCommit();
    return {CommandStatus::accepted, "Recording committed", CommandError::none,
            {}, std::move(created)};
}

commands::CommandResult DawApplication::redoRecordedAudio(
    const history::RecordAudio& recording) {
    using namespace commands;
    auto candidate = session_.project;
    history::UndoableOperation operation;
    operation.payload = recording;
    if (!operation.apply(candidate, true))
        return {CommandStatus::rejected, "Recording history diverged", CommandError::historyInvalid};
    auto candidateWaveforms = session_.waveforms;
    std::vector<audio::PreparedSourceAudio> resources;
    std::size_t candidateBytes{};
    for (const auto* lane : {&recording.first, recording.second.get()}) {
        if (!lane) continue;
        const auto& source = lane->source;
        if (!source.media.fingerprint)
            return {CommandStatus::rejected, "Audio source has no fingerprint", CommandError::historyInvalid};
        auto prepared = audioEngine_.prepareVerifiedWav(source.media.originalPath,
            *source.media.fingerprint, candidateBytes);
        if (!prepared.success())
            return {CommandStatus::rejected,
                    prepared.errorMessage.empty() ? "Audio source is missing or changed" : std::move(prepared.errorMessage),
                    CommandError::preparationFailed, std::move(prepared.result)};
        const auto& metadata = prepared.prepared->metadata;
        if (metadata.sourceFrameCount != source.frameCount || metadata.sourceSampleRate != source.sampleRate ||
            metadata.channelCount != media::channelCount(source.layout))
            return {CommandStatus::rejected, "Audio source metadata changed", CommandError::preparationFailed};
        if (!prepared.prepared->waveform) {
            if (!recording.imported)
                return {CommandStatus::rejected,
                        prepared.prepared->waveformDiagnostic.empty() ? "Recorded waveform could not be prepared"
                                                                      : prepared.prepared->waveformDiagnostic,
                        CommandError::preparationFailed};
            candidateWaveforms.markError(source.id,"Waveform unavailable");
        } else if (candidateWaveforms.store(source.id, prepared.prepared->waveform) !=
                   waveform::WaveformCache::StoreResult::stored) {
            if (!recording.imported)
                return {CommandStatus::rejected, "Recorded waveform exceeds the cache budget", CommandError::capacityExceeded};
            candidateWaveforms.markError(source.id,"Waveform cache limit");
        }
        candidateBytes += metadata.sourceFrameCount.value * metadata.channelCount * sizeof(float);
        resources.push_back({source.id, std::move(prepared.prepared)});
    }
    auto plan = audioEngine_.prepareProcessingPlanWithSources(
        makePlanSpecification(candidate), std::move(resources));
    if (!plan.success())
        return {CommandStatus::rejected, std::move(plan.errorMessage),
                CommandError::preparationFailed};
    struct Context {
        DawApplication* app;
        project::ProjectState* candidate;
        waveform::WaveformCache* waveforms;
        audio::PreparedAudibilityState audibility;
        transport::PlaybackState playback;
        timeline::ProjectFramePosition position;
    } context{this, &candidate, &candidateWaveforms, resolveAudibility(candidate),
              transport_.playback, transport_.position};
    const audio::AudioFileCommitAction commit{&context, [](void* raw) noexcept {
        auto& c = *static_cast<Context*>(raw);
        c.app->session_.project.swap(*c.candidate);
        c.app->session_.waveforms.swap(*c.waveforms);
        c.app->audibility_ = c.audibility;
        c.app->transport_.synchronise(c.playback, c.position,
                                      c.app->session_.project.duration());
        c.app->session_.history.commitRedo();
    }};
    if (!audioEngine_.commitPreparedProcessingPlanPreservingTransport(
            std::move(plan.prepared), commit))
        return {CommandStatus::rejected, "Recorded Redo plan could not be committed",
                CommandError::commitFailed};
    return {CommandStatus::accepted, recording.imported ? "Import restored" : "Recording restored"};
}

audio::PreparedAudibilityState DawApplication::resolveAudibility(
    const project::ProjectState& project, tracks::TrackId overriddenTrack,
    const mixer::TrackMixState* trackMix,
    routing::BusId overriddenBus,
    const mixer::BusMixState* busMix) const noexcept {
    const auto& tracks = project.tracks();
    const auto& buses = project.routing().buses();
    const auto& sends = project.routing().sends();
    const auto effectiveTrackMix = [&](const auto& track) -> const auto& {
        return trackMix != nullptr && track.id == overriddenTrack
                   ? *trackMix
                   : track.mix;
    };
    const auto effectiveBusMix = [&](const auto& bus) -> const auto& {
        return busMix != nullptr && bus.id == overriddenBus ? *busMix
                                                            : bus.mix;
    };
    std::array<const tracks::AudioTrack*, audio::audibilityTrackCapacity>
        orderedTracks{};
    std::array<const routing::AudioBus*, audio::audibilityBusCapacity>
        orderedBuses{};
    std::array<const routing::SendRoute*, audio::audibilitySendCapacity>
        orderedSends{};
    for (std::size_t index = 0; index < tracks.size(); ++index) {
        orderedTracks[index] = &tracks[index];
    }
    for (std::size_t index = 0; index < buses.size(); ++index) {
        orderedBuses[index] = &buses[index];
    }
    for (std::size_t index = 0; index < sends.size(); ++index) {
        orderedSends[index] = &sends[index];
    }
    std::sort(orderedTracks.begin(), orderedTracks.begin() + tracks.size(),
              [](const auto* left, const auto* right) {
                  return left->id < right->id;
              });
    std::sort(orderedBuses.begin(), orderedBuses.begin() + buses.size(),
              [](const auto* left, const auto* right) {
                  return left->id < right->id;
              });
    const auto busIndex = [&](routing::BusId id) noexcept {
        for (std::size_t index = 0; index < buses.size(); ++index) {
            if (orderedBuses[index]->id == id) {
                return index;
            }
        }
        return audio::audibilityMasterDestination;
    };
    const auto trackIndex = [&](tracks::TrackId id) noexcept {
        for (std::size_t index = 0; index < tracks.size(); ++index) {
            if (orderedTracks[index]->id == id) {
                return index;
            }
        }
        return audio::audibilityTrackCapacity;
    };
    const auto sourceKind = [](const routing::SendSource& source) noexcept {
        return std::holds_alternative<tracks::TrackId>(source)
                   ? audio::AudibilitySendSourceKind::track
                   : audio::AudibilitySendSourceKind::bus;
    };
    const auto sourceIndex = [&trackIndex, &busIndex](
                                 const routing::SendSource& source) noexcept {
        if (const auto* track = std::get_if<tracks::TrackId>(&source)) {
            return trackIndex(*track);
        }
        return busIndex(std::get<routing::BusId>(source));
    };
    std::sort(orderedSends.begin(), orderedSends.begin() + sends.size(),
              [&sourceKind, &sourceIndex](const auto* left,
                                          const auto* right) {
                  const auto leftKind = sourceKind(left->source);
                  const auto rightKind = sourceKind(right->source);
                  if (leftKind != rightKind) {
                      return leftKind < rightKind;
                  }
                  const auto leftIndex = sourceIndex(left->source);
                  const auto rightIndex = sourceIndex(right->source);
                  if (leftIndex != rightIndex) {
                      return leftIndex < rightIndex;
                  }
                  if (left->tapPoint != right->tapPoint) {
                      return left->tapPoint ==
                             routing::SendTapPoint::preFaderPrePan;
                  }
                  return left->id < right->id;
              });
    std::array<audio::AudibilityTrackInput, audio::audibilityTrackCapacity>
        resolvedTracks{};
    std::array<audio::AudibilityBusInput, audio::audibilityBusCapacity>
        resolvedBuses{};
    std::array<audio::AudibilitySendInput, audio::audibilitySendCapacity>
        resolvedSends{};
    for (std::size_t trackIndex = 0; trackIndex < tracks.size(); ++trackIndex) {
        const auto& track = *orderedTracks[trackIndex];
        resolvedTracks[trackIndex].solo =
            effectiveTrackMix(track).solo;
        const auto* route = project.routing().findTrackRoute(
            track.id);
        if (route != nullptr &&
            route->destination.kind == routing::DestinationKind::bus) {
            resolvedTracks[trackIndex].destinationBusIndex =
                busIndex(route->destination.bus);
        }
    }
    for (std::size_t index = 0; index < buses.size(); ++index) {
        const auto& bus = *orderedBuses[index];
        resolvedBuses[index].solo = effectiveBusMix(bus).solo;
        if (bus.outputDestination.kind == routing::DestinationKind::bus) {
            resolvedBuses[index].destinationBusIndex =
                busIndex(bus.outputDestination.bus);
        }
    }
    for (std::size_t index = 0; index < sends.size(); ++index) {
        const auto& send = *orderedSends[index];
        resolvedSends[index] = {
            sourceKind(send.source), sourceIndex(send.source),
            busIndex(send.destination),
            send.tapPoint == routing::SendTapPoint::postFaderPostPan};
    }
    return audio::resolveAudibility(
        {resolvedTracks.data(), tracks.size()},
        {resolvedBuses.data(), buses.size()},
        {resolvedSends.data(), sends.size()});
}

void DawApplication::synchroniseTransport() noexcept {
    audioEngine_.serviceLoopbackLatencyTest();
    synchroniseRecording();
    const auto snapshot = audioEngine_.projectedTransportSnapshot();
    // Monitoring is an independent ephemeral read model. It must remain
    // observable even while an unrelated transport ticket is pending.
    inputMonitoringEnabled_ = snapshot.monitoringEnabled;
    inputMonitoringRouteSupported_ = snapshot.monitoringRouteSupported;
    inputMonitoringLifecycleForcedOff_ = snapshot.monitoringLifecycleForcedOff;
    if (snapshot.monitoringLifecycleForcedOff) {
        // A lifecycle loss is not a user Disable: discard the stale desired
        // value so the next Toggle performs one fresh Enable preflight.
        requestedInputMonitoringEnabled_ = false;
    }
    if (audio::MonitorGainDb{snapshot.monitorGainDb}.isValid())
        monitorGain_ = {snapshot.monitorGainDb};
    const auto meters = audioEngine_.meterSnapshot();
    inputMeterAvailable_ = meters.inputAvailable;
    inputMeterPeak_ = meters.input;
    if (std::max(snapshot.lastProcessedCommandSequence, snapshot.projectedThroughTicket) <
        pendingAudioCommandSequence_) {
        return;
    }

    const auto playback = snapshot.playback == transport::PlaybackState::stopped &&
                                  snapshot.playing
                              ? transport::PlaybackState::playing
                              : snapshot.playback;
    transport_.synchronise(playback, snapshot.position, snapshot.duration);
    session_.loopEnabled = snapshot.loopEnabled;
    session_.metronomeEnabled = snapshot.metronomeEnabled;
    session_.metronomeLevel = {snapshot.metronomeLevelDb};
    session_.appliedTemporalRevision = snapshot.temporalRevision;
}

void DawApplication::shutdownRecording() noexcept {
    if (!recordingBusy()) return;
    const auto cleanup = audioEngine_.shutdownRecording();
    recordingPhase_ = audio::RecordingPhase::failed;
    recordingError_ = cleanup.primaryError.empty() ? "Recording cancelled during application shutdown"
                                                    : cleanup.primaryError;
    if (!cleanup.clean()) recordingError_ += "; recording media retained for recovery";
    activeRecording_ = {};
}

commands::CommandResult DawApplication::recoverRecording(
    const std::filesystem::path& file, tracks::TrackId track,
    timeline::ProjectFramePosition position) {
    // Recovery deliberately reuses normal transactional import; it cannot
    // mutate ProjectState before media preparation succeeds.
    return handle(commands::ImportAudioToTrack{file, track, position});
}

void DawApplication::synchroniseRecording() noexcept {
    if (!recordingBusy()) return;
    try {
        audioEngine_.serviceRecording();
        const auto capture = audioEngine_.recordingSnapshot();
        if (capture.session != activeRecording_.session) return;
        recordingPhase_ = capture.phase;
        if (capture.phase == audio::RecordingPhase::capturing ||
            capture.phase == audio::RecordingPhase::prepared) {
            return;
        }
        if (capture.phase == audio::RecordingPhase::failed) {
            recordingError_ = recordingFailureMessage(capture.failure);
            const auto cleanup = audioEngine_.discardRecordingWithDiagnostics(true, recordingError_);
            if (!cleanup.primaryError.empty()) recordingError_ = cleanup.primaryError;
            if (!cleanup.clean()) recordingError_ += "; recording media retained for recovery";
            if (audioEngine_.projectedTransportSnapshot().playing)
                static_cast<void>(audioEngine_.tryRequestStop());
            activeRecording_ = {};
            return;
        }
        if (capture.phase != audio::RecordingPhase::complete) return;

        recordingPhase_ = audio::RecordingPhase::finalizing;
        auto finalized = audioEngine_.finalizeRecording();
        if (!finalized.success()) {
            recordingPhase_ = audio::RecordingPhase::failed;
            recordingError_ = finalized.errorMessage.empty()
                                  ? "Recorded WAV could not be finalized"
                                  : finalized.errorMessage;
            const auto cleanup = audioEngine_.discardRecordingWithDiagnostics(true, recordingError_);
            if (!cleanup.primaryError.empty()) recordingError_ = cleanup.primaryError;
            if (!cleanup.clean()) recordingError_ += "; recording media retained for recovery";
            activeRecording_ = {};
            return;
        }
        auto finalizationWarning = finalized.warningMessage;
        if (activePunch_) finalizationWarning += " | Punch region placed, complete take retained";
        if (session_.secondArmedTrack)
            finalizationWarning += " | Inputs 1 and 2 recorded separately, stereo safety copy retained";
        auto committed = commitRecordedAudio(std::move(finalized));
        if (committed.status == commands::CommandStatus::accepted) {
            recordingPhase_ = audio::RecordingPhase::complete;
            recordingError_ = std::move(finalizationWarning);
        } else {
            recordingPhase_ = audio::RecordingPhase::failed;
            recordingError_ = std::move(committed.message);
        }
        activeRecording_ = {};
    } catch (const std::exception& error) {
        const auto cleanup = audioEngine_.discardRecordingWithDiagnostics(true, error.what());
        recordingPhase_ = audio::RecordingPhase::failed;
        recordingError_ = cleanup.primaryError.empty() ? error.what() : cleanup.primaryError;
        if (!cleanup.clean()) recordingError_ += "; recording media retained for recovery";
        activeRecording_ = {};
    } catch (...) {
        const auto cleanup = audioEngine_.discardRecordingWithDiagnostics(
            true, "Unexpected recording finalization failure");
        recordingPhase_ = audio::RecordingPhase::failed;
        recordingError_ = cleanup.primaryError.empty() ? "Unexpected recording finalization failure"
                                                        : cleanup.primaryError;
        if (!cleanup.clean()) recordingError_ += "; recording media retained for recovery";
        activeRecording_ = {};
    }
}

const project::ProjectState& DawApplication::project() const noexcept {
    return session_.project;
}

const transport::TransportState& DawApplication::transport() const noexcept {
    return transport_;
}

mixer::MeterSnapshot DawApplication::meterSnapshot() const noexcept {
    return audioEngine_.meterSnapshot();
}

InputMonitoringReadModel DawApplication::inputMonitoringReadModel() const noexcept {
    return {inputMonitoringEnabled_, monitorGain_, inputMonitoringRouteSupported_,
            inputMonitoringLifecycleForcedOff_, inputMeterAvailable_, inputMeterPeak_};
}

audio::AudioDeviceConfigurationReadModel DawApplication::audioDeviceConfiguration() {
    return audioEngine_.audioDeviceConfiguration();
}

audio::AudioDeviceCapabilities DawApplication::audioDeviceCapabilities(
    const std::string& input, const std::string& output) {
    return audioEngine_.audioDeviceCapabilities(input, output);
}

audio::DeviceLatencyReadModel DawApplication::deviceLatencyReadModel() const {
    return audioEngine_.deviceLatencyReadModel();
}

RecordingPlacementReadModel DawApplication::recordingPlacementReadModel() const {
    RecordingPlacementReadModel result;
    result.manualOffsetProjectFrames = manualRecordingOffset_;
    result.lastCommittedUnappliedEarlyFrames = lastCommittedUnappliedEarlyFrames_;
    const auto applyEffective = [&result, this](audio::RecordingLatencyStatus status,
                                                 timeline::ProjectFrameCount automatic) {
        const auto effective = audio::computeEffectiveRecordingCompensation(
            status, automatic, manualRecordingOffset_);
        result.effectiveCompensationProjectFrames = effective.value_or(
            timeline::ProjectFrameCount{});
    };
    const auto device = audioEngine_.deviceLatencyReadModel();
    if (!device.configurationAvailable || !device.inputLatencyFrames ||
        !timeline::SampleRate{device.sampleRateHz}.isValid()) {
        applyEffective(audio::RecordingLatencyStatus::unavailable, {});
        return result;
    }
    result.reportedInputLatencyDeviceFrames = {device.inputLatencyFrames.value()};
    const auto converted = audio::convertRecordingLatencyToProjectFrames(
        *result.reportedInputLatencyDeviceFrames, timeline::SampleRate{device.sampleRateHz},
        session_.project.sampleRate());
    if (!converted) {
        result.latencyStatus = audio::RecordingLatencyStatus::invalid;
        applyEffective(result.latencyStatus, {});
        return result;
    }
    result.latencyStatus = audio::RecordingLatencyStatus::reported;
    result.reportedInputLatencyProjectFrames = converted;
    applyEffective(result.latencyStatus, *converted);
    return result;
}

audio::LoopbackLatencyReadModel DawApplication::loopbackLatencyReadModel() const {
    return audioEngine_.loopbackLatencyReadModel();
}

ui::timeline::MetronomeReadModel
DawApplication::metronomeReadModel() const noexcept {
    return {session_.metronomeEnabled, session_.metronomeLevel,
            session_.appliedTemporalRevision};
}

ui::timeline::TimelineSnapshot DawApplication::timelineSnapshot() const {
    auto result = ui::timeline::makeTimelineSnapshot(session_.project,
                                               session_.history.revision(),
                                               transport_);
    result.musicalRevision = musicalRevision_;
    const auto position = musicalTime_->musicalPositionAt(transport_.position);
    if (position) result.musicalPosition = position.value;
    result.loop.documentRange = session_.project.loopRange();
    result.loop.enabled = session_.loopEnabled;
    result.loop.temporalRevision = preparedLoopView_
        ? preparedLoopView_->temporalRevision() : musicalRevision_;
    result.loop.prepared = preparedLoopView_;
    result.metronome = metronomeReadModel();
    if (result.loop.prepared) {
        const auto startLabel = musicalTime_->musicalPositionAt(
            result.loop.prepared->exactStart().exactPosition());
        const auto endLabel = musicalTime_->musicalPositionAt(
            result.loop.prepared->exactEnd().exactPosition());
        if (startLabel) result.loop.startPosition = startLabel.value;
        if (endLabel) result.loop.endPosition = endLabel.value;
    }
    return result;
}

} // namespace vitadaw::application
