#include "vitadaw/application/DawApplication.h"
#include "vitadaw/platform/juce/JuceAudioDeviceAdapter.h"
#include "vitadaw/platform/files/PcmExportEncoding.h"
#include <limits>

#include <juce_audio_formats/juce_audio_formats.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <future>
#include "vitadaw/platform/juce/OfflineFileAnalysis.h"
#include <chrono>
#include "vitadaw/application/ExportBatch.h"
#include <iostream>
#include <string_view>
#include <vector>

namespace vitadaw::platform::juce_adapter {

class AudioExportIntegrationAccess {
public:
    static void failNextInitialisation(JuceAudioDeviceAdapter& adapter) noexcept {
        adapter.wavExportFaults_.failInitialisation = true;
    }

    static void failNextWrite(JuceAudioDeviceAdapter& adapter) noexcept {
        adapter.wavExportFaults_.failWrite = true;
    }

    static void failNextFinalization(JuceAudioDeviceAdapter& adapter) noexcept {
        adapter.wavExportFaults_.failFinalization = true;
    }

    static void failNextFileSync(JuceAudioDeviceAdapter& adapter) noexcept {
        adapter.wavExportFaults_.failFileSync = true;
    }

    static void failNextFileClose(JuceAudioDeviceAdapter& adapter) noexcept {
        adapter.wavExportFaults_.failFileClose = true;
    }

    static void failNextPublication(JuceAudioDeviceAdapter& adapter) noexcept {
        adapter.wavExportFaults_.failPublication = true;
    }

    static void failNextDirectorySync(JuceAudioDeviceAdapter& adapter) noexcept {
        adapter.wavExportFaults_.failDirectorySync = true;
    }

    static void clearFaults(JuceAudioDeviceAdapter& adapter) noexcept {
        adapter.wavExportFaults_ = {};
    }
};

} // namespace vitadaw::platform::juce_adapter

namespace {

using namespace vitadaw;
using Adapter = platform::juce_adapter::JuceAudioDeviceAdapter;
using ExportAccess = platform::juce_adapter::AudioExportIntegrationAccess;

void check(bool condition, std::string_view message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void checkNear(float actual, float expected, std::string_view message) {
    check(std::abs(actual - expected) < 1.0e-6F, message);
}

void checkAccepted(const commands::CommandResult& result, std::string_view message) {
    if (result.status != commands::CommandStatus::accepted) {
        std::cerr << result.message << '\n';
        check(false, message);
    }
}

void writeSource(const juce::File& file,
                 const std::vector<std::vector<float>>& channels,
                 double sampleRate) {
    check(!channels.empty() && channels.size() <= 2 && !channels.front().empty(),
          "source fixture must be mono or stereo with frames");
    for (const auto& channel : channels)
        check(channel.size() == channels.front().size(), "source channels must align");
    juce::AudioBuffer<float> samples(static_cast<int>(channels.size()),
                                     static_cast<int>(channels.front().size()));
    for (std::size_t channel = 0; channel < channels.size(); ++channel) {
        samples.copyFrom(static_cast<int>(channel), 0, channels[channel].data(),
                         static_cast<int>(channels[channel].size()));
    }
    std::unique_ptr<juce::OutputStream> stream = file.createOutputStream();
    juce::WavAudioFormat format;
    auto writer = format.createWriterFor(
        stream, juce::AudioFormatWriterOptions{}
                    .withSampleRate(sampleRate)
                    .withNumChannels(static_cast<int>(channels.size()))
                    .withBitsPerSample(32)
                    .withSampleFormat(
                        juce::AudioFormatWriterOptions::SampleFormat::floatingPoint));
    check(writer != nullptr && writer->writeFromAudioSampleBuffer(
                                  samples, 0, samples.getNumSamples()),
          "source WAV fixture must write");
}

std::vector<std::vector<float>> readWav(const std::filesystem::path& path,
                                        std::uint32_t expectedChannels,
                                        std::size_t expectedFrames) {
    juce::WavAudioFormat format;
    const juce::File file{juce::String(path.string())};
    auto stream = file.createInputStream();
    std::unique_ptr<juce::AudioFormatReader> reader{
        format.createReaderFor(stream.release(), true)};
    check(reader != nullptr && reader->numChannels == expectedChannels &&
              reader->lengthInSamples == static_cast<juce::int64>(expectedFrames),
          "exported WAV header must match the requested float stream");
    juce::AudioBuffer<float> decoded(static_cast<int>(expectedChannels),
                                     static_cast<int>(expectedFrames));
    check(reader->read(decoded.getArrayOfWritePointers(),
                       static_cast<int>(expectedChannels), 0,
                       static_cast<int>(expectedFrames)),
          "exported WAV must decode");
    std::vector<std::vector<float>> result(expectedChannels,
                                            std::vector<float>(expectedFrames));
    for (std::size_t channel = 0; channel < result.size(); ++channel) {
        std::copy_n(decoded.getReadPointer(static_cast<int>(channel)), expectedFrames,
                    result[channel].data());
    }
    return result;
}

tracks::TrackId importTrack(application::DawApplication& app,
                            const std::filesystem::path& file,
                            media::AudioChannelLayout layout) {
    checkAccepted(app.handle(commands::AddAudioTrack{"Export test", layout}),
                  "track creation must prepare");
    const auto track = app.project().tracks().back().id;
    checkAccepted(app.handle(commands::ImportAudioToTrack{file, track, {0}}),
                  "source import must prepare a project for export");
    return track;
}

audio::OfflineRenderRequest request(std::int64_t start, std::int64_t end,
                                    double rate = 8.0, std::uint32_t channels = 2,
                                    std::size_t block = 3) {
    return {{start}, {end}, timeline::SampleRate{rate}, channels, block};
}

struct ProgressProbe {
    std::uint64_t last{};
    std::uint64_t total{};
    std::size_t calls{};
    bool monotonic{true};
    bool reachedTerminal{};
    bool cancel{};
};

struct FinalBlockCancellationProbe {
    std::uint64_t last{};
    std::uint64_t total{};
    bool cancel{};
    bool reachedTerminal{};
};

bool cancellationRequested(void* context) noexcept {
    const auto& probe = *static_cast<ProgressProbe*>(context);
    return probe.cancel && probe.last >= 3;
}

void progress(void* context, timeline::DeviceFrameCount completed,
              timeline::DeviceFrameCount total) noexcept {
    auto& probe = *static_cast<ProgressProbe*>(context);
    probe.monotonic = probe.monotonic && completed.value >= probe.last;
    probe.last = completed.value;
    probe.total = total.value;
    probe.reachedTerminal = probe.reachedTerminal || completed.value == total.value;
    ++probe.calls;
}

bool cancellationAtFinalRenderProgress(void* context) noexcept {
    return static_cast<const FinalBlockCancellationProbe*>(context)->cancel;
}

void cancelAtFinalRenderProgress(void* context, timeline::DeviceFrameCount completed,
                                 timeline::DeviceFrameCount total) noexcept {
    auto& probe = *static_cast<FinalBlockCancellationProbe*>(context);
    probe.last = completed.value;
    probe.total = total.value;
    probe.reachedTerminal = probe.reachedTerminal || completed.value == total.value;
    if (completed.value + 1U == total.value) probe.cancel = true;
}

void compareExport(application::DawApplication& app,
                   const std::filesystem::path& destination,
                   audio::OfflineRenderRequest render,
                   audio::OfflineRenderCallbacks callbacks = {}) {
    const auto expected = app.renderOffline(render);
    check(expected.success(), "equivalent in-memory offline render must succeed");
    const auto exported = app.exportWav({destination, render}, callbacks);
    check(exported.success() && exported.publishedFile == destination &&
              exported.renderedFrames == expected.renderedFrames &&
              std::filesystem::exists(destination) &&
              !exported.retainedTemporaryFile.empty() &&
              std::filesystem::exists(exported.retainedTemporaryFile),
          "streamed WAV export must publish only after completion and retain its temporary");
    const auto decoded = readWav(destination, render.outputChannelCount,
                                 static_cast<std::size_t>(expected.renderedFrames.value));
    check(decoded.size() == expected.channels.size(),
          "decoded export must preserve output channel count");
    for (std::size_t channel = 0; channel < decoded.size(); ++channel) {
        for (std::size_t frame = 0; frame < decoded[channel].size(); ++frame) {
            checkNear(decoded[channel][frame], expected.channels[channel][frame],
                      "streamed float WAV must match the equivalent offline render");
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    const auto directory = juce::File::getSpecialLocation(juce::File::tempDirectory)
        .getNonexistentChildFile("vitadaw-audio-export", "", false);
    check(directory.createDirectory().wasOk(), "temporary export directory must exist");
    const auto path = [&directory](const char* name) {
        return std::filesystem::path{directory.getChildFile(name).getFullPathName().toStdString()};
    };

    const std::vector<float> mono{1.0F, 2.0F, 3.0F, 4.0F, 5.0F, 6.0F, 7.0F, 8.0F};
    const std::vector<float> other(8, 0.5F);
    const std::vector<float> left{1.0F, 2.0F, 3.0F, 4.0F};
    const std::vector<float> right{4.0F, 3.0F, 2.0F, 1.0F};
    writeSource(juce::File{juce::String(path("mono-source.wav").string())}, {mono}, 8.0);
    writeSource(juce::File{juce::String(path("other-source.wav").string())}, {other}, 8.0);
    writeSource(juce::File{juce::String(path("stereo-source.wav").string())},
                {left, right}, 8.0);

    // A/P/F/G/H/N/O: exported blocks decode to the exact same samples as the
    // in-memory consumer, including partial ranges, a tail block and a rate
    // conversion. The operation leaves the installed transport untouched.
    Adapter adapter;
    application::DawApplication app{adapter, timeline::SampleRate{8.0}};
    importTrack(app, path("mono-source.wav"), media::AudioChannelLayout::mono);
    const auto transportBefore = adapter.transportSnapshot();
    const auto recordingBefore = adapter.recordingSnapshot();
    ProgressProbe probe;
    compareExport(app, path("mono-full.wav"), request(0, 8),
                  {&probe, cancellationRequested, progress});
    check(probe.calls >= 2 && probe.monotonic && probe.last == probe.total &&
              probe.total == 8 && probe.reachedTerminal,
          "successful export progress must be monotonic and finish at terminal confirmation");
    compareExport(app, path("mono-partial.wav"), request(2, 7, 8.0, 2, 4));
    compareExport(app, path("mono-tail.wav"), request(0, 8, 8.0, 2, 3));
    compareExport(app, path("mono-half-rate.wav"), request(0, 8, 4.0, 2, 3));
    compareExport(app, path("mono-output.wav"), request(0, 8, 8.0, 1, 3));
    const auto transportAfter = adapter.transportSnapshot();
    const auto recordingAfter = adapter.recordingSnapshot();
    check(transportBefore.playback == transportAfter.playback &&
              transportBefore.position == transportAfter.position &&
              transportBefore.loopEnabled == transportAfter.loopEnabled &&
              transportBefore.monitoringEnabled == transportAfter.monitoringEnabled &&
              recordingBefore.phase == recordingAfter.phase,
          "export must not mutate realtime transport, monitoring or recording state");

    // C/D/E: stereo, existing mono semantics and multiple-track summing all
    // use the same renderer/plan as offline playback.
    Adapter stereoAdapter;
    application::DawApplication stereoApp{stereoAdapter, timeline::SampleRate{8.0}};
    importTrack(stereoApp, path("stereo-source.wav"), media::AudioChannelLayout::stereo);
    compareExport(stereoApp, path("stereo.wav"), request(0, 4, 8.0, 2, 3));
    compareExport(stereoApp, path("stereo-mono.wav"), request(0, 4, 8.0, 1, 3));

    Adapter sumAdapter;
    application::DawApplication sumApp{sumAdapter, timeline::SampleRate{8.0}};
    importTrack(sumApp, path("mono-source.wav"), media::AudioChannelLayout::mono);
    importTrack(sumApp, path("other-source.wav"), media::AudioChannelLayout::mono);
    compareExport(sumApp, path("summed.wav"), request(0, 8));

    // I: no result-sized buffer is required to stream a long silent range.
    Adapter emptyAdapter;
    application::DawApplication emptyApp{emptyAdapter, timeline::SampleRate{8.0}};
    const auto longResult = emptyApp.exportWav(
        {path("long-silence.wav"), request(0, 200003, 8.0, 2, 257)});
    check(longResult.success() && longResult.renderedFrames.value == 200003,
          "long silent export must stream without an in-memory mix result");
    const auto emptyResult = emptyApp.exportWav(
        {path("empty.wav"), request(0, 7, 8.0, 2, 4)});
    check(emptyResult.success(), "empty project export must produce a valid silent WAV");
    const auto emptyDecoded = readWav(path("empty.wav"), 2, 7);
    check(std::all_of(emptyDecoded.front().begin(), emptyDecoded.front().end(),
                      [](float sample) { return sample == 0.0F; }),
          "empty project WAV must contain silence");

    // J: cancellation occurs between blocks and never publishes a final file.
    ProgressProbe cancelledProbe;
    cancelledProbe.cancel = true;
    const auto cancelled = app.exportWav(
        {path("cancelled.wav"), request(0, 8, 8.0, 2, 3)},
        {&cancelledProbe, cancellationRequested, progress});
    check(cancelled.status == audio::WavExportStatus::cancelled &&
              !std::filesystem::exists(path("cancelled.wav")) &&
              !cancelled.retainedTemporaryFile.empty() &&
              std::filesystem::exists(cancelled.retainedTemporaryFile) &&
              cancelledProbe.last < cancelledProbe.total && !cancelledProbe.reachedTerminal,
          "cancelled export must retain only its unpublished temporary");

    // The final rendered block reserves total/total for the successful
    // filesystem commit, so it remains a final cancellable boundary.
    FinalBlockCancellationProbe finalBlockCancellation;
    const auto cancelledAtFinalRender = app.exportWav(
        {path("cancelled-at-final-render.wav"), request(0, 8, 8.0, 2, 3)},
        {&finalBlockCancellation, cancellationAtFinalRenderProgress,
         cancelAtFinalRenderProgress});
    check(cancelledAtFinalRender.status == audio::WavExportStatus::cancelled &&
              !std::filesystem::exists(path("cancelled-at-final-render.wav")) &&
              !cancelledAtFinalRender.retainedTemporaryFile.empty() &&
              std::filesystem::exists(cancelledAtFinalRender.retainedTemporaryFile) &&
              !finalBlockCancellation.reachedTerminal,
          "cancellation after the final render block must prevent finalization and publication");

    // K: construction transfers FD ownership before any fallible writer setup.
    ExportAccess::failNextInitialisation(adapter);
    const auto initialisationFailure = app.exportWav(
        {path("initialisation-failure.wav"), request(0, 8, 8.0, 2, 3)});
    ExportAccess::clearFaults(adapter);
    check(initialisationFailure.status == audio::WavExportStatus::wavInitialisationFailed &&
              !std::filesystem::exists(path("initialisation-failure.wav")) &&
              !initialisationFailure.retainedTemporaryFile.empty() &&
              std::filesystem::exists(initialisationFailure.retainedTemporaryFile),
          "writer initialisation failure must retain the temporary without publishing");

    // L: an audio write failure is distinct from success and cannot publish.
    ExportAccess::failNextWrite(adapter);
    ProgressProbe writeProbe;
    const auto writeFailure = app.exportWav(
        {path("write-failure.wav"), request(0, 8, 8.0, 2, 3)},
        {&writeProbe, cancellationRequested, progress});
    ExportAccess::clearFaults(adapter);
    check(writeFailure.status == audio::WavExportStatus::wavWriteFailed &&
              !std::filesystem::exists(path("write-failure.wav")) &&
              std::filesystem::exists(writeFailure.retainedTemporaryFile) &&
              !writeProbe.reachedTerminal,
          "writer failure must not publish an incomplete WAV");

    ExportAccess::failNextFinalization(adapter);
    ProgressProbe finalizationProbe;
    const auto finalizationFailure = app.exportWav(
        {path("finalization-failure.wav"), request(0, 8, 8.0, 2, 3)},
        {&finalizationProbe, cancellationRequested, progress});
    ExportAccess::clearFaults(adapter);
    check(finalizationFailure.status == audio::WavExportStatus::wavFinalizationFailed &&
              !std::filesystem::exists(path("finalization-failure.wav")) &&
              !finalizationProbe.reachedTerminal,
          "WAV finalization failure must not publish a final file");

    ExportAccess::failNextFileSync(adapter);
    ProgressProbe syncProbe;
    const auto syncFailure = app.exportWav(
        {path("sync-failure.wav"), request(0, 8, 8.0, 2, 3)},
        {&syncProbe, cancellationRequested, progress});
    ExportAccess::clearFaults(adapter);
    check(syncFailure.status == audio::WavExportStatus::wavFinalizationFailed &&
              !std::filesystem::exists(path("sync-failure.wav")) && !syncProbe.reachedTerminal,
          "WAV file fsync failure must not publish terminal progress");

    ExportAccess::failNextFileClose(adapter);
    ProgressProbe closeProbe;
    const auto closeFailure = app.exportWav(
        {path("close-failure.wav"), request(0, 8, 8.0, 2, 3)},
        {&closeProbe, cancellationRequested, progress});
    ExportAccess::clearFaults(adapter);
    check(closeFailure.status == audio::WavExportStatus::wavFinalizationFailed &&
              !std::filesystem::exists(path("close-failure.wav")) && !closeProbe.reachedTerminal,
          "WAV file close failure must not publish terminal progress");

    ExportAccess::failNextPublication(adapter);
    ProgressProbe publicationProbe;
    const auto publicationFailure = app.exportWav(
        {path("publication-failure.wav"), request(0, 8, 8.0, 2, 3)},
        {&publicationProbe, cancellationRequested, progress});
    ExportAccess::clearFaults(adapter);
    check(publicationFailure.status == audio::WavExportStatus::publicationFailed &&
              publicationFailure.publishedFile.empty() &&
              !std::filesystem::exists(path("publication-failure.wav")) &&
              !publicationProbe.reachedTerminal,
          "publication failure must not create a final file");

    ExportAccess::failNextDirectorySync(adapter);
    ProgressProbe directorySyncProbe;
    const auto directorySyncFailure = app.exportWav(
        {path("directory-sync-failure.wav"), request(0, 8, 8.0, 2, 3)},
        {&directorySyncProbe, cancellationRequested, progress});
    ExportAccess::clearFaults(adapter);
    check(directorySyncFailure.status == audio::WavExportStatus::publicationFailed &&
              directorySyncFailure.publishedFile == path("directory-sync-failure.wav") &&
              std::filesystem::exists(directorySyncFailure.publishedFile) &&
              !directorySyncFailure.success() && !directorySyncProbe.reachedTerminal,
          "post-publication directory sync failure must remain an explicit non-success");

    // M/N: existing destinations are never overwritten and malformed requests
    // fail before creating a final file.
    const auto existing = juce::File{juce::String(path("existing.wav").string())};
    check(existing.replaceWithText("preserve me"), "existing destination fixture must write");
    const auto existingResult = app.exportWav(
        {path("existing.wav"), request(0, 8, 8.0, 2, 3)});
    check(existingResult.status == audio::WavExportStatus::destinationExists &&
              existing.loadFileAsString() == "preserve me",
          "existing destination must remain untouched");
    const auto invalid = app.exportWav(
        {path("invalid.wav"), request(4, 4, 8.0, 2, 3)});
    check(invalid.status == audio::WavExportStatus::invalidRequest &&
              !std::filesystem::exists(path("invalid.wav")),
          "invalid export request must not publish a WAV");
    const auto tooLarge = emptyApp.exportWav(
        {path("too-large.wav"), request(0, 600000000, 8.0, 2, 257)});
    check(tooLarge.status == audio::WavExportStatus::invalidRequest &&
              !std::filesystem::exists(path("too-large.wav")),
          "classic WAV data overflow must be rejected before file creation");

    // Integer WAV and AIFF are verified through JUCE readers independent of
    // the packed writer. Five mono frames also exercise the odd 24-bit pad.
    using enum audio::ExportEncoding;
    const auto source = path("reference.wav");
    writeSource(juce::File{juce::String(source.string())},
                {{0.125F, -0.5F, 0.375F, -0.625F, 0.0F, 0.0625F, 0.25F},
                 {0.25F, 0.0F, -0.25F, 0.125F, -0.75F, 0.75F, 0.5F}}, 48000.0);
    Adapter pcmAdapter;
    application::DawApplication pcmApp{pcmAdapter, timeline::SampleRate{48000.0}};
    importTrack(pcmApp, source, media::AudioChannelLayout::stereo);
    for (auto encoding : {wavPcm16, wavPcm24, aiffPcm16, aiffPcm24}) {
        const auto aiff = encoding == aiffPcm16 || encoding == aiffPcm24;
        const auto bits = encoding == wavPcm16 || encoding == aiffPcm16 ? 16U : 24U;
        for (auto channels : {1U, 2U}) {
            const auto render = request(1, 6, 48000.0, channels, 2);
            const auto expected = pcmApp.renderOffline(render);
            check(expected.success(), "PCM reference render succeeds");
            const auto name = std::to_string(bits) + "-" + std::to_string(channels) +
                              (aiff ? ".aiff" : ".wav");
            const auto file = path(name.c_str());
            const auto result = pcmApp.exportWav({file, render, encoding});
            check(result.success() && result.clippedSamples == 0 &&
                  std::filesystem::equivalent(file, result.retainedTemporaryFile),
                  "PCM publication retains the same inode and reports no overs");
            const auto payload = 5 * channels * (bits / 8);
            check(std::filesystem::file_size(file) == (aiff ? 54 : 44) + payload + (payload % 2),
                  "PCM container includes exactly one pad byte for odd payloads");
            const juce::File output{juce::String(file.string())};
            juce::WavAudioFormat wavFormat;
            juce::AiffAudioFormat aiffFormat;
            juce::AudioFormat* decoder = &wavFormat;
            if (aiff) decoder = &aiffFormat;
            std::unique_ptr<juce::AudioFormatReader> reader{
                decoder->createReaderFor(output.createInputStream().release(), true)};
            check(reader && reader->numChannels == channels && reader->bitsPerSample == bits &&
                      reader->lengthInSamples == 5 && reader->sampleRate == 48000 &&
                      !reader->usesFloatingPointData, "PCM format, channels, depth, range and rate");
            juce::AudioBuffer<float> data(static_cast<int>(channels), 5);
            check(reader->read(data.getArrayOfWritePointers(), static_cast<int>(channels), 0, 5),
                  "PCM must decode");
            const auto tolerance = std::ldexp(1.0, 1 - static_cast<int>(bits));
            for (std::uint32_t c = 0; c < channels; ++c)
                for (int i = 0; i < 5; ++i)
                    check(std::abs(data.getSample(static_cast<int>(c), i) -
                                   expected.channels[c][i]) < tolerance, "PCM sample round trip");
            check(pcmApp.exportWav({file, render, encoding}).status ==
                      audio::WavExportStatus::destinationExists, "PCM cannot overwrite");
        }
    }

    const auto badEncoding = pcmApp.exportWav({path("mismatch.wav"), request(0, 7), aiffPcm16});
    const auto badDither = pcmApp.exportWav({path("float-dither.wav"), request(0, 7), wavFloat32, true});
    check(badEncoding.status == audio::WavExportStatus::invalidRequest &&
          badDither.status == audio::WavExportStatus::invalidRequest &&
          !std::filesystem::exists(path("mismatch.wav")) &&
          !std::filesystem::exists(path("float-dither.wav")), "invalid settings fail before publication");

    for (auto encoding : {wavFloat32, wavPcm16, wavPcm24, aiffPcm16, aiffPcm24}) {
        const auto format = platform::files::PcmExportFormat::from(encoding);
        check(format && !format->fits(4294967296ULL, 2, 96000), "reject oversized payload");
        platform::files::PcmExportEncoder encoder{*format, false, 0};
        std::array<std::byte, 4> bytes{};
        check(!encoder.encode(std::numeric_limits<float>::quiet_NaN(), bytes.data()) &&
              !encoder.encode(std::numeric_limits<float>::infinity(), bytes.data()) &&
              !encoder.encode(-std::numeric_limits<float>::infinity(), bytes.data()),
              "non-finite samples must not be encoded");
    }

    const auto saturated = app.exportWav({path("saturated.wav"), request(0, 8), wavPcm16});
    check(saturated.success() && saturated.clippedSamples > 0 &&
          readWav(saturated.publishedFile, 2, 8)[0][7] > 0.99F, "PCM overs must saturate and be counted");
    // TPDF should be near zero on average, with quantized silence in {-1,0,1}
    // and reproducible across block partitions.
    for (auto block : {257, 512}) {
        const auto name = "noise-" + std::to_string(block) + ".wav";
        const auto result = emptyApp.exportWav(
            {path(name.c_str()), request(0, 32768, 8.0, 1, block), wavPcm16, true});
        check(result.success(), "dithered integer export succeeds");
    }
    const auto noise = readWav(path("noise-257.wav"), 1, 32768);
    check(noise == readWav(path("noise-512.wav"), 1, 32768), "dither independent of block capacity");
    int positive{}, negative{};
    for (const auto sample : noise[0]) {
        check(std::abs(sample) <= 1.0F / 32768, "dither on silence is bounded");
        positive += sample > 0;
        negative += sample < 0;
    }
    check(positive > 3500 && positive < 4700 && negative > 3500 && negative < 4700,
          "TPDF creates both signs with the expected density");

    // A snapshot must retain the PCM after adapter destruction. A pre-fader
    // send from the *other* track must not contaminate the isolated stem.
    audio::ExportSnapshot frozen;
    tracks::TrackId isolated;
    {
        Adapter localAdapter;
        application::DawApplication localApp{localAdapter, timeline::SampleRate{8.0}};
        isolated = importTrack(localApp, path("mono-source.wav"), media::AudioChannelLayout::mono);
        const auto unrelated = importTrack(localApp, path("other-source.wav"), media::AudioChannelLayout::mono);
        checkAccepted(localApp.handle(commands::AddBus{"Aux"}), "stem bus");
        checkAccepted(localApp.handle(commands::AddTrackSend{
            unrelated, localApp.project().routing().buses().front().id,
            routing::SendTapPoint::preFaderPrePan, {0.0F}}), "stem pre-fader send");
        std::string error;
        frozen = localApp.captureExport(error);
        check(static_cast<bool>(frozen), "snapshot capture must succeed");
        checkAccepted(localApp.handle(commands::SetTrackMute{isolated, true}), "mutate after capture");
    }
    auto stemJob = std::async(std::launch::async, [&] {
        return frozen({path("stem.wav"), request(0, 8), wavFloat32, false, isolated}, {});
    });
    check(stemJob.get().success() &&
              readWav(path("stem.wav"), 2, 8) == readWav(path("mono-full.wav"), 2, 8),
          "isolated render is identical to the single track after adapter destruction");
    check(frozen({path("bad-stem.wav"), request(0, 8), wavFloat32, false, tracks::TrackId{9999}}, {}).status ==
          audio::WavExportStatus::invalidRequest && !std::filesystem::exists(path("bad-stem.wav")),
          "missing stem must never silently export a full mix");

    // The same background batch used by the dialog does not begin a partial
    // batch if even the last destination collides. Late failures are retained.
    auto waitForBatch = [](const application::ExportBatch& job) {
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (!job.report() && std::chrono::steady_clock::now() < limit)
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        check(job.report() != nullptr, "background export must finish");
        return *job.report();
    };
    {
        application::ExportBatch jobs{frozen, {
            {path("fresh.wav"), request(0, 8), wavFloat32, false, isolated},
            {path("existing.wav"), request(0, 8), wavFloat32, false, isolated}}};
        const auto report = waitForBatch(jobs);
        check(report.published == 0 && !report.error.empty() &&
              !std::filesystem::exists(path("fresh.wav")) &&
              existing.loadFileAsString() == "preserve me", "batch rejects collisions before rendering");
    }
    {
        application::ExportBatch jobs{frozen, {
            {path("batch-001.wav"), request(0, 8), wavFloat32, false, isolated},
            {path("batch-002.wav"), request(0, 8), wavFloat32, false, tracks::TrackId{2}}}};
        const auto report = waitForBatch(jobs);
        check(report.published == 2 && report.error.empty() && !report.unexpectedFailure &&
              jobs.progress() == 1.0, "batch publishes both isolated files and reports completion");
        const auto first = readWav(path("batch-001.wav"), 2, 8);
        const auto second = readWav(path("batch-002.wav"), 2, 8);
        check(first == readWav(path("mono-full.wav"), 2, 8), "aligned stem for track one");
        for (auto sample : second[0])
            checkNear(sample, 0.70710678F, "second stem includes both direct and pre-fader send");
    }
    {
        application::ExportBatch jobs{frozen, {
            {path("partial-001.wav"), request(0, 8)},
            {path("partial-002.wav"), request(0, 8), wavFloat32, false, tracks::TrackId{9999}}}};
        const auto report = waitForBatch(jobs);
        check(report.published == 1 && !report.error.empty() && jobs.progress() == 0.5 &&
              std::filesystem::exists(path("partial-001.wav")) &&
              !std::filesystem::exists(path("partial-002.wav")), "batch reports incomplete publication");
    }
    {
        std::promise<void> release;
        auto barrier = release.get_future().share();
        application::ExportBatch jobs{[barrier, &frozen](const auto& file, auto callbacks) {
            barrier.wait();
            return frozen(file, callbacks);
        }, {{path("cancel-job.wav"), request(0, 8)}}};
        jobs.cancel();
        release.set_value();
        const auto report = waitForBatch(jobs);
        check(report.published == 0 && !report.error.empty() &&
            !std::filesystem::exists(path("cancel-job.wav")), "background cancellation does not publish");
    }

    // Operator-selected offline metering. JUCE decodes the files while the
    // reference quantities are known analytically from the generated samples.
    using FileAnalysis = platform::juce_adapter::OfflineFileAnalysis;
    auto analyze = [](const std::filesystem::path& input) {
        FileAnalysis job(juce::File{juce::String{input.string()}});
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (!job.report() && std::chrono::steady_clock::now() < limit)
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        check(job.report() != nullptr, "analysis must finish");
        if (!job.report()->error) check(job.progress() == 1, "analysis terminal progress");
        return *job.report();
    };
    constexpr int n = audio::SignalAnalysis::fftSize;
    constexpr int count = 8 * n;
    constexpr int bin = 64;
    std::vector<float> signal(count), inverse(count), quadrature(count);
    for (int i = 0; i < count; ++i) {
        const auto phase = 2.0 * std::numbers::pi * i * bin / n;
        signal[i] = static_cast<float>(0.50 * std::sin(phase));
        inverse[i] = -0.5F * signal[i];
        quadrature[i] = static_cast<float>(0.25 * std::cos(phase));
    }
    const auto stereoTest = path("meter-reference.wav");
    writeSource(juce::File{juce::String{stereoTest.string()}}, {signal, inverse}, 48000);
    {
        Adapter exportAdapter;
        application::DawApplication converter{exportAdapter, timeline::SampleRate{48000}};
        const auto track = importTrack(converter,stereoTest,media::AudioChannelLayout::stereo);
        const auto start = 107;
        const auto end = start+4097;
        auto hq = request(start,end,44100,2,127);
        hq.highQualityResampling = true;
        ProgressProbe meter;
        compareExport(converter,path("converted.wav"),hq,{&meter,cancellationRequested,progress});
        constexpr auto convertedLength = (4097 * 441 + 479) / 480;
        check(meter.monotonic && meter.reachedTerminal && meter.total==convertedLength,
              "final progress counts published converted frames");
        const auto aiff = path("converted-stem.aiff");
        const auto stemResult = converter.exportWav({aiff,hq,aiffPcm24,false,track});
        check(stemResult.success() && stemResult.renderedFrames.value==convertedLength,
              "HQ isolated AIFF stem length");
        const auto mixedFile = analyze(path("converted.wav"));
        const auto stemFile = analyze(aiff);
        check(!mixedFile.error && !stemFile.error &&
              mixedFile.signal.rate==44100 && stemFile.signal.rate==44100 &&
              mixedFile.signal.frames==convertedLength && stemFile.signal.frames==convertedLength &&
              mixedFile.signal.channels==2 && stemFile.signal.channels==2 &&
              mixedFile.signal.peak[0]>0.48 &&
              std::abs(stemFile.signal.peak[0]-mixedFile.signal.peak[0])<0.000001,
              "converted float WAV and AIFF PCM24 decode at correct rate with matching peak");
        check(converter.exportWav({aiff,hq,aiffPcm24,false,track}).status==
                  audio::WavExportStatus::destinationExists,"converted stem no replacement");
        ProgressProbe interrupted;
        interrupted.cancel=true;
        const auto target = path("cancelled-conversion.wav");
        const auto aborted = converter.exportWav({target,hq},
            {&interrupted,cancellationRequested,progress});
        check(aborted.status==audio::WavExportStatus::cancelled &&
              !interrupted.reachedTerminal && !std::filesystem::exists(target),
              "cancelled conversion never publishes a final WAV");
    }
    const auto polarity = analyze(stereoTest);
    const auto& stats = polarity.signal;
    check(!polarity.error && stats.frames == count && stats.rate == 48000 && stats.channels == 2 &&
          stats.correlation && std::abs(*stats.correlation + 1.0) < 1e-8 &&
          std::abs(stats.peak[0] - 0.5) < 1e-6 && std::abs(stats.peak[1] - 0.25) < 1e-6 &&
          std::abs(stats.rms[0] - 0.5 / std::sqrt(2.0)) < 1e-6 &&
          std::abs(stats.rms[1] - 0.25 / std::sqrt(2.0)) < 1e-6,
          "polarity, sample peak and RMS agree with analytical reference");
    check(stats.dominantHz && *stats.dominantHz == 1500 && stats.relativePower[bin] == 1.0 &&
          stats.relativePower[2 * bin] < 0.001, "FFT preserves anti-phase content in correct bin");
    for (const auto* pair : {&signal, &quadrature}) {
        const auto file = path(pair == &signal ? "meter-positive.wav" : "meter-orthogonal.wav");
        writeSource(juce::File{juce::String{file.string()}}, {signal, *pair}, 48000);
        const auto phase = analyze(file);
        check(!phase.error && phase.signal.correlation &&
              std::abs(*phase.signal.correlation - (pair == &signal ? 1.0 : 0.0)) < 1e-6,
              "in-phase and quadrature pairs produce the expected correlation");
    }
    for (const auto file : {"24-1.aiff", "16-2.wav", "24-2.aiff", "16-1.wav"}) {
        const auto decoded = analyze(path(file));
        check(!decoded.error && decoded.signal.frames == 5 && decoded.signal.peak[0] > 0.0,
              "short integer WAV and AIFF are measured exactly including the tail");
        if (decoded.signal.channels == 1)
            check(!decoded.signal.correlation, "mono correlation is undefined");
    }
    const auto quiet = path("meter-silent.wav");
    writeSource(juce::File{juce::String{quiet.string()}},
                {std::vector<float>(1234), std::vector<float>(1234)}, 48000);
    const auto silence = analyze(quiet);
    check(!silence.error && !silence.signal.dominantHz && !silence.signal.correlation &&
          silence.signal.peak[0] == 0 && silence.signal.rms[1] == 0 && silence.signal.frames == 1234,
          "silence has no spectral peak or stereo correlation");
    const auto shortFile = path("short-physical.wav");
    std::filesystem::copy_file(stereoTest, shortFile);
    std::filesystem::resize_file(shortFile, 2048);
    check(analyze(shortFile).error && analyze(path("existing.wav")).error,
          "truncated and unrelated data are rejected");
    audio::SignalAnalyzer edge{1, 48000};
    const float impulse = 0.25F;
    const float* sole = &impulse;
    check(edge.consume(&sole, 1) && edge.finish().dominantHz &&
          std::all_of(edge.finish().relativePower.begin(), edge.finish().relativePower.end(),
                      [](double p) { return std::abs(p - 1.0) < 1e-10; }),
          "single impulse on the first frame has a flat spectrum");
    audio::SignalAnalyzer invalidMeter{1, 48000};
    const float bad = std::numeric_limits<float>::quiet_NaN();
    sole = &bad;
    check(!invalidMeter.consume(&sole, 1), "meter rejects non-finite samples");

    if (argc == 2 && std::string_view{argv[1]} == "--retain-fixtures") {
        std::cout << "Export fixtures: " << directory.getFullPathName() << '\n';
    } else {
        check(directory.deleteRecursively(), "temporary export directory must clean up");
    }
    std::cout << "All audio export tests passed\n";
    return EXIT_SUCCESS;
}
