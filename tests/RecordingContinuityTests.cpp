#include "vitadaw/audio/RecordingContinuity.h"
#include "vitadaw/audio/RealtimeAudioEngine.h"

#include <array>
#include <atomic>
#include <barrier>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <new>
#include <thread>
#include <vector>

namespace {
using namespace vitadaw;
thread_local bool realtime{};
std::atomic<std::size_t> allocations{};
void check(bool value, const char* text) {
    if (!value) { std::cerr << "FAILED: " << text << '\n'; std::exit(1); }
}

void intervalBoundaries() {
    for (const auto delta : {8000000ULL, 12000000ULL}) {
        audio::RecordingContinuity detector;
        check(detector.observe(1, timeline::SampleRate{1000}, 10, 0) &&
                  detector.observe(1, timeline::SampleRate{1000}, 10, delta),
              "effective interval/window floor is inclusive at both exact boundaries");
    }
    for (const auto delta : {7999999ULL, 12000001ULL, 0ULL}) {
        audio::RecordingContinuity detector;
        check(detector.observe(1, timeline::SampleRate{1000}, 10, 0) &&
                  !detector.observe(1, timeline::SampleRate{1000}, 10, delta),
              "one ns outside interval tolerance or a duplicate timestamp is rejected");
    }
    // A longer healthy prefix gives the window > 4 ms allowance; the local
    // interval must still enforce its independent 2 ms tolerance.
    for (const auto delta : {1999999ULL, 2000000ULL, 6000000ULL, 6000001ULL}) {
        audio::RecordingContinuity local;
        check(local.observe(1, timeline::SampleRate{1000}, 800, 0) &&
                  local.observe(1, timeline::SampleRate{1000}, 4, 800000000),
              "healthy prefix before local interval boundary");
        check(local.observe(1, timeline::SampleRate{1000}, 4, 800000000 + delta) ==
                  (delta == 2000000 || delta == 6000000),
              "local interval tolerance remains inclusive with larger window allowance");
    }
    audio::RecordingContinuity detector;
    check(detector.observe(1, timeline::SampleRate{48000}, 16, 10000000) &&
              !detector.observe(1, timeline::SampleRate{48000}, 16, 9999999),
          "backwards host time fails independently of small-buffer tolerance");
}

void rateWindowBoundaries() {
    // 100 intervals of 10 ms reach the nominal 1 s renewal exactly. Individual
    // deviations are tiny; only accumulated mismatch can reject them. At
    // interval 40 the 2 ms floor meets the 0.5% allowance, even before renewal.
    for (const auto deviation : {-50001LL, -50000LL, 50000LL, 50001LL}) {
        audio::RecordingContinuity detector;
        std::uint64_t host = 10000000000ULL;
        check(detector.observe(1, timeline::SampleRate{1000}, 10, host), "window anchor");
        for (int index = 1; index <= 100; ++index) {
            host += static_cast<std::uint64_t>(10000000LL + deviation);
            const auto valid = detector.observe(1, timeline::SampleRate{1000}, 10, host);
            check(valid == (index < 40 || std::abs(deviation) == 50000),
                  "partial/full window 0.5% boundary is inclusive, beyond fails both ways");
        }
    }
}

void variableFramesJitterAndMissingEvidence() {
    for (const double rate : {44100.0, 48000.0, 96000.0}) {
        audio::RecordingContinuity detector;
        const std::array<std::size_t, 6> sizes{16, 64, 256, 4096, 1, 1024};
        std::uint64_t frames{};
        for (int block = 0; block < 1000; ++block) {
            const auto count = sizes[static_cast<std::size_t>(block) % sizes.size()];
            const auto host = 5000000000000000000ULL +
                static_cast<std::uint64_t>(std::llround(static_cast<double>(frames) * 1e9 / rate));
            check(detector.observe(3, timeline::SampleRate{rate}, count, host),
                  "variable callback sizes use previous actual frames, even at large host epochs");
            frames += count;
        }
        detector.reset();
        for (int block = 0; block < 1000; ++block) {
            const auto host = static_cast<std::uint64_t>(10000000000LL +
                std::llround(block * 256.0 * 1e9 / rate) + (block % 2 ? 500000 : -500000));
            check(detector.observe(4, timeline::SampleRate{rate}, 256, host),
                  "bounded alternating timestamp jitter is not sustained rate drift");
        }
    }
    audio::RecordingContinuity detector;
    check(detector.observe(1, timeline::SampleRate{1000}, 10, 10000000) &&
              detector.observe(1, timeline::SampleRate{1000}, 0, 9000000000ULL) &&
              detector.observe(1, timeline::SampleRate{1000}, 10, 20000000),
          "zero-frame callbacks supply no timing evidence and do not disturb the anchor");
    check(detector.observe(1, timeline::SampleRate{1000}, 10, {}) &&
              detector.observe(1, timeline::SampleRate{1000}, 10, 9000000000ULL),
          "missing timestamps break the evidence chain without inventing a failure");
    check(detector.observe(2, timeline::SampleRate{1000}, 10, 0),
          "new session starts fresh even when host time goes backwards relative to old take");
}

struct Engine {
    audio::RealtimeAudioEngine value;
    const timeline::SampleRate rate{1000};
    std::size_t offered{};
    Engine() {
        value.configure({rate, {0}, std::span<const audio::PreparedTrackView>{}});
        check(value.prepareLegacyDeviceRate(rate) && value.prepareRecordingCapture(512),
              "prepare device and capture off RT");
        value.deviceInitialising();
        feed({}, 0);
    }
    void begin(audio::RecordingSessionId session) {
        offered = 0;
        check(value.tryRequestRecord({session, {1}, media::AudioChannelLayout::mono}).accepted,
              "Record accepted for fresh session");
    }
    void feed(std::optional<std::uint64_t> host, std::size_t count = 10,
              timeline::SampleRate deviceRate = timeline::SampleRate{1000}) {
        std::array<float, 64> input{}, left{}, right{};
        for (std::size_t frame = 0; frame < count; ++frame)
            input[frame] = static_cast<float>(offered + frame) / 128.0F;
        const std::array<const float*, 1> inputs{input.data()};
        const std::array<float*, 2> outputs{left.data(), right.data()};
        const auto before = allocations.load();
        realtime = true;
        value.processBlock({inputs.data(), 1, count}, {outputs.data(), 2, count}, deviceRate, host);
        realtime = false;
        check(allocations.load() == before, "continuity validation never allocates in callback");
        offered += count;
    }
    void checkPrefix(std::size_t expected) {
        std::array<float, 512> data{};
        const std::array<float*, 1> channels{data.data()};
        check(value.drainRecording({channels.data(), 1, data.size()}) == expected,
              "ring contains exactly accepted frames, no invented silence/duplicate/tail");
        for (std::size_t frame = 0; frame < expected; ++frame)
            check(data[frame] == static_cast<float>(frame) / 128.0F, "accepted PCM prefix is exact");
    }
};

void stopCannotHideEvidenceAndNextSessionIsFresh() {
    Engine engine;
    engine.begin(1);
    engine.feed(1000000000ULL);
    engine.feed(1010000000ULL);
    check(engine.value.tryRequestStop().accepted, "Stop queued before discontinuous callback");
    engine.feed(2020000000ULL);
    const auto failed = engine.value.recordingSnapshot();
    check(failed.phase == audio::RecordingPhase::failed && failed.session == 1 &&
              failed.failure == audio::RecordingFailure::timingDiscontinuity &&
              failed.acceptedDeviceFrames.value == 20 &&
              engine.value.transportSnapshot().position.value == 20,
          "timing failure wins before queued Stop; clock is not repaired or jumped");
    engine.checkPrefix(20);
    engine.value.resetRecordingCapture();
    engine.begin(2);
    check(!engine.value.failRecording(1, audio::RecordingFailure::timingDiscontinuity),
          "stale session timing failure cannot terminalize the next prepared take");
    engine.feed(0);
    engine.feed(10000000);
    check(engine.value.recordingSnapshot().session == 2 &&
              engine.value.recordingSnapshot().phase == audio::RecordingPhase::capturing,
          "next explicit Record neither inherits timing history nor revives the old take");
    check(engine.value.tryRequestStop().accepted, "healthy Stop queued");
    engine.feed(20000000);
    check(engine.value.recordingSnapshot().phase == audio::RecordingPhase::complete,
          "healthy timestamp at Stop completes normally");
    engine.checkPrefix(20);
}

void knownRateChangeBeforeStopAndNoTimestampCompatibility() {
    Engine engine;
    engine.begin(1);
    engine.feed({});
    engine.feed({});
    check(engine.value.tryRequestStop().accepted, "Stop before reported device-rate change");
    engine.feed({}, 10, timeline::SampleRate{2000});
    check(engine.value.recordingSnapshot().phase == audio::RecordingPhase::failed &&
              engine.value.recordingSnapshot().failure == audio::RecordingFailure::sampleRateChanged,
          "known device-rate change is checked even on the callback consuming Stop");
    engine.checkPrefix(20);
    engine.value.resetRecordingCapture();
    engine.begin(2);
    for (int block = 0; block < 10; ++block) engine.feed({});
    check(engine.value.tryRequestStop().accepted, "Stop without timestamps");
    engine.feed({});
    check(engine.value.recordingSnapshot().phase == audio::RecordingPhase::complete,
          "no host timestamp throughout does not imply discontinuity");
    engine.checkPrefix(100);
}

void shortRateWindowCannotBeHiddenByStop() {
    Engine engine;
    engine.begin(1);
    engine.feed(1000000000ULL);
    engine.feed(1010800000ULL);
    engine.feed(1021600000ULL);
    check(engine.value.recordingSnapshot().phase == audio::RecordingPhase::capturing,
          "short rate-window prefix remains inside 2 ms tolerance");
    check(engine.value.tryRequestStop().accepted, "Stop inside short rate window");
    engine.feed(1032400000ULL);
    check(engine.value.recordingSnapshot().phase == audio::RecordingPhase::failed &&
              engine.value.recordingSnapshot().failure == audio::RecordingFailure::timingDiscontinuity,
          "2.4 ms cumulative drift fails before Stop, without waiting a full second");
    engine.checkPrefix(30);
}

void timingFailureRacesWatchdog() {
    Engine engine;
    std::barrier rendezvous{2};
    for (std::uint64_t session = 1; session <= 200; ++session) {
        engine.begin(session);
        engine.feed(1000000000ULL);
        std::thread callback([&] {
            rendezvous.arrive_and_wait();
            engine.feed(2010000000ULL);
        });
        rendezvous.arrive_and_wait();
        static_cast<void>(engine.value.failRecording(session, audio::RecordingFailure::deviceStalled));
        callback.join();
        const auto state = engine.value.recordingSnapshot();
        check(state.session == session && state.phase == audio::RecordingPhase::failed &&
                  (state.failure == audio::RecordingFailure::deviceStalled ||
                   state.failure == audio::RecordingFailure::timingDiscontinuity) &&
                  state.acceptedDeviceFrames.value == 10,
              "watchdog/timing CAS race has one terminal reason and no revived session");
        engine.checkPrefix(10);
        check(engine.value.tryRequestStop().accepted, "Stop failed take");
        engine.feed({}, 0);
        engine.value.resetRecordingCapture();
    }
}
} // namespace

void* operator new(std::size_t size) {
    if (realtime) allocations.fetch_add(1);
    if (auto* memory = std::malloc(size)) return memory;
    throw std::bad_alloc{};
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

int main() {
    intervalBoundaries();
    rateWindowBoundaries();
    variableFramesJitterAndMissingEvidence();
    stopCannotHideEvidenceAndNextSessionIsFresh();
    knownRateChangeBeforeStopAndNoTimestampCompatibility();
    shortRateWindowCannotBeHiddenByStop();
    timingFailureRacesWatchdog();
    std::cout << "Recording continuity tests passed\n";
}
