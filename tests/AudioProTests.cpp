#include "vitadaw/audio/OfflineRenderer.h"
#include "vitadaw/persistence/ProjectPersistence.h"
#include "vitadaw/processors/vitalab/Gainer80DSP.h"
#include "vitadaw/processors/vitalab/TransientShaper.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string_view>

namespace {
using namespace vitadaw;
using namespace vitadaw::processors;

void check(bool valid, std::string_view message) {
    if (!valid) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

constexpr auto g80 = "vitalab.g80.v1";
constexpr auto labT = "vitalab.lab-t.v1";
constexpr timeline::SampleRate rate{48000.0};

void document() {
    project::ProjectState session{rate};
    const auto track = session.addAudioTrack("Signal");
    const auto bus = session.addBus("Return");
    const auto onTrack = session.addProcessor(track, {g80});
    const auto onBus = session.addProcessor(bus, {labT});
    const auto master = session.addProcessor(MasterTarget{}, {labT});
    check(session.setProcessorParameter(onTrack, {1}, -7.3f) &&
          session.setProcessorParameter(onTrack, {2}, 6.0f) &&
          session.setProcessorParameter(onTrack, {3}, 1.0f) &&
          session.setProcessorParameter(onBus, {6}, 20.0f) &&
          session.setProcessorParameter(master, {10}, 0.0f) &&
          session.setProcessorBypass(master, true), "edit Audio Pro parameters");
    check(!session.setProcessorParameter(master, {10}, 0.5f) &&
          !session.setProcessorParameter(onTrack, {2}, 12.5f) &&
          !session.setProcessorParameter(onBus, {6}, std::numeric_limits<float>::quiet_NaN()),
          "reject invalid/discrete values");
    auto saved = persistence::serializeProject(session, "/fixture/test.vitadaw");
    check(saved.result.success(), "serialize inserts");
    auto loaded = persistence::deserializeProject(saved.bytes);
    check(loaded.result.success() && loaded.project &&
          loaded.project->masterInserts() == session.masterInserts() &&
          loaded.project->findBus(bus)->inserts == session.findBus(bus)->inserts &&
          loaded.project->findTrack(track)->inserts == session.findTrack(track)->inserts,
          "round-trip track, bus, master, bypass and parameters");
    auto data = session.documentData();
    auto& params = data.masterInserts.processors.front().parameters;
    params[0].id = params[1].id;
    check(!project::ProjectState::fromDocumentData(data), "duplicate parameter ID");
    params.erase(params.begin());
    check(!project::ProjectState::fromDocumentData(data), "missing parameter");
}

void equivalence(bool useG80, int channels, double frequency) {
    const timeline::SampleRate sr{frequency};
    project::ProjectState session{sr};
    const auto id = session.addProcessor(MasterTarget{}, {useG80 ? g80 : labT});
    const auto config = *session.findProcessor(id);
    auto instance = internalAudioProcessorFactory().create(config);
    check(instance && instance->prepare({sr, 127, channels == 1 ? ChannelLayout::mono :
          ChannelLayout::stereo}) && instance->latency().value == 0, "prepare mono/stereo");
    vitaplug::gainer80::dsp::Gainer80DSP refG;
    labt::TransientShaper refT;
    labt::Parameters params;
    refG.prepare(frequency, 127, channels);
    refT.prepare(frequency, params);
    float maxDifference{};
    for (int b = 0; b < 60; ++b) {
        if (b == 3) {
            if (useG80) {
                instance->applyParameter({{1}, -4.5f});
                instance->applyParameter({{2}, 10.f});
                instance->applyParameter({{3}, 1.f});
                refG.setGainDb(-4.5f);
                refG.setBassDb(10.f);
                refG.setFattyMode(true);
            } else {
                instance->applyParameter({{1}, 76.f});
                instance->applyParameter({{6}, 38.f});
                instance->applyParameter({{7}, 150.f});
                instance->applyParameter({{10}, 0.f});
                params.attack = 76.f;
                params.drive = 38.f;
                params.hpf = 150.f;
                params.linked = false;
                refT.setParameters(params);
            }
        }
        const int count = b == 59 ? 7 : 127;
        std::array<std::array<float, 127>, 2> input{}, output{};
        for (int i = 0; i < count; ++i) {
            input[0][i] = i == 0 ? 0.6f : 0.12f * std::sin((i + b * 127) * 0.013f);
            input[1][i] = channels == 2 ? -0.07f * std::cos(i * 0.3f) : 0.f;
        }
        auto expected = input;
        float* reference[]{expected[0].data(), expected[1].data()};
        if (useG80) refG.process(reference, channels, count);
        else for (int i = 0; i < count; ++i) {
            const auto frame = refT.process(input[0][i], input[1][i], channels);
            for (int c = 0; c < channels; ++c) reference[c][i] = frame.output[c];
        }
        const float* in[]{input[0].data(), input[1].data()};
        float* out[]{output[0].data(), output[1].data()};
        const auto n = static_cast<std::size_t>(count);
        const auto width = static_cast<std::size_t>(channels);
        check(instance->processBlock({{},sr,n}, {in,width,n}, {out,width,n}) !=
              ProcessStatus::failed, "process block");
        for (int c = 0; c < channels; ++c) for (int i = 0; i < count; ++i) {
            check(std::abs(output[c][i] - expected[c][i]) < 0.000002f, "DSP reference");
            maxDifference = std::max(maxDifference, std::abs(output[c][i] - input[c][i]));
            if (b < 3) check(output[c][i] == input[c][i], "neutral must be exact");
        }
    }
    check(maxDifference > 0.01f, "measurable effect");
    auto bad = config;
    bad.parameters.front().value = std::numeric_limits<float>::infinity();
    check(!internalAudioProcessorFactory().create(bad), "reject infinite parameter");
    float invalid[]{std::numeric_limits<float>::quiet_NaN(),
                    std::numeric_limits<float>::infinity(), 0.1f};
    float silence[3]{};
    float* samples[]{invalid, silence};
    const auto width = static_cast<std::size_t>(channels);
    check(instance->processBlock({{},sr,3}, {samples,width,3}, {samples,width,3}) !=
          ProcessStatus::failed && std::all_of(std::begin(invalid), std::end(invalid),
          [](float f) {return std::isfinite(f);}), "in-place nonfinite containment");
}

void bounce(const char* type) {
    project::ProjectState session{rate};
    const auto id = session.addProcessor(MasterTarget{}, {type});
    check(session.setProcessorParameter(id, {1}, std::string_view{type} == g80 ? -8.f : 90.f), "set wet parameter");
    std::array<float, 4096> pcm{};
    pcm[128] = pcm[3000] = 0.5f;
    audio::PreparedSourceView source{{1}, {{pcm.data(), nullptr}}, 1, {pcm.size()},
                                    rate, media::AudioChannelLayout::mono};
    audio::ProcessingPlanSpecification spec;
    spec.projectSampleRate = rate;
    spec.sources.push_back({source.id, source.frameCount, rate, source.layout});
    spec.tracks.push_back({{1}, mixer::prepareLinear(1.f, {}), routing::OutputDestination::master(),
                           {}, source.layout, {{{1}, {1}, {0}, {4096.0}, {0.0}}}});
    auto render = [&] {
        auto result = audio::renderOffline(spec, {&source, 1}, {{0}, {4096}, rate, 2, 127});
        check(result.success() && result.renderedFrames.value == 4096, "offline render");
        return result.channels;
    };
    const auto dry = render();
    spec.masterInserts = session.masterInserts();
    const auto wet = render();
    check(std::abs(wet[0][3000]-dry[0][3000]) > 0.0001f && wet[0] == wet[1], "insert affects audio");
    spec.masterInserts.processors[0].bypassed = true;
    check(render() == dry, "bypass restores dry signal");
}
} // namespace

int main() {
    document();
    for (int count : {1, 2}) for (double hz : {44100., 48000., 96000.})
        for (bool useG80 : {true, false}) equivalence(useG80, count, hz);
    bounce(g80);
    bounce(labT);
    std::cout << "Audio Pro: persistence, DSP equivalence (12 configurations), wet and bypass passed\n";
}
