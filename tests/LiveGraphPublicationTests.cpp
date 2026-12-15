#include "vitadaw/audio/RealtimeAudioEngine.h"
#include "vitadaw/processors/GainProcessor.h"
#include "vitadaw/midi/MidiInstrument.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <new>
#include <string_view>
#include <thread>
#include <vector>

namespace {
thread_local bool inCallback{};
thread_local std::size_t heapOperations{};
}
void* operator new(std::size_t n) {
    if (inCallback) ++heapOperations;
    if (auto* ptr = std::malloc(n ? n : 1)) return ptr;
    throw std::bad_alloc{};
}
void* operator new[](std::size_t n) { return ::operator new(n); }
void operator delete(void* ptr) noexcept {
    if (inCallback && ptr) ++heapOperations;
    std::free(ptr);
}
void operator delete[](void* ptr) noexcept { ::operator delete(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { ::operator delete(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { ::operator delete(ptr); }

using namespace vitadaw;
namespace {
constexpr timeline::SampleRate rate{48000};
using Engine = audio::RealtimeAudioEngine;
void check(bool ok, const char* message) {
    if (!ok) {
        std::cerr << "FAILED: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}
auto specification() {
    audio::ProcessingPlanSpecification spec;
    spec.processingSampleRate = spec.projectSampleRate = rate;
    spec.tracks.resize(1);
    auto& track = spec.tracks.front();
    track.id = {7};
    track.layout = media::AudioChannelLayout::stereo;
    track.inserts.processors.push_back({{2}, {processors::internalGainProcessorType},
                                        {{processors::gainParameterId, 0.0F}}, {}, false});
    return spec;
}
using PCM = std::array<float, 4096>;
auto prepare(const audio::ProcessingPlanSpecification& spec, std::span<const float> samples,
             std::size_t capacity = 64) {
    const audio::PreparedTrackView source{
        {7}, {samples.data(), samples.data()}, 2, {samples.size()}, spec.projectSampleRate,
        {}, {static_cast<std::int64_t>(samples.size())}, {}, {}, {}};
    auto result = audio::prepareProcessingPlan(spec, {&source, 1}, capacity);
    check(result.success(), result.errorMessage.c_str());
    return std::move(result.prepared);
}
void render(Engine& engine, PCM& output, std::size_t n, timeline::SampleRate device = rate) {
    float* channel = output.data();
    inCallback = true;
    engine.processBlock({&channel, 1, n}, device);
    inCallback = false;
    check(heapOperations == 0, "C++ allocation or deallocation during callback");
}
void publication() {
    PCM first, second, output;
    first.fill(0.25F);
    second.fill(0.5F);
    auto oldSpec = specification();
    auto oldPlan = prepare(oldSpec, first);
    auto nextSpec = oldSpec;
    nextSpec.tracks.emplace_back().id = {3};
    auto nextPlan = prepare(nextSpec, second);
    auto engine = std::make_unique<Engine>();
    engine->configure(oldPlan->plan, oldPlan->runtime);
    engine->deviceInitialising();
    engine->deviceConsumerStarted();
    check(engine->tryRequestPlay().accepted, "play");
    render(*engine, output, 127);
    const auto before = engine->transportSnapshot();
    check(before.playing && before.position.value == 127 && output[126] == 0.25F, "baseline");
    auto* instance = oldPlan->runtime.processors[0].instance.get();
    const auto ticket = engine->tryPublishLivePlan(*nextPlan, &oldSpec, nextSpec);
    check(ticket && engine->acknowledgedLivePlan() < ticket, "publication awaits boundary");
    check(engine->tryUpdateTrackMix({3}, {}, nextPlan->plan.audibility),
          "control addresses candidate while RT still owns previous");
    render(*engine, output, 129);
    const auto after = engine->transportSnapshot();
    check(after.playing && after.position.value == 256 && after.commandGeneration == before.commandGeneration,
          "continuous transport");
    check(engine->acknowledgedLivePlan() == ticket && nextPlan->runtime.processors[0].instance.get() == instance,
          "retirement and processor identity");
    oldPlan.reset();
    check(output[0] == 0.5F && output[128] == 0.5F, "new PCM for whole callback");
}

auto start(audio::PreparedProcessingBundle& initial) {
    auto engine = std::make_unique<Engine>();
    engine->configure(initial.plan, initial.runtime);
    engine->deviceInitialising();
    engine->deviceConsumerStarted();
    check(engine->tryRequestPlay().accepted, "queued Play");
    return engine;
}

using Stereo = std::array<PCM, 2>;
void renderStereo(Engine& engine, Stereo& output, std::size_t frames) {
    std::array<float*, 2> channels{output[0].data(), output[1].data()};
    inCallback = true;
    engine.processBlock({channels.data(), channels.size(), frames}, rate);
    inCallback = false;
    check(heapOperations == 0, "C++ allocation or deallocation during stereo callback");
}

void emptySessionLargeBlocks() {
    // At 120 bpm the second beat is frame 24000. Place that whole click
    // inside the last 256 frames, beyond the 512-frame legacy scratch.
    auto context = audio::prepareTemporalContext({}, std::nullopt, rate, rate, 42);
    check(context.success(), "prepare empty-session metronome");
    const auto& click = context.prepared->clicks;
    check(click.frameCount <= 256 && std::any_of(click.normal.begin(),
          click.normal.begin() + click.frameCount, [](float x) { return x != 0.0F; }),
          "audible regular beat fits the test window");
    for (const std::size_t frames : {1024, 2048}) {
        auto engine = std::make_unique<Engine>();
        engine->configure({rate, {}, {}, {}, false});
        check(engine->prepareDeviceBlockCapacity(frames) &&
              engine->preparedBlockCapacity() == frames &&
              engine->configureTemporalContext(context.prepared.get()), "large legacy buffer");
        engine->deviceInitialising();
        engine->deviceConsumerStarted();
        const auto beat = frames - 256;
        check(engine->trySetMetronomeEnabled(true).accepted &&
              engine->trySetMetronomeLevel({0.0F}).accepted &&
              engine->tryRequestSeek({24000 - static_cast<std::int64_t>(beat)}).accepted &&
              engine->tryRequestPlay().accepted, "play metronome in empty session");
        Stereo output{};
        renderStereo(*engine, output, frames);
        const auto snapshot = engine->transportSnapshot();
        check(snapshot.playing && snapshot.metronomeEnabled && snapshot.position.value == 24256,
              "entire oversized device callback advances the clock");
        for (std::size_t i = 0; i < frames; ++i) {
            const auto expected = i >= beat && i - beat < click.frameCount ? click.normal[i - beat] : 0.0F;
            check(output[0][i] == expected && output[1][i] == expected,
                  "one complete on-time stereo click after legacy scratch boundary");
        }
    }
}

void sustainedMidiDuringUnrelatedEdit() {
    midi::Region region;
    region.sound = midi::Sound::sine;
    region.notes.push_back({0, 4 * musical::ppq, 69, 100, 1});
    auto spec = specification();
    auto& track = spec.tracks.emplace_back();
    track.id = {9};
    track.layout = media::AudioChannelLayout::stereo;
    track.midiSchedule = midi::prepare(region, {}, rate);
    const auto build = [](const audio::ProcessingPlanSpecification& value) {
        auto result = audio::prepareProcessingPlanFromSources(value, {}, 127);
        check(result.success(), result.errorMessage.c_str());
        return std::move(result.prepared);
    };
    auto initial = build(spec);
    auto referencePlan = build(spec);
    auto next = spec;
    next.tracks[0].inserts.processors.clear();
    next.tracks[1].midiSchedule = midi::prepare(region, {}, rate);
    auto candidate = build(next);
    auto engine = start(*initial);
    auto reference = start(*referencePlan);
    Stereo actual{}, expected{};
    const auto compare = [&](std::size_t frames) {
        renderStereo(*reference, expected, frames);
        renderStereo(*engine, actual, frames);
        for (std::size_t channel = 0; channel < 2; ++channel) {
            const auto begin = expected[channel].begin();
            check(std::any_of(begin, begin + frames, [](float x) { return std::abs(x) > 0.01F; }),
                  "sustained MIDI reference must be audible");
            check(std::equal(begin, begin + frames, actual[channel].begin()),
                  "sustained MIDI PCM matches the uninterrupted reference");
        }
    };
    compare(257); // past attack, away from a zero crossing
    const auto ticket = engine->tryPublishLivePlan(*candidate, &spec, next);
    check(ticket != 0, "publish removal of another track's insert");
    compare(513);
    check(engine->acknowledgedLivePlan() == ticket && engine->appliedLivePlanCount() == 1,
          "MIDI comparison crossed a real graph exchange");
    initial.reset();
    compare(1024);
    check(engine->transportSnapshot().position.value == 1794, "MIDI playhead remains continuous");
}

void remappingAndRamps() {
    PCM samples, actual, expected;
    samples.fill(0.25F);
    auto previous = specification();
    previous.buses.emplace_back().id = {8};
    previous.sends.push_back({{9}, tracks::TrackId{7}, {8}, routing::SendTapPoint::postFaderPostPan, {}});
    auto initial = prepare(previous, samples);
    auto referencePlan = prepare(previous, samples);
    auto engine = start(*initial);
    auto reference = start(*referencePlan);

    const float gain = processors::GainProcessor::gainDbToLinear(-6.0F);
    previous.tracks[0].inserts.processors[0].parameters[0].value = -6.0F;
    previous.tracks[0].mix.linearGain = 0.6F;
    previous.buses[0].mix.linearGain = 0.7F;
    previous.sends[0].mix.linearGain = 0.8F;
    previous.masterMix.linearGain = 0.9F;
    const auto mask = initial->plan.audibility;
    for (auto* e : {engine.get(), reference.get()}) {
        check(e->tryUpdateProcessorParameter({2}, processors::gainParameterId, gain) &&
              e->tryUpdateTrackMix({7}, previous.tracks[0].mix, mask) &&
              e->tryUpdateBusMix({8}, previous.buses[0].mix, mask) &&
              e->tryUpdateSendMix({9}, previous.sends[0].mix) &&
              e->tryUpdateMasterMix(previous.masterMix), "start five simultaneous ramps");
        render(*e, actual, 47);
    }
    auto next = previous;
    auto& added = next.tracks.emplace_back();
    added.id = {3};
    added.inserts.processors.push_back({{1}, {processors::internalGainProcessorType},
                                        {{processors::gainParameterId, 0.0F}}, {}, false});
    next.buses.emplace_back().id = {4};
    next.sends.push_back({{5}, tracks::TrackId{3}, {4}, routing::SendTapPoint::postFaderPostPan, {}});
    auto candidate = prepare(next, samples);
    auto* retained = initial->runtime.processors[0].instance.get();
    check(engine->tryPublishLivePlan(*candidate, &previous, next) == 1, "publish reindexed graph");
    check(engine->tryUpdateProcessorBypass({1}, true), "bypass new processor before first callback");
    render(*engine, actual, 513);
    render(*reference, expected, 513);
    check(std::equal(actual.begin(), actual.begin() + 513, expected.begin()) &&
          expected[0] > expected[512] && expected[512] > 0.0F, "ramps match uninterrupted render");
    check(candidate->runtime.processors[1].instance.get() == retained &&
          candidate->runtime.processors[0].bypassed && !candidate->runtime.processors[1].bypassed,
          "processor and bypass moved by ID");
    const auto meters = engine->meterSnapshot();
    check(meters.trackCount == 2 && meters.tracks[0].track.value == 3 &&
          meters.tracks[0].peak.left == 0.0F && meters.tracks[1].track.value == 7 &&
          meters.tracks[1].peak.left > 0.0F, "meters match new IDs");
    auto restored = next;
    restored.tracks[0].inserts.processors[0].bypassed = true;
    auto restoredPlan = prepare(restored, samples);
    check(engine->tryPublishLivePlan(*restoredPlan, &next, restored) != 0, "restore bypassed state");
    render(*engine, actual, 1);
    check(restoredPlan->runtime.processors[1].instance.get() != retained &&
          restoredPlan->runtime.processors[1].bypassed && std::abs(actual[0] * gain - expected[512]) < 4e-5F,
          "same ID with different state uses restored processor");
}

void pressureAndTransport() {
    PCM samples, output;
    samples.fill(0.375F);
    const auto old = specification();
    auto initial = prepare(old, samples);
    auto engine = start(*initial);
    auto changed = old;
    changed.tracks.emplace_back().id = {6};
    auto rejected = prepare(changed, samples);
    auto incompatible = prepare(old, samples, 128);
    check(!engine->tryPublishLivePlan(*incompatible, &old, old), "capacity mismatch is transactional");
    for (std::size_t i = 1; i < Engine::parameterCommandCapacity; ++i)
        check(engine->tryUpdateMasterMix({}), "fill parameter FIFO");
    check(!engine->tryPublishLivePlan(*rejected, &old, changed), "reject at parameter FIFO limit");
    render(*engine, output, 1);
    check(engine->appliedLivePlanCount() == 0 && output[0] == samples[0], "rejected edit kept PCM");
    std::array<std::unique_ptr<audio::PreparedProcessingBundle>, Engine::livePlanCapacity> pending;
    for (std::size_t i = 0; i < pending.size(); ++i) {
        pending[i] = prepare(old, samples);
        check(engine->tryPublishLivePlan(*pending[i], &old, old) == i + 1, "fill live plan queue");
    }
    check(!engine->tryPublishLivePlan(*rejected, &old, changed) &&
          !engine->tryUpdateTrackMix({6}, {}, rejected->plan.audibility), "full queue kept control view");
    const auto pause = engine->tryRequestPause();
    check(pause.accepted, "accept Pause during publication");
    render(*engine, output, 0);
    const auto paused = engine->transportSnapshot();
    check(engine->acknowledgedLivePlan() == pending.size() &&
          engine->appliedLivePlanCount() == pending.size() &&
          paused.lastProcessedCommandSequence == pause.sequence &&
          paused.playback == transport::PlaybackState::paused &&
          paused.position.value == 1, "zero-frame swap keeps pause and phase");
    check(engine->tryRequestPlay().accepted &&
          engine->tryPublishLivePlan(*rejected, &old, changed) == pending.size() + 1,
          "queue recovered after ack");
    render(*engine, output, 128);
    check(output[0] == samples[0] && engine->transportSnapshot().position.value == 129,
          "recovered project plays");
    check(engine->tryPublishLivePlan(*initial, &changed, old) != 0, "publication before shutdown");
    engine->releasePreparedReferences();
    check(engine->acknowledgedLivePlan() == pending.size() + 2 &&
          engine->appliedLivePlanCount() == pending.size() + 1, "quiescent retirement is not an RT swap");
}

void recordingGuard() {
    PCM samples{};
    const auto spec = specification();
    auto initial = prepare(spec, samples);
    auto candidate = prepare(spec, samples);
    auto engine = std::make_unique<Engine>();
    engine->configure(initial->plan, initial->runtime);
    check(engine->prepareRecordingCapture(64), "prepare recording ring");
    engine->deviceInitialising();
    engine->deviceConsumerStarted();
    check(engine->tryRequestRecord({1, {7}, media::AudioChannelLayout::mono, {}}).accepted, "record");
    const auto rejected = [&] { return !engine->tryPublishLivePlan(*candidate, &spec, spec); };
    check(rejected(), "reject while record pending");
    const std::array<float, 3> input{0.25F, -0.5F, 0.75F};
    const auto* raw = input.data();
    engine->processBlock({&raw, 1, input.size()}, {nullptr, 0, input.size()}, rate);
    check(rejected() && engine->tryRequestStop().accepted, "reject during capture");
    engine->processBlock({nullptr, 0, 0}, rate);
    std::array<float, 3> drained{};
    auto* out = drained.data();
    check(rejected() && engine->drainRecording({&out, 1, drained.size()}) == input.size() &&
          input == drained && engine->appliedLivePlanCount() == 0, "raw capture survives rejection");
}

void fractionalPhase() {
    PCM samples{};
    PCM actual, expected;
    for (std::size_t i = 0; i < samples.size(); ++i)
        samples[i] = static_cast<float>(i % 31) / 32.0F;
    auto spec = specification();
    spec.projectSampleRate = timeline::SampleRate{44100};
    auto a = prepare(spec, samples);
    auto b = prepare(spec, samples);
    auto candidate = prepare(spec, samples);
    auto engine = start(*a);
    auto reference = start(*b);
    render(*engine, actual, 127);
    render(*reference, expected, 127);
    check(engine->tryPublishLivePlan(*candidate, &spec, spec) != 0, "publish between fractional frames");
    render(*engine, actual, 513);
    render(*reference, expected, 513);
    check(std::equal(actual.begin(), actual.begin() + 513, expected.begin()),
          "44.1/48 kHz resampling phase bit-identical");
}

void concurrentPublication() {
    constexpr std::size_t count = 512;
    struct Owner {
        std::unique_ptr<PCM> pcm;
        std::unique_ptr<audio::PreparedProcessingBundle> graph;
    };
    const auto sample = [](std::size_t i) { return static_cast<float>(i + 1) / 1024.0F; };
    const auto makeOwner = [&](const auto& spec, std::size_t i) {
        Owner result{std::make_unique<PCM>(), {}};
        result.pcm->fill(sample(i));
        result.graph = prepare(spec, *result.pcm);
        return result;
    };
    auto spec = specification();
    auto current = makeOwner(spec, 0);
    auto engine = start(*current.graph);
    std::array<Owner, Engine::livePlanCapacity> retired;
    std::atomic<std::size_t> announced{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    const auto wait = [&] {
        check(std::chrono::steady_clock::now() < deadline, "stress timeout");
        std::this_thread::yield();
    };
    std::thread consumer([&] {
        PCM output;
        while (engine->acknowledgedLivePlan() != count) {
            if (engine->acknowledgedLivePlan() >= announced.load(std::memory_order_acquire)) {
                wait();
                continue;
            }
            render(*engine, output, 7);
            const auto value = sample(engine->acknowledgedLivePlan());
            for (std::size_t i = 0; i < 7; ++i)
                check(output[i] == value, "no mixed-generation samples");
        }
    });
    for (std::size_t i = 1; i <= count; ++i) {
        auto next = specification();
        if (i % 2) next.tracks.emplace_back().id = {3};
        auto owner = makeOwner(next, i);
        while (i - engine->acknowledgedLivePlan() > retired.size()) wait();
        const auto ticket = engine->tryPublishLivePlan(*owner.graph, &spec, next);
        check(ticket == i, "stress ticket");
        retired[(i - 1) % retired.size()] = std::move(current);
        current = std::move(owner);
        spec = std::move(next);
        check(engine->tryUpdateTrackMix({7}, {}, current.graph->plan.audibility) &&
              engine->tryUpdateProcessorParameter({2}, processors::gainParameterId, 1.0F),
              "control updates while callback runs");
        static_cast<void>(engine->projectedTransportSnapshot());
        static_cast<void>(engine->meterSnapshot());
        announced.store(ticket, std::memory_order_release);
    }
    consumer.join();
    check(engine->appliedLivePlanCount() == count, "all graph generations accounted for");
}

// Optional portable timing sample. The interval includes the plan exchange,
// parameter consumption, full render and snapshots, excluding preparation,
// owner destruction and OS/device scheduling before the callback.
void benchmark() {
    using Clock = std::chrono::steady_clock;
    constexpr std::size_t repetitions = 256;
    std::cout << "Hz,frames,n,period_us,p50_us,p99_us,max_us,over_period\n";
    for (const int hz : {44100, 48000, 96000}) {
        for (const std::size_t frames : {64, 128, 256, 512}) {
            const timeline::SampleRate device{static_cast<double>(hz)};
            auto spec = specification();
            spec.processingSampleRate = spec.projectSampleRate = device;
            std::vector<float> samples((repetitions + 2) * frames, 0.125F);
            auto current = prepare(spec, samples, frames);
            auto engine = start(*current);
            PCM output;
            render(*engine, output, frames, device);
            std::array<double, repetitions> us{};
            const auto deadline = 1e6 * frames / hz;
            std::size_t over{};
            for (std::size_t i = 0; i < repetitions; ++i) {
                auto next = spec;
                if (i % 2 == 0) next.tracks.emplace_back().id = {3};
                else next.tracks.pop_back();
                auto candidate = prepare(next, samples, frames);
                check(engine->tryPublishLivePlan(*candidate, &spec, next) == i + 1, "timed publication");
                const auto before = Clock::now();
                render(*engine, output, frames, device);
                us[i] = std::chrono::duration<double, std::micro>(Clock::now() - before).count();
                if (us[i] > deadline) ++over;
                check(engine->appliedLivePlanCount() == i + 1 && output[frames - 1] == 0.125F,
                      "timed graph applied and audible");
                current = std::move(candidate);
                spec = std::move(next);
            }
            std::sort(us.begin(), us.end());
            std::cout << hz << ',' << frames << ',' << repetitions << ',' << deadline << ','
                      << us[(repetitions - 1) / 2] << ',' << us[(repetitions * 99 + 99) / 100 - 1]
                      << ',' << us.back() << ',' << over << '\n';
        }
    }
}
} // namespace

int main(int argc, char** argv) {
    publication();
    emptySessionLargeBlocks();
    sustainedMidiDuringUnrelatedEdit();
    remappingAndRamps();
    pressureAndTransport();
    recordingGuard();
    fractionalPhase();
    concurrentPublication();
    std::cout << "Live graph publication passed\n";
    if (argc > 1 && std::string_view(argv[1]) == "--bench") benchmark();
}
