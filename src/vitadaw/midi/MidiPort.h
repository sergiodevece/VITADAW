#pragma once
#include "vitadaw/midi/MidiRegion.h"
#include <atomic>
#include <memory>
#include <span>
#include <thread>

namespace vitadaw::midi {

struct Message {
    enum class Kind : std::uint8_t { off, control, on };
    Kind kind{};
    int channel{}, number{}, value{};
    [[nodiscard]] bool valid() const noexcept {
        if (kind == Kind::control) return Control{0, number, value, channel}.valid();
        return channel >= 1 && channel <= 16 && number >= 0 && number <= 127 &&
               ((kind == Kind::on && value > 0 && value <= 127) ||
                (kind == Kind::off && value == 0));
    }
};
struct Edge {
    std::size_t offset{};
    Message message;
};
struct Playhead {
    double rate{}, seconds{}, quarterNote{}, bpm{};
    int numerator{4}, denominator{4};
    // Ordered with the first post-wrap block, not a transport stop.
    bool loopWrap{};
};
inline constexpr std::size_t maxEdges = 512;
inline constexpr std::size_t externalDelay = 2048;

// Exclusive render lease per captured state. A snapshot can serve a sequence
// of stem jobs, but concurrent jobs must capture separate plugin instances.
class OfflineExternal {
public:
    virtual ~OfflineExternal() = default;
    [[nodiscard]] virtual double sampleRate() const noexcept = 0;
    [[nodiscard]] bool acquire(double rate) noexcept {
        if (leased_.test_and_set(std::memory_order_acquire)) return false;
        if (begin(rate)) return true;
        release();
        return false;
    }
    void release() noexcept { leased_.clear(std::memory_order_release); }
    [[nodiscard]] virtual bool process(float*, float*, std::size_t, Playhead,
                                       std::span<const Edge>) noexcept = 0;
private:
    virtual bool begin(double) noexcept = 0;
    std::atomic_flag leased_ = ATOMIC_FLAG_INIT;
};

// The bridge is a bounded PCM/event exchange. No JUCE/VST calls, GUI lifetime,
// or filesystem access on this side of the audio callback.
class External {
public:
    virtual ~External() = default;
    [[nodiscard]] virtual bool available() const noexcept { return true; }
    [[nodiscard]] virtual std::shared_ptr<OfflineExternal> snapshot(double) { return {}; }
    virtual void reset() noexcept = 0;
    virtual void process(float*, float*, std::size_t, Playhead, std::span<const Edge>) noexcept = 0;
};

class Port final {
public:
    static constexpr std::size_t capacity = 128;
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
    static_assert(std::atomic<External*>::is_always_lock_free);

    // One serial MIDI producer. Invalidation on overload is preferable to a
    // dropped note-off. Panic may be issued concurrently by the GUI.
    bool push(Message m) noexcept {
        const auto w = written_.load(std::memory_order_relaxed);
        if (!m.valid() || w - read_.load(std::memory_order_acquire) >= capacity) {
            panic();
            return false;
        }
        queue_[w % capacity] = m;
        written_.store(w + 1, std::memory_order_release);
        return true;
    }
    void panic() noexcept { generation_.fetch_add(1); }
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_.load(); }

    // Audio consumer only. A panic discards events preceding the reset.
    void discard() noexcept { read_.store(written_.load(std::memory_order_acquire), std::memory_order_release); }
    template<class Emit> void drain(Emit emit) noexcept {
        auto r = read_.load(std::memory_order_relaxed);
        const auto end = written_.load(std::memory_order_acquire);
        for (; r < end; ++r) emit(queue_[r % capacity]);
        read_.store(r, std::memory_order_release);
    }

    // The UI replaces and destroys devices only after all borrowed callbacks
    // have returned. Each grant belongs to one explicit activation and is never
    // deserialised. Duplicate track IDs in another project cannot acquire it.
    void attach(std::uint64_t grant, External& target) noexcept {
        detach();
        grant_.store(grant);
        external_.store(&target);
    }
    void detach() noexcept {
        external_.store(nullptr);
        while (readers_.load() != 0) std::this_thread::yield();
        grant_.store(0);
    }
    // Called only by the UI producer that owns attach/detach and the device.
    [[nodiscard]] External* controlExternal(std::uint64_t grant) const noexcept {
        return grant && grant == grant_.load() ? external_.load() : nullptr;
    }
    template<class Action>
    void visit(std::uint64_t grant, Action action) noexcept {
        if (!grant || !external_.load()) return;
        readers_.fetch_add(1);
        if (auto* p = external_.load(); p && grant == grant_.load()) action(*p);
        readers_.fetch_sub(1);
    }
private:
    std::array<Message, capacity> queue_{};
    alignas(64) std::atomic<std::uint64_t> written_{};
    alignas(64) std::atomic<std::uint64_t> read_{};
    std::atomic<std::uint64_t> generation_{}, grant_{}, readers_{};
    std::atomic<External*> external_{};
};
} // namespace vitadaw::midi
