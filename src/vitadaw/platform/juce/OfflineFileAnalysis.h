#pragma once

#include "vitadaw/audio/SignalAnalysis.h"
#include <juce_audio_formats/juce_audio_formats.h>
#include <atomic>
#include <filesystem>
#include <thread>

namespace vitadaw::platform::juce_adapter {

// Reads only the explicit file selected by the operator. The worker has no
// handle to the project, host device, live engine or UI.
class OfflineFileAnalysis final {
public:
    struct Report {
        audio::SignalAnalysis signal;
        const char* error{};
    };

    explicit OfflineFileAnalysis(juce::File file)
        : worker_([this, file = std::move(file)] {
              try {
                  report_.error = analyze(file);
              } catch (...) {
                  report_.error = "Unable to complete analysis.";
              }
              complete_.store(true, std::memory_order_release);
          }) {}
    ~OfflineFileAnalysis() {
        cancel();
        worker_.join();
    }
    void cancel() noexcept { cancel_.store(true, std::memory_order_relaxed); }
    double progress() const noexcept { return fraction_.load(std::memory_order_relaxed); }
    const Report* report() const noexcept {
        return complete_.load(std::memory_order_acquire) ? &report_ : nullptr;
    }

private:
    const char* analyze(const juce::File& file) {
        const auto path = std::filesystem::path{file.getFullPathName().toStdString()};
        if (!std::filesystem::is_regular_file(path)) return "Select a regular WAV or AIFF file.";
        const auto modified = std::filesystem::last_write_time(path);
        auto input = file.createInputStream();
        if (!input || !input->openedOk()) return "Unable to read the selected file.";
        const auto bytes = input->getTotalLength();
        const bool aiff = file.hasFileExtension("aiff;aif");
        if (!aiff && !file.hasFileExtension("wav")) return "Only WAV and AIFF are supported.";
        const auto id = input->readInt();
        const auto size = static_cast<std::uint32_t>(aiff ? input->readIntBigEndian() : input->readInt());
        if (bytes < 12 || id != (aiff ? 0x4d524f46 : 0x46464952) ||
            size < 4 || size > bytes - 8 || !input->setPosition(0))
            return "Invalid or incomplete RIFF/FORM file.";

        juce::WavAudioFormat wavFormat;
        juce::AiffAudioFormat aiffFormat;
        juce::AudioFormat* decoder = &wavFormat;
        if (aiff) decoder = &aiffFormat;
        std::unique_ptr<juce::AudioFormatReader> reader{decoder->createReaderFor(input.release(), true)};
        if (!reader || reader->numChannels < 1 || reader->numChannels > 2 ||
            reader->lengthInSamples <= 0 || !std::isfinite(reader->sampleRate) ||
            reader->sampleRate < 8000 || reader->sampleRate > 384000 ||
            reader->bitsPerSample < 8 || reader->bitsPerSample > 32 ||
            reader->lengthInSamples > bytes / (reader->numChannels * ((reader->bitsPerSample + 7) / 8)))
            return "Expected non-empty mono or stereo WAV/AIFF at 8 to 384 kHz.";

        const auto channels = static_cast<int>(reader->numChannels);
        auto analyzer = std::make_unique<audio::SignalAnalyzer>(channels, reader->sampleRate);
        constexpr auto hop = audio::SignalAnalyzer::hop;
        juce::AudioBuffer<float> data(channels, hop);
        const auto frames = reader->lengthInSamples;
        for (juce::int64 pos = 0; pos < frames; pos += hop) {
            if (cancel_.load(std::memory_order_relaxed)) return "Analysis cancelled.";
            const auto count = static_cast<int>(std::min<juce::int64>(hop, frames - pos));
            if (!reader->read(data.getArrayOfWritePointers(), channels, pos, count) ||
                !analyzer->consume(data.getArrayOfReadPointers(), count))
                return "Invalid or non-finite audio.";
            fraction_.store(static_cast<double>(pos + count) / frames, std::memory_order_relaxed);
        }
        if (std::filesystem::last_write_time(path) != modified ||
            std::filesystem::file_size(path) != static_cast<std::uint64_t>(bytes))
            return "File changed during analysis. Select it again.";
        report_.signal = analyzer->finish();
        return nullptr;
    }

    Report report_;
    std::atomic<double> fraction_{};
    std::atomic<bool> cancel_{}, complete_{};
    std::thread worker_;
};

} // namespace vitadaw::platform::juce_adapter
