#include "vitadaw/platform/juce/HostedEffect.h"
#include "vitadaw/platform/host/BundleVerification.h"
#include "vitadaw/platform/host/InsertExchange.h"

#include <juce_audio_processors/juce_audio_processors.h>
#include <chrono>
#include <mutex>
#include <thread>

namespace vitadaw::platform::juce_adapter::hosted {
namespace {
using namespace processors;

void require(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

struct Approval {
    juce::File bundle;
    juce::PluginDescription description;
    juce::String digest;
    std::string name, identity, format;
    std::size_t controls{};

    bool matches(const ProcessorState& state) const {
        const auto data = externalEffectData(state);
        return data.identity == identity && data.format == format &&
               data.name == name && controls == state.parameters.size();
    }
};

class EditorWindow final : public juce::DocumentWindow {
public:
    explicit EditorWindow(const juce::String& name) :
        DocumentWindow(name, juce::Colour{0xff14191f}, closeButton) {
        setUsingNativeTitleBar(true);
    }
    void closeButtonPressed() override { setVisible(false); }
};

class Runtime;

// Message-thread checkpoint for the lifetime of one approval, including
// periods when only history owns it. Never retain the permit in a checkpoint:
// the permit itself owns this cache. Preserve bypass and routing in the model.
struct Checkpoint {
    ProcessorState frozen;
    std::uint64_t revision{};
    std::weak_ptr<Runtime> latest;

    void remember(const ProcessorState& state, std::uint64_t version) {
        auto copy = state;
        copy.externalPermit.reset();
        frozen = std::move(copy);
        revision = version;
    }

    bool restore(ProcessorState& state, std::uint64_t version) const {
        if (!frozen.id.isValid()) return version == 0;
        if (frozen.id != state.id || revision != version) return false;
        state.parameters = frozen.parameters;
        state.serializedState = frozen.serializedState;
        return true;
    }
};

class Runtime final : private juce::AudioProcessorListener {
public:
    Runtime(const Approval& approval, const ProcessorState& state, ProcessingFormat format,
            std::shared_ptr<Checkpoint> checkpoint = {})
        : id(state.id), format_(format), channels_(static_cast<int>(format.channelCount())),
          controls_(state.parameters.size()), checkpoint_(std::move(checkpoint)),
          edits_(checkpoint_ ? externalEffectEdits(state) : nullptr) {
        const auto rate = format.sampleRate.hertz();
        require(format.isValid() && rate >= 8000 && rate <= 384000 &&
                format.maximumBlockSize <= 16384, "Unsupported insert format");
        require(approval.digest.isNotEmpty() &&
                host::verifiedBundleDigest(approval.bundle) == approval.digest,
                "Plug-in executable changed or signature invalid. Scan again.");
        const auto block = static_cast<int>(format.maximumBlockSize);
        juce::addDefaultFormatsToManager(manager_);
        juce::String error;
        effect_ = manager_.createPluginInstance(approval.description, rate, block, error);
        if (!effect_) throw std::runtime_error(error.toStdString());
        juce::PluginDescription actual;
        effect_->fillInPluginDescription(actual);
        require(!actual.isInstrument && actual.pluginFormatName == approval.description.pluginFormatName &&
                (actual.createIdentifierString() + "@" + actual.version).toStdString() == approval.identity,
                "Plug-in identity changed or instrument selected");
        effect_->setNonRealtime(format.mode == ProcessingMode::offline);
        const auto chunk = externalEffectData(state).chunk;
        if (!chunk.empty()) effect_->setStateInformation(chunk.data(), static_cast<int>(chunk.size()));
        auto layout = effect_->getBusesLayout();
        for (auto* buses : {&layout.inputBuses, &layout.outputBuses}) {
            require(!buses->isEmpty(), "Missing audio bus");
            for (auto& bus : *buses) bus = juce::AudioChannelSet::disabled();
            buses->getReference(0) = channels_ == 1 ? juce::AudioChannelSet::mono()
                                                   : juce::AudioChannelSet::stereo();
        }
        require(effect_->setBusesLayout(layout) && effect_->getTotalNumInputChannels() == channels_ &&
                effect_->getTotalNumOutputChannels() == channels_, "Incompatible channel configuration");
        const auto& parameters = effect_->getParameters();
        require(parameters.size() == static_cast<int>(controls_), "Parameter layout changed");
        effect_->setRateAndBufferSizeDetails(rate, block);
        for (const auto& p : state.parameters) {
            auto* control = parameters[static_cast<int>(p.id.value - 1)];
            if (control->getValue() != p.value) control->setValueNotifyingHost(p.value);
        }
        midi_.ensureSize(4096);
        work_.setSize(channels_, block);
        effect_->prepareToPlay(rate, block);
        try {
            latency_ = effect_->getLatencySamples();
            require(latency_ >= 0 && latency_ <= rate * 2, "Unsupported plug-in latency");
            const auto seconds = effect_->getTailLengthSeconds();
            if (std::isinf(seconds) && seconds > 0) tail_ = {TailKind::infinite,{}};
            else if (seconds == 0) tail_ = {TailKind::none,{}};
            else if (seconds > 0 && seconds <= 86400)
                tail_ = {TailKind::finite,{static_cast<std::uint64_t>(std::ceil(seconds * rate))}};
            if (format.mode == ProcessingMode::realtime)
                exchange_ = std::make_unique<host::InsertExchange>(rate,block,channels_,latency_);
            effect_->addListener(this);
            if (exchange_) worker_ = std::jthread([this](std::stop_token token) { work(token); });
        } catch (...) {
            effect_->removeListener(this);
            effect_->releaseResources();
            throw;
        }
    }

    ~Runtime() override {
        if (worker_.joinable()) { worker_.request_stop(); worker_.join(); }
        editor_.reset();
        // Removal can be undone after every live plan has retired. Capture
        // unsaved editor changes after the worker stops, before releasing the
        // SDK object. If this fails, revision mismatch blocks stale recreation.
        if (edits_ && checkpoint_->latest.expired() &&
            checkpoint_->revision != edits_->revision()) {
            try {
                auto copy = checkpoint_->frozen;
                (void)capture(copy, true);
            } catch (...) {}
        }
        effect_->removeListener(this);
        try { effect_->releaseResources(); } catch (...) {}
    }

    bool matches(const ProcessingFormat& f) const noexcept {
        return f.mode == format_.mode && f.sampleRate == format_.sampleRate &&
            f.maximumBlockSize == format_.maximumBlockSize && f.channelLayout == format_.channelLayout;
    }
    bool healthy() const noexcept {
        return !changed_.load(std::memory_order_acquire) && (!exchange_ || exchange_->ready());
    }
    ProcessingFrameCount latency() const noexcept {
        return {exchange_ ? exchange_->delay() : static_cast<std::uint64_t>(latency_)};
    }
    TailInfo tail() const noexcept { return tail_; }
    std::size_t bytes() const noexcept {
        return sizeof(*this) + (exchange_ ? exchange_->bytes() : 0) + 4096 +
            format_.maximumBlockSize * channels_ * sizeof(float);
    }

    bool capture(ProcessorState& copy, bool retiring = false) {
        // Only on a control-side copy, never on a callback, and never race
        // getStateInformation against an SDK processing or parameter call.
        if (id != copy.id || copy.parameters.size() != controls_ || !healthy()) return false;
        if (!edits_ || (!retiring && exchange_ && !exchange_->idle())) return false;
        const auto revision = edits_->revision();
        std::unique_lock lock(native_, std::try_to_lock);
        if (!lock || !healthy()) return false;
        const auto data = externalEffectData(copy);
        juce::MemoryBlock chunk;
        effect_->getStateInformation(chunk);
        if (chunk.isEmpty() && !data.chunk.empty()) return false;
        const auto& params = effect_->getParameters();
        if (params.size() != static_cast<int>(controls_)) return false;
        for (auto& p : copy.parameters)
            p.value = params[static_cast<int>(p.id.value - 1)]->getValue();
        copy.serializedState = packExternalEffect(data.format, data.name, data.identity,
            {static_cast<const std::uint8_t*>(chunk.getData()),chunk.getSize()});
        if (!healthy() || !validExternalEffectState(copy) || revision != edits_->revision()) return false;
        checkpoint_->remember(copy, revision);
        return true;
    }

    bool show() {
        if (!healthy() || !exchange_ ||
            !juce::Desktop::getInstance().getDisplays().getPrimaryDisplay()) return false;
        if (!editor_) {
            auto title = effect_->getName() + "  /  Insert #" + juce::String(juce::uint64(id.value));
            auto window = std::make_unique<EditorWindow>(title);
            std::unique_ptr<juce::AudioProcessorEditor> component;
            if (effect_->hasEditor()) component.reset(effect_->createEditorAndMakeActive());
            if (!component) {
                if (controls_ == 0) return false;
                component = std::make_unique<juce::GenericAudioProcessorEditor>(*effect_);
                window->setName(title + "  /  Generic parameters");
            }
            window->setContentOwned(component.release(), true);
            window->centreWithSize(window->getWidth(), window->getHeight());
            editor_ = std::move(window);
        }
        editor_->setVisible(true);
        editor_->toFront(true);
        return true;
    }

    void parameter(PreparedParameterEvent event) noexcept {
        if (!event.parameter.isValid() || event.parameter.value > controls_ ||
            event.frameOffset != 0 || !(event.preparedValue >= 0.f && event.preparedValue <= 1.f)) return;
        if (exchange_) exchange_->parameter(event);
        else try { apply(event); } catch (...) { fail(); }
    }

    ProcessStatus process(const ProcessorProcessContext& ctx, audio::ConstAudioBlockView input,
                          audio::AudioBlockView output, bool reset) noexcept {
        const auto n = ctx.frameCount;
        const auto count = format_.channelCount();
        if (!input.isValid() || !output.isValid() || !n || n > format_.maximumBlockSize ||
            n > input.frameCount || n > output.frameCount || input.channelCount != count ||
            output.channelCount != count) return ProcessStatus::failed;
        for (std::size_t c = 0; c < count; ++c)
            if (!input.channels[c] || !output.channels[c]) return ProcessStatus::failed;
        const auto frames = static_cast<int>(n);
        if (exchange_) {
            exchange_->process(input.channels,output.channels,frames,reset);
            return ProcessStatus::processed;
        }
        // A separate non-realtime instance runs synchronously on the render thread.
        try {
            for (int c = 0; c < channels_; ++c) work_.copyFrom(c,0,input.channels[c],frames);
            if (!run(frames,reset,{})) return ProcessStatus::failed;
            for (int c = 0; c < channels_; ++c) {
                const auto* samples = work_.getReadPointer(c);
                for (int i = 0; i < frames; ++i) {
                    if (!std::isfinite(samples[i])) return ProcessStatus::failed;
                    output.channels[c][i] = samples[i];
                }
            }
            return ProcessStatus::processed;
        } catch (...) { fail(); return ProcessStatus::failed; }
    }

    const ProcessorInstanceId id;

private:
    void fail() noexcept {
        changed_.store(true, std::memory_order_release);
        if (exchange_) exchange_->fail();
    }
    void audioProcessorParameterChanged(juce::AudioProcessor*,int,float) override {
        if (edits_) edits_->noteEdit();
    }
    void audioProcessorChanged(juce::AudioProcessor*,const ChangeDetails& changes) override {
        if (edits_ && (changes.programChanged || changes.nonParameterStateChanged))
            edits_->noteEdit();
        if (changes.latencyChanged || changes.parameterInfoChanged) fail();
    }
    void apply(PreparedParameterEvent event) {
        effect_->getParameters()[static_cast<int>(event.parameter.value - 1)]->
            setValueNotifyingHost(event.preparedValue);
    }
    bool run(int size, bool reset, std::span<const PreparedParameterEvent> controls) {
        if (!healthy()) return false;
        if (reset) effect_->reset();
        for (auto event : controls) apply(event);
        juce::AudioBuffer<float> view(work_.getArrayOfWritePointers(),channels_,size);
        midi_.clear();
        effect_->processBlock(view,midi_);
        if (view.getNumChannels() != channels_ || view.getNumSamples() != size ||
            effect_->getLatencySamples() != latency_) fail();
        return healthy();
    }
    void work(std::stop_token token) noexcept {
        while (!token.stop_requested() && healthy()) {
            const bool didWork = exchange_->work(work_.getArrayOfWritePointers(),
                [this](int n, bool reset, auto events) {
                    std::lock_guard lock(native_);
                    return run(n,reset,events);
                });
            if (!didWork) std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }

    const ProcessingFormat format_;
    const int channels_;
    const std::size_t controls_;
    const std::shared_ptr<Checkpoint> checkpoint_;
    const std::shared_ptr<const ExternalEffectEdits> edits_;
    juce::AudioPluginFormatManager manager_;
    std::unique_ptr<juce::AudioPluginInstance> effect_;
    std::unique_ptr<EditorWindow> editor_;
    juce::AudioBuffer<float> work_;
    juce::MidiBuffer midi_;
    int latency_{};
    TailInfo tail_{TailKind::unknown,{}};
    std::unique_ptr<host::InsertExchange> exchange_;
    std::atomic<bool> changed_{};
    std::mutex native_;
    std::jthread worker_;
};

// Weak references only, confined to the message thread. Closing the external
// browser does not close an insert editor. Retiring a plan releases its editor
// only after the last processor using that instance has left the audio graph.
std::vector<std::weak_ptr<Runtime>>& registry() {
    static std::vector<std::weak_ptr<Runtime>> entries;
    std::erase_if(entries, [](const auto& x) { return x.expired(); });
    return entries;
}

bool messageThread() {
    auto* manager = juce::MessageManager::getInstanceWithoutCreating();
    return manager && manager->isThisTheMessageThread();
}

std::shared_ptr<Runtime> findLive(ProcessorInstanceId id) {
    if (!messageThread() || !id.isValid()) return {};
    auto& entries = registry();
    for (auto it = entries.rbegin(); it != entries.rend(); ++it)
        if (auto runtime = it->lock(); runtime && runtime->id == id) return runtime;
    return {};
}

struct Session {
    explicit Session(Approval value) : approval(std::move(value)) {}
    const Approval approval;
    ProcessorInstanceId boundId;
    std::vector<std::weak_ptr<Runtime>> instances;
    const std::shared_ptr<Checkpoint> checkpoint = std::make_shared<Checkpoint>();

    std::shared_ptr<Runtime> current(ProcessorInstanceId id) {
        std::erase_if(instances, [](const auto& x) { return x.expired(); });
        for (auto it = instances.rbegin(); it != instances.rend(); ++it)
            if (auto r = it->lock(); r && r->id == id) return r;
        return {};
    }

    std::shared_ptr<Runtime> prepare(const ProcessorState& state, const ProcessingFormat& format) {
        if (!messageThread() || (boundId.isValid() && boundId != state.id)) return {};
        // An offline job owns a frozen copy. Never replace it with current
        // editor values or let its private instance mark the project dirty.
        if (format.mode == ProcessingMode::offline)
            return std::make_shared<Runtime>(approval,state,format);

        auto active = current(state.id);
        if (active && active->matches(format)) return active;
        const auto edits = externalEffectEdits(state);
        if (!edits) return {};
        const auto version = edits->revision();
        auto frozen = state;
        // A device format change must clone the actual editor state. If the
        // worker is busy or state changed during capture, refuse the candidate.
        if (active ? !active->capture(frozen) : !checkpoint->restore(frozen, version))
            return {};
        auto runtime = std::make_shared<Runtime>(approval,frozen,format,checkpoint);
        if (version != edits->revision()) return {};
        checkpoint->remember(frozen, version);
        instances.emplace_back(runtime);
        registry().emplace_back(runtime);
        checkpoint->latest = runtime;
        boundId = state.id;
        return runtime;
    }
};

class HostedProcessor final : public IAudioProcessor {
public:
    HostedProcessor(std::shared_ptr<Session> session, const ProcessorState& state)
        : session_(std::move(session)), state_(state) {}
    ~HostedProcessor() override {
        // The export job runs off the GUI thread. Transfer destruction of
        // its private native instance back to the JUCE message thread.
        if (runtime_ && !messageThread())
            juce::MessageManager::callAsync([r = std::move(runtime_)]() mutable { r.reset(); });
    }
    bool prepare(const ProcessingFormat& format) override {
        if (runtime_) return false;
        // A background export has already frozen its own copy of the state.
        // No callback takes this path. No mutex is held across the handoff.
        const bool dispatched = juce::MessageManager::callSync([&] {
            try { runtime_ = session_->prepare(state_,format); } catch (...) { runtime_.reset(); }
        });
        state_ = {};
        return dispatched && runtime_ != nullptr;
    }
    void reset() noexcept override { reset_ = true; }
    void applyParameter(PreparedParameterEvent event) noexcept override {
        if (runtime_) runtime_->parameter(event);
    }
    ProcessStatus processBlock(const ProcessorProcessContext& ctx, audio::ConstAudioBlockView input,
                               audio::AudioBlockView output) noexcept override {
        if (!runtime_) return ProcessStatus::failed;
        const bool reset = std::exchange(reset_,false) ||
            ctx.discontinuity == TemporalDiscontinuity::seek ||
            ctx.discontinuity == TemporalDiscontinuity::hardDiscontinuity;
        return runtime_->process(ctx,input,output,reset);
    }
    ProcessingFrameCount latency() const noexcept override { return runtime_ ? runtime_->latency() : ProcessingFrameCount{}; }
    TailInfo tail() const noexcept override { return runtime_ ? runtime_->tail() : TailInfo{TailKind::unknown,{}}; }
    ProcessorCapabilities capabilities() const noexcept override { return {false,true,true,true}; }
    std::size_t runtimeMemoryBytes() const noexcept override {
        return sizeof(*this) + (runtime_ ? runtime_->bytes() : 0);
    }
private:
    std::shared_ptr<Session> session_;
    ProcessorState state_;
    std::shared_ptr<Runtime> runtime_;
    bool reset_{};
};

class Permit final : public ExternalEffectPermit, public ExternalEffectEdits {
public:
    explicit Permit(Approval approval) : session_(std::make_shared<Session>(std::move(approval))) {}
    std::unique_ptr<IAudioProcessor> create(const ProcessorState& state) const override {
        if (state.externalPermit.get() != this || !session_->approval.matches(state)) return {};
        return std::make_unique<HostedProcessor>(session_, state);
    }
    bool capture(ProcessorState& copy) const override {
        if (!messageThread() || !session_->approval.matches(copy)) return false;
        if (auto runtime = session_->current(copy.id)) return runtime->capture(copy);
        return (!session_->boundId.isValid() || session_->boundId == copy.id) &&
               session_->checkpoint->restore(copy, revision());
    }
private:
    const std::shared_ptr<Session> session_;
};
} // namespace

processors::ProcessorState authorize(const juce::File& bundle, const juce::var& scan,
                                     const juce::var& settings, const ProcessorState* reconnect) {
    Approval approval;
    auto& description = approval.description;
    description.fileOrIdentifier = bundle.getFullPathName();
    description.pluginFormatName = scan["format"].toString();
    description.name = scan["name"].toString();
    description.version = scan["version"].toString();
    description.manufacturerName = scan["manufacturer"].toString();
    description.uniqueId = static_cast<int>(scan["uid"]);
    description.deprecatedUid = static_cast<int>(scan["legacy"]);
    description.numInputChannels = static_cast<int>(scan["inputs"]);
    description.numOutputChannels = static_cast<int>(scan["outputs"]);
    approval.bundle = bundle;
    approval.digest = scan["binaryHash"].toString();
    approval.name = description.name.toStdString();
    approval.format = description.pluginFormatName.toStdString();
    approval.identity = scan["identity"].toString().toStdString();
    const auto* parameters = scan["parameters"].getArray();
    require(messageThread() && static_cast<bool>(scan["ok"]) && parameters &&
            parameters->size() <= static_cast<int>(maximumExternalParameters) &&
            !static_cast<bool>(scan["instrument"]) &&
            settings["identity"].toString() == scan["identity"].toString() &&
            ((approval.format == "VST3" && bundle.hasFileExtension("vst3")) ||
             (approval.format == "AudioUnit" && bundle.hasFileExtension("component"))) &&
            approval.digest.length() == 64 && approval.digest == host::verifiedBundleDigest(bundle),
            "Use a signed, freshly scanned matching effect");
    if (approval.format == "VST3")
        require((description.createIdentifierString() + "@" + description.version).toStdString()
            == approval.identity, "Scan identity changed");
    approval.controls = static_cast<std::size_t>(parameters->size());
    ProcessorState state;
    if (reconnect) {
        require(reconnect->id.isValid() && validExternalEffectState(*reconnect) &&
                approval.matches(*reconnect), "Wrong effect, version or parameter count");
        state = *reconnect;
    } else {
        state.type.identifier = externalEffectType;
        for (int i = 0; i < parameters->size(); ++i)
            state.parameters.push_back({{static_cast<std::uint32_t>(i + 1)},
                static_cast<float>(parameters->getReference(i)["value"])});
        if (const auto* changes = settings["changes"].getArray()) {
            for (const auto& item : *changes) {
                const auto index = static_cast<int>(item["index"]);
                require(index >= 0 && index < parameters->size(),"Invalid parameter index");
                state.parameters[static_cast<std::size_t>(index)].value = static_cast<float>(item["value"]);
            }
        }
        juce::MemoryOutputStream stateData;
        if (settings["state"].isString()) {
            const auto encoded = settings["state"].toString();
            require(encoded.length() <= static_cast<int>(maximumExternalStateBytes * 4 / 3 + 4) &&
                    juce::Base64::convertFromBase64(stateData,encoded), "Invalid or oversized state");
        }
        state.serializedState = packExternalEffect(approval.format,approval.name,approval.identity,
            {static_cast<const std::uint8_t*>(stateData.getData()),stateData.getDataSize()});
    }
    require(validExternalEffectState(state), "Invalid or oversized external effect state");
    state.externalPermit = std::make_shared<Permit>(std::move(approval));
    return state;
}

bool live(ProcessorInstanceId id) {
    if (auto runtime = findLive(id)) return runtime->healthy();
    return false;
}

bool showEditor(ProcessorInstanceId id) try {
    if (auto runtime = findLive(id)) return runtime->show();
    return false;
} catch (...) {
    return false;
}

} // namespace vitadaw::platform::juce_adapter::hosted
