#pragma once

#include "vitadaw/audio/IAudioEngineControl.h"
#include "vitadaw/commands/Command.h"
#include "vitadaw/project/ProjectState.h"
#include "vitadaw/transport/TransportState.h"
#include "vitadaw/history/UndoManager.h"
#include "vitadaw/application/ProjectSession.h"
#include "vitadaw/platform/files/ProjectFileIO.h"
#include "vitadaw/ui/timeline/TimelineModel.h"

namespace vitadaw::application {

// Ephemeral UI read model. It is populated from bounded RT publications and
// deliberately has no ProjectState or history representation.
struct InputMonitoringReadModel {
    bool enabled{};
    audio::MonitorGainDb gain;
    bool routeSupported{true};
    bool lifecycleForcedOff{};
    bool inputAvailable{};
    mixer::StereoPeak inputPeak;
};

struct RecordingPlacementReadModel {
    std::optional<timeline::DeviceFrameCount> reportedInputLatencyDeviceFrames;
    std::optional<timeline::ProjectFrameCount> reportedInputLatencyProjectFrames;
    timeline::ProjectFrameCount manualOffsetProjectFrames;
    timeline::ProjectFrameCount effectiveCompensationProjectFrames;
    std::uint64_t lastCommittedUnappliedEarlyFrames{};
    audio::RecordingLatencyStatus latencyStatus{audio::RecordingLatencyStatus::unavailable};
};

class DawApplication final : public commands::ICommandHandler {
public:
    DawApplication(audio::IAudioEngineControl& audioEngine,
                   timeline::SampleRate projectSampleRate,
                   platform::files::IProjectFileIO& files = platform::files::nativeProjectFileIO());

    commands::CommandResult handle(const commands::Command& command) override;
    void synchroniseTransport() noexcept;
    [[nodiscard]] bool liveEditingSupported() const noexcept {
        return audioEngine_.supportsLiveGraphEdits();
    }
    // Called by native shutdown before its audio adapter or this application is
    // destroyed. It is intentionally cancellation/recovery only: no model or
    // history commit may occur here.
    void shutdownRecording() noexcept;
    [[nodiscard]] commands::CommandResult recoverRecording(
        const std::filesystem::path&, tracks::TrackId,
        timeline::ProjectFramePosition = {});

    [[nodiscard]] const project::ProjectState& project() const noexcept;
    [[nodiscard]] const transport::TransportState& transport() const noexcept;
    [[nodiscard]] mixer::MeterSnapshot meterSnapshot() const noexcept;
    [[nodiscard]] const history::UndoManager& history() const noexcept { return session_.history; }
    [[nodiscard]] bool canUndo() const noexcept { return session_.history.canUndo(); }
    [[nodiscard]] bool canRedo() const noexcept { return session_.history.canRedo(); }
    [[nodiscard]] std::string_view undoLabel() const noexcept { return session_.history.undoLabel(); }
    [[nodiscard]] std::string_view redoLabel() const noexcept { return session_.history.redoLabel(); }
    void clearHistory() noexcept { session_.history.clearHistory(); }
    // The Studio desktop opts in on construction. Raw command clients retain
    // the original barrier contract until they opt in to gesture history.
    void enableStudioMixHistory() noexcept { studioMixHistory_ = true; }
    [[nodiscard]] bool studioMixHistoryEnabled() const noexcept { return studioMixHistory_; }
    void beginMixGesture() noexcept { mixGesture_ = session_.history.revision() + 1; }
    void endMixGesture() noexcept { mixGesture_ = 0; }
    [[nodiscard]] const ProjectSession& session() const noexcept { return session_; }
    [[nodiscard]] std::uint64_t timelineRevision() const noexcept {
        return session_.history.revision();
    }
    [[nodiscard]] ui::timeline::TimelineSnapshot timelineSnapshot() const;
    [[nodiscard]] const waveform::WaveformCache& waveformCache() const noexcept {
        return session_.waveforms;
    }
    [[nodiscard]] const musical::PreparedMusicalTimeMap& musicalTime() const noexcept { return *musicalTime_; }
    [[nodiscard]] std::uint64_t musicalRevision() const noexcept { return musicalRevision_; }
    [[nodiscard]] bool loopEnabled() const noexcept { return session_.loopEnabled; }
    [[nodiscard]] bool metronomeEnabled() const noexcept { return session_.metronomeEnabled; }
    [[nodiscard]] audio::MetronomeLevelDb metronomeLevel() const noexcept { return session_.metronomeLevel; }
    [[nodiscard]] audio::MidiPreviewBus* midiPreviewBus() noexcept { return audioEngine_.midiPreviewBus(); }
    [[nodiscard]] bool inputMonitoringEnabled() const noexcept {
        return inputMonitoringEnabled_;
    }
    [[nodiscard]] audio::MonitorGainDb monitorGain() const noexcept {
        return monitorGain_;
    }
    [[nodiscard]] InputMonitoringReadModel inputMonitoringReadModel() const noexcept;
    [[nodiscard]] audio::DeviceLatencyReadModel deviceLatencyReadModel() const;
    [[nodiscard]] audio::ListeningSlot* listeningSlot() noexcept { return audioEngine_.listeningSlot(); }
    [[nodiscard]] audio::AudioDeviceConfigurationReadModel audioDeviceConfiguration();
    [[nodiscard]] audio::AudioDeviceCapabilities audioDeviceCapabilities(
        const std::string& input, const std::string& output);
    [[nodiscard]] RecordingPlacementReadModel recordingPlacementReadModel() const;
    [[nodiscard]] audio::LoopbackLatencyReadModel loopbackLatencyReadModel() const;
    // Non-UI 0.8 foundation entry point. The audio backend snapshots the
    // currently committed prepared project and renders it independently of
    // this application's transport and device lifecycle.
    [[nodiscard]] audio::OfflineRenderResult renderOffline(
        const audio::OfflineRenderRequest& request,
        audio::OfflineRenderCallbacks callbacks = {}) {
        return audioEngine_.renderOffline(request, callbacks);
    }
    [[nodiscard]] audio::ExportSnapshot captureExport(std::string& error) const {
        return audioEngine_.captureExport(error);
    }
    // The synchronous entry point leaves project, history and transport unchanged.
    [[nodiscard]] audio::WavExportResult exportWav(
        const audio::WavExportRequest& request,
        audio::OfflineRenderCallbacks callbacks = {}) {
        return audioEngine_.exportWav(request, callbacks);
    }
    [[nodiscard]] std::size_t activeMediaBytes() const noexcept {
        return audioEngine_.preparedAudioBytes();
    }
    [[nodiscard]] std::optional<tracks::TrackId> armedTrack() const noexcept {
        return session_.armedTrack;
    }
    [[nodiscard]] std::optional<tracks::TrackId> secondArmedTrack() const noexcept {
        return session_.secondArmedTrack;
    }
    [[nodiscard]] audio::RecordingPhase recordingPhase() const noexcept {
        return recordingPhase_;
    }
    [[nodiscard]] const std::string& recordingError() const noexcept {
        return recordingError_;
    }
    [[nodiscard]] ui::timeline::MetronomeReadModel
        metronomeReadModel() const noexcept;

private:
    commands::CommandResult musicalCommand(const commands::Command&);
    commands::CommandResult commitMusicalProject(project::ProjectState,
        history::UndoManager::PendingAppend* pending = nullptr, int historyDirection = 0,
        std::unique_ptr<const musical::PreparedMusicalTimeMap> prepared = {});
    commands::CommandResult persistenceCommand(const commands::Command& command);
    persistence::PersistenceResult saveProject(std::filesystem::path path,
        commands::SaveProjectAs::Mode mode = commands::SaveProjectAs::Mode::replace);
    persistence::PersistenceResult loadProject(const commands::LoadProject&);
    commands::CommandResult execute(const commands::Command& command);
    commands::CommandResult traverseHistory(bool forward);
    [[nodiscard]] audio::ProcessingPlanSpecification makePlanSpecification(
        const project::ProjectState& project) const;
    [[nodiscard]] commands::CommandResult commitStructuralProject(
        project::ProjectState candidate, std::string successMessage,
        history::UndoManager::PendingAppend* pending = nullptr,
        int historyDirection = 0,
        std::vector<clips::ClipId> createdClips = {});
    [[nodiscard]] commands::CommandResult commitRecordedAudio(
        audio::RecordingFinalizationResult);
    [[nodiscard]] commands::CommandResult redoRecordedAudio(
        const history::RecordAudio&);
    void synchroniseRecording() noexcept;
    [[nodiscard]] bool recordingBusy() const noexcept {
        return activeRecording_.session != 0;
    }
    [[nodiscard]] audio::PreparedAudibilityState resolveAudibility(
        const project::ProjectState& project,
        tracks::TrackId overriddenTrack = {},
        const mixer::TrackMixState* trackMix = nullptr,
        routing::BusId overriddenBus = {},
        const mixer::BusMixState* busMix = nullptr) const noexcept;

    audio::IAudioEngineControl& audioEngine_;
    ProjectSession session_;
    bool studioMixHistory_{};
    std::uint64_t mixGesture_{};
    platform::files::IProjectFileIO& files_;
    transport::TransportState transport_;
    audio::PreparedAudibilityState audibility_;
    audio::AudioCommandSequence pendingAudioCommandSequence_{};
    std::unique_ptr<const musical::PreparedMusicalTimeMap> musicalTime_;
    std::optional<audio::PreparedLoopView> preparedLoopView_;
    std::uint64_t musicalRevision_{};
    struct PunchRange {
        timeline::ProjectFramePosition in, out;
    };
    // Frozen at Record and replaced on every successful start. Only consulted
    // while activeRecording_ owns the current take, never by the RT thread.
    std::optional<PunchRange> activePunch_;
    audio::RecordingRequest activeRecording_;
    audio::RecordingPhase recordingPhase_{audio::RecordingPhase::idle};
    std::string recordingError_;
    // Application-only read/request model. It must never become a ProjectState
    // or ProjectSession field because Monitoring is not document state.
    bool inputMonitoringEnabled_{};
    bool requestedInputMonitoringEnabled_{};
    bool inputMonitoringRouteSupported_{true};
    bool inputMonitoringLifecycleForcedOff_{};
    bool inputMeterAvailable_{};
    mixer::StereoPeak inputMeterPeak_;
    audio::MonitorGainDb monitorGain_{};
    audio::MonitorGainDb requestedMonitorGain_{};
    timeline::ProjectFrameCount manualRecordingOffset_{};
    std::uint64_t lastCommittedUnappliedEarlyFrames_{};
};

} // namespace vitadaw::application
