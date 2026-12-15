#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <thread>
#include <vector>

namespace vitadaw::audio {

// Optional listening endpoint *after* the master. No external DSP or SDK call
// runs in the device callback. One serial device callback, one worker. All
// storage is allocated before publication. This is intentionally not an insert
// in the project graph: neither captured material nor exports pass through it.
class MonitorPlayback final {
public:
    using Frame = std::uint64_t;
    enum class Status { ready, missedDeadline, invalidSignal, formatChanged, pluginFailed };
    static_assert(std::atomic<Frame>::is_always_lock_free);
    static_assert(std::atomic<Status>::is_always_lock_free);
    static_assert(std::atomic<bool>::is_always_lock_free);
    static_assert(std::atomic<float>::is_always_lock_free);

    MonitorPlayback(double rate, int block, int channelCount, int latency)
        : rate_(rate), block_(block), channels_(channelCount) {
        if (!std::isfinite(rate) || rate < 8000 || rate > 192000 || block < 16 || block > 4096 ||
            channelCount < 1 || channelCount > 2 || latency < 0 || latency > rate * 2)
            throw std::invalid_argument("Unsupported monitor format or latency");
        // At least three full callbacks of scheduling headroom after the
        // latest input block. The dry path also compensates the effect delay.
        lookahead_ = static_cast<Frame>(std::max(block * 4, static_cast<int>(std::ceil(rate * 0.035))));
        delay_ = lookahead_ + static_cast<Frame>(latency);
        capacity_ = delay_ + static_cast<Frame>(block * 2);
        dry_.resize(capacity_ * channels_);
        wet_.resize(capacity_ * channels_);
    }

    [[nodiscard]] Frame delay() const noexcept { return delay_; }
    [[nodiscard]] Frame lookahead() const noexcept { return lookahead_; }
    [[nodiscard]] Status status() const noexcept { return status_.load(); }
    void fail(Status reason) noexcept { status_.store(reason); }
    void setBypass(bool enabled) noexcept { bypass_.store(enabled); }
    [[nodiscard]] float peakHold() const noexcept { return peak_.load(std::memory_order_relaxed); }
    void resetPeak() noexcept { reset_.store(true,std::memory_order_relaxed); }
    [[nodiscard]] Frame rendered() const noexcept { return ready_.load(std::memory_order_acquire); }

    // Worker only. Read and write independent elements of the rings. Frames
    // are reclaimed by the device only after their processing deadline. On
    // any deadline miss the instance is retired instead of reusing stale PCM.
    template <class Processor>
    bool work(float* const* scratch, Processor&& process) noexcept {
        if (status() != Status::ready) return false;
        const auto start = ready_.load(std::memory_order_relaxed);
        const auto available = written_.load(std::memory_order_acquire) - start;
        if (!available) return false;
        const auto count = static_cast<int>(std::min<Frame>(block_, available));
        for (int c = 0; c < channels_; ++c)
            for (int i = 0; i < count; ++i)
                scratch[c][i] = dry_[offset(c, start + i)];
        try {
            if (!process(count)) { fail(Status::pluginFailed); return false; }
        } catch (...) {
            fail(Status::pluginFailed);
            return false;
        }
        for (int c = 0; c < channels_; ++c) {
            for (int i = 0; i < count; ++i) {
                const auto x = scratch[c][i];
                if (!std::isfinite(x)) { fail(Status::invalidSignal); return false; }
                wet_[offset(c, start + i)] = x;
            }
        }
        ready_.store(start + count, std::memory_order_release);
        return true;
    }

    // Device only. The block is left completely dry after a fault.
    void listen(float* const* out, int channels, int count, double rate) noexcept {
        if (count == 0) return;
        if (!out || rate != rate_ || channels != channels_ || count < 0 || count > block_ ||
            !out[0] || (channels_ == 2 && !out[1])) {
            fail(Status::formatChanged);
            return;
        }
        // A non-finite dry sample must not reach the output even when mixed
        // with zero weight, bypassed, or on a block missing its deadline.
        bool invalid=false;
        for (int c=0;c<channels_;++c) {
            for (int i=0;i<count;++i) {
                if (!std::isfinite(out[c][i])) { out[c][i]=0.f; invalid=true; }
            }
        }
        if (invalid) fail(Status::invalidSignal);
        if (status()!=Status::ready) return;
        const auto start = written_.load(std::memory_order_relaxed);
        const auto end = start + count;
        if (end > lookahead_ && rendered() < end - lookahead_) {
            fail(Status::missedDeadline);
            return;
        }
        auto peak=reset_.exchange(false,std::memory_order_relaxed) ? 0.f : peakHold();
        const auto target = bypass_.load() ? 0.0F : 1.0F;
        for (int i = 0; i < count; ++i) {
            const auto time = start + i;
            mix_ += std::clamp(target - mix_, -1.f / 64, 1.f / 64);
            for (int c = 0; c < channels_; ++c) {
                dry_[offset(c, time)] = out[c][i];
                const auto dry = time >= delay_ ? dry_[offset(c, time - delay_)] : 0.0F;
                const auto wet = time >= lookahead_ ? wet_[offset(c, time - lookahead_)] : 0.0F;
                const auto mixed=dry * (1.0F - mix_) + wet * mix_;
                if (!std::isfinite(mixed)) { out[c][i]=0.f; fail(Status::invalidSignal); }
                else out[c][i]=mixed;
                peak=std::max(peak,std::abs(out[c][i]));
            }
        }
        peak_.store(peak,std::memory_order_relaxed);
        written_.store(end, std::memory_order_release);
    }

private:
    std::size_t offset(int channel, Frame sample) const noexcept {
        return capacity_ * channel + sample % capacity_;
    }

    const double rate_;
    const int block_, channels_;
    Frame lookahead_{}, delay_{}, capacity_{};
    std::vector<float> dry_, wet_;
    std::atomic<Status> status_{Status::ready};
    std::atomic<bool> bypass_{false};
    std::atomic<float> peak_{};
    std::atomic<bool> reset_{};
    float mix_{1.0F};
    alignas(64) std::atomic<Frame> written_{};
    alignas(64) std::atomic<Frame> ready_{};
};

class ListeningSlot final {
    static_assert(std::atomic<MonitorPlayback*>::is_always_lock_free);
    static_assert(std::atomic<unsigned>::is_always_lock_free);
public:
    // Only the control thread publishes and retires an instance. Call detach
    // even after an invalidation. The SC reader increment before loading the
    // pointer lets us await an in-progress callback without any wait in RT.
    void attach(MonitorPlayback& monitor) {
        if (owner_) throw std::logic_error("A monitor instance is already reserved");
        owner_=&monitor;
        active_.store(&monitor);
    }
    // Control thread only. A device invalidation bypasses audio immediately
    // but does not permit a take while a worker still awaits retirement.
    [[nodiscard]] bool reserved() const noexcept { return owner_!=nullptr; }
    void invalidate() noexcept { active_.store(nullptr); }
    [[nodiscard]] bool attached(const MonitorPlayback& monitor) const noexcept {
        return active_.load() == &monitor;
    }
    void detach(MonitorPlayback& monitor) noexcept {
        if (owner_!=&monitor) return;
        auto* expected = &monitor;
        active_.compare_exchange_strong(expected, nullptr);
        while (readers_.load()) std::this_thread::yield();
        owner_=nullptr;
    }
    void listen(float* const* out, int channels, int count, double rate) noexcept {
        if (!active_.load()) return;
        readers_.fetch_add(1);
        if (auto* monitor = active_.load()) monitor->listen(out, channels, count, rate);
        readers_.fetch_sub(1);
    }
private:
    MonitorPlayback* owner_{};
    std::atomic<MonitorPlayback*> active_{nullptr};
    std::atomic<unsigned> readers_{0};
};
} // namespace vitadaw::audio
