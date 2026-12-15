#include "vitadaw/midi/MidiInstrument.h"
#include "vitadaw/midi/MidiRegionJson.h"
#include "vitadaw/audio/RealtimeAudioEngine.h"
#include "vitadaw/audio/OfflineRenderer.h"
#include "vitadaw/processors/GainProcessor.h"

#include <nlohmann/json.hpp>
#include <iostream>

namespace {
using namespace vitadaw;
using namespace vitadaw::midi;
constexpr timeline::SampleRate rate{48000};
using Discontinuity = processors::TemporalDiscontinuity;
void check(bool ok, const std::string& label) {
    if (!ok) throw std::runtime_error(label);
    std::cout << "PASS " << label << '\n';
}

// A single, isolated A4 test stimulus on channel 16. At 120 BPM the note
// opens at frame 112.5 and closes at 750. No playback device or media file.
Region probe() {
    Region r;
    r.notes.push_back({72, 480, 69, 100, 16});
    return r;
}
void document() {
    auto r = probe();
    r.controls = {{90, pitchBend, 10245, 16}, {109, 64, 127, 16}};
    r.delay = 11;
    r.grid = 48;
    r.swing = 35;
    r.strength = 50;
    r.gate = 75;
    r.inputChannel = 16;
    r.transpose = -2;
    r.velocity = 5;
    r.sound = Sound::heritage;
    r.inputId = "MIDI fixture";
    r.state.resize(4097, 0x9d);
    r.liveGrant = 42;
    const auto rendered = r.playback(r.notes.front());
    check(rendered == Note{95, 401, 67, 105, 16} && r.notes == probe().notes,
          "source notes survive nondestructive playback transforms");
    using J = nlohmann::json;
    auto j = J::parse(encodeRegion<J>(r).dump());
    r.liveGrant = 0;
    check(decodeRegion(j) == r, "JSON round trip including opaque state without activation");
    auto bad = j;
    bad["notes"][0][0] = std::uint64_t(-1);
    check(!decodeRegion(bad), "reject oversized MIDI integer");
    bad = j;
    bad["state"][0] = "01";
    check(!decodeRegion(bad), "reject truncated opaque state");
    bad = j;
    bad["path"] = "/untrusted";
    check(!decodeRegion(bad), "reject executable paths in MIDI region");
    bad = j;
    bad["controls"][0][2] = 16384;
    check(!decodeRegion(bad), "reject bend past 14 bits");
    r.notes.push_back(r.notes.front());
    check(!r.valid(), "overlap is invalid");
}

struct Spy final : External {
    std::array<Edge, maxEdges> data{};
    std::size_t count{}, resets{}, calls{};
    Playhead timing{};
    void reset() noexcept override { ++resets; }
    void process(float*, float*, std::size_t, Playhead pos, std::span<const Edge> list) noexcept override {
        ++calls;
        std::copy(list.begin(), list.end(), data.begin());
        count = list.size();
        timing = pos;
    }
};
struct Fixture {
    std::array<float, 1024> l{}, r{};
    std::array<audio::DspFramePosition,1024> positions;
    void play(Instrument& synth, std::int64_t start, std::size_t count,
              Discontinuity discontinuity = Discontinuity::continuous) {
        l.fill(0); r.fill(0);
        for (std::size_t i = 0; i < count; ++i)
            positions[i] = {{start + std::int64_t(i)}, {}};
        synth.render(l.data(), r.data(), positions.data(), count, discontinuity);
    }
    bool silent() const { return std::all_of(l.begin(), l.end(), [](auto x){ return x == 0; }); }
};
void events() {
    auto region = probe();
    region.sound = Sound::heritage;
    region.liveGrant = 1;
    region.controls = {{80, pitchBend, 13000, 16}, {96, 64, 127, 16}, {560, 64, 0, 16}};
    musical::MusicalTimeMap map;
    map.tempo.events.push_back({{2}, {240}, {60.}});
    map.tempo.nextId = {3};
    auto port = std::make_shared<Port>();
    Spy spy;
    port->attach(2, spy);
    Instrument synth{prepare(region, map, rate, port), rate};
    Fixture f;
    f.play(synth, 0, 64);
    check(!spy.calls && f.silent(), "different activation cannot borrow external engine");
    port->attach(1, spy);
    f.play(synth, 64, 256);
    check(spy.count == 3 && spy.data[0].offset == 49 && spy.data[0].message.value == 100 &&
          spy.data[0].message.channel == 16 && spy.data[1].offset == 61 &&
          spy.data[1].message.number == pitchBend && spy.data[1].message.value == 13000 &&
          spy.data[2].offset == 86 && spy.timing.bpm == 120,
          "offsets at first causal frame, velocity, pitch wheel, pedal, tempo and channel");
    f.play(synth, 320, 80);
    f.play(synth, 400, 800);
    check(spy.count == 1 && spy.data[0].offset == 725 &&
          spy.data[0].message.kind == Message::Kind::off && spy.timing.bpm == 60,
          "tempo change inside held note");
    f.play(synth, 1200, 256, Discontinuity::seek);
    check(spy.resets && spy.count >= 5 && spy.data[2].message.kind == Message::Kind::on &&
          spy.data[3].message.kind == Message::Kind::off,
          "seek chases a sustained key and controllers");
    port->panic();
    f.play(synth, 1456, 128);
    check(!spy.count, "panic abandons old sustained state");
    port->detach();
    auto calls = spy.calls;
    f.play(synth, 0, 128, Discontinuity::loopWrap);
    check(spy.calls == calls, "detach retires external target");
}
void native() {
    auto r = probe();
    r.controls = {{90, 64, 127, 16}, {1000, 64, 0, 16}};
    auto port = std::make_shared<Port>();
    Instrument synth{prepare(r, {}, rate, port), rate};
    Fixture f;
    f.play(synth, 0, 1024);
    check(f.l[112] == 0 && f.l[114] != 0 && f.l[1018] != 0 && f.l == f.r,
          "sustain carries a held note past its key-up");
    f.play(synth, 1024, 1024);
    check(f.l[512] != 0 && f.l[800] == 0, "pedal lift releases to silence");
    f.play(synth, 130, 128, Discontinuity::seek);
    check(!f.silent(), "mid-note seek retriggers held note");
    port->panic();
    f.play(synth, 258, 128);
    check(f.silent(), "panic cuts held note immediately");
    f.play(synth, 0, 128, Discontinuity::loopWrap);
    check(!f.silent() && f.l[110] == 0, "loop resets voices and restarts exact schedule");
    f.play(synth, 2100, 64, Discontinuity::seek);
    check(port->push({Message::Kind::on, 1, 69, 127}), "live keyboard input");
    f.play(synth, 2164, 128);
    check(!f.silent(), "keyboard reaches track");
    for (std::size_t i = 0; i < Port::capacity; ++i)
        if (!port->push({Message::Kind::control, 1, 7, 100})) throw std::runtime_error("queue capacity");
    check(!port->push({Message::Kind::off, 1, 69, 0}), "overload invalidates take");
    f.play(synth, 2292, 128);
    check(f.silent(), "overflow cannot leave a stuck voice");
}
void integration() {
    audio::ProcessingPlanSpecification spec;
    spec.projectSampleRate = rate;
    spec.processingSampleRate = rate;
    auto& t = spec.tracks.emplace_back();
    t.id = {1};
    t.layout = media::AudioChannelLayout::stereo;
    t.destination = routing::OutputDestination::master();
    t.midiSchedule = prepare(probe(), {}, rate);
    auto result = audio::prepareProcessingPlanFromSources(spec, {}, 127);
    check(result.success(), "MIDI-only graph prepares without PCM");
    auto& p = *result.prepared;
    auto engine = std::make_unique<audio::RealtimeAudioEngine>();
    engine->configure(p.plan, p.runtime);
    engine->deviceInitialising();
    engine->processBlock({nullptr, 0, 0}, rate);
    check(engine->tryRequestPlay().accepted, "MIDI-only main transport accepts Play");
    std::array<float, 1024> l{}, r{};
    float* samples[]{l.data(), r.data()};
    engine->processBlock({samples, 2, l.size()}, rate);
    check(l[112] == 0 && l[114] != 0 && l[950] == 0 && l == r,
          "MIDI-only main transport reaches the master");
    const auto take = audio::renderOffline(spec, {}, {{0}, {1024}, rate, 2, 513});
    check(take.success() && take.channels[0].size() == l.size() &&
          std::equal(l.begin(), l.end(), take.channels[0].begin()),
          "offline matches realtime across 127/513 frame blocks");
    auto& gain = t.inserts.processors.emplace_back();
    gain.id = {1};
    gain.type.identifier = processors::internalGainProcessorType;
    gain.parameters.push_back({processors::gainParameterId, -6.f});
    const auto attenuated = audio::renderOffline(spec, {}, {{0}, {1024}, rate, 2, 64});
    check(attenuated.success() && std::abs(l[417]) > 1e-4 &&
          std::abs(attenuated.channels[0][417] / l[417] - .50118723f) < 4e-5,
          "track insert receives instrument signal before mix");
    check(engine->tryRequestPause().accepted && engine->tryRequestSeek({150}).accepted &&
          engine->tryRequestPlay().accepted, "main pause, seek and resume");
    engine->processBlock({samples, 2, 127}, rate);
    check(l[110] != 0 && engine->tryRequestStop().accepted, "seek chase and stop");
    engine->processBlock({samples, 2, l.size()}, rate);
    check(std::all_of(l.begin(), l.end(), [](auto x){return x == 0;}), "stop silence");
}
}
int main() {
    try { document(); events(); native(); integration(); return 0; }
    catch (const std::exception& e) {std::cerr << "FAIL " << e.what() << '\n'; return 1;}
}
