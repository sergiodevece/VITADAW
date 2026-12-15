#include "vitadaw/platform/juce/StudioChannelModel.h"
#include <algorithm>
#include <cstdlib>
#include <iostream>

using namespace vitadaw;
using namespace platform::juce_adapter::console;
static void check(bool valid, const char* message) {
    if (!valid) {
        std::cerr << "FAIL " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

int main() {
    for (std::size_t n : {0, 1, 7, 8, 9, 16}) {
        processors::InsertChain chain;
        for (std::size_t i = 0; i < n; ++i)
            chain.processors.push_back({{31+i}, {"gain"}, {{{1}, -float(i)}}, {4,2}, i%2==1});
        check(canAddInsert(n) == (n < 8), "ordinary inserts stop at eight");
        check(!insertIndex(chain, {99}), "missing instance must not select a neighbour");
        const auto before = chain;
        for (std::size_t i = 0; i < n; ++i) {
            const auto id = chain.processors[i].id;
            check(insertIndex(chain, id) == i, "resolve actual instance including slots 9 to 16");
            check(moveIndex(chain, id, -1) == (i ? std::optional{i-1} : std::nullopt), "move up by ID");
            check(moveIndex(chain, id, 1) == (i+1<n ? std::optional{i+1} : std::nullopt), "move down by ID");
        }
        check(chain == before, "navigation cannot touch state");
        if (n >= 2) {
            std::reverse(chain.processors.begin(), chain.processors.end());
            check(insertIndex(chain, {31}) == n-1, "same type instances after reorder");
        }
    }

    const tracks::TrackId track{1};
    const routing::BusId bus{1};
    std::vector<routing::SendRoute> sends;
    for (unsigned i=0; i<9; ++i) {
        const auto tap = i%2 == 0 ? routing::SendTapPoint::postFaderPostPan : routing::SendTapPoint::preFaderPrePan;
        sends.push_back({{103+i*3}, track, {30+i}, tap, {{-float(i)}, i%3==1}});
        sends.push_back({{104+i*3}, bus, {30+i}, tap, {{-float(i)}, i%3==2}});
    }
    const auto before = sends;
    for (std::size_t page=0; page<3; ++page) {
        auto a=sendBank(sends,track,page);
        auto b=sendBank(sends,bus,page);
        check(a.page == page && a.count == 9 && a.pages() == 3, "three banks for nine sends");
        for (std::size_t i=0; i<4; ++i) {
            const auto k=page*4+i;
            check(a.ids[i].value == (k<9 ? 103+k*3 : 0), "track ID and empty slots");
            check(b.ids[i].value == (k<9 ? 104+k*3 : 0), "bus ID, independent of track");
        }
    }
    check(sends == before, "no navigation writes, including mute, destination, tap or level");
    check(sendBank(sends,processors::MasterTarget{},1).count==0, "master is not a send source");
    check(sendBank(sends,track,99).page==2, "stale bank request clamps");
    sends.erase(sends.begin());
    auto last = sendBank(sends,track,2);
    check(last.page==1 && last.ids[3].value==127, "deleted route cannot leave a phantom bank");
    check(sendBank({},track,2).page==0, "safe empty bank");
    for (unsigned i=9; i<=64; ++i) sends.push_back({{500+i},track,{30+i},{},{}});
    check(sendBank(sends,track,15).ids[3].value==564, "last of 64 sends remains addressable");
    std::cout << "PASS 0/1/7/8/9/16 inserts and ID-bound send banks up to 64\n";
}
