#pragma once

#include "vitadaw/processors/IAudioProcessor.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <span>
#include <stdexcept>
#include <vector>

namespace vitadaw::platform::host {

// One device writer and one serial plug-in worker. All SDK calls (including
// reset and parameter writes) take place on that worker. The deadline is a
// fixed number of frames, independent of how the engine subdivides a block.
// A fault latches until reactivation. Only the device touches the dry ring
// so it can keep the *same* delay even if a failed worker is still running.
class InsertExchange final {
    using Frame = std::uint64_t;
    using Event = processors::PreparedParameterEvent;
    static constexpr std::size_t eventCapacity = 1024;
    struct Block {
        std::uint16_t size{}, controls{};
        bool reset{};
    };
    static_assert(std::atomic<Frame>::is_always_lock_free);
    static_assert(std::atomic<bool>::is_always_lock_free);

public:
    InsertExchange(double rate, int block, int channels, int latency)
        : block_(block), channels_(channels) {
        if (!(rate >= 8000 && rate <= 384000) || block < 1 || block > 16384 ||
            (channels != 1 && channels != 2) || latency < 0 || latency > rate * 2)
            throw std::invalid_argument("Unsupported real-time insert format");
        lead_ = static_cast<Frame>(std::max(block * 4, static_cast<int>(std::ceil(rate * .010))));
        delay_ = lead_ + static_cast<Frame>(latency);
        capacity_ = lead_ + 2 * block;
        blocks_.resize(capacity_);
        input_.resize(capacity_ * channels_);
        wet_.resize(capacity_ * channels_);
        dry_.resize((delay_ + block) * channels_);
    }

    [[nodiscard]] Frame delay() const noexcept { return delay_; }
    [[nodiscard]] bool ready() const noexcept { return healthy_.load(std::memory_order_acquire); }
    [[nodiscard]] bool idle() const noexcept {
        return submitted_.load(std::memory_order_acquire) == rendered_.load(std::memory_order_acquire);
    }
    void fail() noexcept { healthy_.store(false, std::memory_order_release); }
    [[nodiscard]] std::size_t bytes() const noexcept {
        return sizeof(*this) + sizeof(Block) * blocks_.capacity() +
            sizeof(float) * (input_.capacity() + wet_.capacity() + dry_.capacity());
    }

    // Audio thread. The engine submits boundary events before the matching block.
    void parameter(Event event) noexcept {
        if (!ready()) return;
        if (nextEvent_ - consumedEvents_.load(std::memory_order_acquire) >= eventCapacity) {
            fail();
            return;
        }
        events_[nextEvent_++ % eventCapacity] = event;
        ++pending_;
    }

    // The calling adapter has already verified the channel pointers and lengths.
    void process(const float* const* input, float* const* output, int size, bool reset) noexcept {
        if (size <= 0 || size > block_) { fail(); return; }
        const auto start = deviceCursor_;
        const auto end = start + size;
        if (reset) epoch_ = start;
        if (end > lead_ && rendered_.load(std::memory_order_acquire) < end - lead_) fail();
        const bool active = ready();
        if (active) blocks_[start % capacity_] = {static_cast<std::uint16_t>(size), pending_, reset};
        pending_ = 0;
        for (int i = 0; i < size; ++i) {
            const auto time = start + i;
            for (int c = 0; c < channels_; ++c) {
                const auto x = input[c][i];
                const auto finite = std::isfinite(x) ? x : 0.f;
                const auto stride = delay_ + block_;
                dry_[stride * c + time % stride] = finite;
                if (active) input_[offset(c, time)] = finite;
                output[c][i] = time - epoch_ < delay_ ? 0.f :
                    active ? wet_[offset(c, time - lead_)] :
                             dry_[stride * c + (time - delay_) % stride];
            }
        }
        deviceCursor_ = end;
        if (active) submitted_.store(end, std::memory_order_release);
    }

    // Worker thread. Consume complete graph subblocks, preserving event and
    // discontinuity boundaries even if the device has queued several at once.
    template<class Process>
    bool work(float* const* scratch, Process&& process) noexcept try {
        if (!ready()) return false;
        const auto start = rendered_.load(std::memory_order_relaxed);
        if (submitted_.load(std::memory_order_acquire) == start) return false;
        const auto block = blocks_[start % capacity_];
        auto first = consumedEvents_.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < block.controls; ++i)
            controls_[i] = events_[(first + i) % eventCapacity];
        consumedEvents_.store(first + block.controls, std::memory_order_release);
        for (int c = 0; c < channels_; ++c)
            for (int i = 0; i < block.size; ++i)
                scratch[c][i] = input_[offset(c, start + i)];
        if (!process(block.size, block.reset, std::span<const Event>{controls_.data(),block.controls})) {
            fail();
            return false;
        }
        for (int c = 0; c < channels_; ++c) {
            for (int i = 0; i < block.size; ++i) {
                const auto sample = scratch[c][i];
                if (!std::isfinite(sample)) { fail(); return false; }
                wet_[offset(c, start + i)] = sample;
            }
        }
        rendered_.store(start + block.size, std::memory_order_release);
        return true;
    } catch (...) {
        fail();
        return false;
    }

private:
    [[nodiscard]] Frame offset(int c, Frame t) const noexcept {
        return c * capacity_ + t % capacity_;
    }

    const int block_, channels_;
    Frame lead_{}, delay_{}, capacity_{};
    std::vector<Block> blocks_;
    std::vector<float> input_, wet_, dry_;
    std::array<Event, eventCapacity> events_{}, controls_{};
    std::atomic<bool> healthy_{true};
    alignas(64) std::atomic<Frame> submitted_{};
    Frame deviceCursor_{}, epoch_{}, nextEvent_{};
    std::uint16_t pending_{};
    alignas(64) std::atomic<Frame> rendered_{}, consumedEvents_{};
};
} // namespace vitadaw::platform::host
