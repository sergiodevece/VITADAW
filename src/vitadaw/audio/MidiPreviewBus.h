#pragma once
#include "vitadaw/audio/AudioBlockView.h"
#include "vitadaw/midi/MidiPort.h"
#include "vitadaw/tracks/AudioTrack.h"
#include <map>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <stdexcept>
#include <thread>
#include <vector>

namespace vitadaw::audio {

// Optional monitor instrument. The editor prepares a single immutable event
// schedule in device frames OR starts a live keyboard. Neither path owns a
// device or writes to project media. The device is the only voice-state writer.
class MidiPreview final {
public:
    using Frame = std::uint64_t;
    static constexpr std::size_t voices=16;
    static constexpr std::size_t queueCapacity=256;
    static constexpr std::size_t maxEvents=8192;

    struct Strike {
        int key{},velocity{},channel{};
    };
    struct Note {
        Frame start{},end{}; // [start, end), relative to editor play
        Strike strike;
    };
    enum class State { playing, complete, lostEvent, formatChanged, polyphony };
    static_assert(std::atomic<Frame>::is_always_lock_free);
    static_assert(std::atomic<State>::is_always_lock_free);

    // Empty schedule selects live input. Allocation, tuning and density
    // checks are complete before the control thread publishes this object.
    explicit MidiPreview(double rate,std::vector<Note> notes={})
        : rate_(rate),notes_(std::move(notes)) {
        if(!(rate>=8000 && rate<=384000) || notes_.size()>maxEvents)
            throw std::invalid_argument("Unsupported MIDI preview format");
        for (int i=0;i<128;++i) {
            const auto hz=440.*std::exp2((i-69)/12.);
            step_[i]=hz<rate*.5 ? std::numbers::pi_v<double>*2.*hz/rate : 0.;
        }
        std::sort(notes_.begin(),notes_.end(),[](const auto& a,const auto& b){return a.start<b.start;});
        std::array<Frame,voices> freeAt{};
        for(const auto& n:notes_) {
            if(!valid(n.strike) || n.strike.velocity==0 || n.end<=n.start ||
               n.end-n.start<3 || n.end>rate_*3600.*12)
                throw std::invalid_argument("Invalid or unplayable preview note");
            auto end=std::min_element(freeAt.begin(),freeAt.end());
            if(*end>n.start) throw std::invalid_argument("Preview supports 16 simultaneous voices");
            *end=n.end;
            last_=std::max(last_,n.end);
        }
        release_=static_cast<Frame>(rate_*.004);
    }

    [[nodiscard]] State state() const noexcept { return state_.load(); }
    [[nodiscard]] double positionSeconds() const noexcept {
        return static_cast<double>(published_.load())/rate_;
    }
    void lostEvent() noexcept { state_.store(State::lostEvent); }

    // One explicitly serialised MIDI producer. On overflow invalidate the
    // whole audition; silently dropping a note-off could leave a stuck voice.
    bool push(Strike s) noexcept {
        if(!notes_.empty() || state()!=State::playing) return false;
        const auto w=written_.load(std::memory_order_relaxed);
        if(!valid(s) || w-read_.load(std::memory_order_acquire)>=queueCapacity) {
            lostEvent(); return false;
        }
        events_[w%queueCapacity]=s;
        written_.store(w+1,std::memory_order_release);
        return true;
    }

    // Serial audio callback only. Incoming keyboard events latch on block
    // boundaries, scheduled note edges use individual device frame positions.
    void render(AudioBlockView out,double rate) noexcept {
        if(state()!=State::playing || out.frameCount==0) return;
        if(!out.isValid() || out.channelCount>2 || rate!=rate_ ||
           !out.channels[0] || (out.channelCount==2 && !out.channels[1])) {
            state_.store(State::formatChanged); return;
        }
        if(notes_.empty()) {
            auto r=read_.load(std::memory_order_relaxed);
            const auto bound=written_.load(std::memory_order_acquire);
            for(;r<bound;++r) {
                const auto e=events_[r%queueCapacity];
                // A re-strike releases only the matching MIDI key/channel.
                for (auto& v:active_)
                    if (v.end>frame_ && v.key==e.key && v.channel==e.channel)
                        v.end=std::min(v.end,frame_+release_);
                // Cap an unmatched key in case the physical controller vanishes.
                if (e.velocity && !startVoice(e,frame_+static_cast<Frame>(rate_*30.))) return;
            }
            read_.store(r,std::memory_order_release);
        }
        for(std::size_t i=0;i<out.frameCount;++i) {
            while(next_<notes_.size() && notes_[next_].start==frame_) {
                const auto& n=notes_[next_++];
                if(!startVoice(n.strike,n.end)) return;
            }
            double mix{};
            for(auto& v:active_) {
                if(v.end<=frame_) continue;
                const auto edge=std::min(frame_-v.start,v.end-frame_-1);
                const auto shape=std::min(1.,static_cast<double>(edge)/v.taper);
                mix+=std::sin(v.phase)*shape*v.amplitude;
                v.phase+=step_[v.key];
                if(v.phase>=std::numbers::pi_v<double>*2.) v.phase-=std::numbers::pi_v<double>*2.;
            }
            if(mix!=0.) {
                // Add only as much as the existing output can accommodate.
                // Never clamp a hot master or change an idle backing sample.
                for(std::size_t c=0;c<out.channelCount;++c) {
                    auto& dry=out.channels[c][i];
                    if(std::abs(dry)<1.f)
                        dry=std::clamp(dry+static_cast<float>(mix),-1.f,1.f);
                }
            }
            ++frame_;
            if(!notes_.empty() && frame_>=last_) {
                state_.store(State::complete);
                break;
            }
        }
        published_.store(frame_);
    }

private:
    struct Voice {
        Frame start{},end{};
        double phase{},amplitude{},taper{};
        int key{},channel{};
    };
    bool valid(Strike s) const noexcept {
        return s.key>=0 && s.key<128 && step_[s.key]>0 && s.channel>=1 &&
            s.channel<=16 && s.velocity>=0 && s.velocity<=127;
    }
    bool startVoice(Strike s,Frame end) noexcept {
        for(auto& v:active_) if(v.end<=frame_) {
            v={frame_,end,0.,s.velocity*(.045/127.),std::min<double>(release_,(end-frame_)*.5),s.key,s.channel};
            return true;
        }
        state_.store(State::polyphony);
        return false;
    }

    const double rate_;
    std::vector<Note> notes_;
    std::array<double,128> step_{};
    std::array<Voice,voices> active_{};
    std::array<Strike,queueCapacity> events_{};
    std::size_t next_{};
    Frame frame_{},last_{},release_{};
    alignas(64) std::atomic<Frame> written_{};
    alignas(64) std::atomic<Frame> read_{};
    std::atomic<Frame> published_{};
    std::atomic<State> state_{State::playing};
};

// The control thread owns the instrument. Retire only after unlinking it
// from MIDI input and waiting here for any in-flight device callback. The
// audio thread never waits, allocates, releases objects or takes a mutex.
class MidiPreviewBus final {
    static_assert(std::atomic<MidiPreview*>::is_always_lock_free);
    static_assert(std::atomic<unsigned>::is_always_lock_free);
public:
    // All map access, external activation and retirement are UI-only.
    // Prepared plans retain their independent endpoint through publication.
    [[nodiscard]] std::shared_ptr<midi::Port> midiPort(tracks::TrackId id) {
        std::erase_if(ports_, [](const auto& pair) { return pair.second.port.expired(); });
        auto& entry = ports_[id];
        auto port = entry.port.lock();
        if (!port) {
            port = std::make_shared<midi::Port>();
            entry.port = port;
        }
        return port;
    }
    void connect(tracks::TrackId id, std::uint64_t grant, std::unique_ptr<midi::External> owned) {
        auto port = midiPort(id);
        auto& entry = ports_.at(id);
        port->detach();
        entry.device = std::move(owned);
        entry.grant = grant;
        if (entry.device) port->attach(grant, *entry.device);
    }
    [[nodiscard]] midi::External* connected(tracks::TrackId id, std::uint64_t grant) noexcept {
        const auto it = ports_.find(id);
        return it != ports_.end() && grant && grant == it->second.grant
            ? it->second.device.get() : nullptr;
    }
    bool attach(MidiPreview& preview) noexcept {
        MidiPreview* empty=nullptr;
        return active_.compare_exchange_strong(empty,&preview);
    }
    bool attached(const MidiPreview& preview) const noexcept { return active_.load()==&preview; }
    void invalidate() noexcept { active_.store(nullptr); }
    void detach(MidiPreview& preview) noexcept {
        auto* expected=&preview;
        active_.compare_exchange_strong(expected,nullptr);
        while(readers_.load()!=0) std::this_thread::yield();
    }
    void render(AudioBlockView out,double rate) noexcept {
        if(!active_.load()) return;
        readers_.fetch_add(1);
        if(auto* p=active_.load()) p->render(out,rate);
        readers_.fetch_sub(1);
    }
private:
    struct Entry {
        std::weak_ptr<midi::Port> port;
        std::uint64_t grant{};
        std::unique_ptr<midi::External> device;
        ~Entry() { if (auto p = port.lock()) p->detach(); }
    };
    std::map<tracks::TrackId, Entry> ports_;
    std::atomic<MidiPreview*> active_{nullptr};
    std::atomic<unsigned> readers_{};
};

} // namespace vitadaw::audio
