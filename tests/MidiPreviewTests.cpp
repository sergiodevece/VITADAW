#include "vitadaw/audio/MidiPreviewBus.h"
#include <iostream>
#include <memory>
#include <stdexcept>
#include <cstdlib>

namespace {
using namespace vitadaw::audio;
void expect(bool pass, const char* message) {
    if (!pass) throw std::runtime_error(message);
    std::cout << "PASS " << message << '\n';
}

struct Output {
    std::array<float,4096> left{},right{};
    float* samples[2]{left.data(),right.data()};
    AudioBlockView block(std::size_t n) { return {samples,2,n}; }
};

void scheduled() {
    // One isolated tuning probe, deliberately crossing two buffer boundaries.
    const std::vector<MidiPreview::Note> notes{{511,1303,{69,127,1}}};
    MidiPreview a(48000,notes), b(48000,notes);
    Output first, second;
    first.left.fill(.12f);
    second.left.fill(.12f);
    a.render(first.block(1900),48000);
    std::size_t offset=0;
    for (auto count : {17U,494U,1U,512U,64U,812U}) {
        float* channels[]{second.left.data()+offset,second.right.data()+offset};
        b.render({channels,2,count},48000);
        offset+=count;
    }
    expect(first.left==second.left && first.right==second.right,"deterministic across variable blocks");
    expect(a.state()==MidiPreview::State::complete && b.state()==a.state() &&
        a.positionSeconds()==1303./48000.,"completion in device frames");
    bool edges=true,frequency=true;
    for (std::size_t i=0;i<1900;++i) {
        if(i<=511 || i>=1302) edges &= first.left[i]==.12f && first.right[i]==0;
        if(i>=711 && i<1100) {
            const auto ideal=.045*std::sin((i-511)*2.*std::numbers::pi_v<double>*440./48000.);
            frequency &= std::abs(first.right[i]-ideal)<1.e-6;
        }
    }
    expect(edges && first.right[512]!=0 && first.right[1301]!=0,"silence outside exact note edges");
    expect(frequency,"A4 440 Hz with unit velocity");
    bool rejected=false;
    try { MidiPreview tooMany(44100,std::vector<MidiPreview::Note>(17,notes.front())); }
    catch (const std::invalid_argument&) { rejected=true; }
    expect(rejected,"preflight rejects 17 simultaneous notes");
}

void live() {
    MidiPreviewBus bus;
    MidiPreview instrument(44100);
    Output output;
    expect(bus.attach(instrument) && !bus.attach(instrument),"exclusive monitor publication");
    expect(instrument.push({60,96,16}),"live channel 16 note-on");
    bus.render(output.block(1900),44100);
    expect(output.left[1300]!=0 && output.left==output.right,"sine signal in both channels");
    output.left.fill(0);output.right.fill(0);
    expect(instrument.push({60,0,1}),"unrelated channel note-off");
    bus.render(output.block(512),44100);
    expect(output.left[500]!=0,"channel pairing");
    expect(instrument.push({60,0,16}),"live note-off");
    output.left.fill(0);output.right.fill(0);
    bus.render(output.block(512),44100);
    expect(output.left[43]!=0 && std::all_of(output.left.begin()+180,output.left.end(),
        [](auto x){return x==0;}),"release then exact silence");
    bus.render(output.block(128),48000);
    expect(instrument.state()==MidiPreview::State::formatChanged,"rate change stops monitor");
    bus.detach(instrument);

    MidiPreview flood(48000);
    for (std::size_t i=0;i<MidiPreview::queueCapacity;++i)
        if (!flood.push({69,127,1})) throw std::runtime_error("queue too small");
    expect(!flood.push({69,0,1}) && flood.state()==MidiPreview::State::lostEvent,
           "lost note-off invalidates preview");
    output.left.fill(.37f);
    flood.render(output.block(256),48000);
    expect(std::all_of(output.left.begin(),output.left.end(),[](float x){return x==.37f;}),
           "overflow leaves the original signal unchanged");
    MidiPreview over(48000);
    for (int i=0;i<17;++i) over.push({60,96,1});
    over.render(output.block(64),48000);
    expect(over.state()==MidiPreview::State::polyphony,"live polyphony fails closed");

    MidiPreview gone(48000);
    expect(bus.attach(gone) && gone.push({60,120,1}),"publish replacement after disconnect");
    bus.invalidate();
    bus.render(output.block(64),48000);
    expect(gone.positionSeconds()==0. && !bus.attached(gone),"device loss retires monitor");
    bus.detach(gone);
}

void retireUnderLoad() {
    MidiPreviewBus bus;
    std::atomic<bool> run{true};
    std::atomic<unsigned> callbacks{};
    std::thread rt([&]{
        Output o;
        while(run.load()) {
            o.left.fill(0);
            o.right.fill(0);
            bus.render(o.block(64),48000);
            ++callbacks;
        }
    });
    while(!callbacks.load()) std::this_thread::yield();
    int consumed{};
    for(int i=0;i<2000;++i) {
        auto instrument=std::make_unique<MidiPreview>(48000);
        if (!bus.attach(*instrument)) std::abort();
        instrument->push({69,16,1});
        std::this_thread::yield();
        instrument->push({69,0,1});
        if(i%3==0) bus.invalidate();
        bus.detach(*instrument);
        consumed+=instrument->positionSeconds()>0;
    }
    run=false;
    rt.join();
    std::cout<<"callbacks="<<callbacks<<" active sessions observed="<<consumed<<'\n';
    MidiPreview finalPreview(48000);
    expect(bus.attach(finalPreview),"2000 attach, detach, destroy cycles with concurrent rendering");
    bus.detach(finalPreview);
}
}

int main() {
    try { scheduled(); live(); retireUnderLoad(); return 0; }
    catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<'\n';return 1;}
}
