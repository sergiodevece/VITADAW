#pragma once
#include "vitadaw/audio/DspFramePosition.h"
#include "vitadaw/midi/MidiPort.h"
#include "vitadaw/processors/IAudioProcessor.h"

#include <numbers>
#include <stdexcept>

namespace vitadaw::midi {
struct Scheduled {
    audio::exact::Position at;
    Message message;
};

// Seek checkpoints avoid replaying a complete sequence on any audio callback.
// Positive velocity is pressed, negative is held only by sustain.
struct Chase {
    struct Channel {
        std::array<std::int8_t, 128> notes{};
        std::array<std::int8_t, 128> cc{};
        int bend{-1};
        Channel() noexcept { cc.fill(-1); }
        void pedalUp() noexcept { for (auto& n : notes) if (n < 0) n = 0; }
    };
    std::array<Channel, 16> channels;
    void apply(Message m) noexcept {
        auto& channel = channels[m.channel - 1];
        if (m.kind != Message::Kind::control) {
            auto& v = channel.notes[m.number];
            if (m.kind == Message::Kind::on) v = static_cast<std::int8_t>(m.value);
            else if (channel.cc[64] >= 64 && v > 0) v = static_cast<std::int8_t>(-v);
            else if (channel.cc[64] < 64) v = 0;
        } else if (m.number == pitchBend) channel.bend = m.value;
        else if (m.number == 120 || m.number == 123) channel.notes.fill(0);
        else if (m.number == 121) {
            channel.cc.fill(-1);
            channel.bend = -1;
            channel.pedalUp();
        } else {
            channel.cc[m.number] = static_cast<std::int8_t>(m.value);
            if (m.number == 64 && m.value < 64) channel.pedalUp();
        }
    }
    template<class Emit> void emit(Emit send) const noexcept {
        for (int c = 1; c <= 16; ++c) {
            const auto& channel = channels[c - 1];
            if (channel.bend >= 0) send(Message{Message::Kind::control, c, pitchBend, channel.bend});
            for (int i = 0; i != 128; ++i)
                if (channel.cc[i] >= 0) send(Message{Message::Kind::control, c, i, channel.cc[i]});
            for (int i = 0; i != 128; ++i) {
                const auto velocity = channel.notes[i];
                if (velocity) send(Message{Message::Kind::on, c, i, std::abs(int(velocity))});
                if (velocity < 0) send(Message{Message::Kind::off, c, i, 0});
            }
        }
    }
};

struct Schedule {
    static constexpr std::size_t stride = 256;
    timeline::SampleRate projectRate;
    timeline::ProjectFrameCount duration;
    std::vector<Scheduled> events;
    std::vector<Chase> checkpoints;
    std::shared_ptr<const musical::PreparedMusicalTimeMap> tempo;
    std::shared_ptr<OfflineExternal> offline;
    std::shared_ptr<Port> port;
    Sound sound{};
    bool muted{};
    std::uint64_t grant{};
    [[nodiscard]] std::size_t bytes() const noexcept {
        return sizeof(*this) + events.capacity()*sizeof(Scheduled) +
            checkpoints.capacity()*sizeof(Chase) + sizeof(Port) +
            (tempo ? musical::PreparedMusicalTimeMap::memoryBudget : 0);
    }
};

[[nodiscard]] inline std::shared_ptr<const Schedule> prepare(
    const Region& r, const musical::MusicalTimeMap& map, timeline::SampleRate projectRate,
    std::shared_ptr<Port> port = {}) {
    if (!r.valid()) throw std::invalid_argument("Invalid MIDI region or overlapping transformed notes");
    auto compiled = musical::PreparedMusicalTimeMap::compile(map, projectRate);
    if (!compiled) throw std::invalid_argument("MIDI time map unsupported");
    auto s = std::make_shared<Schedule>();
    s->projectRate = projectRate;
    s->duration = r.duration(map, projectRate);
    s->port = std::move(port);
    s->sound = r.sound;
    s->muted = r.muted;
    s->grant = r.liveGrant;
    s->events.reserve(r.notes.size()*2 + r.controls.size() + 16);
    const auto add = [&](Tick tick, Message message) {
        const auto position = compiled.value->exactProjectFrameAtTick({tick});
        if (!position) throw std::invalid_argument("Unsupported MIDI time");
        s->events.push_back({position.value, message});
    };
    for (auto note : r.notes) {
        const auto n = r.playback(note);
        add(n.start, {Message::Kind::on, n.channel, n.key, n.velocity});
        add(n.end, {Message::Kind::off, n.channel, n.key, 0});
    }
    std::array<bool,16> sustain{};
    for (const auto& c : r.controls) {
        add(c.tick + r.delay, {Message::Kind::control, c.channel, c.number, c.value});
        if (c.number == 64 && c.value >= 64) sustain[c.channel-1] = true;
    }
    const auto end = r.endTick();
    for (int c = 1; c <= 16; ++c)
        if (sustain[c-1]) add(end, {Message::Kind::control, c, 64, 0});
    std::stable_sort(s->events.begin(), s->events.end(), [](const Scheduled& a, const Scheduled& b) {
        const auto cmp = audio::exact::comparePositions(a.at, b.at);
        return cmp < 0 || (cmp == 0 && a.message.kind < b.message.kind);
    });
    Chase chase;
    s->checkpoints.reserve(s->events.size()/Schedule::stride);
    std::size_t count{};
    for (const auto& e : s->events) {
        chase.apply(e.message);
        if (++count % Schedule::stride == 0) s->checkpoints.push_back(chase);
    }
    if (r.sound == Sound::heritage) s->tempo = std::move(compiled.value);
    return s;
}

class Sine final {
    struct Voice {
        int key{}, channel{};
        double phase{}, amplitude{}, env{};
        bool released{}, held{};
        std::uint64_t order{};
    };
    struct Channel {
        bool sustain{};
        double pitch{1.}, level{1.}, expression{1.}, pan{};
    };
    std::array<Voice, 32> voices_{};
    std::array<Channel, 16> channels_{};
    std::array<double, 128> pitch_{};
    double edge_{};
    std::uint64_t next_{};
public:
    explicit Sine(double rate) noexcept : edge_(1./(.004 * rate)) {
        for (std::size_t i = 0; i < pitch_.size(); ++i)
            pitch_[i] = 2.*std::numbers::pi*440.*std::exp2((double(i)-69.)/12.) / rate;
    }
    void reset() noexcept { voices_ = {}; channels_ = {}; next_ = 0; }
    void receive(Message m) noexcept {
        auto& c = channels_[m.channel - 1];
        if (m.kind == Message::Kind::control) {
            switch (m.number) {
                case pitchBend: c.pitch = std::exp2((m.value-8192) / (8192.*6.)); return;
                case 7: c.level = m.value / 127.; return;
                case 10: c.pan = (m.value-64) / (m.value >= 64 ? 63. : 64.); return;
                case 11: c.expression = m.value / 127.; return;
                case 64: c.sustain = m.value >= 64; break;
                case 121: c = {}; break;
                case 120: case 123: break;
                default: return;
            }
            for (auto& v : voices_) if (v.channel == m.channel) {
                if (m.number == 120) v = {};
                else if (m.number == 123 || (v.held && !c.sustain)) v.released = true;
            }
            return;
        }
        for (auto& v : voices_) if (v.channel == m.channel && v.key == m.number && !v.released) {
            v.held = c.sustain && m.kind == Message::Kind::off;
            v.released = !v.held;
        }
        if (m.kind == Message::Kind::off) return;
        // Steal the oldest voice only when all 32 voices are occupied.
        auto& slot = *std::min_element(voices_.begin(), voices_.end(),
            [](const Voice& a, const Voice& b) { return a.order < b.order; });
        slot = {m.number, m.channel, 0., .045*m.value/127., 0., false, false, ++next_};
    }
    void render(float* l, float* r, std::size_t frames) noexcept {
        for (auto& v : voices_) if (v.channel != 0) {
            const auto& c = channels_[v.channel - 1];
            const auto step = pitch_[v.key] * c.pitch;
            const auto amp = step < std::numbers::pi ? v.amplitude * c.level * c.expression : 0.;
            for (std::size_t i = 0; i < frames; ++i) {
                const auto sample = std::sin(v.phase) * amp * v.env;
                l[i] += static_cast<float>(sample * (1.-std::max(0., c.pan)));
                r[i] += static_cast<float>(sample * (1.+std::min(0., c.pan)));
                v.phase += step;
                if (v.phase >= 2.*std::numbers::pi) v.phase -= 2.*std::numbers::pi;
                if (!v.released) v.env = std::min(1., v.env + edge_);
                else if ((v.env -= edge_) <= 0.) { v = {}; break; }
            }
        }
    }
};

class Instrument final {
    using Discontinuity = processors::TemporalDiscontinuity;
    std::shared_ptr<const Schedule> schedule_;
    Port* port_{};
    double rate_{};
    Sine sine_;
    std::array<Edge, maxEdges> edges_{};
    std::size_t next_{};
    std::uint64_t generation_{};
    bool fresh_{true}, failed_{};
    OfflineExternal* offline_{};

    void silence() noexcept {
        if (schedule_->sound == Sound::sine) sine_.reset();
        else if (port_) port_->visit(schedule_->grant, [](External& external){ external.reset(); });
    }
    [[nodiscard]] Playhead playhead(const audio::DspFramePosition& pos) const noexcept {
        const auto& tempo = *schedule_->tempo;
        const auto sig = tempo.timeSignatureAt(pos.exactPosition()).value;
        const auto seconds = pos.approximate() / schedule_->projectRate.hertz();
        return {rate_, seconds, tempo.quarterNotePositionAt(timeline::Seconds{seconds}).value.value,
                tempo.tempoAt(pos.exactPosition()).value.value, int(sig.numerator), int(sig.denominator)};
    }
public:
    explicit Instrument(std::shared_ptr<const Schedule> schedule, timeline::SampleRate rate,
                        processors::ProcessingMode mode = processors::ProcessingMode::realtime)
        : schedule_(std::move(schedule)),
          port_(mode == processors::ProcessingMode::realtime ? schedule_->port.get() : nullptr),
          rate_(rate.hertz()), sine_(rate_), generation_(port_ ? port_->generation() : 0) {
        if (mode == processors::ProcessingMode::offline && schedule_->sound == Sound::heritage && !schedule_->muted) {
            if (!schedule_->offline || !schedule_->offline->acquire(rate_))
                throw std::invalid_argument("Offline Heritage instance is unavailable");
            offline_ = schedule_->offline.get();
        }
    }
    Instrument(const Instrument&) = delete;
    Instrument& operator=(const Instrument&) = delete;
    ~Instrument() { if (offline_) offline_->release(); }
    [[nodiscard]] bool failed() const noexcept { return failed_; }
    [[nodiscard]] processors::ProcessingFrameCount latency() const noexcept {
        return {!offline_ && schedule_->sound == Sound::heritage && schedule_->grant && !schedule_->muted
                ? externalDelay : 0U};
    }
    void reset() noexcept {
        silence();
        if (port_) port_->discard();
        fresh_ = true;
    }

    // Only the serial audio consumer touches the voice state and event index.
    // Positions are the engine's exact DSP coordinates, already split at wraps.
    void render(float* l, float* r, const audio::DspFramePosition* positions,
                std::size_t frames, Discontinuity discontinuity) noexcept {
        if (frames == 0) return;
        const auto& s = *schedule_;
        if (s.muted) { if (port_) port_->discard(); return; }
        std::size_t count{};
        bool overflow{};
        const auto emit = [&](Message m, std::size_t offset = 0) {
            if (count < edges_.size()) edges_[count++] = {offset, m};
            else overflow = true;
        };
        bool panic{};
        if (port_) {
            const auto generation = port_->generation();
            panic = generation != generation_;
            generation_ = generation;
        }
        // A wrap changes musical position while device time remains continuous.
        // Reset Heritage voices in its queued job, after the previous pass has
        // rendered. A simultaneous panic or hard restart still retires all PCM.
        const bool orderedWrap = !fresh_ && !panic && s.sound == Sound::heritage &&
                                 discontinuity == Discontinuity::loopWrap;
        if (fresh_ || discontinuity != Discontinuity::continuous || panic) {
            if (!orderedWrap) silence();
            if (port_ && (panic || !fresh_)) port_->discard();
            fresh_ = false;
            const auto start = positions[0].exactPosition();
            next_ = static_cast<std::size_t>(std::lower_bound(s.events.begin(), s.events.end(), start,
                [](const Scheduled& e, auto t){return audio::exact::comparePositions(e.at,t) < 0;}) - s.events.begin());
            if (!panic && next_ > 0) {
                const auto checkpoint = next_ / Schedule::stride;
                Chase state;
                if (checkpoint) state = s.checkpoints[checkpoint - 1];
                for (auto i = checkpoint*Schedule::stride; i < next_; ++i) state.apply(s.events[i].message);
                state.emit(emit);
            }
        }
        if (port_) port_->drain([&](Message m){ emit(m); });
        // Causal placement at the first device sample at or beyond this tick.
        std::size_t from{};
        while (next_ < s.events.size() &&
               audio::exact::comparePositions(s.events[next_].at, positions[frames-1].exactPosition()) <= 0) {
            const auto& event = s.events[next_++];
            from = static_cast<std::size_t>(std::lower_bound(positions + from, positions + frames, event.at,
                [](const auto& pos, auto t){return audio::exact::comparePositions(pos.exactPosition(), t) < 0;}) - positions);
            emit(event.message, from);
        }
        if (overflow) { failed_ = true; silence(); return; }
        if (s.sound == Sound::heritage) {
            auto timing = playhead(positions[0]);
            timing.loopWrap = orderedWrap;
            if (offline_) {
                if (!offline_->process(l, r, frames, timing, {edges_.data(), count}))
                    failed_ = true;
            } else if (port_) port_->visit(s.grant, [&](External& external) {
                external.process(l, r, frames, timing, {edges_.data(), count});
            });
            return;
        }
        from = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const auto& edge = edges_[i];
            sine_.render(l + from, r + from, edge.offset - from);
            sine_.receive(edge.message);
            from = edge.offset;
        }
        sine_.render(l + from, r + from, frames - from);
    }
};
} // namespace vitadaw::midi
