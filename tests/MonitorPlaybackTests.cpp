#include "vitadaw/audio/MonitorPlayback.h"
#include <chrono>
#include <iostream>
#include <limits>
#include <memory>

namespace {
using namespace vitadaw::audio;
void require(bool ok) {
    if (!ok) throw std::runtime_error("Monitor playback assertion failed");
}

void signal(int channels, int block, int latency, int rate) {
    MonitorPlayback monitor{static_cast<double>(rate),block,channels,latency};
    ListeningSlot slot;
    slot.attach(monitor);
    const int frames = static_cast<int>(monitor.delay()) * 5 + block;
    std::vector<float> source(frames), left(block), right(block), a(block), b(block);
    for (int i = 0; i < frames; ++i)
        if (i % 511 == 0 || i == 511 * 3 - 1) source[i] = 0.25f;
    float* out[]{left.data(),right.data()};
    float* work[]{a.data(),b.data()};
    int processed = 0;
    const int switchAt = frames / 2;
    for (int start = 0; start < frames;) {
        const auto count = std::min(frames - start, start % 3 == 0 ? block : block - 1);
        for (int i = 0; i < count; ++i) {
            left[i] = source[start+i];
            right[i] = -left[i];
        }
        if (start >= switchAt) monitor.setBypass(true);
        slot.listen(out,channels,count,rate);
        for (int i = 0; i < count; ++i) {
            const auto index = start + i - static_cast<int>(monitor.delay());
            const float expected = index < 0 ? 0 : source[index];
            // The synthetic effect delays by latency samples. Dry and wet
            // impulses must remain identical through the 64-frame crossfade.
            require(left[i] == expected && (channels == 1 || right[i] == -expected));
        }
        require(monitor.work(work,[&](int size) {
            for (int i = 0; i < size; ++i,++processed) {
                require(a[i] == source[processed] && (channels == 1 || b[i] == -a[i]));
                a[i] = processed < latency ? 0 : source[processed - latency];
                b[i] = -a[i];
            }
            return true;
        }));
        start += count;
    }
    require(processed == frames && monitor.status() == MonitorPlayback::Status::ready);
    slot.invalidate();
    require(!slot.attached(monitor) && slot.reserved());
    slot.detach(monitor);
    require(!slot.reserved());
}

void overload() {
    MonitorPlayback monitor{48000,64,1,0};
    float buf[64]{},*out[]{buf};
    for(int n=0;n<40;++n) {
        std::fill_n(buf,64,0.f);
        monitor.listen(out,1,64,48000);
        require(monitor.work(out,[&](int count){
            std::fill_n(buf,count,0.f);
            if(n==0) buf[0]= -1.25f;
            return true;
        }));
    }
    require(monitor.peakHold()==1.25f);
    monitor.resetPeak();
    monitor.listen(out,1,64,48000);
    require(monitor.peakHold()==0.f);
}

void faults() {
    using Status = MonitorPlayback::Status;
    float scratch[64]{}, *out[]{scratch};
    MonitorPlayback blocked{48000,64,1,0};
    for (int i = 0; i < 40; ++i) {
        scratch[0] = 0.2f;
        blocked.listen(out,1,64,48000);
    }
    require(blocked.status()==Status::missedDeadline && scratch[0]==0.2f);
    MonitorPlayback contaminated{48000,64,1,0};
    scratch[2]=std::numeric_limits<float>::quiet_NaN();
    scratch[31]=std::numeric_limits<float>::infinity();
    contaminated.listen(out,1,64,48000);
    require(scratch[2]==0 && scratch[31]==0 && contaminated.status()==Status::invalidSignal);
    require(!contaminated.work(out,[](int){return true;}));
    scratch[1]=-std::numeric_limits<float>::infinity();
    contaminated.listen(out,1,64,48000);
    require(scratch[1]==0);
    MonitorPlayback invalid{48000,64,1,0};
    invalid.listen(out,1,64,48000);
    require(!invalid.work(out,[&](int){ scratch[0]=std::numeric_limits<float>::quiet_NaN(); return true; }));
    require(invalid.status()==Status::invalidSignal);
    for (int i=0;i<3;++i) {
        MonitorPlayback mismatch{48000,64,1,0};
        mismatch.listen(out,i==0?2:1,i==1?65:64,i==2?44100:48000);
        require(mismatch.status()==Status::formatChanged);
    }
    scratch[0]=0.f; // Previous fault injection wrote a NaN to the shared test scratch.
    MonitorPlayback failure{48000,64,1,0};
    failure.listen(out,1,64,48000);
    require(!failure.work(out,[](int)->bool { throw std::runtime_error("Plugin fault"); }));
    require(failure.status()==Status::pluginFailed);
}

void parallelWorker() {
    using namespace std::chrono;
    MonitorPlayback monitor{48000,64,2,0};
    ListeningSlot slot;
    std::jthread worker([&](std::stop_token token) {
        float a[64]{}, b[64]{}, *pcm[]{a,b};
        while(!token.stop_requested()) {
            if (!monitor.work(pcm,[&](int count) {
                for (int i=0;i<count;++i) {
                    a[i]*=0.25f;
                    b[i]*=0.25f;
                }
                return true;
            })) std::this_thread::yield();
        }
    });
    slot.attach(monitor);
    float a[64]{}, b[64]{}, *pcm[]{a,b};
    std::uint64_t time=0;
    const auto end=steady_clock::now()+seconds{15};
    for (int n=0;n<10000;++n) {
        const int count=(n%3)==0?64:37;
        // Variable packets and up to 256 outstanding frames exercise ring
        // wrap concurrently, without treating TSan as a timing benchmark.
        while(time>monitor.rendered()+256) {
            require(steady_clock::now()<end);
            std::this_thread::yield();
        }
        for(int i=0;i<count;++i) {
            a[i]=static_cast<float>((time+i)%97)/128.f;
            b[i]=-a[i];
        }
        slot.listen(pcm,2,count,48000);
        for(int i=0;i<count;++i,++time) {
            const auto v=time<monitor.delay()?0.f:static_cast<float>((time-monitor.delay())%97)/512.f;
            require(a[i]==v && b[i]==-v);
        }
    }
    slot.detach(monitor);
    worker.request_stop();
    worker.join();
    require(monitor.status()==MonitorPlayback::Status::ready);
}

void lifecycle() {
    ListeningSlot slot;
    std::atomic<bool> run{true};
    std::thread callback([&]{
        float data[64]{}, *out[]{data};
        while(run.load()) slot.listen(out,1,64,48000);
    });
    for(int i=0; i<2000; ++i) {
        auto monitor=std::make_unique<MonitorPlayback>(48000,64,1,0);
        slot.attach(*monitor);
        if (i%2) slot.invalidate();
        slot.detach(*monitor);
    }
    run=false;
    callback.join();
}
}
int main() {
    for (int channels:{1,2}) for (int latency:{0,6,128,5066})
        for(int block:{64,512,1024}) for(int rate:{44100,48000,96000}) signal(channels,block,latency,rate);
    faults(); lifecycle(); parallelWorker(); overload();
    std::cout << "PASS 72 monitor alignments, peak hold/reset, faults, 2000 concurrent retirements, 10000 worker packets\n";
}
