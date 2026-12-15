#include "vitadaw/processors/AudioPro.h"
#include "vitadaw/processors/vitalab/Gainer80DSP.h"
#include "vitadaw/processors/vitalab/TransientShaper.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace vitadaw::processors {
namespace {

constexpr AudioProParameter gainerParams[]{
    {{1}, "Gain", " dB", -24, 24, 0},
    {{2}, "Bass", " dB", 0, 12, 0},
    {{3}, "Bass frequency (off 80 Hz / on 160 Hz)", "", 0, 1, 0, true}
};
constexpr AudioProParameter transientParams[]{
    {{1}, "Attack", " %", -100, 100, 0},
    {{2}, "Sustain", " %", -100, 100, 0},
    {{3}, "Shape", " %", -100, 100, 0},
    {{4}, "Sensitivity", " %", 0, 100, 50},
    {{5}, "Smooth", " %", 0, 100, 25},
    {{6}, "Drive", " %", 0, 100, 0},
    {{7}, "Sidechain HPF", " Hz", 0, 500, 0},
    {{8}, "Mix", " %", 0, 100, 100},
    {{9}, "Output", " dB", -18, 18, 0},
    {{10}, "Stereo link", "", 0, 1, 1, true}
};

static_assert(std::size(gainerParams) <= maximumAudioProParameters &&
              std::size(transientParams) <= maximumAudioProParameters);

// The graph owns bypass, parameter ordering and all scratch buffers. The two
// upstream DSPs remain independent, fixed-size objects built outside the callback.
template<bool g80>
class NativeProcessor final : public IAudioProcessor {
    static constexpr auto schema = g80 ? std::span<const AudioProParameter>(gainerParams)
                                       : std::span<const AudioProParameter>(transientParams);
    using Engine = std::conditional_t<g80, vitaplug::gainer80::dsp::Gainer80DSP,
                                    labt::TransientShaper>;
    Engine dsp_;
    std::array<float, schema.size()> values_{};
    ProcessingFormat format_{};

    [[nodiscard]] labt::Parameters transient() const noexcept requires (!g80) {
        const auto& v = values_;
        return {v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9] == 1.f, false};
    }
    void update() noexcept {
        if constexpr (g80) {
            dsp_.setGainDb(values_[0]);
            dsp_.setBassDb(values_[1]);
            dsp_.setFattyMode(values_[2] == 1.f);
        } else {
            dsp_.setParameters(transient());
        }
    }

public:
    explicit NativeProcessor(const ProcessorState& state) {
        for (const auto& p : state.parameters) values_[p.id.value - 1] = p.value;
    }

    bool prepare(const ProcessingFormat& format) override {
        if (!format.isValid() || format.sampleRate.hertz() < 8000 ||
            format.sampleRate.hertz() > 384000 ||
            format.maximumBlockSize > static_cast<std::size_t>(std::numeric_limits<int>::max()))
            return false;
        format_ = format;
        if constexpr (g80) {
            dsp_.prepare(format.sampleRate.hertz(), static_cast<int>(format.maximumBlockSize),
                         static_cast<int>(format.channelCount()));
            update();
        } else {
            dsp_.prepare(format.sampleRate.hertz(), transient());
        }
        return true;
    }

    void reset() noexcept override {
        if constexpr (g80) dsp_.reset();
        else dsp_.prepare(format_.sampleRate.hertz(), transient());
    }

    void applyParameter(PreparedParameterEvent event) noexcept override {
        if (event.frameOffset != 0 || !event.parameter.isValid() ||
            event.parameter.value > schema.size()) return;
        const auto slot = event.parameter.value - 1;
        if (!schema[slot].accepts(event.preparedValue)) return;
        values_[slot] = event.preparedValue;
        update();
    }

    ProcessStatus processBlock(const ProcessorProcessContext& context,
                               audio::ConstAudioBlockView input,
                               audio::AudioBlockView output) noexcept override {
        const auto channels = format_.channelCount();
        const auto frames = context.frameCount;
        if (!input.isValid() || !output.isValid() || input.channelCount != channels ||
            output.channelCount != channels || frames == 0 || frames > format_.maximumBlockSize ||
            frames > input.frameCount || frames > output.frameCount) return ProcessStatus::failed;
        for (std::size_t c = 0; c < channels; ++c)
            if (!input.channels[c] || !output.channels[c]) return ProcessStatus::failed;
        if constexpr (g80) {
            // Contain nonfinite or extreme input before it can poison either IIR state.
            for (std::size_t c = 0; c < channels; ++c) {
                for (std::size_t i = 0; i < frames; ++i) {
                    const auto x = input.channels[c][i];
                    output.channels[c][i] = std::isfinite(x) ? std::clamp(x, -1.0e6f, 1.0e6f) : 0.f;
                }
            }
            dsp_.process(output.channels, static_cast<int>(channels), static_cast<int>(frames));
        } else {
            for (std::size_t i = 0; i < frames; ++i) {
                const auto frame = dsp_.process(input.channels[0][i],
                    channels == 2 ? input.channels[1][i] : 0.f, static_cast<int>(channels));
                output.channels[0][i] = frame.output[0];
                if (channels == 2) output.channels[1][i] = frame.output[1];
            }
        }
        return ProcessStatus::processed;
    }

    ProcessingFrameCount latency() const noexcept override { return {}; }
    TailInfo tail() const noexcept override { return {g80 ? TailKind::unknown : TailKind::none, {}}; }
    ProcessorCapabilities capabilities() const noexcept override { return {true, true, true, true}; }
    std::size_t runtimeMemoryBytes() const noexcept override { return sizeof(*this); }
};
} // namespace

bool AudioProParameter::accepts(float value) const noexcept {
    return std::isfinite(value) && value >= minimum && value <= maximum &&
           (!toggle || value == 0.f || value == 1.f);
}

std::span<const AudioProParameter> audioProParameters(std::string_view type) noexcept {
    if (type == gainer80Type) return gainerParams;
    if (type == labTType) return transientParams;
    return {};
}

bool validAudioProParameter(std::string_view type, ParameterId id, float value) noexcept {
    const auto schema = audioProParameters(type);
    return id.isValid() && id.value <= schema.size() && schema[id.value - 1].accepts(value);
}

bool validAudioProState(const ProcessorState& state) noexcept {
    const auto schema = audioProParameters(state.type.identifier);
    if (schema.empty() || !state.serializedState.empty() ||
        state.parameters.size() != schema.size()) return false;
    for (std::size_t i = 0; i < schema.size(); ++i)
        if (state.parameters[i].id != schema[i].id ||
            !schema[i].accepts(state.parameters[i].value)) return false;
    return true;
}

std::unique_ptr<IAudioProcessor> createAudioPro(const ProcessorState& state) {
    if (!validAudioProState(state)) return {};
    if (state.type.identifier == gainer80Type) return std::make_unique<NativeProcessor<true>>(state);
    return std::make_unique<NativeProcessor<false>>(state);
}

} // namespace vitadaw::processors
