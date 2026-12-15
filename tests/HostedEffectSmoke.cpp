// Explicit opt-in. No audio devices or projects. The scan must be from the
// sibling helper for the preverified fixture. --editor is a separate GUI check.
#include "vitadaw/platform/juce/HostedEffect.h"
#include "vitadaw/audio/RealtimeAudioEngine.h"
#include "vitadaw/audio/PreparedProcessingPlan.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <array>
#include <iostream>
#include <thread>

namespace {
using namespace vitadaw;
namespace hosted = platform::juce_adapter::hosted;
constexpr auto trusted = "6e5f1864ca8fa4468d89415530830b0395e8f5dcee8451a859f7d5437f2c69cb";
constexpr int block = 512, frames = 32 * block;
constexpr timeline::SampleRate rate{48000};
using Signal = std::array<std::vector<float>,2>;

void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}

Signal render(audio::ProcessingPlanSpecification spec, const Signal& source,
              int& latency, bool editor, processors::ProcessorState* capture = nullptr) {
    const std::array tracks{audio::PreparedTrackView{
        {1},{{source[0].data(),source[1].data()}},2,{frames},rate,{0},{frames},{0},{},{}}};
    auto plan = audio::prepareProcessingPlan(spec,tracks,block);
    require(plan.success(), "prepare: " + plan.errorMessage);
    latency = 0;
    for (const auto& descriptor : plan.prepared->plan.processors)
        latency += static_cast<int>(descriptor.latency.value);
    const bool live = spec.processingMode == processors::ProcessingMode::realtime;
    if (editor) require(hosted::showEditor({1}) && hosted::showEditor({2}) && hosted::showEditor({1}),
                        "independent editor windows and focus existing instance");
    audio::RealtimeAudioEngine engine;
    engine.configure(plan.prepared->plan,plan.prepared->runtime);
    engine.deviceInitialising();
    engine.processBlock({},rate);
    require(engine.tryRequestPlay().accepted,"Play");
    Signal signal{std::vector<float>(frames),std::vector<float>(frames)};
    for (int i=0; i<frames; i+=block) {
        float* output[]{signal[0].data()+i,signal[1].data()+i};
        engine.processBlock({output,2,block},rate);
        if (live) {
            // Leave worker scheduling headroom. This is a PCM and routing
            // oracle, not a deadline or device performance measurement.
            std::this_thread::sleep_for(std::chrono::milliseconds(14));
            for (std::uint64_t id=1; id<=3; ++id)
                require(hosted::live({id}),"worker, format, latency or signal fault");
        }
    }
    if (capture) require(processors::captureExternalEffectState(*capture),"capture native state");
    return signal;
}

void run(const juce::File& bundle, const juce::var& scan, bool editor) {
    require(bundle.isDirectory() && bundle.getFileName()=="VitaPlug LAB-T.vst3" &&
            scan["binaryHash"].toString()==trusted,"only the preverified LAB-T binary is allowed");
    int index=-1;
    const auto controls=scan["parameters"];
    for (int i=0; i<controls.size(); ++i)
        if (controls[i]["name"].toString()=="Output") index=i;
    require(index>=0,"LAB-T Output");
    const auto effect=[&](std::uint64_t id, float value) {
        auto state=hosted::authorize(bundle,scan,scan);
        state.id={id};
        state.parameters[static_cast<std::size_t>(index)].value=value;
        return state;
    };
    auto first=effect(1,.25f), second=effect(2,.5f), third=effect(3,.5f);
    require(!hosted::live({1}),"consent alone must not instantiate DSP");
    audio::ProcessingPlanSpecification spec;
    spec.projectSampleRate=rate;
    spec.processingSampleRate=rate;
    spec.tracks = {{{1},{},routing::OutputDestination::toBus({1}),{{first}},
                    media::AudioChannelLayout::stereo,{}}};
    spec.buses = {{{1},{},{},{{second}}}};
    spec.masterInserts.processors={third};
    Signal source{std::vector<float>(frames),std::vector<float>(frames)};
    for (int i=0; i<8192; i+=641) {
        source[0][i]=.25f;
        source[1][i+1]=-.125f;
    }
    int delay{}, offlineDelay{};
    const auto realtime=render(spec,source,delay,editor,&first);
    require(!hosted::live({1}) && !hosted::live({2}) && !hosted::live({3}),"retirement");
    require(delay==3*4*block,"declared per-instance scheduling delay");
    require(std::abs(first.parameters[static_cast<std::size_t>(index)].value-.25f)<1e-5f &&
            !processors::externalEffectData(first).chunk.empty(),"saved controls and native state");
    first.externalPermit.reset();
    auto invalid=first;
    invalid.serializedState=processors::packExternalEffect("VST3","QA","wrong", {});
    bool refused{};
    try { (void)hosted::authorize(bundle,scan,scan,&invalid); } catch (...) { refused=true; }
    require(refused,"reconnection to wrong identity refused");
    spec.tracks[0].inserts.processors[0]=hosted::authorize(bundle,scan,scan,&first);
    spec.processingMode=processors::ProcessingMode::offline;
    const auto offline=render(spec,source,offlineDelay,false);
    require(offlineDelay==0,"LAB-T native offline latency");
    float delta{}, difference{}, peak{};
    for (int c=0; c<2; ++c) {
        for (int i=0; i<frames; ++i) {
            const auto v=realtime[c][i];
            require(std::isfinite(v) && std::isfinite(offline[c][i]),"finite signal");
            peak=std::max(peak,std::abs(v));
            difference=std::max(difference,std::abs(v-(i<delay ? 0.f : offline[c][i-delay])));
            delta=std::max(delta,std::abs(offline[c][i]-source[c][i]));
        }
    }
    std::cout << "LAB-T instances=3 latency=" << delay << " peak=" << peak
              << " dry_delta=" << delta << " rt_offline_error=" << difference << std::endl;
    require(peak>.001f && delta>.01f && difference<4e-5f,"nontrivial wet signal and aligned restore");
}
} // namespace

int main(int argc,char** argv) try {
    juce::ScopedJuceInitialiser_GUI gui;
    require(argc==3 || (argc==4 && std::string(argv[3])=="--editor"),
            "usage: trusted.vst3 signed-scan.json [--editor]");
    run(juce::File{juce::String::fromUTF8(argv[1])},
        juce::JSON::parse(juce::File{juce::String::fromUTF8(argv[2])}), argc==4);
    return 0;
} catch (const std::exception& e) {
    std::cerr << "Hosted effect smoke failed: " << e.what() << '\n';
    return 1;
}
