#pragma once

#include "vitadaw/audio/OfflineRenderer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <limits>
#include <vector>

namespace vitadaw::audio::detail {

// Final-bus converter. Called strictly by the synchronous offline renderer,
// never by an audio callback. The DSP graph runs at the project rate first.
// The FIR needs only the current window, independent of the export length.
class OfflineSampleRateConverter {
public:
    OfflineSampleRateConverter(double inputHz, const OfflineRenderRequest& request,
                               std::size_t total, OfflineRenderBlockConsumer consumer,
                               OfflineRenderCallbacks callbacks)
        : step_(inputHz/request.sampleRate.hertz()), channels_(request.outputChannelCount),
          block_(std::min<std::size_t>(8192,request.processingBlockSize)), total_(total),
          destination_(consumer), callbacks_(callbacks) {
        const double scale = std::min(1.0,1.0/step_);
        // Stretch the filter in input time when downsampling. Reducing the
        // number of fractional phases at the same time bounds the table size.
        radius_ = static_cast<std::size_t>(std::ceil(96.0/scale));
        phases_ = static_cast<std::size_t>(std::ceil(512.0*scale));
        taps_ = radius_*2;
        for (std::size_t ch=0; ch<channels_; ++ch) {
            input_[ch].resize(2*taps_); // mirrored ring, contiguous dot products
            output_[ch].resize(block_);
        }
        kernel_.resize((phases_+1)*taps_);
        // Blackman-windowed sinc. Each phase has unit DC gain. Interpolate
        // adjacent phases linearly to avoid rounding a fractional position.
        constexpr auto pi = std::numbers::pi_v<double>;
        const double cutoff = 0.955*scale; // relative to the input Nyquist
        for (std::size_t p=0; p<=phases_; ++p) {
            auto* weights = kernel_.data()+p*taps_;
            const double offset = double(p)/phases_;
            double sum = 0;
            for (std::size_t k=0; k<taps_; ++k) {
                const double position = double(k)+1.0-radius_-offset;
                const double w = position*pi/radius_;
                const double x = position*pi*cutoff;
                const double window = 0.42+0.5*std::cos(w)+0.08*std::cos(2*w);
                weights[k] = window*(x==0.0 ? 1.0 : std::sin(x)/x);
                sum += weights[k];
            }
            for (std::size_t k=0; k<taps_; ++k) weights[k] /= sum;
        }
    }

    [[nodiscard]] std::size_t delivered() const noexcept { return delivered_; }

    OfflineRenderStatus push(ConstAudioBlockView block) noexcept {
        for (std::size_t i=0; i<block.frameCount; ++i) {
            for (std::size_t ch=0; ch<channels_; ++ch) {
                const auto v = block.channels[ch][i];
                if (!std::isfinite(v)) return OfflineRenderStatus::renderFailed;
                input_[ch][write_] = input_[ch][write_+taps_] = v;
            }
            if (const auto status = advance(); status != OfflineRenderStatus::success) return status;
        }
        return OfflineRenderStatus::success;
    }

    OfflineRenderStatus finish() noexcept {
        // The selected interval alone is audible. Extend it with silence on
        // both sides so no samples beyond a trim/range leak into the export.
        for (std::size_t n=0; n<radius_ && delivered_+pending_ < total_; ++n) {
            for (std::size_t ch=0; ch<channels_; ++ch)
                input_[ch][write_] = input_[ch][write_+taps_] = 0.0F;
            if (const auto status = advance(); status != OfflineRenderStatus::success) return status;
        }
        if (delivered_+pending_ != total_) return OfflineRenderStatus::renderFailed;
        return pending_ ? publish() : OfflineRenderStatus::success;
    }

private:
    OfflineRenderStatus publish() noexcept {
        if (callbacks_.cancellationRequested && callbacks_.cancellationRequested(callbacks_.context))
            return OfflineRenderStatus::cancelled;
        const float* views[]{output_[0].data(),output_[1].data()};
        if (!destination_.consume(destination_.context,{views,channels_,pending_}))
            return OfflineRenderStatus::consumerFailed;
        delivered_ += pending_;
        pending_ = 0;
        if (callbacks_.progress)
            callbacks_.progress(callbacks_.context,{delivered_},{total_});
        return OfflineRenderStatus::success;
    }

    OfflineRenderStatus advance() noexcept {
        if (++write_ == taps_) write_ = 0;
        ++received_;
        if (received_ <= radius_) return OfflineRenderStatus::success;
        const auto centre = received_-radius_-1;
        while (delivered_+pending_ < total_) {
            // Derive every phase from its absolute output index. There is
            // no running fractional accumulator or block-dependent drift.
            const double position = double(delivered_+pending_)*step_;
            if (position >= double(centre+1)) break;
            const double phase = std::clamp(position-double(centre),0.0,1.0)*phases_;
            const auto idx = std::min(phases_-1,static_cast<std::size_t>(phase));
            const double frac = phase-double(idx);
            const auto* low = kernel_.data()+idx*taps_;
            const auto* high = low+taps_;
            for (std::size_t ch=0; ch<channels_; ++ch) {
                const float* in = input_[ch].data()+write_;
                double sample = 0;
                for (std::size_t k=0; k<taps_; ++k)
                    sample += double(in[k])*(low[k]+frac*(high[k]-low[k]));
                if (!std::isfinite(sample) || std::abs(sample)>std::numeric_limits<float>::max())
                    return OfflineRenderStatus::renderFailed;
                output_[ch][pending_] = static_cast<float>(sample);
            }
            if (++pending_ == block_) {
                if (const auto status = publish(); status != OfflineRenderStatus::success) return status;
            }
        }
        return OfflineRenderStatus::success;
    }

    double step_;
    std::size_t channels_,block_,total_;
    OfflineRenderBlockConsumer destination_;
    OfflineRenderCallbacks callbacks_;
    std::size_t radius_{},phases_{},taps_{},write_{},received_{},delivered_{},pending_{};
    std::vector<double> kernel_;
    std::array<std::vector<float>,2> input_,output_;
};

} // namespace vitadaw::audio::detail
