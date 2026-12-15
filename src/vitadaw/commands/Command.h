#pragma once
#include "vitadaw/musical/MusicalTime.h"
#include "vitadaw/timeline/Marker.h"
#include "vitadaw/audio/PreparedTemporalContext.h"
#include "vitadaw/audio/InputMonitoring.h"
#include "vitadaw/audio/AudioDeviceConfiguration.h"
#include <type_traits>

#include "vitadaw/tracks/AudioTrack.h"
#include "vitadaw/routing/RoutingState.h"
#include "vitadaw/processors/InsertTarget.h"
#include "vitadaw/persistence/PersistenceResult.h"

#include <filesystem>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace vitadaw::commands {

struct SetTrackIdentity {
    tracks::TrackId track;
    std::string name;
    std::uint8_t colour{};
};
struct AddAudioTrack {
    std::string name{};
    media::AudioChannelLayout layout{media::AudioChannelLayout::mono};
    // When present the source, including its layout, defines the new track.
    std::optional<tracks::TrackId> duplicateSource{};
    [[nodiscard]] static AddAudioTrack duplicate(tracks::TrackId source) {
        AddAudioTrack request;
        request.duplicateSource = source;
        return request;
    }
};
// Secondary assigns hardware input 2 to another mono track. Standard
// arming remains exclusive unless explicitly followed by a secondary arm.
struct SetTrackRecordArmed { tracks::TrackId track; bool armed{}; bool secondary{}; };
// Retain the complete take. On Stop, place only the applied musical
// locator range as an editable region. Loop playback must be disabled.
struct Record { bool punchRange{}; };
struct CancelRecording {};
struct DeleteAudioTrack { tracks::TrackId track; };
enum class TrackPlacement { before, after };
struct ReorderAudioTrack {
    tracks::TrackId track;
    tracks::TrackId anchor;
    TrackPlacement placement{TrackPlacement::before};
};

struct AddBus {
    std::string name;
};

struct LoadAudioFile {
    std::filesystem::path file;
    tracks::TrackId track;
};

struct ImportAudioToTrack {
    std::filesystem::path file;
    tracks::TrackId track;
    timeline::ProjectFramePosition projectStart{0};
};

// By default only an empty project can import without a target. Explicit
// new-track imports prepare and commit track, source and clip together.
struct ImportAudioFile {
    std::filesystem::path file;
    timeline::ProjectFramePosition projectStart{0};
    bool newTrack{};
};

struct AddClip {
    tracks::TrackId track;
    media::SourceId source;
    timeline::ProjectFramePosition projectStart;
    timeline::ProjectFrameDuration duration;
    timeline::SourceFramePosition sourceOffset{0.0};
};

struct EditRegionGain {
    enum class Mode { reset, fadeIn, fadeOut, crossfade, ramp };
    std::vector<clips::ClipId> clips;
    Mode mode{};
    double frames{};
    float startGain{1}, endGain{1};
};
struct RemoveClip { clips::ClipId clip; };
struct RemoveSource { media::SourceId source; };
struct MoveClip {
    clips::ClipId clip;
    tracks::TrackId targetTrack;
    timeline::ProjectFramePosition projectStart;

    MoveClip(clips::ClipId id,
             timeline::ProjectFramePosition position) noexcept
        : clip(id), projectStart(position) {}
    MoveClip(clips::ClipId id, tracks::TrackId track,
             timeline::ProjectFramePosition position) noexcept
        : clip(id), targetTrack(track), projectStart(position) {}
};
struct DuplicateClip {
    clips::ClipId clip;
    timeline::ProjectFramePosition projectStart;
};
struct SplitClip {
    clips::ClipId clip;
    timeline::ProjectFramePosition splitPosition;
};
struct TrimClipLeft {
    clips::ClipId clip;
    timeline::ProjectFramePosition projectStart;
};
struct TrimClipRight {
    clips::ClipId clip;
    timeline::ProjectFramePosition projectEnd;
};
struct DeleteClip { clips::ClipId clip; };
struct MoveClips {
    std::vector<clips::ClipId> clips;
    std::int64_t deltaFrames{};
};
struct DeleteClips { std::vector<clips::ClipId> clips; };
struct DuplicateClips {
    std::vector<clips::ClipId> clips;
    std::int64_t deltaFrames{};
};

struct Play {};
struct EditMarker { timeline::Marker marker; bool remove{}; };
struct AddTempoChange { musical::MusicalTickPosition tick; musical::TempoBpm bpm; };
struct MoveTempoChange { musical::TempoEventId id; musical::MusicalTickPosition tick; };
struct SetTempo { musical::TempoEventId id; musical::TempoBpm bpm; };
struct RemoveTempoChange { musical::TempoEventId id; };
struct AddTimeSignatureChange { musical::BarIndex bar; musical::TimeSignature signature; };
struct MoveTimeSignatureChange { musical::TimeSignatureEventId id; musical::BarIndex bar; };
struct SetTimeSignature { musical::TimeSignatureEventId id; musical::TimeSignature signature; };
struct RemoveTimeSignatureChange { musical::TimeSignatureEventId id; };
struct SetLoopRangeMusical { musical::MusicalTickPosition start, end; };
struct SetLoopEnabled { bool enabled{}; };
struct SetMetronomeEnabled { bool enabled{}; };
struct SetMetronomeLevel { audio::MetronomeLevelDb level; };
struct EnableInputMonitoring {};
struct DisableInputMonitoring {};
struct ToggleInputMonitoring {};
struct SetMonitorGain { audio::MonitorGainDb gain; };
struct SetAudioBufferSize { std::uint32_t frames{}; };
struct ApplyAudioDeviceConfiguration { audio::AudioDeviceConfiguration configuration; };
struct SetRecordingOffset { std::int64_t projectFrames{}; };
struct StartLoopbackLatencyTest {
    std::uint32_t inputChannel{};
    std::uint32_t outputChannel{};
};
struct CancelLoopbackLatencyTest {};
template<class T> inline constexpr bool isMusicalCommand =
    std::is_same_v<T, AddTempoChange> || std::is_same_v<T, MoveTempoChange> ||
    std::is_same_v<T, SetTempo> || std::is_same_v<T, RemoveTempoChange> ||
    std::is_same_v<T, AddTimeSignatureChange> || std::is_same_v<T, MoveTimeSignatureChange> ||
    std::is_same_v<T, SetTimeSignature> || std::is_same_v<T, RemoveTimeSignatureChange> ||
    std::is_same_v<T, SetLoopRangeMusical>;
struct Pause {};
struct Stop {};
struct SeekToProjectFrame { timeline::ProjectFramePosition position; };
struct GoToStart {};
struct GoToEnd {};
struct Undo {};
struct Redo {};
struct SaveProject {};
struct SaveProjectAs {
    // Existing programmatic Save As callers use the replace contract. File
    // pickers must first try createNew, then request explicit replace consent.
    enum class Mode { replace, createNew, recoveryCopy };
    std::filesystem::path path;
    Mode mode{Mode::replace};
};
struct LoadProject {
    enum class Source { document, recoveryCopy, emptySession };
    std::filesystem::path path;
    bool discardUnsaved{};
    Source source{Source::document};
    std::filesystem::path relinkDirectory{};
};
struct SetTrackAutomation {
    tracks::TrackId track;
    mixer::GainDb gain;
    mixer::Pan pan;
    bool clear{};
    // Explicit, validated replacement of both lanes in one undoable edit.
    std::optional<mixer::TrackAutomation> envelope{};
};
struct SetTrackGain { tracks::TrackId track; mixer::GainDb gain; };
struct SetTrackPan { tracks::TrackId track; mixer::Pan pan; };
struct SetTrackMute { tracks::TrackId track; bool muted{}; };
struct SetTrackPolarity { tracks::TrackId track; bool inverted{}; };
struct SetMidiRegion { tracks::TrackId track; std::optional<midi::Region> region; };
struct CopyProcessor { processors::ProcessorInstanceId source; processors::InsertTarget target; };
struct PutExternalEffect { processors::InsertTarget target; processors::ProcessorState state; };
struct SetTrackSolo { tracks::TrackId track; bool solo{}; };
struct SetMasterGain { mixer::GainDb gain; };
struct SetBusGain { routing::BusId bus; mixer::GainDb gain; };
struct SetBusPan { routing::BusId bus; mixer::Pan pan; };
struct SetBusMute { routing::BusId bus; bool muted{}; };
struct SetBusSolo { routing::BusId bus; bool solo{}; };
struct SetTrackOutputDestination {
    tracks::TrackId track;
    routing::OutputDestination destination;
};
struct SetBusOutputDestination {
    routing::BusId bus;
    routing::OutputDestination destination;
};
struct AddTrackSend {
    tracks::TrackId track;
    routing::BusId destination;
    routing::SendTapPoint tapPoint{routing::SendTapPoint::postFaderPostPan};
    mixer::GainDb level;
};
struct AddBusSend {
    routing::BusId bus;
    routing::BusId destination;
    routing::SendTapPoint tapPoint{routing::SendTapPoint::postFaderPostPan};
    mixer::GainDb level;
};
struct SetSendRoute {
    routing::SendId send;
    routing::BusId destination;
    routing::SendTapPoint tapPoint{routing::SendTapPoint::postFaderPostPan};
};
struct RemoveSend { routing::SendId send; };
struct SetSendLevel { routing::SendId send; mixer::GainDb level; };
struct SetSendMute { routing::SendId send; bool muted{}; };
struct AddProcessor {
    processors::InsertTarget target;
    processors::ProcessorType type;
};
struct RemoveProcessor { processors::ProcessorInstanceId processor; };
struct MoveProcessor {
    processors::ProcessorInstanceId processor;
    std::size_t newIndex{};
};
struct SetProcessorBypass {
    processors::ProcessorInstanceId processor;
    bool bypassed{};
};
struct SetProcessorParameter {
    processors::ProcessorInstanceId processor;
    processors::ParameterId parameter;
    float value{};
};

using Command = std::variant<AddAudioTrack, DeleteAudioTrack, ReorderAudioTrack,
                             SetTrackRecordArmed, Record, CancelRecording,
                             AddBus, LoadAudioFile,
                             ImportAudioToTrack, ImportAudioFile,
                             AddClip, EditRegionGain, RemoveClip,
                             RemoveSource, MoveClip, DuplicateClip, SplitClip, SetTrackIdentity,
                             TrimClipLeft, TrimClipRight, DeleteClip,
                             MoveClips, DeleteClips, DuplicateClips,
                             AddTempoChange, MoveTempoChange, SetTempo, RemoveTempoChange,
                             AddTimeSignatureChange, MoveTimeSignatureChange, SetTimeSignature, RemoveTimeSignatureChange,
                             SetLoopRangeMusical, SetLoopEnabled,
                             SetMetronomeEnabled, SetMetronomeLevel,
                             EnableInputMonitoring, DisableInputMonitoring,
                             ToggleInputMonitoring, SetMonitorGain, SetAudioBufferSize,
                             ApplyAudioDeviceConfiguration,
                             SetRecordingOffset, StartLoopbackLatencyTest,
                             CancelLoopbackLatencyTest,
                             Play, Pause, Stop, SeekToProjectFrame, EditMarker, GoToStart,
                             GoToEnd, Undo, Redo, SaveProject, SaveProjectAs, LoadProject,
                             SetTrackGain, SetTrackPan, SetTrackMute,
                             SetTrackSolo, SetTrackPolarity, SetMidiRegion, CopyProcessor, PutExternalEffect, SetMasterGain,
                             SetBusGain, SetBusPan, SetBusMute, SetBusSolo,
                             SetTrackOutputDestination,
                             SetBusOutputDestination, AddTrackSend, AddBusSend,
                             SetSendRoute, RemoveSend, SetSendLevel,
                             SetSendMute, AddProcessor, RemoveProcessor,
                             MoveProcessor, SetProcessorBypass,
                             SetProcessorParameter, SetTrackAutomation>;

enum class CommandStatus {
    accepted,
    rejected,
};

enum class CommandError {
    none,
    nothingToUndo,
    nothingToRedo,
    validationFailed,
    historyInvalid,
    historyCapacityExceeded,
    clipNotFound,
    invalidPosition,
    zeroLengthClip,
    sourceBoundsExceeded,
    transportMustBeStopped,
    invalidState,
    transportUnavailable,
    seekRejectedWhilePlaying,
    preparationFailed,
    capacityExceeded,
    userCancelled,
    fileNotFound,
    permissionDenied,
    unsupportedFormat,
    decodeFailed,
    trackNotFound,
    layoutMismatch,
    selectTargetTrack,
    noTargetTrack,
    commitFailed,
};

struct CommandResult {
    CommandResult(CommandStatus s = CommandStatus::accepted, std::string text = {},
        CommandError e = CommandError::none, persistence::PersistenceResult p = {},
        std::vector<clips::ClipId> created = {}) noexcept
        : status(s), message(std::move(text)), error(e), persistence(std::move(p)),
          createdClips(std::move(created)) {}
    CommandStatus status{CommandStatus::accepted};
    std::string message;
    CommandError error{CommandError::none};
    persistence::PersistenceResult persistence;
    // Specific structural result used to transfer DuplicateClips selection.
    std::vector<clips::ClipId> createdClips;
};

class ICommandHandler {
public:
    virtual ~ICommandHandler() = default;
    virtual CommandResult handle(const Command& command) = 0;
};

} // namespace vitadaw::commands
