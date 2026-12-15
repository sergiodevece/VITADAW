#include "vitadaw/platform/host/InsertExchange.h"
#include <iostream>
#include <stdexcept>
#include <array>
#include <limits>
#include <thread>

namespace {
using namespace vitadaw::platform::host;
void check(bool b) { if (!b) throw std::runtime_error("exchange invariant"); }

void run() {
    // At 8 kHz the fixed 4*32 look-ahead dominates the 10 ms floor.
    InsertExchange queue(8000,32,2,0);
    check(queue.delay()==128);
    float a[32]{}, b[32]{}, x[32]{}, y[32]{};
    const float* in[]{a,b};
    float* out[]{x,y};
    int resets=0, changes=0, sample=0;
    for (int block=0;block<500;++block) {
        const int n=1+(block*19)%32;
        const bool reset=block==0 || block==207;
        if (reset) sample=0;
        for (int i=0;i<n;++i) {
            a[i]=static_cast<float>(sample+i+1);
            b[i]=-a[i];
        }
        queue.parameter({{7},.5f,0});
        queue.process(in,out,n,reset);
        for (int i=0;i<n;++i) {
            const auto v=sample+i<128 ? 0.f : (sample+i-128+1)*.5f;
            check(x[i]==v && y[i]==-v);
        }
        check(queue.work(out,[&](int size,bool fresh,auto controls) {
            if (fresh) ++resets;
            if (controls.size()!=1 || controls[0].parameter.value!=7 ||
                controls[0].preparedValue!=.5f || size!=n) throw std::runtime_error("events");
            ++changes;
            for (int i=0;i<size;++i) { x[i]*=.5f; y[i]*=.5f; }
            return true;
        }));
        sample+=n;
        check(queue.ready() && queue.idle());
    }
    check(resets==2 && changes==500);

    // A real concurrent producer and consumer, with the consumer allowed
    // to lag up to two blocks. Force wraparound of PCM and event queues.
    {
        InsertExchange overlap(8000,32,2,0);
        std::atomic<int> done{};
        std::jthread worker([&](std::stop_token stop) {
            float u[32]{}, v[32]{};
            float* scratch[]{u,v};
            int blocks=0;
            while (!stop.stop_requested() && overlap.ready()) {
                const auto work=overlap.work(scratch,[&](int size,bool fresh,auto controls) {
                    const auto value=static_cast<float>(blocks+1);
                    if (size!=32 || fresh!=(blocks==0) || controls.size()!=1 ||
                        controls[0].parameter.value!=3 || controls[0].preparedValue!=value ||
                        u[0]!=value || v[31]!=-value) return false;
                    for (int i=0;i<32;++i) { u[i]*=.5f; v[i]*=.5f; }
                    return true;
                });
                if (work) done.store(++blocks);
                else std::this_thread::yield();
            }
        });
        for (int n=0;n<8192;++n) {
            while (done.load()<n-2 && overlap.ready()) std::this_thread::yield();
            check(overlap.ready());
            const auto value=static_cast<float>(n+1);
            std::fill_n(a,32,value); std::fill_n(b,32,-value);
            overlap.parameter({{3},value,0});
            overlap.process(in,out,32,n==0);
            const auto expected=n<4 ? 0.f : (value-4)*.5f;
            for (int i=0;i<32;++i) check(x[i]==expected && y[i]==-expected);
        }
        while (!overlap.idle() && overlap.ready()) std::this_thread::yield();
        check(overlap.ready());
    }

    InsertExchange overflow(8000,32,2,0);
    for (int i=0;i<1025;++i) overflow.parameter({{4},.5f,0});
    check(!overflow.ready());
    InsertExchange fail(8000,32,2,11);
    for (int i=0;i<5;++i) fail.process(in,out,32,false);
    check(!fail.ready() && x[11]==a[0] && y[11]==b[0]); // aligned dry on deadline miss
    InsertExchange nan(8000,32,2,0);
    nan.process(in,out,32,false);
    nan.work(out,[&](int,bool,auto) { x[0]=std::numeric_limits<float>::quiet_NaN(); return true; });
    check(!nan.ready());
    InsertExchange error(8000,32,2,0);
    error.process(in,out,32,false);
    error.work(out,[](int,bool,auto) -> bool { throw std::runtime_error("worker"); });
    check(!error.ready());
}
}
int main() try {
    run();
    std::cout << "PASS hosted effect exchange\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
