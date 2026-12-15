#include "vitadaw/processors/GainProcessor.h"

#include "vitadaw/audio/OfflineRenderer.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace vitadaw::processors;

void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

// Fail only after the consumer has received one complete healthy block.
struct BrokenInsert final : IAudioProcessor {
    bool first{true};
    bool prepare(const ProcessingFormat& f) override { return f.mode == ProcessingMode::offline; }
    void reset() noexcept override {}
    void applyParameter(PreparedParameterEvent) noexcept override {}
    ProcessStatus processBlock(const ProcessorProcessContext& ctx,
                               vitadaw::audio::ConstAudioBlockView in,
                               vitadaw::audio::AudioBlockView out) noexcept override {
        if (!first) return ProcessStatus::failed;
        first=false;
        for (std::size_t c=0; c<out.channelCount; ++c)
            std::copy_n(in.channels[c],ctx.frameCount,out.channels[c]);
        return ProcessStatus::processed;
    }
    ProcessingFrameCount latency() const noexcept override { return {}; }
    TailInfo tail() const noexcept override { return {TailKind::none,{}}; }
    ProcessorCapabilities capabilities() const noexcept override { return {}; }
    std::size_t runtimeMemoryBytes() const noexcept override { return sizeof(*this); }
};

struct TestPermit final : ExternalEffectPermit {
    mutable unsigned created{};
    bool refuse{}, failDuringRender{};
    std::unique_ptr<IAudioProcessor> create(const ProcessorState&) const override {
        ++created;
        if (failDuringRender) return std::make_unique<BrokenInsert>();
        return std::make_unique<GainProcessor>(-6.f);
    }
    bool capture(ProcessorState& copy) const override {
        copy.parameters[0].value = 0.125f;
        return !refuse;
    }
};

void checkInterruptedExport(ProcessorState state) {
    using namespace vitadaw;
    state.bypassed=false;
    const timeline::SampleRate rate{48000};
    std::array<float,256> samples;
    samples.fill(.25f);
    const audio::PreparedSourceView source{{1},{{samples.data(),nullptr}},1,
        {samples.size()},rate,media::AudioChannelLayout::mono};
    audio::ProcessingPlanSpecification spec;
    spec.projectSampleRate=rate;
    spec.sources.push_back({source.id,source.frameCount,source.sampleRate,source.layout});
    audio::ProcessingPlanTrackSpecification track;
    track.id={1};
    track.destination=routing::OutputDestination::master();
    track.clips.push_back({{1},{1},{0},{256.},{0}});
    spec.tracks.push_back(track);
    spec.masterInserts.processors.push_back(state);
    for (const bool convert : {false,true}) {
        std::size_t delivered{};
        const audio::OfflineRenderBlockConsumer consumer{&delivered,
            [](void* context, audio::ConstAudioBlockView block) noexcept {
                *static_cast<std::size_t*>(context)+=block.frameCount;
                return true;
            }};
        const audio::OfflineRenderRequest request{{0},{256},
            convert ? timeline::SampleRate{44100} : rate,2,64,convert};
        const auto result=audio::renderOfflineBlocks(spec,std::span{&source,1},request,consumer);
        check(result.status==audio::OfflineRenderStatus::renderFailed &&
              result.renderedFrames.value==delivered && delivered<=64 &&
              (convert || delivered==64), "abort before delivering a failed block");
    }
}

void run() {
    const std::array<std::uint8_t, 4> opaque{0,255,1,0};
    ProcessorState state{{17},{externalEffectType},{{{1},.5f},{{2},.9f}},
        packExternalEffect("VST3","QA Effect","VST3-qa@1",opaque),false};
    const auto& factory = internalAudioProcessorFactory();
    check(validExternalEffectState(state), "valid envelope");
    check(externalEffectName(state) == "QA Effect", "display name");
    const auto parsed = externalEffectData(state);
    check(parsed.format == "VST3" && parsed.identity == "VST3-qa@1" &&
          std::ranges::equal(parsed.chunk,opaque), "opaque state including NUL preserved");

    auto bad = state;
    bad.parameters[0].value = std::numeric_limits<float>::quiet_NaN();
    check(!factory.create(bad), "NaN rejected");
    bad = state;
    bad.parameters[1].id = {1};
    check(!factory.create(bad), "duplicated control rejected");
    bad = state;
    bad.serializedState.resize(6);
    check(!factory.create(bad), "truncated state rejected");
    bad = state;
    bad.serializedState.resize(maximumExternalStateBytes+1);
    check(!factory.create(bad), "oversize refused");
    check(packExternalEffect("bad","X","X",{}).empty(), "unknown format refused");
    check(packExternalEffect("AudioUnit","A\nB","X",{}).empty(), "ambiguous name refused");

    const auto original = state;
    auto inactive = factory.create(state);
    ProcessingFormat format{vitadaw::timeline::SampleRate{48000},128,ChannelLayout::stereo};
    check(inactive && inactive->prepare(format), "unapproved session usable");
    const float left[]{.25f, -.75f}, right[]{.125f, .875f};
    const float* in[]{left,right};
    float a[2]{}, b[2]{};
    float* out[]{a,b};
    ProcessorProcessContext ctx{};
    ctx.frameCount=2;
    check(inactive->processBlock(ctx,{in,2,2},{out,2,2}) == ProcessStatus::processed &&
          std::ranges::equal(left,a) && std::ranges::equal(right,b), "unapproved dry");
    check(captureExternalEffectState(state) && original == state, "absent opaque data retained");
    format.mode=ProcessingMode::offline;
    check(!factory.create(state)->prepare(format), "never silently export missing active FX");
    state.bypassed=true;
    check(factory.create(state)->prepare(format), "explicit missing bypass export");

    auto permit = std::make_shared<TestPermit>();
    state.externalPermit = permit;
    check(factory.create(state) && permit->created == 1, "authorized factory selected");
    permit->refuse = true;
    check(!captureExternalEffectState(state) && state.parameters[0].value == .5f,
          "failed capture is atomic");
    permit->refuse = false;
    check(captureExternalEffectState(state) && state.parameters[0].value == .125f,
          "live capture");
    check(factory.create(original) && permit->created == 1,
          "ID alone never grants authorization");
    permit->failDuringRender = true;
    checkInterruptedExport(state);
}
} // namespace

int main() try {
    run();
    std::cout << "PASS hosted effect core\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
