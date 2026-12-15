// Offline comparison helper for AudioProHostProbe.py. Interleaved float32 on stdin/stdout.
#include "vitadaw/processors/AudioPro.h"
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    using namespace vitadaw;
    if (argc != 3) return 1;
    const std::string_view type{argv[1]};
    if (type != "g80" && type != "labt") return 1;
    const auto channels = std::stoul(argv[2]);
    if (channels != 1 && channels != 2) return 1;
    processors::ProcessorState state;
    state.id = {1};
    state.type.identifier = type == "g80" ? processors::gainer80Type : processors::labTType;
    for (const auto& p : processors::audioProParameters(state.type.identifier))
        state.parameters.push_back({p.id, p.initial});
    if (type == "g80") {
        state.parameters.at(0).value = -6.f;
        state.parameters.at(1).value = 6.f;
        state.parameters.at(2).value = 1.f;
    } else {
        state.parameters.at(0).value = 50.f;
        state.parameters.at(5).value = 25.f;
        state.parameters.at(6).value = 125.f;
    }
    auto fx = processors::internalAudioProcessorFactory().create(state);
    const timeline::SampleRate rate{48000.};
    const auto layout = channels == 1 ? processors::ChannelLayout::mono : processors::ChannelLayout::stereo;
    const auto mode = processors::ProcessingMode::offline;
    if (!fx || !fx->prepare({rate, 512, layout, mode})) return 1;
    float interleaved[1024]{}, left[512]{}, right[512]{};
    float* samples[]{left, right};
    while (std::cin) {
        std::cin.read(reinterpret_cast<char*>(interleaved), 512 * channels * sizeof(float));
        if (std::cin.gcount() % (sizeof(float) * channels)) return 1;
        const auto count = std::cin.gcount() / sizeof(float) / channels;
        if (!count) break;
        for (std::size_t i = 0; i < count; ++i)
            for (std::size_t c = 0; c < channels; ++c) samples[c][i] = interleaved[channels*i+c];
        if (fx->processBlock({{}, rate, count, mode}, {samples, channels, count},
                             {samples, channels, count}) == processors::ProcessStatus::failed) return 1;
        for (std::size_t i = 0; i < count; ++i)
            for (std::size_t c = 0; c < channels; ++c) interleaved[channels*i+c] = samples[c][i];
        std::cout.write(reinterpret_cast<char*>(interleaved), count * channels * sizeof(float));
    }
    return std::cout.good() && std::cin.eof() ? 0 : 1;
}
