#include "vitadaw/audio/RealtimeAudioEngine.h"
#include "vitadaw/midi/MidiInstrument.h"
#include "vitadaw/audio/StereoAccumulator.h"
#include "vitadaw/audio/TrackMixerProcessing.h"
#include "vitadaw/audio/BusMixerProcessing.h"

#include <algorithm>
#include <cmath>
#include <type_traits>

namespace vitadaw::audio {

void RealtimeAudioEngine::configure(PreparedProjectView project) noexcept {
    deviceUnavailable();
    offlineInsertFailed_ = false;
    projectSampleRate_ = project.projectSampleRate;
    projectDuration_ = project.duration;
    trackMixCount_ = std::min(project.tracks.size(), maximumTrackCount);
    for (std::size_t index = 0; index < trackMixCount_; ++index) {
        legacyTracks_[index] = {};
        legacyTracks_[index].source = project.tracks[index];
        legacyTracks_[index].id = project.tracks[index].id;
        legacyTracks_[index].layout =
            project.tracks[index].channelCount == 2
                ? media::AudioChannelLayout::stereo
                : media::AudioChannelLayout::mono;
        legacyTracks_[index].destinationBusIndex = masterDestinationIndex;
        legacyOrder_[index] = {ProcessingStepKind::track, index};
        trackMix_[index].reset(project.tracks[index].mix.isValid()
                                   ? project.tracks[index].mix
                                   : mixer::PreparedTrackMixState{});
        meterTrackIds_[index] = project.tracks[index].id;
    }
    legacyOrder_[trackMixCount_] = {ProcessingStepKind::master, 0};
    tracks_ = {legacyTracks_.data(), trackMixCount_};
    buses_ = {};
    sends_ = {};
    processors_ = {};
    order_ = {legacyOrder_.data(), trackMixCount_ + 1};
    masterInserts_ = {};
    processingFormat_ = {project.projectSampleRate,
                         defaultProcessingBlockCapacity,
                         processors::ChannelLayout::stereo,
                         processors::ProcessingMode::realtime};
    runtime_ = nullptr;
    plan_ = nullptr;
    blockCapacity_ = defaultProcessingBlockCapacity;
    monitoringStagingPrepared_ = prepareMonitoringStaging(blockCapacity_);
    masterMix_.reset(project.masterMix.isValid()
                         ? project.masterMix
                         : mixer::PreparedMasterMixState{});
    audibility_ = {};
    for (std::size_t index = 0; index < trackMixCount_; ++index) {
        if (!project.anySolo || project.tracks[index].mix.solo) {
            audibility_.setTrack(index);
            audibility_.setTrackMeter(index);
        }
    }
    busMixCount_ = 0;
    sendMixCount_ = 0;
    resetPlanQueue();
    clock_.prepare(project.duration);
    if (!prepareLegacyDeviceRate(project.projectSampleRate)) {
        deviceError();
        return;
    }
    if (!configureTemporalContext(temporalContext_))
        static_cast<void>(configureTemporalContext(nullptr));
    clearMeters();
    publishMeters();
    publishTransport();
}

void RealtimeAudioEngine::configure(const PreparedProcessingPlan& plan,
                                    ProcessingPlanRuntime& runtime) noexcept {
    deviceUnavailable();
    offlineInsertFailed_ = false;
    projectSampleRate_ = plan.projectSampleRate;
    projectDuration_ = plan.duration;
    tracks_ = plan.tracks;
    buses_ = plan.buses;
    sends_ = plan.sends;
    processors_ = plan.processors;
    order_ = plan.order;
    masterInserts_ = plan.masterInserts;
    processingFormat_ = plan.stereoProcessingFormat;
    runtime_ = &runtime;
    plan_ = &plan;
    blockCapacity_ = plan.blockCapacity;
    monitoringStagingPrepared_ = prepareMonitoringStaging(blockCapacity_);
    trackMixCount_ = std::min(tracks_.size(), maximumTrackCount);
    for (std::size_t index = 0; index < trackMixCount_; ++index) {
        trackMix_[index].reset(tracks_[index].source.mix.isValid()
                                   ? tracks_[index].source.mix
                                   : mixer::PreparedTrackMixState{});
        meterTrackIds_[index] = tracks_[index].id;
    }
    for (std::size_t index = 0;
         index < std::min(buses_.size(), maximumBusCount); ++index) {
        meterBusIds_[index] = buses_[index].id;
        busMix_[index].reset(buses_[index].mix.isValid()
                                 ? buses_[index].mix
                                 : mixer::PreparedBusMixState{});
    }
    busMixCount_ = std::min(buses_.size(), maximumBusCount);
    sendMixCount_ = std::min(sends_.size(), maximumPreparedSends);
    for (std::size_t index = 0; index < sendMixCount_ &&
                                index < runtime.sendMix.size(); ++index) {
        runtime.sendMix[index].reset(sends_[index].mix);
    }
    masterMix_.reset(plan.masterMix.isValid()
                         ? plan.masterMix
                         : mixer::PreparedMasterMixState{});
    audibility_ = plan.audibility;
    resetPlanQueue();
    resetProcessors();
    clock_.prepare(plan.duration);
    baseClockFormat_ = plan.exactClock;
    static_cast<void>(clock_.prepareFormat(plan.exactClock));
    if (!configureTemporalContext(temporalContext_))
        static_cast<void>(configureTemporalContext(nullptr));
    clearMeters();
    publishMeters();
    publishTransport();
}

namespace {
constexpr auto missingIndex = std::numeric_limits<std::uint16_t>::max();
static_assert(std::max({maximumPreparedTracks, maximumPreparedBuses,
                        maximumPreparedSends, maximumPreparedProcessors}) < missingIndex);

template<class Range, class Id>
std::uint16_t previousIndex(const Range& range, Id id) noexcept {
    const auto it = std::find_if(range.begin(), range.end(),
        [id](const auto& entry) { return entry.id == id; });
    return it == range.end() ? missingIndex
                             : static_cast<std::uint16_t>(it - range.begin());
}

const processors::ProcessorState* processorState(
    const ProcessingPlanSpecification& spec, processors::ProcessorInstanceId id) noexcept {
    const auto find = [id](const processors::InsertChain& chain) {
        const auto i = previousIndex(chain.processors, id);
        return i == missingIndex ? nullptr : &chain.processors[i];
    };
    for (const auto& track : spec.tracks)
        if (const auto* state = find(track.inserts)) return state;
    for (const auto& bus : spec.buses)
        if (const auto* state = find(bus.inserts)) return state;
    return find(spec.masterInserts);
}

// The uncompensated runtime has no delay lines. The compensated runtime
// transfers compatible rings by route ID using its precomputed lookup.
template<class Runtime>
void transferDelays(Runtime& next, const PreparedProcessingPlan& nextPlan,
                    const PreparedProcessingPlan& previousPlan, Runtime& previous) noexcept {
    if constexpr (requires { next.adoptRouteDelays(nextPlan, previousPlan, previous); })
        next.adoptRouteDelays(nextPlan, previousPlan, previous);
}
} // namespace

void RealtimeAudioEngine::resetPlanQueue() noexcept {
    // Quiescent: replacing all render views also retires any unconsumed plans.
    parameterReadIndex_.store(0, std::memory_order_relaxed);
    parameterWriteIndex_.store(0, std::memory_order_relaxed);
    controlPlan_ = plan_;
    controlTracks_ = tracks_;
    acknowledgedLivePlan_.store(publishedLivePlan_, std::memory_order_release);
}

std::uint64_t RealtimeAudioEngine::tryPublishLivePlan(
    PreparedProcessingBundle& next,
    const ProcessingPlanSpecification* previousSpecification,
    const ProcessingPlanSpecification& nextSpecification) noexcept {
    const auto& plan = next.plan;
    const auto& format = plan.stereoProcessingFormat;
    const auto clock = temporalContext_ ? temporalContext_->exactClock : baseClockFormat_;
    if (deviceState() != DeviceProcessingState::operational ||
        capture_.snapshot().phase != RecordingPhase::idle ||
        publishedLivePlan_ == std::numeric_limits<std::uint64_t>::max() ||
        publishedLivePlan_ - acknowledgedLivePlan() >= livePlanCapacity ||
        &plan == controlPlan_ || !monitoringStagingPrepared_ ||
        plan.projectSampleRate != projectSampleRate_ ||
        plan.blockCapacity != blockCapacity_ || format.mode != processingFormat_.mode ||
        format.sampleRate != processingFormat_.sampleRate ||
        !plan.exactClock.valid || !processingPlanSupportsClock(plan, clock) ||
        plan.tracks.size() > maximumTrackCount || plan.buses.size() > maximumBusCount ||
        plan.sends.size() > maximumPreparedSends || plan.processors.size() > maximumPreparedProcessors)
        return 0;

    // Immutable descriptors only. The previous runtime can be rendering,
    // or itself still waiting in the FIFO. Never inspect it on control.
    auto& transfer = livePlans_[publishedLivePlan_ % livePlanCapacity];
    transfer.bundle = &next;
    for (std::size_t i = 0; i < plan.tracks.size(); ++i) {
        const auto id = plan.tracks[i].id;
        const auto old = transfer.tracks[i] = previousIndex(controlTracks_, id);
        // Control owns the new bundle. Retain the same renderer across
        // unrelated edits without reading any mutable voice data. Musical map
        // edits use a stopped, joint plan/context commit, never this FIFO.
        if (old == missingIndex || !controlTracks_[old].instrument ||
            !plan.tracks[i].instrument || !previousSpecification) continue;
        const auto before = previousIndex(previousSpecification->tracks, id);
        const auto after = previousIndex(nextSpecification.tracks, id);
        if (before == missingIndex || after == missingIndex) continue;
        const auto& a = previousSpecification->tracks[before].midiSchedule;
        const auto& b = nextSpecification.tracks[after].midiSchedule;
        if (a && b && !a->offline && !b->offline && a->port == b->port &&
            a->sound == b->sound && a->muted == b->muted && a->grant == b->grant &&
            a->duration == b->duration &&
            std::equal(a->events.begin(),a->events.end(),b->events.begin(),b->events.end(),
                [](const midi::Scheduled& x,const midi::Scheduled& y) noexcept {
                    return exact::comparePositions(x.at,y.at)==0 &&
                        x.message.kind==y.message.kind && x.message.number==y.message.number &&
                        x.message.channel==y.message.channel && x.message.value==y.message.value;
                }))
            next.plan.tracks[i].instrument = controlTracks_[old].instrument;
    }
    for (std::size_t i = 0; i < plan.buses.size(); ++i)
        transfer.buses[i] = controlPlan_ ? previousIndex(controlPlan_->buses, plan.buses[i].id)
                                         : missingIndex;
    for (std::size_t i = 0; i < plan.sends.size(); ++i)
        transfer.sends[i] = controlPlan_ ? previousIndex(controlPlan_->sends, plan.sends[i].id)
                                         : missingIndex;
    for (std::size_t i = 0; i < plan.processors.size(); ++i) {
        transfer.processors[i] = missingIndex;
        if (!controlPlan_ || !previousSpecification) continue;
        const auto& item = plan.processors[i];
        const auto index = previousIndex(controlPlan_->processors, item.id);
        if (index == missingIndex) continue;
        const auto& previous = controlPlan_->processors[index];
        const auto* oldState = processorState(*previousSpecification, item.id);
        const auto* newState = processorState(nextSpecification, item.id);
        if (previous.format.channelLayout == item.format.channelLayout &&
            previous.latency == item.latency && oldState && newState && *oldState == *newState)
            transfer.processors[i] = index;
    }

    const auto ticket = publishedLivePlan_ + 1;
    if (!enqueueParameter(LivePlanCommand{ticket})) return 0;
    publishedLivePlan_ = ticket;
    controlPlan_ = &plan;
    controlTracks_ = plan.tracks;
    return ticket;
}

void RealtimeAudioEngine::applyLivePlan(std::uint64_t ticket) noexcept {
    const auto& transfer = livePlans_[(ticket - 1) % livePlanCapacity];
    const auto& next = transfer.bundle->plan;
    auto& nextRuntime = transfer.bundle->runtime;
    const auto rate = processingFormat_.sampleRate;
    for (std::size_t i = 0; i < next.tracks.size(); ++i) {
        const auto old = transfer.tracks[i];
        const auto& track = next.tracks[i];
        if (old == missingIndex) nextTrackMix_[i].reset(track.source.mix);
        else {
            nextTrackMix_[i] = trackMix_[old];
            nextTrackMix_[i].setTarget(track.source.mix, rate);
        }
        meterTrackIds_[i] = track.id;
    }
    for (std::size_t i = 0; i < next.buses.size(); ++i) {
        const auto old = transfer.buses[i];
        const auto& bus = next.buses[i];
        if (old == missingIndex) nextBusMix_[i].reset(bus.mix);
        else {
            nextBusMix_[i] = busMix_[old];
            nextBusMix_[i].setTarget(bus.mix, rate);
        }
        meterBusIds_[i] = bus.id;
    }
    if (runtime_) {
        for (std::size_t i = 0; i < next.sends.size(); ++i) {
            const auto old = transfer.sends[i];
            if (old == missingIndex) continue;
            nextRuntime.sendMix[i] = runtime_->sendMix[old];
            nextRuntime.sendMix[i].setTarget(next.sends[i].mix, rate);
        }
        // Swap in-place. The displaced, freshly prepared instances and delay
        // buffers travel back with the retired bundle, never destroyed here.
        static_assert(std::is_nothrow_swappable_v<ProcessorRuntime>);
        for (std::size_t i = 0; i < next.processors.size(); ++i) {
            const auto old = transfer.processors[i];
            if (old != missingIndex)
                std::swap(nextRuntime.processors[i], runtime_->processors[old]);
        }
        transferDelays(nextRuntime, next, *plan_, *runtime_);
    }

    tracks_ = next.tracks;
    buses_ = next.buses;
    sends_ = next.sends;
    processors_ = next.processors;
    order_ = next.order;
    masterInserts_ = next.masterInserts;
    runtime_ = &nextRuntime;
    plan_ = &next;
    trackMixCount_ = tracks_.size();
    busMixCount_ = buses_.size();
    sendMixCount_ = sends_.size();
    std::copy_n(nextTrackMix_.begin(), trackMixCount_, trackMix_.begin());
    std::copy_n(nextBusMix_.begin(), busMixCount_, busMix_.begin());
    masterMix_.setTarget(next.masterMix, rate);
    audibility_ = next.audibility;
    projectDuration_ = next.duration;
    clock_.updateContentDuration(next.duration);
    appliedLivePlanCount_.fetch_add(1, std::memory_order_release);
    // Last access to the old runtime and the transfer slot precedes this
    // release. The producer may immediately reclaim both after acquire.
    acknowledgedLivePlan_.store(ticket, std::memory_order_release);
}

bool RealtimeAudioEngine::prepareDeviceBlockCapacity(std::size_t capacity) noexcept {
    if (capacity == 0) {
        monitoringStagingPrepared_ = false;
        return false;
    }
    const auto previousCapacity = blockCapacity_;
    blockCapacity_ = capacity;
    monitoringStagingPrepared_ = prepareMonitoringStaging(capacity);
    if (monitoringStagingPrepared_) return true;
    blockCapacity_ = previousCapacity;
    return false;
}

bool RealtimeAudioEngine::canConfigureTemporalContext(
    const PreparedTemporalContext* context) const noexcept {
    const auto format = context ? context->exactClock : baseClockFormat_;
    if (!format.valid) return false;
    if (context && (context->projectSampleRate != projectSampleRate_ ||
                    context->deviceSampleRate != processingFormat_.sampleRate))
        return false;
    if (plan_ && !processingPlanSupportsClock(*plan_, format)) return false;
    if (!plan_) {
        for (std::size_t index = 0; index < trackMixCount_; ++index) {
            const auto& source = legacyTracks_[index].source;
            if (source.isAvailable() &&
                !exact::sourceMappingSupportsPhaseDenominator(
                    source.exactSource, format.denominator)) return false;
        }
    }
    exact::ProjectPhase certificate;
    if (!certificate.installPreparedFormat(format)) return false;
    const auto checkpoint = clock_.checkpoint();
    return certificate.restore({{checkpoint.position.value, checkpoint.phase}});
}

bool RealtimeAudioEngine::configureTemporalContext(
    const PreparedTemporalContext* context) noexcept {
    if (!plan_ && context &&
        processingFormat_.sampleRate != context->deviceSampleRate &&
        !prepareLegacyDeviceRate(context->deviceSampleRate)) return false;
    if (!canConfigureTemporalContext(context)) return false;
    const auto format = context ? context->exactClock : baseClockFormat_;
    if (!clock_.prepareFormat(format)) return false;
    temporalContext_ = context;
    loopEnabled_ = loopEnabled_ && temporalContext_ != nullptr &&
                   temporalContext_->loop.has_value();
    const auto loop = loopEnabled_ && temporalContext_->loop
        ? std::optional<RealtimeProjectClock::LoopBounds>{temporalContext_->loop->clockBounds}
        : std::nullopt;
    clock_.setPlaybackPolicy(loop, metronomeEnabled_ && !loop);
    clearMetronomeRuntime();
    metronomeLevelSmoother_.reset(prepareMetronomeLevel(metronomeLevel_));
    publishTransport();
    return true;
}

bool RealtimeAudioEngine::prepareLegacyDeviceRate(timeline::SampleRate deviceRate) noexcept {
    if (runtime_ != nullptr) return processingFormat_.sampleRate == deviceRate;
    const auto baseFormat = exact::clockForPreparation(projectSampleRate_.hertz(), deviceRate.hertz());
    if (!baseFormat.valid) return false;
    const auto format = temporalContext_ &&
                                temporalContext_->projectSampleRate == projectSampleRate_ &&
                                temporalContext_->deviceSampleRate == deviceRate
                            ? temporalContext_->exactClock : baseFormat;
    if (!format.valid) return false;
    std::array<exact::SourceMapping, maximumTrackCount> mappings;
    for (std::size_t i = 0; i < trackMixCount_; ++i) {
        const auto& track = legacyTracks_[i].source;
        if (!track.isAvailable()) continue;
        mappings[i] = exact::sourceForPreparation(track.sourceSampleRate.hertz(), projectSampleRate_.hertz(),
            static_cast<double>(track.clipDuration.value), static_cast<double>(track.sourceOffset.value), format);
        if (!mappings[i].valid) return false;
    }
    if (!clock_.prepareFormat(format)) return false;
    baseClockFormat_ = baseFormat;
    for (std::size_t i = 0; i < trackMixCount_; ++i) legacyTracks_[i].source.exactSource = mappings[i];
    processingFormat_.sampleRate = deviceRate;
    return true;
}

RealtimeAudioEngine::TemporalCheckpoint
RealtimeAudioEngine::temporalCheckpoint() const noexcept {
    return {clock_.checkpoint(), loopEnabled_, metronomeEnabled_,
            clock_.isRunUntilStop(),
            metronomeLevel_,
            {pendingMetronomeWrap_, pendingMetronomeEvent_,
             pendingMetronomeAccent_}};
}

bool RealtimeAudioEngine::restoreTemporalCheckpoint(
    TemporalCheckpoint checkpoint) noexcept {
    if (!clock_.restoreQuiescentCheckpoint(checkpoint.clock)) return false;
    loopEnabled_ = checkpoint.loopEnabled && temporalContext_ != nullptr &&
                   temporalContext_->loop.has_value();
    metronomeEnabled_ = checkpoint.metronomeEnabled;
    metronomeLevel_ = checkpoint.metronomeLevel;
    const auto loop = loopEnabled_ && temporalContext_->loop
        ? std::optional<RealtimeProjectClock::LoopBounds>{temporalContext_->loop->clockBounds}
        : std::nullopt;
    clock_.setPlaybackPolicy(loop, checkpoint.runUntilStop);
    metronomeLevelSmoother_.reset(prepareMetronomeLevel(metronomeLevel_));
    clearMetronomeVoices();
    pendingMetronomeWrap_ = metronomeEnabled_ &&
        checkpoint.pendingMetronomeBoundary.crossedLoopStart;
    pendingMetronomeEvent_ = metronomeEnabled_ &&
        checkpoint.pendingMetronomeBoundary.eventPending;
    pendingMetronomeAccent_ = pendingMetronomeEvent_ &&
        checkpoint.pendingMetronomeBoundary.accent;
    publishTransport();
    return true;
}

void RealtimeAudioEngine::resetTemporalSessionState() noexcept {
    loopEnabled_ = false;
    metronomeEnabled_ = false;
    metronomeLevel_ = {};
    clock_.setPlaybackPolicy(std::nullopt, false);
    metronomeLevelSmoother_.reset(prepareMetronomeLevel(metronomeLevel_));
    clearMetronomeRuntime();
    publishTransport();
}

void RealtimeAudioEngine::releasePreparedReferences() noexcept {
    // Lifecycle publication/reset may still consult the old views here.
    deviceUnavailable();
    temporalContext_ = nullptr;
    configure({projectSampleRate_, {}, {}, {}, false});
}

void RealtimeAudioEngine::deviceErrorPreservingTransport() noexcept {
    if (capture_.isActive()) {
        capture_.fail(RecordingFailure::deviceLost);
        clock_.stop();
        clock_.setPlaybackPolicy(std::nullopt, metronomeEnabled_);
    }
    const auto closure = lifecycleGate_.close(DeviceProcessingState::error);
    resolveCommandsThrough(closure.cancellationWatermark);
    resetProcessors();
    clearMetronomeVoices();
    disableInputMonitoringForLifecycle();
    publishTransport();
}

void RealtimeAudioEngine::deviceInitialising() noexcept {
    transitionAwayFromOperational(DeviceProcessingState::initializing);
    // This lifecycle entry is quiescent and certifies a newly starting device.
    // It is not an unexpected input loss, so direct core users may enqueue a
    // normal Enable before the first callback begins consuming commands.
    monitoringLifecycleForcedOff_ = false;
    monitoringLifecycleBlocked_ = false;
}

void RealtimeAudioEngine::deviceInitialisingPreservingTransport() noexcept {
    if (capture_.isActive()) {
        capture_.fail(RecordingFailure::deviceLost);
        clock_.stop();
        clock_.setPlaybackPolicy(std::nullopt, metronomeEnabled_);
    }
    const auto closure = lifecycleGate_.close(DeviceProcessingState::initializing);
    resolveCommandsThrough(closure.cancellationWatermark);
    resetProcessors();
    clearMetronomeVoices();
    publishTransport();
}

void RealtimeAudioEngine::deviceConsumerStarted() noexcept {
    lifecycleGate_.consumerStarted();
}

void RealtimeAudioEngine::deviceStopped() noexcept {
    transitionAwayFromOperational(DeviceProcessingState::stopped);
}

void RealtimeAudioEngine::deviceError() noexcept {
    transitionAwayFromOperational(DeviceProcessingState::error);
}

void RealtimeAudioEngine::deviceUnavailable() noexcept {
    transitionAwayFromOperational(DeviceProcessingState::unavailable);
}

DeviceProcessingState RealtimeAudioEngine::deviceState() const noexcept {
    return lifecycleGate_.state();
}

void RealtimeAudioEngine::transitionAwayFromOperational(
    DeviceProcessingState state) noexcept {
    const auto recording = capture_.isActive();
    const auto closure = lifecycleGate_.close(state);
    resolveCommandsThrough(closure.cancellationWatermark);
    if (recording) {
        capture_.fail(RecordingFailure::deviceLost);
        clock_.stop();
        clock_.setPlaybackPolicy(std::nullopt, metronomeEnabled_);
    } else {
        clock_.stopAndRewind();
    }
    resetProcessors();
    clearMetronomeRuntime();
    disableInputMonitoringForLifecycle();
    publishTransport();
}

void RealtimeAudioEngine::disableInputMonitoringForLifecycle() noexcept {
    monitoringEnabled_ = false;
    monitoringRouteSupported_ = false;
    monitoringLifecycleForcedOff_ = true;
    monitoringLifecycleBlocked_ = true;
    monitorGainSmoother_.reset(0.0F);
}

void RealtimeAudioEngine::requestInputMonitoringLifecycleOff() noexcept {
    monitoringLifecycleOffRequested_.store(true, std::memory_order_release);
}

void RealtimeAudioEngine::notifyInputMonitoringHardwarePrepared() noexcept {
    monitoringHardwarePrepared_.store(true, std::memory_order_release);
}

AudioControlRequestResult RealtimeAudioEngine::tryRequestPlay() noexcept {
    refreshTransportProjection();
    if (deviceState() != DeviceProcessingState::operational ||
        (!hasPreparedAudio() &&
         !projectedLoopEnabled_ && !projectionBase_.metronomeEnabled)) {
        return {false, 0, AudioControlRejection::unavailable,
                transport::PlaybackState::stopped, {}, false};
    }
    const auto reduction = transport::reduceTransport(
        projectedTransport_, {transport::TransportActionKind::play, {}},
        transportReductionPolicy());
    const auto request = enqueue(CommandType::play);
    if (!request.accepted) return request;
    commitTransportProjection(reduction, request.sequence);
    return {true, request.sequence, AudioControlRejection::none,
            reduction.state.playback, reduction.state.position, true};
}

AudioControlRequestResult RealtimeAudioEngine::trySetLoopEnabled(bool enabled) noexcept {
    refreshTransportProjection();
    if (deviceState() != DeviceProcessingState::operational ||
        projectedTransport_.playback != transport::PlaybackState::stopped ||
        (enabled && (temporalContext_ == nullptr || !temporalContext_->loop))) return {};
    return enqueue(CommandType::setLoopEnabled, {}, enabled ? 1.0F : 0.0F);
}

AudioControlRequestResult RealtimeAudioEngine::trySetMetronomeEnabled(bool enabled) noexcept {
    refreshTransportProjection();
    if (deviceState() != DeviceProcessingState::operational) return {};
    return enqueue(CommandType::setMetronomeEnabled, {}, enabled ? 1.0F : 0.0F);
}

AudioControlRequestResult RealtimeAudioEngine::trySetMetronomeLevel(
    MetronomeLevelDb level) noexcept {
    refreshTransportProjection();
    if (deviceState() != DeviceProcessingState::operational || !level.isValid()) return {};
    return enqueue(CommandType::setMetronomeLevel, {}, level.value);
}

AudioControlRequestResult
RealtimeAudioEngine::trySetInputMonitoringEnabled(bool enabled) noexcept {
    refreshTransportProjection();
    if (deviceState() != DeviceProcessingState::operational) return {};
    return enqueue(CommandType::setInputMonitoringEnabled, {},
                   enabled ? 1.0F : 0.0F);
}

void RealtimeAudioEngine::restoreInputMonitoringAfterControlledReconfigure(
    bool enabled) noexcept {
    // This is a quiescent-only writer used after the adapter has rebuilt the
    // device/plan. Concurrent lifecycle loss uses the mailbox consumed below.
    monitoringEnabled_ = enabled;
    monitoringRouteSupported_ = enabled;
    monitoringLifecycleForcedOff_ = false;
    monitoringLifecycleBlocked_ = false;
    monitorGainSmoother_.reset(0.0F);
    if (enabled) {
        monitorGainSmoother_.setTarget(monitorGainLinear_, processingFormat_.sampleRate,
                                       inputMonitoringSmoothingSeconds);
    }
    publishTransport();
}

bool RealtimeAudioEngine::trySetMonitorGain(MonitorGainDb gain) noexcept {
    if (!gain.isValid()) return false;
    // Command/control thread only. A single coherent payload lets the callback
    // discard stale slider values without entering either bounded FIFO.
    monitorGainMailbox_.store(packMonitorGain(gain, prepareMonitorGain(gain)),
                              std::memory_order_release);
    return true;
}

AudioControlRequestResult RealtimeAudioEngine::tryRequestPause() noexcept {
    if (capture_.isCapturing())
        return {false, 0, AudioControlRejection::disallowedState,
                transport::PlaybackState::playing, {}, false};
    if (deviceState() != DeviceProcessingState::operational)
        return {false, 0, AudioControlRejection::unavailable,
                transport::PlaybackState::stopped, {}, false};
    refreshTransportProjection();
    const auto reduction = transport::reduceTransport(
        projectedTransport_, {transport::TransportActionKind::pause, {}});
    const auto request = enqueue(CommandType::pause);
    if (!request.accepted) return request;
    commitTransportProjection(reduction, request.sequence);
    return {true, request.sequence, AudioControlRejection::none,
            reduction.state.playback, reduction.state.position, true};
}

AudioControlRequestResult RealtimeAudioEngine::tryRequestStop() noexcept {
    if (deviceState() != DeviceProcessingState::operational) {
        const auto generation = lifecycleGate_.generation();
        const auto snapshot = transportExchange_.snapshot();
        if (snapshot.commandGeneration != generation ||
            generation != lifecycleGate_.generation() ||
            deviceState() == DeviceProcessingState::operational ||
            snapshot.playback != transport::PlaybackState::stopped ||
            snapshot.position.value != 0) {
            return {false, 0, AudioControlRejection::unavailable,
                    transport::PlaybackState::stopped, {}, false,
                    AudioControlDisposition::rejected};
        }
        projectedTransport_.synchronise(snapshot.playback, snapshot.position,
                                        snapshot.duration);
        projectedTransportSequence_ = snapshot.lastProcessedCommandSequence;
        return {true, snapshot.lastProcessedCommandSequence,
                AudioControlRejection::none, snapshot.playback,
                snapshot.position, true, AudioControlDisposition::alreadySatisfied};
    }
    refreshTransportProjection();
    const auto reduction = transport::reduceTransport(
        projectedTransport_, {transport::TransportActionKind::stop, {}});
    const auto request = enqueue(CommandType::stop);
    if (!request.accepted) return request;
    commitTransportProjection(reduction, request.sequence);
    return {true, request.sequence, AudioControlRejection::none,
            reduction.state.playback, reduction.state.position, true};
}

AudioControlRequestResult RealtimeAudioEngine::tryRequestSeek(
    timeline::ProjectFramePosition position) noexcept {
    if (capture_.isCapturing())
        return {false, 0, AudioControlRejection::disallowedState,
                transport::PlaybackState::playing, {}, false};
    if (deviceState() != DeviceProcessingState::operational)
        return {false, 0, AudioControlRejection::unavailable,
                transport::PlaybackState::stopped, {}, false};
    refreshTransportProjection();
    const auto reduction = transport::reduceTransport(
        projectedTransport_, {transport::TransportActionKind::seek, position});
    if (!reduction.accepted) {
        const auto invalid =
            !timeline::isSupportedProjectFramePosition(position);
        return {false, 0, invalid ? AudioControlRejection::invalidPosition
                                 : AudioControlRejection::disallowedState,
                transport::PlaybackState::stopped, {}, false};
    }
    const auto request = enqueue(CommandType::seek, position);
    if (!request.accepted) return request;
    commitTransportProjection(reduction, request.sequence);
    return {true, request.sequence, AudioControlRejection::none,
            reduction.state.playback, reduction.state.position, true};
}

bool RealtimeAudioEngine::tryUpdateTrackMix(
    tracks::TrackId track, mixer::PreparedTrackMixState mix,
    PreparedAudibilityState audibility) noexcept {
    if (!track.isValid() || !mix.isValid()) return false;
    const auto index = previousIndex(controlTracks_, track);
    if (index == missingIndex) return false;
    return enqueueParameter(TrackMixCommand{index, mix, audibility});
}

bool RealtimeAudioEngine::tryUpdateBusMix(
    routing::BusId bus, mixer::PreparedBusMixState mix,
    PreparedAudibilityState audibility) noexcept {
    if (!bus.isValid() || !mix.isValid() || !controlPlan_) return false;
    const auto index = previousIndex(controlPlan_->buses, bus);
    if (index == missingIndex) return false;
    return enqueueParameter(BusMixCommand{index, mix, audibility});
}

bool RealtimeAudioEngine::tryUpdateSendMix(
    routing::SendId send, mixer::PreparedSendMixState mix) noexcept {
    if (!send.isValid() || !mix.isValid() || controlPlan_ == nullptr) {
        return false;
    }
    const auto found = std::lower_bound(
        controlPlan_->sendIndexById.begin(), controlPlan_->sendIndexById.end(), send,
        [](const auto& candidate, const auto value) {
            return candidate.id < value;
        });
    if (found == controlPlan_->sendIndexById.end() || found->id != send ||
        found->denseIndex >= controlPlan_->sends.size()) {
        return false;
    }
    return enqueueParameter(SendMixCommand{found->denseIndex, mix});
}

bool RealtimeAudioEngine::tryUpdateMasterMix(
    mixer::PreparedMasterMixState mix) noexcept {
    return mix.isValid() && enqueueParameter(MasterMixCommand{mix});
}

bool RealtimeAudioEngine::tryUpdateProcessorBypass(
    processors::ProcessorInstanceId processor, bool bypassed) noexcept {
    if (!processor.isValid() || controlPlan_ == nullptr) {
        return false;
    }
    const auto found = std::lower_bound(
        controlPlan_->processorIndexById.begin(), controlPlan_->processorIndexById.end(), processor,
        [](const auto& candidate, const auto value) {
            return candidate.id < value;
        });
    if (found == controlPlan_->processorIndexById.end() || found->id != processor ||
        found->denseIndex >= controlPlan_->processors.size()) {
        return false;
    }
    return enqueueParameter(ProcessorBypassCommand{
        found->denseIndex,
        bypassed});
}

bool RealtimeAudioEngine::tryUpdateProcessorParameter(
    processors::ProcessorInstanceId processor,
    processors::ParameterId parameter, float preparedValue,
    std::uint32_t frameOffset) noexcept {
    if (!processor.isValid() || !parameter.isValid() ||
        !std::isfinite(preparedValue) || frameOffset != 0 ||
        controlPlan_ == nullptr) {
        return false;
    }
    const auto found = std::lower_bound(
        controlPlan_->processorIndexById.begin(), controlPlan_->processorIndexById.end(), processor,
        [](const auto& candidate, const auto value) {
            return candidate.id < value;
        });
    if (found == controlPlan_->processorIndexById.end() || found->id != processor ||
        found->denseIndex >= controlPlan_->processors.size()) {
        return false;
    }
    return enqueueParameter(ProcessorParameterCommand{
        found->denseIndex,
        parameter, preparedValue, frameOffset});
}

RealtimeTransportSnapshot RealtimeAudioEngine::transportSnapshot() const noexcept {
    return transportExchange_.snapshot();
}

RealtimeTransportSnapshot RealtimeAudioEngine::projectedTransportSnapshot() noexcept {
    refreshTransportProjection();
    auto result = projectionBase_;
    result.playback = projectedTransport_.playback;
    result.playing = result.playback == transport::PlaybackState::playing;
    result.position = projectedTransport_.position;
    result.duration = projectedTransport_.duration;
    result.projectedThroughTicket = projectedTransportSequence_;
    result.loopEnabled = projectedLoopEnabled_;
    result.beforeContentEnd = projectedBoundaries_.beforeContentEnd;
    result.beforeLoopEnd = projectedBoundaries_.beforeLoopEnd;
    return result;
}

mixer::MeterSnapshot RealtimeAudioEngine::meterSnapshot() const noexcept {
    return meterExchange_.snapshot();
}

bool RealtimeAudioEngine::prepareRecordingCapture(std::size_t frameCapacity) {
    return capture_.prepare(frameCapacity);
}

AudioControlRequestResult RealtimeAudioEngine::tryRequestRecord(
    RecordingRequest request) noexcept {
    refreshTransportProjection();
    if (deviceState() != DeviceProcessingState::operational ||
        projectedTransport_.playback != transport::PlaybackState::stopped ||
        projectedLoopEnabled_ || !capture_.canPrepareRequest() || !request.session ||
        !request.track.isValid()) {
        return {false, 0, AudioControlRejection::disallowedState,
                transport::PlaybackState::stopped, {}, false};
    }
    if (!capture_.prepareRequest(request)) {
        return {false, 0, AudioControlRejection::disallowedState,
                transport::PlaybackState::stopped, {}, false};
    }
    const auto result = enqueue(CommandType::beginRecord, {}, 0.0F, request);
    if (!result.accepted) {
        capture_.clearPreparedRequest();
        return result;
    }
    projectedTransport_.playback = transport::PlaybackState::playing;
    projectedTransportSequence_ = result.sequence;
    return {true, result.sequence, AudioControlRejection::none,
            projectedTransport_.playback, projectedTransport_.position, true};
}

bool RealtimeAudioEngine::tryCancelRecording() noexcept {
    const auto session = capture_.activeSession();
    if (session == 0) return false;
    // A take that has not begun is cancelled directly. If the callback begins
    // it concurrently, the session-scoped CAS still terminalizes that session.
    if (capture_.isPrepared())
        return capture_.failSession(session, RecordingFailure::cancelled);
    if (!capture_.isCapturing()) return false;
    // A capturing take is cancelled by the callback, which also stops the
    // clock. The command names its session, so it cannot cancel a later take.
    RecordingRequest cancelled;
    cancelled.session = session;
    return enqueue(CommandType::cancelRecord, {}, 0.0F, cancelled).accepted;
}

bool RealtimeAudioEngine::failRecording(RecordingSessionId session,
                                        RecordingFailure reason) noexcept {
    // Writer failures and the callback watchdog act on the non-RT service
    // thread. They terminalize the named session directly, without depending on
    // command-queue space, and a single CAS makes the session check and the
    // transition one atomic step.
    return capture_.failSession(session, reason);
}

RecordingSnapshot RealtimeAudioEngine::recordingSnapshot() const noexcept {
    return capture_.snapshot();
}

RecordingCaptureTelemetry RealtimeAudioEngine::recordingTelemetry() const noexcept {
    return capture_.telemetry();
}

void RealtimeAudioEngine::setRecordingServiceBudgetFrames(std::size_t frames) noexcept {
    capture_.setServiceBudgetFrames(frames);
}

std::size_t RealtimeAudioEngine::drainRecording(AudioBlockView output) noexcept {
    return capture_.drain(output);
}

void RealtimeAudioEngine::resetRecordingCapture() noexcept {
    capture_.reset();
}

void RealtimeAudioEngine::processBlock(AudioBlockView output,
                                       timeline::SampleRate deviceSampleRate) noexcept {
    processBlock({}, output, deviceSampleRate);
}

void RealtimeAudioEngine::processBlock(ConstAudioBlockView input,
                                       AudioBlockView output,
                                       timeline::SampleRate deviceSampleRate,
                                       std::optional<std::uint64_t> hostTimeNs) noexcept {
    if (deviceSampleRate.isValid()) {
        // Entry into the real callback (or its faithful offline equivalent) is
        // direct evidence that an initialising device has an active consumer.
        deviceConsumerStarted();
    }

    // Validate a take already capturing BEFORE a queued Stop can publish
    // complete. Never use snapshot() here: metadata belongs to control (C2-2b).
    const auto sessionAtEntry = capture_.capturingSession();
    const auto validateTiming = [&](RecordingSessionId session) noexcept {
        if (capture_.capturingSampleRate() != deviceSampleRate) {
            static_cast<void>(capture_.failSession(session, RecordingFailure::sampleRateChanged));
        } else if (!recordingContinuity_.observe(session, deviceSampleRate,
                                                 input.frameCount, hostTimeNs)) {
            static_cast<void>(capture_.failSession(session, RecordingFailure::timingDiscontinuity));
        }
    };
    if (sessionAtEntry != 0 && deviceSampleRate.isValid()) validateTiming(sessionAtEntry);
    else if (sessionAtEntry == 0) recordingContinuity_.reset();

    consumeInputMonitoringLifecycleRequests();
    consumeCommands();
    consumeParameterCommands(deviceSampleRate);
    clearMeters();
    if (deviceState() != DeviceProcessingState::operational ||
        !projectSampleRate_.isValid() || blockCapacity_ == 0 ||
        !deviceSampleRate.isValid() ||
        processingFormat_.sampleRate != deviceSampleRate) {
        clearOutput(output);
        publishMeters();
        publishTransport();
        return;
    }
    consumeMonitorGain(deviceSampleRate);

    // A beginRecord consumed in this callback seeds its own timing evidence.
    // Existing takes were checked above, including the callback consuming Stop.
    const auto capturing = capture_.capturingSession();
    if (capturing != 0 && capturing != sessionAtEntry) validateTiming(capturing);
    capture_.capture(input);
    // Input metering observes the same raw callback samples as Capture, before
    // Monitor Gain, staging or any output mutation can affect interpretation.
    measureInputPeak(input);
    // Preserve raw Monitoring input before output is touched. Capture keeps
    // its own independent raw path above and therefore never depends on this
    // scratch buffer.
    const auto monitoringInput = monitoringEnabled_ || monitorGainSmoother_.isSmoothing()
        ? stageMonitoringInput(input) : StagedMonitoringInput{};
    clearOutput(output);

    if (!clock_.isPlaying()) {
        advanceSmoothers(output.frameCount);
        mixInputMonitoring(monitoringInput, output, deviceSampleRate);
        publishMeters();
        publishTransport();
        return;
    }

    for (std::size_t offset = 0; offset < output.frameCount;) {
        // Temporal scheduling has its own fixed upper bound even if a future
        // prepared DSP plan chooses a larger scratch block.
        constexpr std::size_t maximumTemporalSubBlockFrames = 1024;
        const auto capacityCount = std::min(
            {blockCapacity_, output.frameCount - offset,
             runtime_ ? maximumTemporalSubBlockFrames : legacyPositions_.size(),
             maximumTemporalSubBlockFrames});
        const auto count = clock_.continuousFramesAvailable(capacityCount);
        processSubBlock(output, offset, count);
        offset += count;
        if (clock_.consumeWrapped()) {
            pendingMetronomeWrap_ = metronomeEnabled_;
            processorDiscontinuity_ =
                processors::TemporalDiscontinuity::loopWrap;
        }
        if (!clock_.isPlaying()) {
            break;
        }
    }
    mixInputMonitoring(monitoringInput, output, deviceSampleRate);
    publishMeters();
    publishTransport();
}

void RealtimeAudioEngine::consumeInputMonitoringLifecycleRequests() noexcept {
    // The control side never writes these RT-owned fields. A device/input loss
    // is reduced to this bounded atomic handoff and takes effect at the start
    // of a callback, before any command can render or capture a block.
    if (monitoringLifecycleOffRequested_.exchange(false, std::memory_order_acq_rel)) {
        monitoringEnabled_ = false;
        monitoringRouteSupported_ = false;
        monitoringLifecycleForcedOff_ = true;
        monitoringLifecycleBlocked_ = true;
        monitorGainSmoother_.reset(0.0F);
    }
    if (monitoringHardwarePrepared_.exchange(false, std::memory_order_acq_rel)) {
        // A completed hardware preflight is the only non-loss path that may
        // make a later Enable command effective again.
        monitoringLifecycleForcedOff_ = false;
        monitoringLifecycleBlocked_ = false;
    }
}

bool RealtimeAudioEngine::enqueueParameter(ParameterCommand command) noexcept {
    const auto write = parameterWriteIndex_.load(std::memory_order_relaxed);
    const auto nextWrite = (write + 1) % parameterCommandCapacity;
    if (nextWrite == parameterReadIndex_.load(std::memory_order_acquire)) {
        return false;
    }
    parameterCommands_[write] = command;
    parameterWriteIndex_.store(nextWrite, std::memory_order_release);
    return true;
}

void RealtimeAudioEngine::consumeParameterCommands(
    timeline::SampleRate deviceSampleRate) noexcept {
    auto read = parameterReadIndex_.load(std::memory_order_relaxed);
    const auto write = parameterWriteIndex_.load(std::memory_order_acquire);
    while (read != write) {
        const auto command = parameterCommands_[read];
        std::visit(
            [this, deviceSampleRate](const auto& value) noexcept {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, LivePlanCommand>) {
                    applyLivePlan(value.ticket);
                } else if constexpr (std::is_same_v<T, TrackMixCommand>) {
                    if (value.trackIndex < trackMixCount_) {
                        trackMix_[value.trackIndex].setTarget(value.mix,
                                                              deviceSampleRate);
                        audibility_ = value.audibility;
                    }
                } else if constexpr (std::is_same_v<T, BusMixCommand>) {
                    if (value.busIndex < busMixCount_) {
                        busMix_[value.busIndex].setTarget(value.mix,
                                                          deviceSampleRate);
                        audibility_ = value.audibility;
                    }
                } else if constexpr (std::is_same_v<T, MasterMixCommand>) {
                    masterMix_.setTarget(value.mix, deviceSampleRate);
                } else if constexpr (std::is_same_v<T, SendMixCommand>) {
                    if (runtime_ != nullptr &&
                        value.sendIndex < sendMixCount_ &&
                        value.sendIndex < runtime_->sendMix.size()) {
                        runtime_->sendMix[value.sendIndex].setTarget(
                            value.mix, deviceSampleRate);
                    }
                } else if constexpr (
                    std::is_same_v<T, ProcessorBypassCommand>) {
                    if (runtime_ != nullptr &&
                        value.processorIndex < runtime_->processors.size()) {
                        runtime_->processors[value.processorIndex].bypassed =
                            value.bypassed;
                    }
                } else if constexpr (
                    std::is_same_v<T, ProcessorParameterCommand>) {
                    if (runtime_ != nullptr &&
                        value.processorIndex < runtime_->processors.size()) {
                        runtime_->processors[value.processorIndex]
                            .instance->applyParameter(
                                {value.parameter, value.preparedValue,
                                 value.frameOffset});
                        if (!clock_.isPlaying()) {
                            runtime_->processors[value.processorIndex]
                                .instance->reset();
                        }
                    }
                }
            },
            command);
        read = (read + 1) % parameterCommandCapacity;
    }
    parameterReadIndex_.store(read, std::memory_order_release);
}

void RealtimeAudioEngine::clearMeters() noexcept {
    std::fill(trackPeaks_.begin(), trackPeaks_.begin() + trackMixCount_,
              mixer::StereoPeak{});
    masterPeak_ = {};
    inputPeak_ = {};
    inputMeterAvailable_ = false;
    std::fill(busPeaks_.begin(),
              busPeaks_.begin() + std::min(buses_.size(), maximumBusCount),
              mixer::StereoPeak{});
}

void RealtimeAudioEngine::publishMeters() noexcept {
    meterExchange_.publish(
        {meterTrackIds_.data(), trackMixCount_},
        {trackPeaks_.data(), trackMixCount_},
        {meterBusIds_.data(), std::min(buses_.size(), maximumBusCount)},
        {busPeaks_.data(), std::min(buses_.size(), maximumBusCount)},
        masterPeak_, inputPeak_, inputMeterAvailable_);
}

void RealtimeAudioEngine::measureInputPeak(ConstAudioBlockView input) noexcept {
    if (input.channels == nullptr || input.channelCount == 0 ||
        input.channels[0] == nullptr) return;
    inputMeterAvailable_ = true;
    for (std::size_t frame = 0; frame < input.frameCount; ++frame) {
        inputPeak_.left = std::max(inputPeak_.left,
                                   std::abs(input.channels[0][frame]));
    }
    if (input.channelCount > 1 && input.channels[1] != nullptr) {
        for (std::size_t frame = 0; frame < input.frameCount; ++frame) {
            inputPeak_.right = std::max(inputPeak_.right,
                                        std::abs(input.channels[1][frame]));
        }
    } else {
        inputPeak_.right = inputPeak_.left;
    }
}

void RealtimeAudioEngine::processSubBlock(
    AudioBlockView output, std::size_t outputOffset, std::size_t frameCount) noexcept {
    auto* masterLeft = runtime_ != nullptr ? runtime_->master.left.data()
                                           : legacyMasterLeft_.data();
    auto* masterRight = runtime_ != nullptr ? runtime_->master.right.data()
                                            : legacyMasterRight_.data();
    auto* positions = runtime_ != nullptr ? runtime_->projectPositions.data()
                                          : legacyPositions_.data();
    std::fill_n(masterLeft, frameCount, 0.0F);
    std::fill_n(masterRight, frameCount, 0.0F);
    if (runtime_ != nullptr) {
        for (std::size_t index = 0; index < buses_.size(); ++index) {
            std::fill_n(runtime_->buses[index].left.data(), frameCount, 0.0F);
            std::fill_n(runtime_->buses[index].right.data(), frameCount, 0.0F);
        }
    }

    std::size_t validFrames{};
    while (validFrames < frameCount && clock_.isPlaying()) {
        positions[validFrames] = clock_.renderPosition();
        ++validFrames;
        clock_.advanceDeviceFrame();
    }

    if (validFrames == 0) {
        return;
    }

    prepareMetronomeEvents(positions, validFrames);

    if (runtime_ == nullptr) {
        processLegacySubBlock(output, outputOffset, validFrames, positions);
        return;
    }

    // A soft seek notifies processors without resetting their bypass history.
    // Suppress its old pipeline contents while the destination is primed.
    // Pause and loop wrap deliberately retain the continuous signal path.
    if (processorDiscontinuity_ == processors::TemporalDiscontinuity::hardDiscontinuity ||
        processorDiscontinuity_ == processors::TemporalDiscontinuity::seek) {
        for (auto& delay : runtime_->routeDelays) delay.reset();
        runtime_->seekPreroll =
            processorDiscontinuity_ == processors::TemporalDiscontinuity::seek &&
            plan_->compensation == RouteLatencyCompensation::enabled
                ? plan_->masterOutputLatency.maximum.value : 0;
    }

    const processors::ProcessorProcessContext context{
        {positions[0].approximate()}, processingFormat_.sampleRate, validFrames,
        processingFormat_.mode, true, processorDiscontinuity_};

    for (const auto& step : order_) {
        if (step.kind == ProcessingStepKind::track) {
            const auto& route = tracks_[step.index];
            auto& scratch =
                runtime_->processorScratch[route.inserts.scratchIndex];
            std::fill_n(scratch.first.left.data(), validFrames, 0.0F);
            std::fill_n(scratch.first.right.data(), validFrames, 0.0F);
            if (route.clips.count != 0) {
                const auto candidates = findPreparedClipCandidates(
                    *plan_, route, positions[0], positions[validFrames - 1]);
                for (std::size_t candidate = 0;
                     candidate < candidates.count; ++candidate) {
                    const auto& clip =
                        plan_->clips[candidates.first + candidate];
                    for (std::size_t frame = 0; frame < validFrames; ++frame) {
                        const auto rendered = renderPreparedClipAtDspPosition(
                            *plan_, clip, positions[frame]);
                        scratch.first.left[frame] += rendered.left;
                        scratch.first.right[frame] += rendered.right;
                    }
                }
            } else {
                for (std::size_t frame = 0; frame < validFrames; ++frame) {
                    const auto rendered = renderTrackAtDspPosition(
                        route.source, positions[frame], projectSampleRate_);
                    scratch.first.left[frame] = rendered.left;
                    scratch.first.right[frame] = rendered.right;
                }
            }
            if (route.instrument)
                route.instrument->render(scratch.first.left.data(), scratch.first.right.data(),
                                         positions, validFrames, processorDiscontinuity_);
            // Raw capture has already branched. Invert linked audio once,
            // before the first insert and both send taps. No added latency.
            for (std::size_t frame=0; frame<validFrames; ++frame) {
                const auto sign=trackMix_[step.index].nextPolarity();
                scratch.first.left[frame]*=sign;
                scratch.first.right[frame]*=sign;
            }
            const auto processed = processInsertChain(route.inserts, context);
            for (std::size_t frame = 0; frame < validFrames; ++frame) {
                const StereoSample rendered{
                    processed.left[frame],
                    processed.channelCount == 1 ? processed.left[frame]
                                                : processed.right[frame]};
                auto mix = trackMix_[step.index].next();
                if (route.automation.active())
                    mix = route.automation.apply(mix, positions[frame].approximate());
                const auto preTap = makeTrackPreFaderPrePanTap(
                    rendered, static_cast<std::uint32_t>(processed.channelCount));
                const auto postTap = makeTrackPostFaderPostPanTap(
                    rendered, static_cast<std::uint32_t>(processed.channelCount),
                    mix);
                auto contribution = audibility_.trackIsAudible(step.index)
                                        ? postTap : StereoSample{};
                runtime_->compensate(route.outputDelay, contribution.left, contribution.right);
                const auto meterSample =
                    audibility_.trackMeterIsAudible(step.index)
                        ? postTap
                        : StereoSample{};
                trackPeaks_[step.index].left = std::max(
                    trackPeaks_[step.index].left, std::abs(meterSample.left));
                trackPeaks_[step.index].right = std::max(
                    trackPeaks_[step.index].right, std::abs(meterSample.right));
                if (route.destinationBusIndex == masterDestinationIndex) {
                    masterLeft[frame] += contribution.left;
                    masterRight[frame] += contribution.right;
                } else {
                    auto& destination = runtime_->buses[route.destinationBusIndex];
                    destination.left[frame] += contribution.left;
                    destination.right[frame] += contribution.right;
                }
                distributeSends(route.preFaderSends, preTap, frame);
                distributeSends(route.postFaderSends, postTap, frame);
            }
        } else if (step.kind == ProcessingStepKind::bus) {
            const auto bufferIndex = buses_[step.index].bufferIndex;
            const auto& bus = runtime_->buses[bufferIndex];
            auto& scratch = runtime_->processorScratch[
                buses_[step.index].inserts.scratchIndex];
            std::copy_n(bus.left.data(), validFrames,
                        scratch.first.left.data());
            std::copy_n(bus.right.data(), validFrames,
                        scratch.first.right.data());
            const auto processed =
                processInsertChain(buses_[step.index].inserts, context);
            for (std::size_t frame = 0; frame < validFrames; ++frame) {
                const StereoSample input{processed.left[frame],
                                         processed.right[frame]};
                const auto mix = busMix_[step.index].next();
                const auto preTap = makeBusPreFaderPreBalanceTap(input);
                const auto postTap =
                    makeBusPostFaderPostBalanceTap(input, mix);
                auto contribution = audibility_.busIsAudible(step.index)
                                        ? postTap : StereoSample{};
                runtime_->compensate(buses_[step.index].outputDelay,
                                     contribution.left, contribution.right);
                const auto meterSample =
                    audibility_.busMeterIsAudible(step.index)
                        ? postTap
                        : StereoSample{};
                busPeaks_[step.index].left = std::max(
                    busPeaks_[step.index].left, std::abs(meterSample.left));
                busPeaks_[step.index].right = std::max(
                    busPeaks_[step.index].right, std::abs(meterSample.right));
                distributeSends(buses_[step.index].preFaderSends, preTap,
                                frame);
                distributeSends(buses_[step.index].postFaderSends, postTap,
                                frame);
                const auto destination = buses_[step.index].destinationBusIndex;
                if (destination == masterDestinationIndex) {
                    masterLeft[frame] += contribution.left;
                    masterRight[frame] += contribution.right;
                } else {
                    auto& destinationBuffer = runtime_->buses[
                        buses_[destination].bufferIndex];
                    destinationBuffer.left[frame] += contribution.left;
                    destinationBuffer.right[frame] += contribution.right;
                }
            }
        } else {
            auto& scratch =
                runtime_->processorScratch[masterInserts_.scratchIndex];
            std::copy_n(masterLeft, validFrames, scratch.first.left.data());
            std::copy_n(masterRight, validFrames, scratch.first.right.data());
            const auto processed = processInsertChain(masterInserts_, context);
            for (std::size_t frame = 0; frame < validFrames; ++frame) {
                StereoSample mixed{processed.left[frame],
                                   processed.right[frame]};
                if (runtime_->seekPreroll != 0) {
                    --runtime_->seekPreroll;
                    mixed = {};
                }
                const auto click = renderMetronomeSample(frame);
                mixed.left += click;
                mixed.right += click;
                applyMasterGain(mixed, masterMix_.next());
                masterPeak_.left = std::max(masterPeak_.left,
                                            std::abs(mixed.left));
                masterPeak_.right = std::max(masterPeak_.right,
                                             std::abs(mixed.right));
                if (output.channels != nullptr && output.channelCount > 0 &&
                    output.channels[0] != nullptr) {
                    output.channels[0][outputOffset + frame] = mixed.left;
                }
                if (output.channels != nullptr && output.channelCount > 1 &&
                    output.channels[1] != nullptr) {
                    output.channels[1][outputOffset + frame] = mixed.right;
                }
            }
        }
    }

    if (!clock_.isPlaying()) {
        resetProcessors();
        clearMetronomeRuntime();
    } else {
        processorDiscontinuity_ = processors::TemporalDiscontinuity::continuous;
    }
}

void RealtimeAudioEngine::processLegacySubBlock(
    AudioBlockView output, std::size_t outputOffset, std::size_t validFrames,
    const DspFramePosition* positions) noexcept {
    auto* masterLeft = legacyMasterLeft_.data();
    auto* masterRight = legacyMasterRight_.data();
    for (const auto& step : order_) {
        if (step.kind == ProcessingStepKind::track) {
            const auto& route = tracks_[step.index];
            for (std::size_t frame = 0; frame < validFrames; ++frame) {
                auto rendered = renderTrackAtDspPosition(
                    route.source, positions[frame], projectSampleRate_);
                const auto sign=trackMix_[step.index].nextPolarity();
                rendered.left*=sign;
                rendered.right*=sign;
                const auto mix = trackMix_[step.index].next();
                const auto postTap = makeTrackPostFaderPostPanTap(
                    rendered, route.source.channelCount, mix);
                const auto contribution = audibility_.trackIsAudible(step.index)
                                              ? postTap
                                              : StereoSample{};
                const auto meterSample =
                    audibility_.trackMeterIsAudible(step.index)
                        ? postTap
                        : StereoSample{};
                trackPeaks_[step.index].left = std::max(
                    trackPeaks_[step.index].left, std::abs(meterSample.left));
                trackPeaks_[step.index].right = std::max(
                    trackPeaks_[step.index].right, std::abs(meterSample.right));
                masterLeft[frame] += contribution.left;
                masterRight[frame] += contribution.right;
            }
        } else if (step.kind == ProcessingStepKind::master) {
            for (std::size_t frame = 0; frame < validFrames; ++frame) {
                StereoSample mixed{masterLeft[frame], masterRight[frame]};
                const auto click = renderMetronomeSample(frame);
                mixed.left += click;
                mixed.right += click;
                applyMasterGain(mixed, masterMix_.next());
                masterPeak_.left =
                    std::max(masterPeak_.left, std::abs(mixed.left));
                masterPeak_.right =
                    std::max(masterPeak_.right, std::abs(mixed.right));
                if (output.channels != nullptr && output.channelCount > 0 &&
                    output.channels[0] != nullptr) {
                    output.channels[0][outputOffset + frame] = mixed.left;
                }
                if (output.channels != nullptr && output.channelCount > 1 &&
                    output.channels[1] != nullptr) {
                    output.channels[1][outputOffset + frame] = mixed.right;
                }
            }
        }
    }
}

RealtimeAudioEngine::ProcessedNodeBlock
RealtimeAudioEngine::processInsertChain(
    PreparedInsertRange range,
    const processors::ProcessorProcessContext& context) noexcept {
    auto& scratch = runtime_->processorScratch[range.scratchIndex];
    ProcessedNodeBlock current{
        scratch.first.left.data(), scratch.first.right.data(),
        static_cast<std::size_t>(range.layout)};
    bool currentIsFirst = true;
    for (std::size_t offset = 0; offset < range.count; ++offset) {
        const auto processorIndex = range.first + offset;
        auto& processor = runtime_->processors[processorIndex];
        auto& outputBuffer = currentIsFirst ? scratch.second : scratch.first;
        const std::array<const float*, 2> inputChannels{current.left,
                                                        current.right};
        const std::array<float*, 2> outputChannels{outputBuffer.left.data(),
                                                   outputBuffer.right.data()};
        const audio::ConstAudioBlockView input{
            inputChannels.data(), current.channelCount, context.frameCount};
        const audio::AudioBlockView output{
            outputChannels.data(), current.channelCount, context.frameCount};
        processors::ProcessStatus status;
        if (processors_[processorIndex].capabilities.supportsOutOfPlace) {
            status = processor.instance->processBlock(context, input, output);
        } else {
            for (std::size_t channel = 0; channel < current.channelCount;
                 ++channel) {
                std::copy_n(inputChannels[channel], context.frameCount,
                            outputChannels[channel]);
            }
            const std::array<const float*, 2> aliasedInputChannels{
                outputChannels[0], outputChannels[1]};
            status = processor.instance->processBlock(
                context,
                {aliasedInputChannels.data(), current.channelCount,
                 context.frameCount},
                output);
        }
        if (status == processors::ProcessStatus::failed) {
            if (context.mode == processors::ProcessingMode::offline) offlineInsertFailed_ = true;
            for (std::size_t channel = 0; channel < current.channelCount;
                 ++channel) {
                std::fill_n(outputChannels[channel], context.frameCount, 0.0F);
            }
        }
        processor.bypassDelay.process(input, output, processor.bypassed);
        current = {outputBuffer.left.data(), outputBuffer.right.data(),
                   current.channelCount};
        currentIsFirst = !currentIsFirst;
    }
    return current;
}

void RealtimeAudioEngine::resetProcessors() noexcept {
    for (const auto& track : tracks_) if (track.instrument) track.instrument->reset();
    if (runtime_ != nullptr) {
        for (auto& processor : runtime_->processors) {
            processor.instance->reset();
            processor.bypassDelay.reset();
        }
    }
    processorDiscontinuity_ = processors::TemporalDiscontinuity::hardDiscontinuity;
}

void RealtimeAudioEngine::distributeSends(PreparedSendRange range,
                                          StereoSample tap,
                                          std::size_t frame) noexcept {
    for (std::size_t offset = 0; offset < range.count; ++offset) {
        const auto sendIndex = range.first + offset;
        const auto& send = sends_[sendIndex];
        const auto sendMix = runtime_->sendMix[send.runtimeIndex].next();
        const bool open = !sendMix.muted && audibility_.sendIsAudible(send.audibilityIndex);
        if (!open && send.outputDelay.frames == 0) continue;
        // A closed send must still advance a delayed branch with zeros.
        auto contribution = open ? StereoSample{tap.left * sendMix.linearGain,
                                                tap.right * sendMix.linearGain}
                                 : StereoSample{};
        runtime_->compensate(send.outputDelay, contribution.left, contribution.right);
        auto& destination = runtime_->buses[send.destinationBufferIndex];
        destination.left[frame] += contribution.left;
        destination.right[frame] += contribution.right;
    }
}

void RealtimeAudioEngine::advanceSmoothers(std::size_t frameCount) noexcept {
    for (std::size_t frame = 0; frame < frameCount; ++frame) {
        for (std::size_t index = 0; index < trackMixCount_; ++index) {
            static_cast<void>(trackMix_[index].nextPolarity());
            static_cast<void>(trackMix_[index].next());
        }
        for (std::size_t index = 0; index < busMixCount_; ++index) {
            static_cast<void>(busMix_[index].next());
        }
        if (runtime_ != nullptr) {
            for (std::size_t index = 0; index < sendMixCount_; ++index) {
                static_cast<void>(runtime_->sendMix[index].next());
            }
        }
        static_cast<void>(masterMix_.next());
        static_cast<void>(metronomeLevelSmoother_.next());
    }
}

void RealtimeAudioEngine::clearOutput(AudioBlockView output) noexcept {
    for (std::size_t channel = 0; channel < output.channelCount; ++channel) {
        if (output.channels != nullptr && output.channels[channel] != nullptr) {
            std::fill_n(output.channels[channel], output.frameCount, 0.0F);
        }
    }
}

bool RealtimeAudioEngine::prepareMonitoringStaging(std::size_t capacity) noexcept {
    if (forcedMonitoringStagingPreparationFailuresForTesting_ != 0) {
        --forcedMonitoringStagingPreparationFailuresForTesting_;
        monitoringInputStaging_ = {};
        monitoringStagingCapacity_ = 0;
        return false;
    }
    if (capacity == monitoringStagingCapacity_) return capacity != 0;
    try {
        std::array<std::vector<float>, 2> prepared;
        prepared[0].resize(capacity);
        prepared[1].resize(capacity);
        monitoringInputStaging_.swap(prepared);
        monitoringStagingCapacity_ = capacity;
        return true;
    } catch (...) {
        monitoringInputStaging_ = {};
        monitoringStagingCapacity_ = 0;
        return false;
    }
}

RealtimeAudioEngine::StagedMonitoringInput
RealtimeAudioEngine::stageMonitoringInput(ConstAudioBlockView input) noexcept {
    StagedMonitoringInput result;
    result.limited = input.channelCount > 2;
    // A block beyond the prepared capacity is explicitly unsupported for
    // Monitoring: no partial mix can accidentally read output-overwritten raw
    // input. Capture has already consumed its independent input path.
    if (input.frameCount > monitoringStagingCapacity_) {
        result.limited = true;
        return result;
    }
    if (input.channels == nullptr || input.channelCount == 0 ||
        input.channels[0] == nullptr) return result;

    result.frameCount = input.frameCount;
    std::copy_n(input.channels[0], result.frameCount,
                monitoringInputStaging_[0].data());
    result.left = monitoringInputStaging_[0].data();
    if (input.channelCount > 1 && input.channels[1] != nullptr) {
        std::copy_n(input.channels[1], result.frameCount,
                    monitoringInputStaging_[1].data());
        result.right = monitoringInputStaging_[1].data();
    }
    return result;
}

std::uint64_t RealtimeAudioEngine::packMonitorGain(
    MonitorGainDb gain, float linear) noexcept {
    return (static_cast<std::uint64_t>(
                std::bit_cast<std::uint32_t>(gain.value)) << 32U) |
        static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(linear));
}

void RealtimeAudioEngine::unpackMonitorGain(std::uint64_t payload,
                                            MonitorGainDb& gain,
                                            float& linear) noexcept {
    gain.value = std::bit_cast<float>(static_cast<std::uint32_t>(payload >> 32U));
    linear = std::bit_cast<float>(static_cast<std::uint32_t>(payload));
}

void RealtimeAudioEngine::consumeMonitorGain(
    timeline::SampleRate deviceSampleRate) noexcept {
    const auto payload = monitorGainMailbox_.load(std::memory_order_acquire);
    if (payload == consumedMonitorGainPayload_) return;

    MonitorGainDb gain;
    float linear{};
    unpackMonitorGain(payload, gain, linear);
    consumedMonitorGainPayload_ = payload;
    // The producer validates before publishing. Retain this guard so a future
    // producer cannot inject an invalid target into the RT state.
    if (!gain.isValid() || !std::isfinite(linear) || linear < 0.0F) return;
    monitorGain_ = gain;
    monitorGainLinear_ = linear;
    if (monitoringEnabled_) {
        monitorGainSmoother_.setTarget(monitorGainLinear_, deviceSampleRate,
                                       inputMonitoringSmoothingSeconds);
    }
}

void RealtimeAudioEngine::mixInputMonitoring(
    StagedMonitoringInput input, AudioBlockView output,
    timeline::SampleRate) noexcept {
    const bool fading = monitorGainSmoother_.isSmoothing();
    const bool active = monitoringEnabled_ || fading;
    if (!active) return;

    const bool hasInput0 = input.left != nullptr;
    const bool hasInput1 = input.right != nullptr;
    const bool hasOutput0 = output.channels != nullptr && output.channelCount > 0 &&
                            output.channels[0] != nullptr;
    const bool hasOutput1 = output.channels != nullptr && output.channelCount > 1 &&
                            output.channels[1] != nullptr;
    const bool limitedLayout = input.limited || output.channelCount > 2;
    const bool canMix = hasInput0 && hasOutput0;
    monitoringRouteSupported_ = canMix && !limitedLayout;
    const auto commonFrames = std::min(input.frameCount, output.frameCount);

    // Always advance the ramp, including an incomplete device block, so a
    // missing input cannot freeze a gain transition. The first two channels are
    // the explicitly supported foundation; extra channels are never mixed.
    for (std::size_t frame = 0; frame < output.frameCount; ++frame) {
        const auto gain = monitorGainSmoother_.next();
        if (!canMix || frame >= commonFrames) continue;

        const auto left = input.left[frame];
        if (!hasInput1) {
            output.channels[0][frame] += left * gain;
            if (hasOutput1) output.channels[1][frame] += left * gain;
            continue;
        }

        const auto right = input.right[frame];
        if (hasOutput1) {
            output.channels[0][frame] += left * gain;
            output.channels[1][frame] += right * gain;
        } else {
            output.channels[0][frame] += 0.5F * (left + right) * gain;
        }
    }
}

void RealtimeAudioEngine::clearMetronomeVoices() noexcept {
    for (auto& voice : metronomeVoices_) voice = {};
    metronomeEventCount_ = 0;
}

void RealtimeAudioEngine::clearMetronomePendingScheduling() noexcept {
    pendingMetronomeEvent_ = false;
    pendingMetronomeAccent_ = false;
    pendingMetronomeWrap_ = false;
}

void RealtimeAudioEngine::clearMetronomeRuntime() noexcept {
    clearMetronomeVoices();
    clearMetronomePendingScheduling();
}

void RealtimeAudioEngine::prepareMetronomeEvents(
    const DspFramePosition* positions, std::size_t frameCount) noexcept {
    metronomeEventCount_ = 0;
    if (!metronomeEnabled_ || temporalContext_ == nullptr || frameCount == 0) return;
    const auto appendEvent = [this](std::size_t frame, bool accent) noexcept {
        if (metronomeEventCount_ && metronomeEvents_[metronomeEventCount_ - 1].frame == frame) {
            metronomeEvents_[metronomeEventCount_ - 1].accent |= accent;
            return;
        }
        if (metronomeEventCount_ < metronomeEvents_.size())
            metronomeEvents_[metronomeEventCount_++] = {frame, accent};
    };
    if (pendingMetronomeEvent_) {
        appendEvent(0, pendingMetronomeAccent_);
        pendingMetronomeEvent_ = pendingMetronomeAccent_ = false;
    }
    auto start = positions[0].exactPosition();
    // The device sample after a wrap can lie strictly beyond loopStart. Keep
    // the crossed interval explicitly, including its first event, rather than
    // inferring it from the post-wrap locator. Placement below maps any crossed
    // beat to frame zero and coalesces equal-frame events exactly once.
    if (pendingMetronomeWrap_ && loopEnabled_ && temporalContext_->loop)
        start = exact::boundaryPosition(temporalContext_->loop->clockBounds.exactStart);
    pendingMetronomeWrap_ = false;
    if (exact::floorPosition(start).frame > musical::maximumCoordinate) return;
    exact::ProjectPhase next{clock_.exactFormat(), positions[frameCount - 1].exactPosition()};
    next.advance(std::nullopt);
    auto exclusive = next.position();
    const auto* loop = loopEnabled_ && temporalContext_->loop ? &*temporalContext_->loop : nullptr;
    if (loop && exact::compareBoundary(exclusive, loop->clockBounds.exactEnd) > 0)
        exclusive = exact::boundaryPosition(loop->clockBounds.exactEnd);
    if (!clock_.isPlaying() && !loop) {
        const exact::Position end{clock_.duration().value, {}};
        if (exact::comparePositions(exclusive, end) > 0) exclusive = end;
    }
    const auto firstFloor = exact::floorPosition(start).frame;
    const auto lastFloor = exact::floorPosition(exclusive).frame;
    // Prepared segment count <= 8191. With certified device rate >= 1 Hz,
    // tempo <= 400 and denominator <= 64, <= 108 beats/second plus the bounded
    // signature anchors can fall in a subblock. No search over project duration.
    for (const auto& segment : temporalContext_->beats) {
        // A loop endpoint at the same document tick overrides the segment's
        // prepared anchor below. Its conservative range must include that
        // endpoint too; the ordinary segment-only range cannot cull it.
        if (!loop && (segment.lastFrame <= firstFloor || segment.firstFrame > lastFloor)) continue;
        const auto beatCount = static_cast<std::uint64_t>(
            (segment.endTick - 1 - segment.firstTick) / segment.ticksPerBeat + 1);
        const auto beatPosition = [&](std::uint64_t index) noexcept {
            const auto tick = segment.firstTick + static_cast<std::int64_t>(index) * segment.ticksPerBeat;
            // Identical document ticks share their prepared loop boundary.
            if (loop && tick == loop->musical.start.value) return exact::boundaryPosition(loop->clockBounds.exactStart);
            if (loop && tick == loop->musical.end.value) return exact::boundaryPosition(loop->clockBounds.exactEnd);
            return segment.positionAt(tick);
        };
        std::uint64_t low = 0, high = beatCount;
        while (low < high) {
            const auto middle = low + (high - low) / 2;
            if (exact::comparePositions(beatPosition(middle), start) < 0) low = middle + 1;
            else high = middle;
        }
        for (auto index = low; index < beatCount; ++index) {
            const auto beat = beatPosition(index);
            if (exact::comparePositions(beat, exclusive) >= 0 ||
                exact::floorPosition(beat).frame > musical::maximumCoordinate) break;
            std::size_t begin = 0, end = frameCount;
            while (begin < end) {
                const auto middle = begin + (end - begin) / 2;
                if (exact::comparePositions(positions[middle].exactPosition(), beat) < 0) begin = middle + 1;
                else end = middle;
            }
            const auto tick = segment.firstTick + static_cast<std::int64_t>(index) * segment.ticksPerBeat;
            const bool accent = (tick - segment.signatureTick) % segment.ticksPerBar == 0;
            if (begin == frameCount) {
                pendingMetronomeEvent_ = true;
                pendingMetronomeAccent_ |= accent;
            } else appendEvent(begin, accent);
        }
    }
}

float RealtimeAudioEngine::renderMetronomeSample(std::size_t frame) noexcept {
    if (temporalContext_ == nullptr) {
        static_cast<void>(metronomeLevelSmoother_.next());
        return 0.0F;
    }
    for (std::size_t index = 0; index < metronomeEventCount_; ++index) {
        if (metronomeEvents_[index].frame != frame) continue;
        auto* selected = &metronomeVoices_[0];
        for (auto& voice : metronomeVoices_) {
            if (!voice.active) { selected = &voice; break; }
            if (voice.frame > selected->frame) selected = &voice;
        }
        *selected = {true, metronomeEvents_[index].accent, 0};
    }
    float sample{};
    for (auto& voice : metronomeVoices_) {
        if (!voice.active) continue;
        const auto& table = voice.accent ? temporalContext_->clicks.accent
                                         : temporalContext_->clicks.normal;
        sample += table[voice.frame++];
        if (voice.frame >= temporalContext_->clicks.frameCount) voice.active = false;
    }
    return sample * metronomeLevelSmoother_.next();
}

AudioControlRequestResult RealtimeAudioEngine::enqueue(
    CommandType type, timeline::ProjectFramePosition target, float value,
    RecordingRequest recording) noexcept {
    if (pendingCommandCount_ == pendingCommandCapacity) {
        return {false, 0, AudioControlRejection::queueFull,
                transport::PlaybackState::stopped, {}, false};
    }
    const auto claim = lifecycleGate_.tryClaim();
    if (!claim.active) {
        return {false, 0, AudioControlRejection::unavailable,
                transport::PlaybackState::stopped, {}, false};
    }

    // Admission was computed from this confirmed generation plus pure replay.
    // A close/reopen before claim must not accept old-context semantics. A close
    // after this check still invalidates the same token at tryAccept().
    if (claim.generation != projectionBase_.commandGeneration) {
        lifecycleGate_.reject(claim);
        return {false, 0, AudioControlRejection::unavailable,
                transport::PlaybackState::stopped, {}, false};
    }

    const auto write = commandWriteIndex_.load(std::memory_order_relaxed);
    const auto nextWrite = (write + 1) % commandCapacity;
    if (nextWrite == commandReadIndex_.load(std::memory_order_acquire)) {
        lifecycleGate_.reject(claim);
        return {false, 0, AudioControlRejection::queueFull,
                transport::PlaybackState::stopped, {}, false};
    }

    const auto sequence = lifecycleGate_.reserveSequence(claim);
    if (sequence == 0) {
        lifecycleGate_.reject(claim);
        return {false, 0, AudioControlRejection::unavailable,
                transport::PlaybackState::stopped, {}, false};
    }
    commands_[write] = {type, sequence, claim.generation, target, value, recording};

    if (!lifecycleGate_.tryAccept(claim)) {
        return {false, 0, AudioControlRejection::unavailable,
                transport::PlaybackState::stopped, {}, false};
    }
    // The command becomes visible to RT only after its acceptance point.
    commandWriteIndex_.store(nextWrite, std::memory_order_release);
    // Space was secured before acceptance. Only this producer touches the log.
    pendingCommands_[pendingCommandCount_++] = commands_[write];
    return {true, sequence, AudioControlRejection::none,
            transport::PlaybackState::stopped, {}, false};
}

void RealtimeAudioEngine::consumeCommands() noexcept {
    auto read = commandReadIndex_.load(std::memory_order_relaxed);
    const auto write = commandWriteIndex_.load(std::memory_order_acquire);
    const auto generation = lifecycleGate_.generation();
    while (read != write) {
        const auto queued = commands_[read];
        read = (read + 1) % commandCapacity;
        if (queued.generation == generation) {
            if (queued.type == CommandType::stop) {
                if (capture_.isCapturing()) capture_.stop();
                clock_.stop();
                const auto loop = loopEnabled_ && temporalContext_ != nullptr &&
                                          temporalContext_->loop
                    ? std::optional<RealtimeProjectClock::LoopBounds>{temporalContext_->loop->clockBounds}
                    : std::nullopt;
                clock_.setPlaybackPolicy(loop, metronomeEnabled_ && !loop);
                resetProcessors();
                clearMetronomeRuntime();
            } else if (queued.type == CommandType::pause) {
                clock_.pause();
                for (const auto& track : tracks_) if (track.instrument) track.instrument->reset();
                // Pause cancels already-started click tails, but deliberately
                // preserves an unrendered musical boundary obligation. Stop
                // and Seek clear both voices and pending state.
                clearMetronomeVoices();
            } else if (queued.type == CommandType::seek) {
                if (clock_.seek(queued.target)) {
                    for (const auto& track : tracks_) if (track.instrument) track.instrument->reset();
                    processorDiscontinuity_ =
                        processors::TemporalDiscontinuity::seek;
                    clearMetronomeRuntime();
                }
            } else if (queued.type == CommandType::play) {
                static_cast<void>(clock_.play());
            } else if (queued.type == CommandType::beginRecord) {
                // begin() succeeds only for the session prepared right now. A
                // rejected command (stale, cancelled, failed, cleaned up, or
                // for another session) changes neither the capture nor the
                // transport; the control side observes it through the
                // transport snapshot and the capture phase.
                if (capture_.begin(queued.recording, clock_.publicPosition(),
                                   processingFormat_.sampleRate)) {
                    static_cast<void>(clock_.record());
                }
            } else if (queued.type == CommandType::cancelRecord) {
                // The capture cancel names its session, so a stale cancel
                // cannot terminalize a later take. The transport stop is
                // unconditional, as before: the projection already replayed
                // this command as a stop, and in FIFO order a later take can
                // at most be prepared here (its beginRecord was enqueued after
                // this command).
                static_cast<void>(capture_.failSession(queued.recording.session,
                                                       RecordingFailure::cancelled));
                clock_.stop();
                clock_.setPlaybackPolicy(std::nullopt, metronomeEnabled_);
                resetProcessors();
                clearMetronomeRuntime();
            } else if (queued.type == CommandType::setLoopEnabled) {
                loopEnabled_ = queued.value != 0.0F;
                const auto loop = loopEnabled_ && temporalContext_ != nullptr &&
                                          temporalContext_->loop
                    ? std::optional<RealtimeProjectClock::LoopBounds>{temporalContext_->loop->clockBounds}
                    : std::nullopt;
                clock_.setPlaybackPolicy(loop, metronomeEnabled_ && !loop);
            } else if (queued.type == CommandType::setMetronomeEnabled) {
                const auto wasUnbounded = clock_.isRunUntilStop();
                metronomeEnabled_ = queued.value != 0.0F;
                if (!metronomeEnabled_) {
                    // While running, let an already-started 4 ms click finish
                    // its prepared envelope. Only future beats are cancelled:
                    // cutting the voice here would create a discontinuity.
                    if (clock_.isPlaying()) clearMetronomePendingScheduling();
                    else clearMetronomeRuntime();
                }
                const auto loop = loopEnabled_ && temporalContext_ != nullptr &&
                                          temporalContext_->loop
                    ? std::optional<RealtimeProjectClock::LoopBounds>{temporalContext_->loop->clockBounds}
                    : std::nullopt;
                const auto preserveUnboundedPlayback =
                    clock_.isPlaying() && !loop && wasUnbounded;
                clock_.setPlaybackPolicy(loop,
                    !loop && (metronomeEnabled_ || preserveUnboundedPlayback));
            } else if (queued.type == CommandType::setMetronomeLevel) {
                metronomeLevel_ = {queued.value};
                metronomeLevelSmoother_.setTarget(
                    prepareMetronomeLevel(metronomeLevel_),
                    temporalContext_ ? temporalContext_->clicks.deviceSampleRate
                                     : projectSampleRate_,
                    metronomeSmoothingSeconds);
            } else if (queued.type == CommandType::setInputMonitoringEnabled) {
                monitoringEnabled_ = queued.value != 0.0F && !monitoringLifecycleBlocked_;
                if (queued.value != 0.0F && monitoringEnabled_)
                    monitoringLifecycleForcedOff_ = false;
                monitorGainSmoother_.setTarget(
                    monitoringEnabled_ ? monitorGainLinear_ : 0.0F,
                    processingFormat_.sampleRate, inputMonitoringSmoothingSeconds);
            }
        }
        resolveCommandsThrough(queued.sequence);
    }
    commandReadIndex_.store(read, std::memory_order_release);
}

void RealtimeAudioEngine::refreshTransportProjection() noexcept {
    const auto snapshot = transportExchange_.snapshot();
    projectionBase_ = snapshot;
    projectedTransport_.synchronise(snapshot.playback, snapshot.position,
                                    snapshot.duration);
    projectedBoundaries_ = {snapshot.beforeContentEnd, snapshot.beforeLoopEnd};
    projectedLoopEnabled_ = snapshot.loopEnabled;
    projectedTransportSequence_ = snapshot.lastProcessedCommandSequence;
    std::size_t retained{};
    for (std::size_t index = 0; index < pendingCommandCount_; ++index) {
        const auto command = pendingCommands_[index];
        if (command.sequence <= snapshot.lastProcessedCommandSequence) continue;
        // A newer coherent generation cancels older history even if the late
        // reservation was not observed in the closure's watermark.
        if (command.generation < snapshot.commandGeneration) continue;
        pendingCommands_[retained++] = command;
        if (command.type == CommandType::setLoopEnabled) {
            projectedLoopEnabled_ = command.value != 0.0F;
        } else if (command.type == CommandType::setMetronomeEnabled) {
            projectionBase_.metronomeEnabled = command.value != 0.0F;
        } else if (command.type == CommandType::setMetronomeLevel) {
            projectionBase_.metronomeLevelDb = command.value;
        } else if (command.type == CommandType::beginRecord) {
            projectedTransport_.playback = transport::PlaybackState::playing;
            projectedTransportSequence_ = command.sequence;
        } else if (command.type == CommandType::cancelRecord) {
            const auto reduction = transport::reduceTransport(projectedTransport_,
                {transport::TransportActionKind::stop, {}}, transportReductionPolicy());
            commitTransportProjection(reduction, command.sequence);
        } else if (command.type == CommandType::play || command.type == CommandType::pause ||
                   command.type == CommandType::stop || command.type == CommandType::seek) {
            const auto action = command.type == CommandType::play ? transport::TransportActionKind::play :
                command.type == CommandType::pause ? transport::TransportActionKind::pause :
                command.type == CommandType::stop ? transport::TransportActionKind::stop :
                                                   transport::TransportActionKind::seek;
            const auto policy = transportReductionPolicy();
            const auto reduction = transport::reduceTransport(projectedTransport_,
                {action, command.target}, policy);
            commitTransportProjection(reduction, command.sequence);
        }
        projectedTransportSequence_ = command.sequence;
    }
    pendingCommandCount_ = retained;
}

transport::TransportReductionPolicy
RealtimeAudioEngine::transportReductionPolicy() const noexcept {
    transport::TransportReductionPolicy result;
    result.boundaries = projectedBoundaries_;
    if (projectedLoopEnabled_ &&
        temporalContext_ != nullptr && temporalContext_->loop) {
        result.loop = transport::TransportReductionPolicy::Loop{
            temporalContext_->loop->clockBounds};
    }
    return result;
}

void RealtimeAudioEngine::commitTransportProjection(
    const transport::TransportReduction& reduction,
    AudioCommandSequence sequence) noexcept {
    auto boundaryPolicy = transportReductionPolicy();
    // Preserve the prepared loop relation while disabled, so a later pending
    // enable never has to infer the residue from the public integer.
    if (temporalContext_ && temporalContext_->loop)
        boundaryPolicy.loop = transport::TransportReductionPolicy::Loop{
            temporalContext_->loop->clockBounds};
    projectedBoundaries_ = transport::boundariesAfterReduction(
        reduction, projectedBoundaries_, boundaryPolicy);
    projectedTransport_ = reduction.state;
    projectedTransportSequence_ = sequence;
}

void RealtimeAudioEngine::publishTransport() noexcept {
    RealtimeTransportSnapshot state{
        clock_.isPlaying(), clock_.publicPosition(), clock_.duration(),
        lastResolvedCommandSequence_.load(std::memory_order_acquire),
        clock_.playback(), loopEnabled_, metronomeEnabled_, metronomeLevel_.value,
        temporalContext_ ? temporalContext_->revision : 0, lifecycleGate_.generation(),
        clock_.boundaryFacts().beforeContentEnd,
        temporalContext_ && temporalContext_->loop &&
            clock_.isBefore(temporalContext_->loop->clockBounds.exactEnd)};
    state.monitoringEnabled = monitoringEnabled_;
    state.monitorGainDb = monitorGain_.value;
    state.monitoringRouteSupported = monitoringRouteSupported_;
    state.monitoringLifecycleForcedOff = monitoringLifecycleForcedOff_;
    transportExchange_.publish(state);
}

void RealtimeAudioEngine::resolveCommandsThrough(
    AudioCommandSequence sequence) noexcept {
    auto resolved = lastResolvedCommandSequence_.load(std::memory_order_relaxed);
    while (resolved < sequence &&
           !lastResolvedCommandSequence_.compare_exchange_weak(
               resolved, sequence, std::memory_order_release,
               std::memory_order_relaxed)) {
    }
}

bool RealtimeAudioEngine::hasPreparedAudio() const noexcept {
    return std::any_of(controlTracks_.begin(), controlTracks_.end(),
                       [this](const auto& track) {
                           return track.instrument || track.source.isAvailable() ||
                                  (controlPlan_ != nullptr && track.clips.count != 0);
                       });
}

} // namespace vitadaw::audio
