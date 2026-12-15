// One explicit bundle per invocation. Scanning and offline rendering execute here.
#include <juce_audio_processors_headless/juce_audio_processors_headless.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include <nlohmann/json.hpp>
#include "BundleVerification.h"
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
constexpr int block = 512;
constexpr auto maxRequest = 24 * 1024 * 1024;

void require(bool ok, const std::string& reason) {
    if (!ok) throw std::runtime_error(reason);
}

juce::File file(const fs::path& path) {
    require(path.is_absolute(), "Use absolute paths");
    return juce::File(juce::String::fromUTF8(path.string().c_str()));
}

// A new sibling directory holds the incomplete file. A hard link publishes it
// without the existence-check/rename race that can overwrite a user's export.
class StagedFile {
public:
    explicit StagedFile(const fs::path& target)
        : destination(target), folder(target.parent_path() / (".vitadaw-" + juce::Uuid{}.toString().toStdString())),
          data(folder / "payload") {
        require(target.is_absolute() && !fs::exists(target), "Destination already exists or path is relative");
        require(fs::create_directory(folder), "Cannot stage output");
    }
    ~StagedFile() {
        std::error_code ec;
        fs::remove(data, ec);
        fs::remove(folder, ec);
    }
    void publish() const { fs::create_hard_link(data, destination); }
    const fs::path destination, folder, data;
};

std::unique_ptr<juce::AudioFormatReader> openWav(const fs::path& path) {
    auto stream = file(path).createInputStream();
    require(stream && stream->openedOk(), "Cannot open input WAV");
    juce::WavAudioFormat wav;
    std::unique_ptr<juce::AudioFormatReader> reader(wav.createReaderFor(stream.release(), true));
    require(reader && reader->lengthInSamples > 0 && reader->sampleRate >= 8000 &&
            reader->sampleRate <= 384000 && (reader->numChannels == 1 || reader->numChannels == 2),
            "Expected a non-empty mono or stereo WAV");
    require(reader->lengthInSamples <= 0x7fff0000LL / (4 * reader->numChannels),
            "Render exceeds this host's 2 GiB safety limit");
    return reader;
}

void finiteSamples(const juce::AudioBuffer<float>& audio) {
    for (int c = 0; c < audio.getNumChannels(); ++c)
        for (int i = 0; i < audio.getNumSamples(); ++i)
            if (!std::isfinite(audio.getSample(c, i)))
                throw std::runtime_error("Non-finite audio, render cancelled");
}

void render(juce::AudioFormatReader& input, const StagedFile& staged,
            juce::AudioPluginInstance& processor, bool bypass, juce::int64 tailFrames) {
    const int latency = bypass ? 0 : processor.getLatencySamples();
    require(latency >= 0 && latency <= input.sampleRate * 30, "Unsupported plug-in latency");
    const int channels = static_cast<int>(input.numChannels);
    const auto duration = input.lengthInSamples + tailFrames;
    require(duration <= 0x7fff0000LL / (4 * input.numChannels),
            "Render including tail exceeds the 2 GiB safety limit");
    auto stream = file(staged.data).createOutputStream();
    require(stream && stream->openedOk(), "Output creation failed");
    std::unique_ptr<juce::OutputStream> target = std::move(stream);
    juce::WavAudioFormat wav;
    auto writer = wav.createWriterFor(target, juce::AudioFormatWriterOptions{}
        .withSampleRate(input.sampleRate).withNumChannels(channels).withBitsPerSample(32)
        .withSampleFormat(juce::AudioFormatWriterOptions::SampleFormat::floatingPoint));
    require(writer != nullptr, "Cannot start WAV writer");
    juce::AudioBuffer<float> audio(channels, block);
    juce::MidiBuffer midi;
    const auto total = duration + latency;
    for (juce::int64 pos = 0; pos < total; pos += block) {
        const int count = static_cast<int>(std::min<juce::int64>(block, total - pos));
        audio.setSize(channels, count, false, false, true);
        audio.clear();
        // Only read source frames. The remaining zero input keeps the effect
        // running for its fixed latency and the user-selected decay interval.
        if (pos < input.lengthInSamples) {
            const int n = static_cast<int>(std::min<juce::int64>(count, input.lengthInSamples - pos));
            require(input.read(&audio, 0, n, pos, true, channels == 2), "WAV read failed");
            finiteSamples(audio);
        }
        if (!bypass) {
            midi.clear();
            processor.processBlock(audio, midi);
            require(processor.getLatencySamples() == latency, "Latency changed during render");
            require(audio.getNumChannels() == channels && audio.getNumSamples() == count,
                    "Plug-in changed block dimensions");
            finiteSamples(audio);
        }
        const int skip = static_cast<int>(std::clamp<juce::int64>(latency - pos, 0, count));
        if (count > skip)
            require(writer->writeFromAudioSampleBuffer(audio, skip, count - skip), "WAV write failed");
    }
    require(writer->flush(), "WAV flush failed");
    writer.reset();
    auto check = openWav(staged.data);
    require(check->lengthInSamples == duration && check->numChannels == input.numChannels
            && check->sampleRate == input.sampleRate && check->usesFloatingPointData
            && fs::file_size(staged.data) >= static_cast<uintmax_t>(duration) * channels * 4,
            "Incomplete WAV output");
    check.reset();
}

Json run(const Json& request, std::unique_ptr<StagedFile>& output) {
    const auto path = request.at("plugin").get<std::string>();
    const auto bundle = file(path);
    require(bundle.exists() && bundle.hasFileExtension("vst3;component"), "Select a VST3 or AU bundle");
    const auto digest = vitadaw::platform::host::verifiedBundleDigest(bundle);
#if JUCE_MAC
    require(digest.isNotEmpty(), "Bundle signature or executable check failed");
#endif
    const bool processing = request.contains("input");
    auto reader = processing ? openWav(request.at("input").get<std::string>()) : nullptr;
    const auto rate = reader ? reader->sampleRate : 48000.0;
    juce::int64 tailFrames{};
    if (request.contains("tailSeconds")) {
        const auto& tail = request.at("tailSeconds");
        require(processing && tail.is_number_integer() && tail>=0 && tail<=10,
                "Tail length must be a whole number from 0 to 10 seconds");
        tailFrames=static_cast<juce::int64>(std::llround(rate*tail.get<int>()));
    }
    juce::AudioPluginFormatManager manager;
    juce::addHeadlessDefaultFormatsToManager(manager);
    juce::OwnedArray<juce::PluginDescription> descriptions;
    for (auto* format : manager.getFormats())
        if (format->fileMightContainThisPluginType(bundle.getFullPathName()))
            format->findAllTypesForFile(descriptions, bundle.getFullPathName());
    if (descriptions.isEmpty() && bundle.hasFileExtension("component"))
        throw std::runtime_error("AU not found or blocked. Check macOS AU registration and architecture.");
    require(descriptions.size() == 1 && !descriptions[0]->isInstrument,
            "Expected exactly one loadable effect, not an instrument or shell");
    const auto& description = *descriptions[0];
    const auto identity = (description.createIdentifierString() + "@" + description.version).toStdString();
    if (request.contains("identity"))
        require(request.at("identity") == identity, "Plug-in or version changed: scan again");
    juce::String error;
    auto instance = manager.createPluginInstance(description, rate, block, error);
    require(instance != nullptr, "Instantiation failed: " + error.toStdString());
    auto& fx = *instance;
    fx.setNonRealtime(true);
    if (request.contains("state")) {
        require(request.contains("identity"), "State has no plug-in identity");
        juce::MemoryOutputStream state;
        require(juce::Base64::convertFromBase64(state, juce::String(request.at("state").get<std::string>()))
                && state.getDataSize() <= maxRequest / 2, "Invalid plug-in state");
        if (state.getDataSize()) fx.setStateInformation(state.getData(), static_cast<int>(state.getDataSize()));
    }
    if (reader) {
        const auto channels = static_cast<int>(reader->numChannels);
        auto layout = fx.getBusesLayout();
        require(!layout.inputBuses.isEmpty() && !layout.outputBuses.isEmpty(), "Effect has no main input or output");
        for (auto* buses : {&layout.inputBuses, &layout.outputBuses}) {
            for (auto& bus : *buses) bus = juce::AudioChannelSet::disabled();
            buses->getReference(0) = channels == 1 ? juce::AudioChannelSet::mono() : juce::AudioChannelSet::stereo();
        }
        require(fx.setBusesLayout(layout) && fx.getTotalNumInputChannels() == channels
                && fx.getTotalNumOutputChannels() == channels, "Effect does not support this WAV layout");
    }
    fx.setRateAndBufferSizeDetails(rate, block);
    const auto& parameters = fx.getParameters();
    require(parameters.size() <= 4096, "Too many parameters for the generic editor");
    for (const auto& change : request.value("changes", Json::array())) {
        const int index = change.at("index").get<int>();
        const float value = change.at("value").get<float>();
        require(index >= 0 && index < parameters.size() && value >= 0 && value <= 1,
                "Invalid normalized parameter");
        parameters[index]->setValueNotifyingHost(value);
    }
    fx.prepareToPlay(rate, block);
    Json result{{"ok", true}, {"identity", identity}, {"format", description.pluginFormatName.toStdString()},
                {"name", description.name.toStdString()}, {"latency", fx.getLatencySamples()},
                {"parameters", Json::array()}};
    // Pass the selected effect descriptor back to the UI. No in-process
    // rescan when the operator explicitly opts in to trusted monitor FX.
    result["binaryHash"] = digest.toStdString();
    result["instrument"] = description.isInstrument;
    result["version"] = description.version.toStdString();
    result["uid"] = description.uniqueId;
    result["legacy"] = description.deprecatedUid;
    result["manufacturer"] = description.manufacturerName.toStdString();
    result["inputs"] = description.numInputChannels;
    result["outputs"] = description.numOutputChannels;
    for (const auto* param : parameters)
        result["parameters"].push_back({{"name", param->getName(80).toStdString()}, {"value", param->getValue()}});
    if (reader) {
        const auto dest = request.at("output").get<std::string>();
        require(file(dest).hasFileExtension("wav"), "Destination must be a new .wav file");
        const auto bypass = request.value("bypass", false);
        output = std::make_unique<StagedFile>(dest);
        render(*reader, *output, fx, bypass, tailFrames);
        result["frames"] = reader->lengthInSamples + tailFrames;
        result["tailFrames"] = tailFrames;
        result["bypass"] = bypass;
    }
    juce::MemoryBlock state;
    fx.getStateInformation(state);
    if (state.getSize() > 0 && state.getSize() <= maxRequest / 2)
        result["state"] = juce::Base64::toBase64(state.getData(), state.getSize()).toStdString();
    fx.releaseResources();
    return result;
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "usage: vitadaw_plugin_host request.json new-response.json\n";
        return 2;
    }
    juce::ScopedJuceInitialiser_GUI juceRuntime;
    try {
        StagedFile response(fs::absolute(argv[2]));
        Json result;
        try {
            require(fs::file_size(argv[1]) <= maxRequest, "Request too large");
            std::unique_ptr<StagedFile> output;
            result = run(Json::parse(std::ifstream(argv[1])), output);
            if (output) output->publish();
        } catch (const std::exception& e) {
            result = {{"ok", false}, {"error", e.what()}};
        }
        std::ofstream out(response.data);
        out << result.dump();
        out.close();
        require(out.good(), "Cannot write response");
        response.publish();
        return result.at("ok") == true ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 2;
    }
}
