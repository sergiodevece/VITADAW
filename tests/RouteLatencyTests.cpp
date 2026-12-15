#include "vitadaw/audio/OfflineRenderer.h"
#include "vitadaw/audio/RealtimeAudioEngine.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <new>
#include <string_view>
#include <vector>

namespace {

using namespace vitadaw;

// This test exercises the engine synchronously on the calling thread.
thread_local bool watchHeap{};
thread_local std::size_t heapChanges{};

void check(bool condition, std::string_view message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

using Stereo = std::array<std::vector<float>, 2>;
constexpr timeline::SampleRate rate{48000};
constexpr std::size_t sampleCount = 800;
constexpr std::size_t impulse = 61;
constexpr float left = 0.25F;
constexpr float right = -0.125F;

struct Fixture {
    std::array<float, sampleCount> l{}, r{};
    std::array<audio::PreparedSourceView, 1> sources{{
        {{1}, {{l.data(), r.data()}}, 2, {sampleCount}, rate,
         media::AudioChannelLayout::stereo}}};
    audio::ProcessingPlanSpecification spec;

    Fixture() {
        l[impulse] = left;
        r[impulse] = right;
        spec.projectSampleRate = rate;
        spec.sources.push_back({{1}, {sampleCount}, rate,
                                media::AudioChannelLayout::stereo});
        spec.tracks.push_back({{10}, {}, {}, {}, media::AudioChannelLayout::stereo,
                               {{{1}, {1}, {0}, {sampleCount}, {0}}}});
    }
};

struct Playback {
    audio::RealtimeAudioEngine engine;

    explicit Playback(audio::PreparedProcessingBundle& bundle,
                      const audio::PreparedTemporalContext* loop = nullptr) {
        engine.configure(bundle.plan, bundle.runtime);
        if (loop) check(engine.configureTemporalContext(loop), "configure loop");
        engine.deviceInitialising();
        engine.deviceConsumerStarted();
        if (loop) check(engine.trySetLoopEnabled(true).accepted, "enable loop");
        check(engine.tryRequestPlay().accepted, "play accepted");
    }

    Stereo render(std::size_t count) {
        Stereo pcm{std::vector<float>(count), std::vector<float>(count)};
        const std::array channels{pcm[0].data(), pcm[1].data()};
        watchHeap = true;
        engine.processBlock({channels.data(), channels.size(), count}, rate);
        watchHeap = false;
        check(heapChanges == 0, "callback neither allocates nor frees");
        return pcm;
    }
};

constexpr std::size_t delay = 137;

// Deliberately independent of the engine's bypass and compensation lines.
class Delay final : public processors::IAudioProcessor {
    std::vector<std::array<float, 2>> history;
    std::size_t head{};
    float sign;
    bool fail;

public:
    Delay(std::size_t samples, float polarity, bool failProcessing)
        : history(samples), sign(polarity), fail(failProcessing) {}
    bool prepare(const processors::ProcessingFormat& format) override {
        return format.channelCount() == 2 && !history.empty();
    }
    void reset() noexcept override {
        head = 0;
        std::fill(history.begin(), history.end(), std::array<float, 2>{});
    }
    void applyParameter(processors::PreparedParameterEvent) noexcept override {}
    processors::ProcessStatus processBlock(
        const processors::ProcessorProcessContext& context,
        audio::ConstAudioBlockView input, audio::AudioBlockView output) noexcept override {
        if (fail) return processors::ProcessStatus::failed;
        for (std::size_t n = 0; n < context.frameCount; ++n) {
            for (std::size_t c = 0; c < 2; ++c) {
                output.channels[c][n] = sign * history[head][c];
                history[head][c] = input.channels[c][n];
            }
            head = (head + 1) % history.size();
        }
        return processors::ProcessStatus::processed;
    }
    processors::ProcessingFrameCount latency() const noexcept override { return {history.size()}; }
    processors::TailInfo tail() const noexcept override { return {}; }
    processors::ProcessorCapabilities capabilities() const noexcept override { return {}; }
    std::size_t runtimeMemoryBytes() const noexcept override {
        return history.size() * sizeof(history.front());
    }
};

struct Factory final : processors::IAudioProcessorFactory {
    std::unique_ptr<processors::IAudioProcessor> create(
        const processors::ProcessorState& state) const override {
        return std::make_unique<Delay>(
            static_cast<std::size_t>(state.parameters[0].value), state.parameters[1].value,
            state.type.identifier == "test.fail");
    }
};
const Factory factory;

processors::ProcessorState processor(std::uint64_t id, std::size_t samples,
                                     float sign = 1.0F, bool bypass = false) {
    return {{id}, {"test.delay"}, {{{1}, static_cast<float>(samples)}, {{2}, sign}}, {}, bypass};
}

void parallel(Fixture& f, float sign, bool bypass) {
    f.spec.buses = {{{20}, {}, {}, {{processor(1, delay, sign, bypass)}}}};
    f.spec.sends = {{{40}, tracks::TrackId{10}, {20},
                     routing::SendTapPoint::postFaderPostPan, {}}};
}

void testParallel() {
    Fixture control;
    parallel(control, 1, false);
    auto raw = audio::prepareProcessingPlanFromSources(
        control.spec, control.sources, 64, audio::defaultProcessingMemoryBudgetBytes,
        &factory, audio::RouteLatencyCompensation::disabled);
    check(raw.success(), raw.errorMessage);
    const auto split = Playback{*raw.prepared}.render(513);
    for (std::size_t n = 0; n < 513; ++n) {
        const auto scale = (n == impulse || n == impulse + delay) ? 1 : 0;
        check(split[0][n] == scale * left && split[1][n] == scale * right,
              "uncompensated control has two independent arrivals");
    }
    for (auto sign : {1.F, -1.F}) {
        for (auto bypass : {false, true}) {
            Fixture f;
            parallel(f, sign, bypass);
            auto built = audio::prepareProcessingPlanFromSources(
                f.spec, f.sources, 64, audio::defaultProcessingMemoryBudgetBytes, &factory);
            check(built.success(), built.errorMessage);
            const auto pcm = Playback{*built.prepared}.render(513);
            const auto offline = audio::renderOffline(
                f.spec, f.sources, {{0}, {513}, rate, 2, 127}, {}, &factory);
            check(offline.success(), offline.errorMessage);
            for (std::size_t n = 0; n < 513; ++n) {
                const auto scale = n == impulse + delay ? (bypass ? 2 : 1 + sign) : 0;
                check(pcm[0][n] == scale * left && pcm[1][n] == scale * right,
                      "PDC adds or nulls only at k+D across callbacks");
            }
            check(offline.channels[0] == pcm[0] && offline.channels[1] == pcm[1],
                  "offline and realtime agree across different block sizes");
        }
    }
}

void testNestedRoutes() {
    // Track 10 -> A (23) -> master. Track 11 (137) and 12 -> B (13).
    // Both track 10 and A feed B through independent pre/post fader sends.
    // The master insert adds a further 5 frames to the aligned mix.
    Fixture f;
    auto slow = f.spec.tracks[0];
    slow.id = {11};
    slow.clips[0].id = {2};
    slow.destination = routing::OutputDestination::toBus({20});
    auto dry = slow;
    dry.id = {12};
    dry.clips[0].id = {3};
    dry.mix.linearGain = 0.125F;
    slow.inserts.processors = {processor(1, delay)};
    f.spec.tracks[0].mix.linearGain = 0.5F;
    f.spec.tracks[0].destination = routing::OutputDestination::toBus({100});
    f.spec.tracks.push_back(dry);
    f.spec.tracks.push_back(slow);
    f.spec.buses = {{{100}, {0.5F}, {}, {{processor(2, 23)}}},
                    {{20}, {}, {}, {{processor(3, 13)}}}};
    f.spec.masterInserts.processors = {processor(4, 5)};
    constexpr auto pre = routing::SendTapPoint::preFaderPrePan;
    constexpr auto post = routing::SendTapPoint::postFaderPostPan;
    f.spec.sends = {{{40}, tracks::TrackId{10}, {20}, pre, {0.25F}},
                    {{10}, routing::BusId{100}, {20}, post, {0.5F}},
                    {{30}, routing::BusId{100}, {20}, pre, {}},
                    {{20}, tracks::TrackId{10}, {20}, post, {0.25F}}};
    auto built = audio::prepareProcessingPlanFromSources(
        f.spec, f.sources, 64, audio::defaultProcessingMemoryBudgetBytes, &factory);
    check(built.success(), built.errorMessage);
    const auto& p = built.prepared->plan;
    check(p.tracks[0].outputDelay.frames == 0 &&
          p.tracks[1].outputDelay.frames == 0 &&
          p.tracks[2].outputDelay.frames == delay &&
          p.buses[1].outputDelay.frames == delay + 13 - 23 &&
          p.masterOutputLatency.minimum.value == delay + 18 &&
          p.masterOutputLatency.minimum == p.masterOutputLatency.maximum,
          "each sum aligns at its own maximum, with master delay counted once");
    for (const auto& send : p.sends) {
        const auto source = send.sourceKind == audio::PreparedSendSourceKind::bus ? 23U : 0U;
        check(send.sourceTapLatency.maximum.value == source &&
              send.outputDelay.frames == delay - source, "independent send delay");
    }
    const auto pcm = Playback{*built.prepared}.render(513);
    const auto offline = audio::renderOffline(
        f.spec, f.sources, {{0}, {513}, rate, 2, 129}, {}, &factory);
    check(offline.success() && offline.channels[0] == pcm[0] &&
          offline.channels[1] == pcm[1], "nested buses agree offline");
    // A main .25, A sends .5 + .125, track sends .25 + .125,
    // delayed track 1.0 and dry track .125. Each contribution occurs once.
    for (std::size_t n = 0; n < 513; ++n) {
        const auto scale = n == impulse + delay + 18 ? 2.375F : 0.0F;
        check(pcm[0][n] == scale * left && pcm[1][n] == scale * right,
              "pre/post levels are applied once before their own delay");
    }
}

void testBudgetAndSourceLatency() {
    Fixture f;
    parallel(f, 1, false);
    auto raw = audio::prepareProcessingPlanFromSources(
        f.spec, f.sources, 64, audio::defaultProcessingMemoryBudgetBytes,
        &factory, audio::RouteLatencyCompensation::disabled);
    check(raw.success() && raw.prepared->runtime.routeDelays.empty(),
          "control uses no compensation memory");
    const auto budget = raw.prepared->plan.runtimeMemoryBytes +
                        sizeof(audio::RouteDelayLine) + 2 * delay * sizeof(float);
    check(!audio::prepareProcessingPlanFromSources(
              f.spec, f.sources, 64, budget - 1, &factory).success(),
          "one byte below required memory rejects the candidate");
    auto built = audio::prepareProcessingPlanFromSources(
        f.spec, f.sources, 64, budget, &factory);
    check(built.success() && built.prepared->plan.runtimeMemoryBytes == budget &&
          built.prepared->runtime.routeDelays.size() == 1,
          "exact budget counts only nonzero delays");
    f.spec.tracks[0].sourceLatency = {35};
    f.spec.tracks[0].inserts.processors = {processor(2, 7)};
    auto instrument = audio::prepareProcessingPlanFromSources(
        f.spec, f.sources, 64, audio::defaultProcessingMemoryBudgetBytes, &factory);
    check(instrument.success() &&
              instrument.prepared->plan.sends.front().sourceTapLatency.maximum.value == 42 &&
              instrument.prepared->plan.masterOutputLatency.maximum.value == delay + 42,
          "source latency precedes inserts and both paths");
    f.spec.tracks[0].sourceLatency = {std::numeric_limits<std::uint64_t>::max()};
    check(!audio::prepareProcessingPlanFromSources(
              f.spec, f.sources, 64, audio::defaultProcessingMemoryBudgetBytes, &factory).success(),
          "source plus insert overflow rejects before publication");
}

void testEndOfSource() {
    Fixture f;
    parallel(f, 1, false);
    f.l.back() = -left;
    f.r.back() = -right;
    auto built = audio::prepareProcessingPlanFromSources(
        f.spec, f.sources, 64, audio::defaultProcessingMemoryBudgetBytes, &factory);
    constexpr auto end = sampleCount + delay;
    check(built.success() && built.prepared->plan.duration.value == end,
          "playback allows the last input frame to reach master");
    const auto pcm = Playback{*built.prepared}.render(end + 1);
    check(pcm[0][end - 1] == -2 * left && pcm[1][end - 1] == -2 * right &&
              pcm[0][end] == 0 && pcm[1][end] == 0, "last impulse then silence");
    const auto full = audio::renderOffline(
        f.spec, f.sources, {{0}, {end}, rate, 2, 127}, {}, &factory);
    const auto shortRange = audio::renderOffline(
        f.spec, f.sources, {{0}, {sampleCount}, rate, 2, 127}, {}, &factory);
    check(full.success() && full.renderedFrames.value == end &&
              shortRange.success() && shortRange.renderedFrames.value == sampleCount,
          "offline respects the requested range including explicit drain");
    for (std::size_t c = 0; c < 2; ++c) {
        check(std::equal(full.channels[c].begin(), full.channels[c].end(), pcm[c].begin()) &&
                  std::equal(shortRange.channels[c].begin(), shortRange.channels[c].end(),
                             pcm[c].begin()), "offline drain and hard crop match playback");
    }
    f.spec.processingSampleRate = timeline::SampleRate{44100};
    auto converted = audio::prepareProcessingPlanFromSources(
        f.spec, f.sources, 64, audio::defaultProcessingMemoryBudgetBytes, &factory);
    check(converted.success() &&
              converted.prepared->plan.duration.value == sampleCount + 150,
          "137 processing frames at 44.1 kHz require 150 project frames at 48 kHz");
}

void testAlignedExport() {
    Fixture f;
    parallel(f, 1, false);
    f.l.front() = left * 0.5F;
    f.r.front() = right * 0.5F;
    f.l.back() = -left;
    f.r.back() = -right;
    auto reference = f.spec;
    reference.buses[0].inserts.processors.clear();
    // In addition to the 137-frame return, the master delays both paths.
    f.spec.masterInserts.processors = {processor(2, 11)};
    audio::OfflineRenderRequest request{{0}, {sampleCount}, rate, 2, 64};
    check(!request.trimProcessingLatency, "legacy export timing remains the API default");
    request.trimProcessingLatency = true;
    const auto aligned = audio::renderOffline(f.spec, f.sources, request, {}, &factory);
    check(aligned.success() && aligned.renderedFrames.value == sampleCount,
          "priming does not change export length");
    for (std::size_t n = 0; n < sampleCount; ++n)
        check(aligned.channels[0][n] == 2 * f.l[n] && aligned.channels[1][n] == 2 * f.r[n],
              "first and last samples and all interior samples land at their original frames");

    request.startSample = {sampleCount - 1};
    const auto one = audio::renderOffline(f.spec, f.sources, request, {}, &factory);
    check(one.success() && one.renderedFrames.value == 1 &&
              one.channels[0][0] == -2 * left && one.channels[1][0] == -2 * right,
          "a one-frame range shorter than the latency still yields the last impulse");
    request.startSample = {0};
    for (auto hz : {44100, 96000}) {
        request.sampleRate = timeline::SampleRate{static_cast<double>(hz)};
        for (bool convert : {false, true}) {
            request.highQualityResampling = convert;
            request.processingBlockSize = 127;
            const auto actual = audio::renderOffline(f.spec, f.sources, request, {}, &factory);
            request.processingBlockSize = 31;
            const auto expected = audio::renderOffline(reference, f.sources, request, {}, &factory);
            const auto frames = hz == 44100 ? 735U : 1600U;
            check(actual.success() && expected.success() && actual.renderedFrames.value == frames &&
                      actual.channels == expected.channels,
                  "remove latency at the engine rate before final resampling");
        }
    }

    // Cancellation and insert errors during the discarded frames must be
    // observed even though no progress or audio can yet be published.
    request = {{0}, {sampleCount}, rate, 2, 64, false, true};
    unsigned polls{};
    const auto cancelled = audio::renderOffline(
        f.spec, f.sources, request,
        {&polls, [](void* context) noexcept { return ++*static_cast<unsigned*>(context) == 3; }},
        &factory);
    check(cancelled.status == audio::OfflineRenderStatus::cancelled &&
              cancelled.renderedFrames.value == 0, "cancel while priming before any output");
    f.spec.masterInserts.processors[0].type.identifier = "test.fail";
    const auto failed = audio::renderOffline(f.spec, f.sources, request, {}, &factory);
    check(failed.status == audio::OfflineRenderStatus::renderFailed &&
              failed.renderedFrames.value == 0, "insert failure during priming aborts export");
}

void testTransport() {
    Fixture f;
    parallel(f, -1, true);
    f.l[300] = -left;
    f.r[300] = -right;
    auto built = audio::prepareProcessingPlanFromSources(
        f.spec, f.sources, 64, audio::defaultProcessingMemoryBudgetBytes, &factory);
    check(built.success(), built.errorMessage);
    Playback playback{*built.prepared};
    const auto expect = [&](std::size_t count, std::size_t arrival, float gain) {
        const auto pcm = playback.render(count);
        for (std::size_t n = 0; n < count; ++n) {
            const auto scale = n == arrival ? gain : 0;
            check(pcm[0][n] == scale * left && pcm[1][n] == scale * right,
                  "transport preserves or discards pending samples at the correct boundary");
        }
    };
    expect(127, 0, 0);
    expect(0, 0, 0);
    check(playback.engine.tryRequestPause().accepted, "pause accepted");
    expect(128, 0, 0);
    check(playback.engine.tryRequestPlay().accepted, "resume accepted");
    expect(129, impulse + delay - 127, 2);
    check(playback.engine.tryRequestStop().accepted &&
          playback.engine.tryRequestStop().accepted &&
          playback.engine.tryRequestPlay().accepted, "rewind accepted");
    expect(96, 0, 0);
    check(playback.engine.tryRequestPause().accepted, "pause for seek accepted");
    expect(0, 0, 0);
    check(playback.engine.tryRequestSeek({300}).accepted &&
          playback.engine.tryRequestPlay().accepted, "seek to opposite impulse");
    expect(200, delay, -2);
    check(playback.engine.tryRequestStop().accepted &&
          playback.engine.tryRequestStop().accepted &&
          playback.engine.tryRequestPlay().accepted, "second rewind accepted");
    expect(96, 0, 0);
    check(playback.engine.tryRequestStop().accepted &&
          playback.engine.tryRequestStop().accepted &&
          playback.engine.tryRequestPlay().accepted, "rewind clears undelivered impulse");
    expect(256, impulse + delay, 2);
}

void testDelayAdoption() {
    for (auto changeTap : {false, true}) {
        Fixture f;
        auto slow = f.spec.tracks[0];
        slow.id = {11};
        slow.clips[0].id = {2};
        slow.destination = routing::OutputDestination::toBus({20});
        slow.inserts.processors = {processor(1, delay)};
        f.spec.tracks.push_back(slow);
        f.spec.buses = {{{20}, {}, {}, {}}};
        f.spec.sends = {{{40}, tracks::TrackId{10}, {20},
                         routing::SendTapPoint::postFaderPostPan, {0.5F}}};
        auto old = audio::prepareProcessingPlanFromSources(
            f.spec, f.sources, 64, audio::defaultProcessingMemoryBudgetBytes, &factory);
        check(old.success(), old.errorMessage);
        Playback{*old.prepared}.render(64);
        // Insert lower stable IDs, changing all three dense positions.
        f.spec.tracks.push_back({{5}, {}, {}, {}, media::AudioChannelLayout::stereo, {}});
        f.spec.buses.push_back({{5}, {}, {}, {}});
        if (changeTap) f.spec.sends[0].tapPoint = routing::SendTapPoint::preFaderPrePan;
        f.spec.sends.push_back({{1}, tracks::TrackId{5}, {20},
                                routing::SendTapPoint::postFaderPostPan, {}});
        auto next = audio::prepareProcessingPlanFromSources(
            f.spec, f.sources, 64, audio::defaultProcessingMemoryBudgetBytes, &factory);
        check(next.success(), next.errorMessage);
        auto& runtime = next.prepared->runtime;
        const auto& plan = next.prepared->plan;
        watchHeap = true;
        runtime.adoptRouteDelays(plan, old.prepared->plan, old.prepared->runtime);
        watchHeap = false;
        check(heapChanges == 0, "route delay handoff neither allocates nor frees");
        old.prepared.reset();
        const auto checkHistory = [&](audio::PreparedRouteDelay line, float gain) {
            check(line.frames == delay, "probe targets a compensated line");
            for (std::size_t n = 0; n < delay; ++n) {
                float l{}, r{};
                runtime.compensate(line, l, r);
                const auto scale = n == impulse + delay - 64 ? gain : 0;
                check(l == scale * left && r == scale * right,
                      "only stable sources, destinations and taps inherit history");
            }
        };
        checkHistory(plan.tracks[0].outputDelay, 0);
        checkHistory(plan.tracks[1].outputDelay, 1);
        checkHistory(plan.sends[0].outputDelay, 0);
        checkHistory(plan.sends[1].outputDelay, changeTap ? 0 : 0.5F);
    }
}

void testLoopWrap() {
    // At 120 BPM and 48 kHz, the minimum 1024-tick loop lasts 1600 frames.
    // The full delay exceeds a loop. Clearing either history on wrap loses it.
    constexpr auto loopFrames = 1600U;
    constexpr auto longDelay = loopFrames + 57;
    auto temporal = audio::prepareTemporalContext(
        {}, musical::MusicalLoopRange{{0}, {1024}}, rate, rate, 1);
    check(temporal.success(), "loop context prepares");
    Fixture f;
    parallel(f, 1, false);
    f.spec.buses[0].inserts.processors = {processor(1, longDelay)};
    auto built = audio::prepareProcessingPlanFromSources(
        f.spec, f.sources, 127, audio::defaultProcessingMemoryBudgetBytes, &factory);
    check(built.success(), built.errorMessage);
    Playback playback{*built.prepared, temporal.prepared.get()};
    const auto pcm = playback.render(3 * loopFrames);
    for (std::size_t n = 0; n < pcm[0].size(); ++n) {
        const auto scale = (n == impulse + longDelay ||
                            n == impulse + longDelay + loopFrames) ? 2 : 0;
        check(pcm[0][n] == scale * left && pcm[1][n] == scale * right,
              "loop wrap preserves the delayed signal across repetitions");
    }
}

void testFullGraph() {
    Fixture f;
    f.l[100] = f.l[333] = left;
    f.r[100] = f.r[333] = right;
    for (std::uint64_t id = 1; id <= 128; ++id) {
        audio::ProcessingPlanBusSpecification bus;
        bus.id = {id};
        if (id < 128) bus.destination = routing::OutputDestination::toBus({id + 1});
        if (id == 1) bus.inserts.processors = {processor(1, delay)};
        f.spec.buses.push_back(bus);
    }
    f.spec.tracks[0].mix.linearGain = 0.5F;
    for (std::uint64_t i = 0; i < 256; ++i) {
        if (i != 0) f.spec.tracks.push_back({{10 + i}, {}, {}, {},
                                             media::AudioChannelLayout::stereo, {}});
        auto& track = f.spec.tracks.back();
        track.destination = routing::OutputDestination::toBus({1});
        for (std::uint64_t j = 0; j < 4; ++j) {
            f.spec.sends.push_back({{1 + 4 * i + j}, track.id, {125 + j},
                                    routing::SendTapPoint::postFaderPostPan, {}});
        }
    }
    auto built = audio::prepareProcessingPlanFromSources(
        f.spec, f.sources, 512, audio::defaultProcessingMemoryBudgetBytes, &factory);
    check(built.success(), built.errorMessage);
    check(built.prepared->runtime.routeDelays.size() == 1024 &&
              built.prepared->plan.runtimeMemoryBytes <= audio::defaultProcessingMemoryBudgetBytes,
          "all 1024 sends have independent compensation at full graph capacity");
    Playback playback{*built.prepared};
    const auto verify = [&](std::size_t offset, std::size_t count) {
        const auto pcm = playback.render(count);
        for (std::size_t n = 0; n < count; ++n) {
            const auto time = offset + n;
            const auto scale = time == 100 + delay ? 2.0F
                : (time == impulse + delay || time == 333 + delay) ? 2.5F : 0.0F;
            check(pcm[0][n] == scale * left && pcm[1][n] == scale * right,
                  "256 tracks, 128 buses and 1024 sends preserve the aligned signal");
        }
    };
    verify(0, 64);
    // Mute one send between the first and second impulses. The first is
    // already in flight and must arrive once, even while the send is closed.
    check(playback.engine.tryUpdateSendMix({1}, {1, true}), "mute send");
    verify(64, 240);
    check(playback.engine.tryUpdateSendMix({1}, {1, false}), "reopen send");
    verify(304, 209);
}

void testBusCapacity() {
    Fixture f;
    f.spec.tracks[0].destination = routing::OutputDestination::toBus({1});
    for (std::uint64_t id = 1; id <= 128; ++id) {
        audio::ProcessingPlanBusSpecification bus;
        bus.id = {id};
        if (id < 128) bus.destination = routing::OutputDestination::toBus({id + 1});
        bus.mix.solo = id == 128;
        f.spec.buses.push_back(bus);
    }
    auto built = audio::prepareProcessingPlanFromSources(f.spec, f.sources);
    check(built.success(), built.errorMessage);
    Playback playback{*built.prepared};
    const auto pcm = playback.render(129);
    const auto meters = playback.engine.meterSnapshot();
    check(pcm[0][impulse] == left && pcm[1][impulse] == right,
          "128-bus chain reaches master with final bus soloed");
    check(meters.busCount == 128 && meters.buses[127].bus.value == 128 &&
              meters.buses[127].peak == mixer::StereoPeak{left, -right},
          "last bus has both meters and correct ID");
    auto extra = f.spec.buses.back();
    extra.id = {129};
    f.spec.buses.push_back(extra);
    check(!audio::prepareProcessingPlanFromSources(f.spec, f.sources).success(),
          "129 buses rejected before publication");
}

} // namespace

void* operator new(std::size_t bytes) {
    if (watchHeap) ++heapChanges;
    if (auto* ptr = std::malloc(bytes == 0 ? 1 : bytes)) return ptr;
    throw std::bad_alloc{};
}
void* operator new[](std::size_t bytes) { return ::operator new(bytes); }
void operator delete(void* ptr) noexcept {
    if (watchHeap && ptr != nullptr) ++heapChanges;
    std::free(ptr);
}
void operator delete[](void* ptr) noexcept { ::operator delete(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { ::operator delete(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { ::operator delete(ptr); }

int main() {
    testBusCapacity();
    testParallel();
    testNestedRoutes();
    testBudgetAndSourceLatency();
    testEndOfSource();
    testAlignedExport();
    testTransport();
    testDelayAdoption();
    testLoopWrap();
    testFullGraph();
    std::cout << "Route latency and bus capacity tests passed\n";
}
