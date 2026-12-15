#pragma once

#include "vitadaw/audio/AudibilityState.h"
#include "vitadaw/audio/MixerSmoother.h"
#include "vitadaw/audio/PreparedProject.h"
#include "vitadaw/audio/DspFramePosition.h"
#include "vitadaw/processors/IAudioProcessor.h"
#include "vitadaw/routing/RoutingState.h"

#include <array>
#include <cstddef>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace vitadaw::midi { struct Schedule; class Instrument; }

namespace vitadaw::audio {

inline constexpr std::size_t maximumPreparedTracks = 256;
inline constexpr std::size_t maximumPreparedSources = 2048;
inline constexpr std::size_t maximumPreparedClips = 32768;
inline constexpr std::size_t maximumPreparedClipsPerTrack = 4096;
inline constexpr std::size_t maximumPreparedBuses = 128;
inline constexpr std::size_t maximumPreparedSends = 1024;
inline constexpr std::size_t maximumPreparedSendsPerTrack = 64;
inline constexpr std::size_t maximumPreparedSendsPerBus = 64;
inline constexpr std::size_t maximumPreparedProcessors = 512;
inline constexpr std::size_t maximumPreparedProcessorsPerChain = 16;
inline constexpr std::size_t defaultProcessingBlockCapacity = 512;
inline constexpr std::size_t defaultProcessingMemoryBudgetBytes =
    32U * 1024U * 1024U;
inline constexpr std::size_t masterDestinationIndex =
    std::numeric_limits<std::size_t>::max();
static_assert(maximumPreparedTracks == audibilityTrackCapacity);
static_assert(maximumPreparedBuses == audibilityBusCapacity);
static_assert(maximumPreparedSends == audibilitySendCapacity);

struct ProcessingPlanTrackSpecification {
    tracks::TrackId id;
    mixer::PreparedTrackMixState mix;
    routing::OutputDestination destination;
    processors::InsertChain inserts;
    media::AudioChannelLayout layout{media::AudioChannelLayout::mono};
    std::vector<clips::AudioClip> clips;
    std::optional<mixer::TrackAutomation> automation{};
    // Processing frames actually incurred before inserts, e.g. an instrument.
    processors::ProcessingFrameCount sourceLatency{};
    std::shared_ptr<const midi::Schedule> midiSchedule{};
};

struct ProcessingPlanSourceSpecification {
    media::SourceId id;
    timeline::SourceFrameCount frameCount;
    timeline::SampleRate sampleRate;
    media::AudioChannelLayout layout{media::AudioChannelLayout::mono};
};

struct ProcessingPlanBusSpecification {
    routing::BusId id;
    mixer::PreparedBusMixState mix;
    routing::OutputDestination destination{routing::OutputDestination::master()};
    processors::InsertChain inserts;
};

struct ProcessingPlanSendSpecification {
    routing::SendId id;
    routing::SendSource source;
    routing::BusId destination;
    routing::SendTapPoint tapPoint{routing::SendTapPoint::postFaderPostPan};
    mixer::PreparedSendMixState mix;
};

struct ProcessingPlanSpecification {
    timeline::SampleRate projectSampleRate;
    std::vector<ProcessingPlanTrackSpecification> tracks;
    std::vector<ProcessingPlanSourceSpecification> sources;
    std::vector<ProcessingPlanBusSpecification> buses;
    std::vector<ProcessingPlanSendSpecification> sends;
    mixer::PreparedMasterMixState masterMix;
    processors::InsertChain masterInserts;
    timeline::SampleRate processingSampleRate;
    processors::ProcessingMode processingMode{processors::ProcessingMode::realtime};
};

struct PreparedSendRange {
    std::size_t first{};
    std::size_t count{};

    bool operator==(const PreparedSendRange&) const = default;
};

struct PreparedInsertRange {
    std::size_t first{};
    std::size_t count{};
    std::size_t scratchIndex{};
    processors::ChannelLayout layout{processors::ChannelLayout::stereo};
    processors::ProcessingFrameCount latency;
};

struct PreparedLatencyRange {
    processors::ProcessingFrameCount minimum;
    processors::ProcessingFrameCount maximum;

    bool operator==(const PreparedLatencyRange&) const = default;
};

enum class RouteLatencyCompensation : std::uint8_t { disabled, enabled };

// Only nonzero differences consume runtime delay storage.
struct PreparedRouteDelay {
    std::size_t frames{};
    std::size_t runtimeIndex{};
};

struct PreparedTrackRoute {
    PreparedTrackView source;
    mixer::PreparedTrackAutomation automation{};
    tracks::TrackId id;
    media::AudioChannelLayout layout{media::AudioChannelLayout::mono};
    PreparedClipRange clips;
    std::size_t destinationBusIndex{masterDestinationIndex};
    PreparedSendRange preFaderSends;
    PreparedSendRange postFaderSends;
    PreparedInsertRange inserts;
    PreparedLatencyRange preFaderTapLatency;
    PreparedLatencyRange postFaderTapLatency;
    PreparedLatencyRange mainOutputLatency;
    PreparedRouteDelay outputDelay{};
    processors::ProcessingFrameCount sourceLatency{};
    std::shared_ptr<midi::Instrument> instrument{};
};

enum class PreparedSendSourceKind : std::uint8_t { track, bus };

struct PreparedSendDescriptor {
    routing::SendId id;
    PreparedSendSourceKind sourceKind{PreparedSendSourceKind::track};
    std::size_t sourceIndex{};
    std::size_t destinationBusIndex{masterDestinationIndex};
    std::size_t destinationBufferIndex{masterDestinationIndex};
    routing::SendTapPoint tapPoint{routing::SendTapPoint::postFaderPostPan};
    std::size_t runtimeIndex{};
    std::size_t audibilityIndex{};
    mixer::PreparedSendMixState mix;
    PreparedLatencyRange sourceTapLatency;
    PreparedRouteDelay outputDelay{};
};

struct PreparedSendIndex {
    routing::SendId id;
    std::size_t denseIndex{};
};

struct PreparedBusNode {
    routing::BusId id;
    std::size_t bufferIndex{};
    mixer::PreparedBusMixState mix;
    std::size_t destinationBusIndex{masterDestinationIndex};
    PreparedSendRange preFaderSends;
    PreparedSendRange postFaderSends;
    PreparedInsertRange inserts;
    PreparedLatencyRange inputLatency;
    PreparedLatencyRange preFaderTapLatency;
    PreparedLatencyRange postFaderTapLatency;
    PreparedLatencyRange mainOutputLatency;
    PreparedRouteDelay outputDelay{};
};

struct PreparedProcessorDescriptor {
    processors::ProcessorInstanceId id;
    std::size_t runtimeIndex{};
    std::size_t chainIndex{};
    processors::ProcessingFormat format;
    processors::ProcessingFrameCount latency;
    processors::TailInfo tail;
    processors::ProcessorCapabilities capabilities;
    bool initiallyBypassed{};
};

struct PreparedProcessorIndex {
    processors::ProcessorInstanceId id;
    std::size_t denseIndex{};
};

enum class ProcessingStepKind : std::uint8_t { track, bus, master };

struct ProcessingStep {
    ProcessingStepKind kind{ProcessingStepKind::master};
    std::size_t index{};
};

struct PreparedProcessingPlan {
    exact::ClockFormat exactClock;
    timeline::SampleRate projectSampleRate;
    timeline::ProjectFrameCount duration;
    std::vector<PreparedTrackRoute> tracks;
    std::vector<PreparedSourceView> sources;
    std::vector<PreparedClipView> clips;
    std::vector<std::int64_t> clipPrefixMaximumEnd;
    std::vector<PreparedBusNode> buses;
    std::vector<PreparedSendDescriptor> sends;
    std::vector<PreparedSendIndex> sendIndexById;
    std::vector<PreparedProcessorDescriptor> processors;
    std::vector<PreparedProcessorIndex> processorIndexById;
    std::vector<ProcessingStep> order;
    std::size_t blockCapacity{};
    std::size_t runtimeMemoryBytes{};
    processors::ProcessingFormat stereoProcessingFormat;
    mixer::PreparedMasterMixState masterMix;
    PreparedInsertRange masterInserts;
    PreparedLatencyRange masterInputLatency;
    PreparedLatencyRange masterOutputLatency;
    PreparedAudibilityState audibility;
    RouteLatencyCompensation compensation{RouteLatencyCompensation::disabled};
};

[[nodiscard]] inline bool processingPlanSupportsClock(
    const PreparedProcessingPlan& plan, exact::ClockFormat clock) noexcept {
    if (!clock.valid) return false;
    for (const auto& clip : plan.clips)
        if (!exact::sourceMappingSupportsPhaseDenominator(
                clip.exactSource, clock.denominator)) return false;
    for (const auto& track : plan.tracks)
        if (track.source.isAvailable() &&
            !exact::sourceMappingSupportsPhaseDenominator(
                track.source.exactSource, clock.denominator)) return false;
    return true;
}

struct StereoWorkBuffer {
    std::vector<float> left;
    std::vector<float> right;

    explicit StereoWorkBuffer(std::size_t capacity);
};

struct ProcessorNodeScratch {
    StereoWorkBuffer first;
    StereoWorkBuffer second;

    explicit ProcessorNodeScratch(std::size_t capacity);
};

class BypassDelayLine {
public:
    BypassDelayLine() = default;
    BypassDelayLine(processors::ProcessingFrameCount latency,
                    std::size_t channelCount);

    void reset() noexcept;
    void process(audio::ConstAudioBlockView input,
                 audio::AudioBlockView output, bool writeOutput) noexcept;
    [[nodiscard]] std::size_t memoryBytes() const noexcept;

private:
    std::array<std::vector<float>, 2> samples_;
    std::size_t latency_{};
    std::size_t channelCount_{};
    std::size_t writePosition_{};
};

struct ProcessorRuntime {
    std::unique_ptr<processors::IAudioProcessor> instance;
    BypassDelayLine bypassDelay;
    bool bypassed{};
};

// Stereo contributions are delayed after the tap and its gain. Reset only
// invalidates history, so a seek has bounded cost independent of delay length.
class RouteDelayLine {
public:
    explicit RouteDelayLine(std::size_t frames) : samples_(frames) {}

    void reset() noexcept { cursor_ = filled_ = 0; }
    void process(float& left, float& right) noexcept {
        auto& sample = samples_[cursor_];
        const float inputL = left;
        const float inputR = right;
        if (filled_ == samples_.size()) {
            left = sample[0];
            right = sample[1];
        } else {
            left = right = 0.0F;
            ++filled_;
        }
        sample = {inputL, inputR};
        if (++cursor_ == samples_.size()) cursor_ = 0;
    }

private:
    std::vector<std::array<float, 2>> samples_;
    std::size_t cursor_{};
    std::size_t filled_{};
};

struct ProcessingPlanRuntime {
    std::vector<StereoWorkBuffer> buses;
    std::vector<SendMixSmoother> sendMix;
    StereoWorkBuffer master;
    std::vector<DspFramePosition> projectPositions;
    std::vector<ProcessorNodeScratch> processorScratch;
    std::vector<ProcessorRuntime> processors;
    std::vector<RouteDelayLine> routeDelays;
    std::uint64_t seekPreroll{};

    void adoptRouteDelays(const PreparedProcessingPlan& next,
                          const PreparedProcessingPlan& previous,
                          ProcessingPlanRuntime& previousRuntime) noexcept;

    void compensate(PreparedRouteDelay delay, float& left, float& right) noexcept {
        if (delay.frames != 0) routeDelays[delay.runtimeIndex].process(left, right);
    }

    ProcessingPlanRuntime(std::size_t busCount, std::size_t sendCount,
                          std::size_t nodeCount, std::size_t capacity);
};

struct PreparedProcessingBundle {
    PreparedProcessingPlan plan;
    ProcessingPlanRuntime runtime;

    PreparedProcessingBundle(PreparedProcessingPlan preparedPlan,
                             ProcessingPlanRuntime preparedRuntime);
};

struct ProcessingPlanPreparationResult {
    std::unique_ptr<PreparedProcessingBundle> prepared;
    std::string errorMessage;

    [[nodiscard]] bool success() const noexcept { return prepared != nullptr; }
};

// The original PreparedTrackView API remains an uncompensated control by
// default. Applications and offline export use the source-catalog API below.
[[nodiscard]] ProcessingPlanPreparationResult prepareProcessingPlan(
    const ProcessingPlanSpecification& specification,
    std::span<const PreparedTrackView> sources,
    std::size_t blockCapacity = defaultProcessingBlockCapacity,
    std::size_t memoryBudgetBytes = defaultProcessingMemoryBudgetBytes,
    const processors::IAudioProcessorFactory* processorFactory = nullptr,
    RouteLatencyCompensation compensation = RouteLatencyCompensation::disabled)
    noexcept;

[[nodiscard]] ProcessingPlanPreparationResult prepareProcessingPlanFromSources(
    const ProcessingPlanSpecification& specification,
    std::span<const PreparedSourceView> sources,
    std::size_t blockCapacity = defaultProcessingBlockCapacity,
    std::size_t memoryBudgetBytes = defaultProcessingMemoryBudgetBytes,
    const processors::IAudioProcessorFactory* processorFactory = nullptr,
    RouteLatencyCompensation compensation = RouteLatencyCompensation::enabled)
    noexcept;

} // namespace vitadaw::audio
