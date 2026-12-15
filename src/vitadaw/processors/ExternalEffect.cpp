#include "vitadaw/processors/IAudioProcessor.h"

#include <algorithm>
#include <cmath>

namespace vitadaw::processors {
namespace {

// v1 consists of three LF-terminated labels followed by arbitrary plug-in bytes.
// Bound the labels separately from the whole envelope. No paths are resolved.
bool validLabels(std::string_view format, std::string_view name,
                 std::string_view identity) noexcept {
    const auto printable = [](std::string_view s) {
        return !s.empty() && std::none_of(s.begin(), s.end(),
            [](unsigned char ch) { return ch < 32 || ch == 127; });
    };
    return (format == "VST3" || format == "AudioUnit") &&
        name.size() <= 512 && identity.size() <= 1024 &&
        printable(name) && printable(identity);
}

class UnavailableEffect final : public IAudioProcessor {
public:
    explicit UnavailableEffect(bool bypassed) : bypassed_(bypassed) {}
    bool prepare(const ProcessingFormat& format) override {
        // Never print an incomplete mix just because a bundle is unavailable.
        return format.isValid() && (format.mode == ProcessingMode::realtime || bypassed_);
    }
    void reset() noexcept override {}
    void applyParameter(PreparedParameterEvent) noexcept override {}
    ProcessStatus processBlock(const ProcessorProcessContext& ctx,
                               audio::ConstAudioBlockView input,
                               audio::AudioBlockView output) noexcept override {
        if (!input.isValid() || !output.isValid() || input.channelCount != output.channelCount ||
            ctx.frameCount > input.frameCount || ctx.frameCount > output.frameCount)
            return ProcessStatus::failed;
        for (std::size_t c = 0; c < input.channelCount; ++c) {
            if (!input.channels[c] || !output.channels[c]) return ProcessStatus::failed;
            if (input.channels[c] != output.channels[c])
                std::copy_n(input.channels[c], ctx.frameCount, output.channels[c]);
        }
        return ProcessStatus::processed;
    }
    ProcessingFrameCount latency() const noexcept override { return {}; }
    TailInfo tail() const noexcept override { return {TailKind::none,{}}; }
    ProcessorCapabilities capabilities() const noexcept override { return {true,true,true,true}; }
    std::size_t runtimeMemoryBytes() const noexcept override { return sizeof(*this); }
private:
    bool bypassed_;
};
} // namespace

ExternalEffectData externalEffectData(const ProcessorState& state) noexcept {
    const auto& bytes = state.serializedState;
    if (state.type.identifier != externalEffectType || bytes.empty() ||
        bytes.size() > maximumExternalStateBytes) return {};
    std::string_view rest{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    const auto read = [&rest](std::size_t max) {
        const auto end = rest.substr(0, max + 1).find('\n');
        if (end == std::string_view::npos) return std::string_view{};
        const auto label = rest.substr(0, end);
        rest.remove_prefix(end + 1);
        return label;
    };
    const auto format = read(9);
    const auto name = read(512);
    const auto identity = read(1024);
    if (!validLabels(format, name, identity)) return {};
    return {format, name, identity, std::span{bytes}.last(rest.size())};
}

std::string externalEffectName(const ProcessorState& state) {
    return std::string{externalEffectData(state).name};
}

std::vector<std::uint8_t> packExternalEffect(std::string_view format, std::string_view name,
                                          std::string_view identity,
                                          std::span<const std::uint8_t> chunk) {
    if (!validLabels(format, name, identity)) return {};
    const auto header = format.size() + name.size() + identity.size() + 3;
    if (chunk.size() > maximumExternalStateBytes - header) return {};
    std::vector<std::uint8_t> bytes;
    bytes.reserve(header + chunk.size());
    for (const auto label : {format, name, identity}) {
        bytes.insert(bytes.end(), label.begin(), label.end());
        bytes.push_back('\n');
    }
    if (!chunk.empty()) bytes.insert(bytes.end(), chunk.begin(), chunk.end());
    return bytes;
}

bool validExternalEffectState(const ProcessorState& state) noexcept {
    if (externalEffectData(state).identity.empty() ||
        state.parameters.size() > maximumExternalParameters) return false;
    for (std::size_t i = 0; i < state.parameters.size(); ++i) {
        const auto& p = state.parameters[i];
        if (p.id.value != i + 1 || !(p.value >= 0.f && p.value <= 1.f)) return false;
    }
    return true;
}

std::shared_ptr<const ExternalEffectEdits> externalEffectEdits(const ProcessorState& state) noexcept {
    if (!state.externalPermit || state.type.identifier != externalEffectType) return {};
    return std::dynamic_pointer_cast<const ExternalEffectEdits>(state.externalPermit);
}

bool captureExternalEffectState(ProcessorState& state) noexcept try {
    if (!validExternalEffectState(state)) return false;
    if (!state.externalPermit) return true;
    auto copy = state;
    if (!state.externalPermit->capture(copy) || !validExternalEffectState(copy)) return false;
    const auto before = externalEffectData(state), after = externalEffectData(copy);
    if (copy.parameters.size() != state.parameters.size() || before.identity != after.identity ||
        before.format != after.format || before.name != after.name) return false;
    state.parameters.swap(copy.parameters);
    state.serializedState.swap(copy.serializedState);
    return true;
} catch (...) {
    return false;
}

std::unique_ptr<IAudioProcessor> createExternalEffect(const ProcessorState& state) {
    if (!state.id.isValid() || !validExternalEffectState(state)) return {};
    if (state.externalPermit) return state.externalPermit->create(state);
    return std::make_unique<UnavailableEffect>(state.bypassed);
}

} // namespace vitadaw::processors
