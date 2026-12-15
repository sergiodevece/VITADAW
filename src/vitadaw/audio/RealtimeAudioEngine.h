#pragma once
#include "vitadaw/audio/RecordingContinuity.h"

#include "vitadaw/audio/CommandLifecycleGate.h"
#include "vitadaw/audio/InputMonitoring.h"
#include "vitadaw/audio/IRealtimeAudioProcessor.h"
#include "vitadaw/audio/DeviceProcessingState.h"
#include "vitadaw/audio/PreparedProject.h"
#include "vitadaw/audio/PreparedProcessingPlan.h"
#include "vitadaw/audio/PreparedTemporalContext.h"
#include "vitadaw/audio/MixerSmoother.h"
#include "vitadaw/audio/RealtimeMeterExchange.h"
#include "vitadaw/audio/RealtimeCapture.h"
#include "vitadaw/audio/RealtimeProjectClock.h"
#include "vitadaw/audio/RealtimeTransportExchange.h"
#include "vitadaw/audio/TrackMixerProcessing.h"
#include "vitadaw/transport/TransportReducer.h"

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <variant>
#include <vector>

namespace vitadaw::platform::juce_adapter {
class MonitoringIntegrationAccess;
}

namespace vitadaw::audio {

// Portable N-track render used by both the JUCE callback and offline tests.
// configure() and lifecycle transitions that mutate the clock are called only
// while processBlock() is quiescent. Consumer confirmation may happen at RT
// callback entry. Resources remain owned by the adapter and must outlive this
// engine's prepared project view.
class RealtimeAudioEngine final {
    friend struct TransportTestAccess;
public:
    static constexpr std::size_t commandCapacity = 8;
    static constexpr std::size_t pendingCommandCapacity = 2 * (commandCapacity - 1);
    static constexpr std::size_t parameterCommandCapacity = 64;
    static constexpr std::size_t maximumTrackCount = maximumPreparedTracks;
    static constexpr std::size_t maximumBusCount = maximumPreparedBuses;

    void configure(PreparedProjectView project) noexcept;
    // Quiescent/offline preparation for the legacy hardware-free entry point.
    // A changed device rate must be certified before its first processBlock.
    [[nodiscard]] bool prepareLegacyDeviceRate(timeline::SampleRate deviceRate) noexcept;
    void configure(const PreparedProcessingPlan& plan,
                   ProcessingPlanRuntime& runtime) noexcept;
    // Only the owning offline render thread reads this after processBlock.
    // The failure survives transport resets until the next configure().
    [[nodiscard]] bool offlineInsertFailed() const noexcept { return offlineInsertFailed_; }
    // Single control producer, fresh independently prepared bundle. Zero
    // rejects without publication. Keep the PREVIOUS bundle and all of its
    // sources alive until acknowledgedLivePlan() reaches the returned ticket.
    // The new bundle in turn lives until replaced and retired, or quiescence.
    static constexpr std::size_t livePlanCapacity = 8;
    [[nodiscard]] std::uint64_t tryPublishLivePlan(
        PreparedProcessingBundle& next,
        const ProcessingPlanSpecification* previousSpecification,
        const ProcessingPlanSpecification& nextSpecification) noexcept;
    [[nodiscard]] std::uint64_t acknowledgedLivePlan() const noexcept {
        return acknowledgedLivePlan_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t appliedLivePlanCount() const noexcept {
        return appliedLivePlanCount_.load(std::memory_order_acquire);
    }
    // Called only with a quiescent consumer. The supplied context remains owned
    // off RT and must outlive every callback until the next quiescent swap.
    [[nodiscard]] bool canConfigureTemporalContext(
        const PreparedTemporalContext* context) const noexcept;
    bool configureTemporalContext(const PreparedTemporalContext* context) noexcept;
    struct PendingMetronomeBoundaryState {
        // Minimal musical obligation only. No voices, PCM or scheduler tables.
        bool crossedLoopStart{};
        bool eventPending{};
        bool accent{};
        bool operator==(const PendingMetronomeBoundaryState&) const = default;
    };
    struct TemporalCheckpoint {
        RealtimeProjectClock::Checkpoint clock;
        bool loopEnabled{};
        bool metronomeEnabled{};
        bool runUntilStop{};
        MetronomeLevelDb metronomeLevel;
        PendingMetronomeBoundaryState pendingMetronomeBoundary;
    };
    [[nodiscard]] TemporalCheckpoint temporalCheckpoint() const noexcept;
    bool restoreTemporalCheckpoint(TemporalCheckpoint) noexcept;
    void resetTemporalSessionState() noexcept;
    // Quiescent only. Owners must stay alive until all engine views are retired.
    void releasePreparedReferences() noexcept;
    void deviceErrorPreservingTransport() noexcept;
    // Lifecycle transitions may race with the application command producer.
    // Transitions away from operational are invoked only while render is
    // quiescent (JUCE serialises them against its callback).
    void deviceInitialising() noexcept;
    // Controlled callback re-registration after a quiescent temporal commit.
    // It closes the command generation exactly like initialisation but keeps
    // the already-restored stopped/paused clock position.
    void deviceInitialisingPreservingTransport() noexcept;
    void deviceConsumerStarted() noexcept;
    void deviceStopped() noexcept;
    void deviceError() noexcept;
    void deviceUnavailable() noexcept;
    [[nodiscard]] DeviceProcessingState deviceState() const noexcept;

    [[nodiscard]] AudioControlRequestResult tryRequestPlay() noexcept;
    [[nodiscard]] AudioControlRequestResult tryRequestPause() noexcept;
    [[nodiscard]] AudioControlRequestResult tryRequestStop() noexcept;
    [[nodiscard]] AudioControlRequestResult tryRequestSeek(
        timeline::ProjectFramePosition) noexcept;
    [[nodiscard]] AudioControlRequestResult trySetLoopEnabled(bool) noexcept;
    [[nodiscard]] AudioControlRequestResult trySetMetronomeEnabled(bool) noexcept;
    [[nodiscard]] AudioControlRequestResult trySetMetronomeLevel(MetronomeLevelDb) noexcept;
    [[nodiscard]] AudioControlRequestResult trySetInputMonitoringEnabled(bool) noexcept;
    // Quiescent lifecycle-only restoration after a successful controlled
    // device reprepare.  Unexpected loss transitions always clear this state.
    void restoreInputMonitoringAfterControlledReconfigure(bool enabled) noexcept;
    // Control/lifecycle threads publish only these lock-free requests.  The
    // audio callback is the sole writer of effective Monitoring RT state.
    void requestInputMonitoringLifecycleOff() noexcept;
    void notifyInputMonitoringHardwarePrepared() noexcept;
    // Single application/control-thread producer. The callback only loads the
    // latest prepared payload and never uses the command FIFO for gain.
    [[nodiscard]] bool trySetMonitorGain(MonitorGainDb) noexcept;
    [[nodiscard]] bool tryUpdateTrackMix(
        tracks::TrackId track, mixer::PreparedTrackMixState mix,
        PreparedAudibilityState audibility) noexcept;
    [[nodiscard]] bool tryUpdateBusMix(
        routing::BusId bus, mixer::PreparedBusMixState mix,
        PreparedAudibilityState audibility) noexcept;
    [[nodiscard]] bool tryUpdateSendMix(
        routing::SendId send, mixer::PreparedSendMixState mix) noexcept;
    [[nodiscard]] bool tryUpdateMasterMix(
        mixer::PreparedMasterMixState mix) noexcept;
    [[nodiscard]] bool tryUpdateProcessorBypass(
        processors::ProcessorInstanceId processor, bool bypassed) noexcept;
    [[nodiscard]] bool tryUpdateProcessorParameter(
        processors::ProcessorInstanceId processor,
        processors::ParameterId parameter, float preparedValue,
        std::uint32_t frameOffset = 0) noexcept;
    [[nodiscard]] RealtimeTransportSnapshot transportSnapshot() const noexcept;
    // Single application producer only. Confirmed snapshot plus bounded pure replay.
    [[nodiscard]] RealtimeTransportSnapshot projectedTransportSnapshot() noexcept;
    [[nodiscard]] mixer::MeterSnapshot meterSnapshot() const noexcept;
    // Control/test observation of the currently prepared callback capacity.
    // processBlock never derives or mutates this value.
    [[nodiscard]] std::size_t preparedBlockCapacity() const noexcept {
        return blockCapacity_;
    }
    // Quiescent-only device preparation for the empty/legacy project path.
    [[nodiscard]] bool prepareDeviceBlockCapacity(std::size_t capacity) noexcept;
    // This reflects non-RT staging preparation for the installed plan. A
    // device configuration cannot be certified unless it is true.
    [[nodiscard]] bool monitoringStagingPrepared() const noexcept {
        return monitoringStagingPrepared_;
    }

    // prepareRecordingCapture is quiescent/non-RT. Input capture itself is
    // driven by the same callback and command generation as transport.
    [[nodiscard]] bool prepareRecordingCapture(std::size_t frameCapacity);
    [[nodiscard]] AudioControlRequestResult tryRequestRecord(
        RecordingRequest) noexcept;
    [[nodiscard]] bool tryCancelRecording() noexcept;
    [[nodiscard]] bool failRecording(RecordingSessionId, RecordingFailure) noexcept;
    // Control thread only: the snapshot reads request metadata that the control
    // thread itself writes. The callback uses lock-free capture accessors.
    [[nodiscard]] RecordingSnapshot recordingSnapshot() const noexcept;
    [[nodiscard]] RecordingCaptureTelemetry recordingTelemetry() const noexcept;
    // Non-RT: the nominal frame distance between two writer service calls.
    void setRecordingServiceBudgetFrames(std::size_t) noexcept;
    [[nodiscard]] std::size_t drainRecording(AudioBlockView) noexcept;
    void resetRecordingCapture() noexcept;

    void processBlock(AudioBlockView output,
                      timeline::SampleRate deviceSampleRate) noexcept;
    void processBlock(ConstAudioBlockView input, AudioBlockView output,
                      timeline::SampleRate deviceSampleRate,
                      std::optional<std::uint64_t> hostTimeNs = {}) noexcept;

private:
    friend class ::vitadaw::platform::juce_adapter::MonitoringIntegrationAccess;
    static_assert(std::atomic<std::size_t>::is_always_lock_free);
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
    static_assert(std::atomic<std::int64_t>::is_always_lock_free);

    enum class CommandType : std::uint8_t {
        play, pause, stop, seek, beginRecord, cancelRecord, setLoopEnabled,
        setMetronomeEnabled, setMetronomeLevel, setInputMonitoringEnabled
    };
    struct QueuedCommand {
        CommandType type{CommandType::stop};
        AudioCommandSequence sequence{};
        std::uint64_t generation{};
        timeline::ProjectFramePosition target;
        float value{};
        RecordingRequest recording;
    };
    struct TrackMixCommand {
        std::size_t trackIndex{};
        mixer::PreparedTrackMixState mix;
        PreparedAudibilityState audibility;
    };
    struct BusMixCommand {
        std::size_t busIndex{};
        mixer::PreparedBusMixState mix;
        PreparedAudibilityState audibility;
    };
    struct MasterMixCommand {
        mixer::PreparedMasterMixState mix;
    };
    struct SendMixCommand {
        std::size_t sendIndex{};
        mixer::PreparedSendMixState mix;
    };
    struct ProcessorBypassCommand {
        std::size_t processorIndex{};
        bool bypassed{};
    };
    struct ProcessorParameterCommand {
        std::size_t processorIndex{};
        processors::ParameterId parameter;
        float preparedValue{};
        std::uint32_t frameOffset{};
    };
    // Graph changes and dense-index updates share one FIFO cutoff. A
    // parameter can only run against the exact table that resolved its ID.
    struct LivePlanCommand { std::uint64_t ticket{}; };
    struct LivePlanTransfer {
        PreparedProcessingBundle* bundle{};
        std::array<std::uint16_t, maximumTrackCount> tracks;
        std::array<std::uint16_t, maximumBusCount> buses;
        std::array<std::uint16_t, maximumPreparedSends> sends;
        std::array<std::uint16_t, maximumPreparedProcessors> processors;
    };
    void resetPlanQueue() noexcept;
    void applyLivePlan(std::uint64_t ticket) noexcept;
    using ParameterCommand =
        std::variant<TrackMixCommand, BusMixCommand, MasterMixCommand,
                     SendMixCommand, ProcessorBypassCommand,
                     ProcessorParameterCommand, LivePlanCommand>;
    static_assert(std::is_trivially_copyable_v<ParameterCommand>);

    [[nodiscard]] AudioControlRequestResult enqueue(
        CommandType type, timeline::ProjectFramePosition target = {},
        float value = 0.0F, RecordingRequest recording = {}) noexcept;
    void refreshTransportProjection() noexcept;
    [[nodiscard]] transport::TransportReductionPolicy
    transportReductionPolicy() const noexcept;
    void commitTransportProjection(
        const transport::TransportReduction&, AudioCommandSequence) noexcept;
    void consumeCommands() noexcept;
    void consumeParameterCommands(
        timeline::SampleRate deviceSampleRate) noexcept;
    void consumeMonitorGain(timeline::SampleRate deviceSampleRate) noexcept;
    [[nodiscard]] bool enqueueParameter(ParameterCommand command) noexcept;
    void publishTransport() noexcept;
    void publishMeters() noexcept;
    void clearMeters() noexcept;
    void measureInputPeak(ConstAudioBlockView input) noexcept;
    static void clearOutput(AudioBlockView output) noexcept;
    void advanceSmoothers(std::size_t frameCount) noexcept;
    struct StagedMonitoringInput {
        const float* left{};
        const float* right{};
        std::size_t frameCount{};
        bool limited{};
    };
    [[nodiscard]] bool prepareMonitoringStaging(std::size_t capacity) noexcept;
    [[nodiscard]] StagedMonitoringInput
    stageMonitoringInput(ConstAudioBlockView input) noexcept;
    void mixInputMonitoring(StagedMonitoringInput input, AudioBlockView output,
                            timeline::SampleRate deviceSampleRate) noexcept;
    void distributeSends(PreparedSendRange range, StereoSample tap,
                         std::size_t frame) noexcept;
    void processSubBlock(AudioBlockView output, std::size_t outputOffset,
                         std::size_t frameCount) noexcept;
    void prepareMetronomeEvents(const DspFramePosition* positions,
                               std::size_t frameCount) noexcept;
    [[nodiscard]] float renderMetronomeSample(std::size_t frame) noexcept;
    void clearMetronomeRuntime() noexcept;
    void clearMetronomeVoices() noexcept;
    void clearMetronomePendingScheduling() noexcept;
    void processLegacySubBlock(
        AudioBlockView output, std::size_t outputOffset,
        std::size_t validFrames, const DspFramePosition* positions) noexcept;
    struct ProcessedNodeBlock {
        float* left{};
        float* right{};
        std::size_t channelCount{};
    };
    [[nodiscard]] ProcessedNodeBlock processInsertChain(
        PreparedInsertRange range,
        const processors::ProcessorProcessContext& context) noexcept;
    void resetProcessors() noexcept;
    void transitionAwayFromOperational(DeviceProcessingState state) noexcept;
    void disableInputMonitoringForLifecycle() noexcept;
    void consumeInputMonitoringLifecycleRequests() noexcept;
    void resolveCommandsThrough(AudioCommandSequence sequence) noexcept;
    [[nodiscard]] bool hasPreparedAudio() const noexcept;
    [[nodiscard]] static std::uint64_t packMonitorGain(
        MonitorGainDb gain, float linear) noexcept;
    static void unpackMonitorGain(std::uint64_t payload, MonitorGainDb& gain,
                                  float& linear) noexcept;

    timeline::SampleRate projectSampleRate_;
    timeline::ProjectFrameCount projectDuration_;
    std::span<const PreparedTrackRoute> tracks_;
    std::span<const PreparedBusNode> buses_;
    std::span<const PreparedSendDescriptor> sends_;
    std::span<const PreparedProcessorDescriptor> processors_;
    std::span<const ProcessingStep> order_;
    PreparedInsertRange masterInserts_;
    processors::ProcessingFormat processingFormat_;
    bool offlineInsertFailed_{};
    std::size_t blockCapacity_{defaultProcessingBlockCapacity};
    ProcessingPlanRuntime* runtime_{};
    const PreparedProcessingPlan* plan_{};
    const PreparedTemporalContext* temporalContext_{};
    std::array<PreparedTrackRoute, maximumTrackCount> legacyTracks_{};
    std::array<ProcessingStep, maximumTrackCount + 1> legacyOrder_{};
    std::array<float, defaultProcessingBlockCapacity> legacyMasterLeft_{};
    std::array<float, defaultProcessingBlockCapacity> legacyMasterRight_{};
    std::array<DspFramePosition, defaultProcessingBlockCapacity> legacyPositions_{};
    RealtimeProjectClock clock_;
    exact::ClockFormat baseClockFormat_;
    RealtimeTransportExchange transportExchange_;
    std::array<QueuedCommand, commandCapacity> commands_{};
    std::atomic<std::size_t> commandWriteIndex_{};
    std::atomic<std::size_t> commandReadIndex_{};
    CommandLifecycleGate lifecycleGate_;
    std::atomic<AudioCommandSequence> lastResolvedCommandSequence_{};
    // Single-producer projection: resolved RT snapshot plus accepted commands
    // which have not yet been observed as resolved.
    transport::TransportState projectedTransport_;
    AudioCommandSequence projectedTransportSequence_{};
    transport::TransportBoundaryFacts projectedBoundaries_;
    std::array<QueuedCommand, pendingCommandCapacity> pendingCommands_{};
    std::size_t pendingCommandCount_{};
    bool projectedLoopEnabled_{};
    RealtimeTransportSnapshot projectionBase_;
    std::array<TrackMixSmoother, maximumTrackCount> trackMix_{};
    std::size_t trackMixCount_{};
    std::array<BusMixSmoother, maximumBusCount> busMix_{};
    std::size_t busMixCount_{};
    std::size_t sendMixCount_{};
    MasterMixSmoother masterMix_;
    PreparedAudibilityState audibility_;
    std::array<ParameterCommand, parameterCommandCapacity> parameterCommands_{};
    std::atomic<std::size_t> parameterWriteIndex_{};
    std::atomic<std::size_t> parameterReadIndex_{};
    // Control owns the latest enqueued immutable plan view. Never read the
    // callback's plan_, runtime_, spans or mixer counts from the producer.
    const PreparedProcessingPlan* controlPlan_{};
    std::span<const PreparedTrackRoute> controlTracks_;
    std::uint64_t publishedLivePlan_{};
    std::atomic<std::uint64_t> acknowledgedLivePlan_{};
    std::atomic<std::uint64_t> appliedLivePlanCount_{};
    std::array<LivePlanTransfer, livePlanCapacity> livePlans_{};
    std::array<TrackMixSmoother, maximumTrackCount> nextTrackMix_{};
    std::array<BusMixSmoother, maximumBusCount> nextBusMix_{};
    std::array<tracks::TrackId, maximumTrackCount> meterTrackIds_{};
    std::array<mixer::StereoPeak, maximumTrackCount> trackPeaks_{};
    std::array<routing::BusId, maximumBusCount> meterBusIds_{};
    std::array<mixer::StereoPeak, maximumBusCount> busPeaks_{};
    mixer::StereoPeak masterPeak_;
    mixer::StereoPeak inputPeak_;
    bool inputMeterAvailable_{};
    RealtimeMeterExchange meterExchange_;
    RealtimeCapture capture_;
    RecordingContinuity recordingContinuity_; // sole writer: audio callback
    processors::TemporalDiscontinuity processorDiscontinuity_{
        processors::TemporalDiscontinuity::hardDiscontinuity};
    bool loopEnabled_{};
    bool metronomeEnabled_{};
    MetronomeLevelDb metronomeLevel_{};
    LinearSmoother metronomeLevelSmoother_;
    bool monitoringEnabled_{};
    MonitorGainDb monitorGain_{};
    float monitorGainLinear_{prepareMonitorGain(monitorGain_)};
    LinearSmoother monitorGainSmoother_;
    // Allocated only while the callback is quiescent. Monitoring snapshots the
    // supported raw channels before output is cleared, so the core remains
    // correct even if a backend supplies overlapping input/output storage.
    std::array<std::vector<float>, 2> monitoringInputStaging_;
    std::size_t monitoringStagingCapacity_{};
    bool monitoringStagingPrepared_{};
    // Hardware-free lifecycle tests can prove that an explicit reconfigure
    // treats staging preparation as transactional. Production never sets it.
    std::uint32_t forcedMonitoringStagingPreparationFailuresForTesting_{};
    // A packed pair prevents an RT reader from observing a dB value and a
    // linear factor from different slider publications.
    std::atomic<std::uint64_t> monitorGainMailbox_{};
    std::uint64_t consumedMonitorGainPayload_{};
    bool monitoringRouteSupported_{true};
    bool monitoringLifecycleForcedOff_{};
    bool monitoringLifecycleBlocked_{};
    std::atomic<bool> monitoringLifecycleOffRequested_{};
    std::atomic<bool> monitoringHardwarePrepared_{};
    struct MetronomeVoice { bool active{}; bool accent{}; std::size_t frame{}; };
    std::array<MetronomeVoice, metronomeVoiceCount> metronomeVoices_{};
    struct MetronomeEvent { std::size_t frame{}; bool accent{}; };
    // One entry per distinct device frame is sufficient: musical boundaries
    // which quantise causally to the same frame start one (accent-dominant)
    // click. The prepared processing limit is far below this fixed RT bound.
    std::array<MetronomeEvent, maximumClickTableFrames> metronomeEvents_{};
    std::size_t metronomeEventCount_{};
    bool pendingMetronomeEvent_{};
    bool pendingMetronomeAccent_{};
    bool pendingMetronomeWrap_{};
};

} // namespace vitadaw::audio
