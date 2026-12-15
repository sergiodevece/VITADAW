#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <optional>

namespace vitadaw::audio {

struct SignalAnalysis {
    static constexpr int fftSize = 2048;
    int channels{};
    double rate{};
    std::uint64_t frames{};
    std::array<double, 2> peak{}, rms{};
    std::optional<double> correlation;
    // Sum channel powers, never waveforms. The spectrum remains meaningful
    // for anti-phase stereo. Values are relative to the strongest bin.
    std::array<double, fftSize / 2 + 1> relativePower{};
    std::optional<double> dominantHz;
};

// A fixed-memory offline meter. One half-window at a time, with a zero
// prefix/suffix so that an impulse on either file boundary is still included.
class SignalAnalyzer {
    static constexpr int n = SignalAnalysis::fftSize;
    using Complex = std::complex<double>;
public:
    static constexpr int hop = n / 2;

    SignalAnalyzer(int channels, double rate) noexcept {
        result_.channels = channels;
        result_.rate = rate;
        for (int i = 0; i < hop; ++i) {
            const double angle = -2.0 * std::numbers::pi * i / n;
            roots_[i] = {std::cos(angle), std::sin(angle)};
            window_[i] = 0.5 - 0.5 * roots_[i].real();
            window_[i + hop] = 1.0 - window_[i];
        }
    }

    // One hop per call, except the final short tail. All inputs are linear
    // samples. Non-finite data invalidates the entire file.
    bool consume(const float* const* channels, int count) noexcept {
        if (!channels || count <= 0 || count > hop || result_.channels < 1 ||
            result_.channels > 2 || finished_ || lastPartial_) return false;
        lastPartial_ = count < hop;
        for (int c = 0; c < result_.channels; ++c) {
            if (!channels[c]) return false;
            for (int i = 0; i < count; ++i) {
                const double x = channels[c][i];
                if (!std::isfinite(x)) return false;
                result_.peak[c] = std::max(result_.peak[c], std::abs(x));
                energy_[c] += x * x;
                if (c == 1) cross_ += x * channels[0][i];
            }
            transform(c, channels[c], count);
        }
        result_.frames += static_cast<std::uint64_t>(count);
        return true;
    }

    const SignalAnalysis& finish() noexcept {
        if (finished_ || !result_.frames) return result_;
        finished_ = true;
        for (int c = 0; c < result_.channels; ++c) {
            transform(c, nullptr, 0);
            result_.rms[c] = std::sqrt(energy_[c] / static_cast<double>(result_.frames));
        }
        if (energy_[0] > 0 && energy_[1] > 0)
            result_.correlation = std::clamp(cross_ / std::sqrt(energy_[0] * energy_[1]), -1.0, 1.0);
        auto& power = result_.relativePower;
        const auto best = std::max_element(power.begin(), power.end());
        const auto maximum = *best;
        if (maximum > 0) {
            result_.dominantHz = (best - power.begin()) * result_.rate / n;
            for (auto& x : power) x /= maximum;
        }
        return result_;
    }

private:
    void transform(int c, const float* next, int count) noexcept {
        for (int i = 0; i < hop; ++i) {
            bins_[i] = previous_[c][i] * window_[i];
            previous_[c][i] = i < count ? next[i] : 0;
            bins_[i + hop] = previous_[c][i] * window_[i + hop];
        }
        // In-place radix-2 FFT with a precomputed table of roots of unity.
        for (int i = 1, j = 0; i < n; ++i) {
            int bit = n / 2;
            for (; j & bit; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) std::swap(bins_[i], bins_[j]);
        }
        for (int size = 2; size <= n; size *= 2) {
            const auto half = size / 2;
            for (int first = 0; first < n; first += size)
                for (int i = 0; i < half; ++i) {
                    auto& a = bins_[first + i];
                    auto& b = bins_[first + i + half];
                    const auto t = roots_[i * (n / size)] * b;
                    b = a - t;
                    a += t;
                }
        }
        for (int i = 0; i <= hop; ++i) result_.relativePower[i] += std::norm(bins_[i]);
    }

    SignalAnalysis result_;
    std::array<double, 2> energy_{};
    double cross_{};
    bool finished_{}, lastPartial_{};
    std::array<std::array<float, hop>, 2> previous_{};
    std::array<double, n> window_{};
    std::array<Complex, hop> roots_{};
    std::array<Complex, n> bins_{};
};

} // namespace vitadaw::audio
