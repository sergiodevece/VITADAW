// Explicit, local, preverified VST3 only. No sound device or actual project.
#include "vitadaw/platform/juce/MonitorPlugin.h"
#include <iostream>

namespace {
using namespace vitadaw;
using namespace platform::juce_adapter;

void require(bool ok,const char* why) {
    if (!ok) throw std::runtime_error(why);
}

struct Result {
    juce::var state;
    std::vector<float> output;
    float delta{};
};

void paced(const juce::File& bundle,const juce::var& scan,const juce::var& settings) {
    using namespace std::chrono;
    audio::ListeningSlot slot;
    MonitorPlugin live(bundle,scan,settings,48000,512,2);
    live.start(slot);
    const int delay=static_cast<int>(live.delay());
    float a[512]{},b[512]{},*out[]{a,b};
    const auto start=steady_clock::now();
    int pulses=0;
    double maxMicros=0;
    for (int n=0;n<480;++n) {
        std::this_thread::sleep_until(start+nanoseconds{n*512LL*1000000000LL/48000});
        std::fill_n(a,512,0.f); std::fill_n(b,512,0.f);
        a[0]=0.05f; b[1]=-0.05f;
        const auto begin=steady_clock::now();
        slot.listen(out,2,512,48000);
        maxMicros=std::max(maxMicros,duration<double,std::micro>(steady_clock::now()-begin).count());
        require(live.status()==MonitorPlugin::Status::ready,"simulated callback missed a worker deadline");
        if(n*512>=delay && std::abs(a[0])>1.e-5f && std::abs(b[1])>1.e-5f) ++pulses;
    }
    const auto secs=duration<double>(steady_clock::now()-start).count();
    live.stop();
    std::cout << "paced_seconds=" << secs << " simulated_device_blocks=480 pulses=" << pulses
              << " max_tap_wall_us=" << maxMicros << std::endl;
    require(delay==2048 && pulses==476,"unexpected output alignment");
}

Result run(const juce::File& bundle, const juce::var& scan, const juce::var& settings,
           int channels, int size, double rate, bool bypass) {
    audio::ListeningSlot slot;
    MonitorPlugin live(bundle,scan,settings,rate,size,channels);
    live.bypass(bypass);
    live.start(slot);
    const int delay=static_cast<int>(live.delay());
    const int frames=delay+16384;
    std::vector<float> left(size),right(size);
    float* samples[]{left.data(),right.data()};
    Result result;
    result.output.reserve(frames*channels);
    const auto source=[room=scan["name"].toString()=="LAB-RC"](int c,int i) {
        if(i<0 || i>=16384) return 0.f;
        const auto n=static_cast<unsigned>(i*2+c);
        const auto x=(n^0xea8b732du)*0x9e3779b9u;
        const auto bits=(x^(x>>13))*0x85ebca6bu;
        const float noise=(static_cast<float>(bits>>12)/524288.f-1.f);
        if(room) return noise*0.05f; // no impulse or exported audio for room response tests
        if(i==2047 || i==4096 || i==8295 || i%919==0) return c==0?0.76f:-0.49f;
        return noise*(i<8192?0.13f:0.51f);
    };
    float peak=0.f;
    for (int pos=0; pos<frames; pos+=size) {
        const auto count=std::min(frames-pos,size);
        for (int i=0; i<count; ++i) {
            left[i]=source(0,pos+i);
            right[i]=source(1,pos+i);
        }
        slot.listen(samples,channels,count,rate);
        // Explicit worker drain between synthetic callbacks. This test
        // checks signals/timing and state, not hardware deadline capacity.
        for(int wait=0;wait<1000 && live.rendered()<static_cast<std::uint64_t>(pos+count)
                && live.status()==MonitorPlugin::Status::ready;++wait)
            std::this_thread::sleep_for(std::chrono::microseconds(150));
        require(live.status()==MonitorPlugin::Status::ready && live.rendered()>=static_cast<std::uint64_t>(pos+count),
                "worker processing failed");
        for (int c=0;c<channels;++c) for (int i=0;i<count;++i) {
            const auto v=samples[c][i];
            require(std::isfinite(v),"non-finite sample");
            result.output.push_back(v);
            result.delta=std::max(result.delta,std::abs(v-source(c,pos+i-delay)));
            peak=std::max(peak,std::abs(v));
        }
    }
    require(peak>0,"silence");
    if (bypass) require(result.delta==0.f,"unaligned bypass");
    live.stop();
    require(!live.attached(),"retirement failed");
    result.state=live.capture(scan);
    std::cout << "channels=" << channels << " sr=" << rate << " block=" << size << " total_delay=" << delay
        << " has_editor=" << live.hasEditor() << " bypass=" << bypass << " peak=" << peak
        << " dry_delta=" << result.delta << std::endl;
    return result;
}
}

int main(int argc, char** argv) {
    try {
        juce::ScopedJuceInitialiser_GUI gui;
        require(argc==8 || argc==9, "Usage: trusted.vst3 scan.json channels block rate parameter value [--pace-lab-t]");
        juce::File bundle{juce::String::fromUTF8(argv[1])};
        const auto scan=juce::JSON::parse(juce::File{juce::String::fromUTF8(argv[2])});
        const int channels=std::stoi(argv[3]),block=std::stoi(argv[4]),index=std::stoi(argv[6]);
        const auto rate=std::stod(argv[5]);
        auto settings=scan.clone();
        juce::var change(new juce::DynamicObject());
        change.getDynamicObject()->setProperty("index",index);
        change.getDynamicObject()->setProperty("value",std::stod(argv[7]));
        juce::Array<juce::var> changes;
        changes.add(change);
        settings.getDynamicObject()->setProperty("changes",changes);
        const auto normal=run(bundle,scan,scan,channels,block,rate,false);
        const auto wet=run(bundle,scan,settings,channels,block,rate,false);
        const auto recalled=run(bundle,scan,wet.state,channels,block,rate,false);
        const auto bypass=run(bundle,scan,wet.state,channels,block,rate,true);
        require(normal.output.size()==wet.output.size() && wet.output.size()==recalled.output.size(),
                "unexpected latency change");
        float maxDiff=0,maxError=0;
        for (std::size_t i=0;i<wet.output.size();++i) {
            maxDiff=std::max(maxDiff,std::abs(normal.output[i]-wet.output[i]));
            maxError=std::max(maxError,std::abs(wet.output[i]-recalled.output[i]));
        }
        std::cout<<"parameter_delta="<<maxDiff<<" state_error="<<maxError<<std::endl;
        require(maxDiff>1.e-6f && maxError<2.e-6f,"parameter or recall outside tolerance");
        if (argc==9 && std::string(argv[8])=="--pace-lab-t" && scan["name"].toString()=="VitaPlug LAB-T")
            paced(bundle,scan,settings);
        std::cout<<"PASS "<<scan["identity"].toString()<<std::endl;
    } catch (const std::exception& e) {
        std::cerr<<"FAIL "<<e.what()<<std::endl;
        return 1;
    }
}
