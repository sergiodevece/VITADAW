#pragma once
#include "vitadaw/audio/MonitorPlayback.h"
#include <juce_audio_processors/juce_audio_processors.h>
#include <chrono>
#include <thread>

namespace vitadaw::platform::juce_adapter {

// Lifetime is confined to the message thread. The effect executes on a
// dedicated worker because even the JUCE VST3 wrapper acquires a spin lock
// in processBlock. The device callback sees only a prepared PCM exchange.
class MonitorPlugin final : private juce::AudioProcessorListener {
    struct Editor final : juce::DocumentWindow {
        explicit Editor(const juce::String& name) :
            DocumentWindow(name,juce::Colour{0xff14191f},closeButton) {}
        void closeButtonPressed() override { setVisible(false); }
    };

public:
    using Status = audio::MonitorPlayback::Status;

    MonitorPlugin(const juce::File& bundle, const juce::var& scan, const juce::var& settings,
                  double rate, int block, int channels) : rate_(rate), channels_(channels) {
        using namespace juce;
        if (rate < 8000 || rate > 192000 || !std::isfinite(rate) || block < 16 || block > 4096 ||
            channels < 1 || channels > 2)
            throw std::invalid_argument("Unsupported monitor format");
        PluginDescription d;
        d.fileOrIdentifier = bundle.getFullPathName();
        d.pluginFormatName = scan["format"].toString();
        d.name = scan["name"].toString();
        d.version = scan["version"].toString();
        d.manufacturerName = scan["manufacturer"].toString();
        d.uniqueId = static_cast<int>(scan["uid"]);
        d.deprecatedUid = static_cast<int>(scan["legacy"]);
        d.numInputChannels = static_cast<int>(scan["inputs"]);
        d.numOutputChannels = static_cast<int>(scan["outputs"]);
        const auto id = d.createIdentifierString() + "@" + d.version;
        if (!bundle.isDirectory() || !bundle.hasFileExtension("vst3") ||
            d.pluginFormatName != "VST3" || id != scan["identity"].toString() ||
            id != settings["identity"].toString() || !scan["parameters"].isArray())
            throw std::invalid_argument("Scan the selected VST3 again");
        addDefaultFormatsToManager(manager_);
        String error;
        fx_ = manager_.createPluginInstance(d,rate,block,error);
        if (!fx_) throw std::runtime_error(("Cannot load effect: " + error).toStdString());
        PluginDescription actual;
        fx_->fillInPluginDescription(actual);
        if (actual.isInstrument || actual.createIdentifierString() + "@" + actual.version != id)
            throw std::runtime_error("Effect identity or version changed");
        fx_->setNonRealtime(false);
        if (settings["state"].isString()) {
            MemoryOutputStream state;
            if (!Base64::convertFromBase64(state,settings["state"].toString()) ||
                state.getDataSize() > 12*1024*1024) throw std::runtime_error("Invalid state");
            if (state.getDataSize()) fx_->setStateInformation(state.getData(),static_cast<int>(state.getDataSize()));
        }
        auto layout = fx_->getBusesLayout();
        for (auto* buses : {&layout.inputBuses, &layout.outputBuses}) {
            if (buses->isEmpty()) throw std::runtime_error("Effect has no main audio bus");
            for (auto& bus : *buses) bus = AudioChannelSet::disabled();
            buses->getReference(0) = channels == 1 ? AudioChannelSet::mono() : AudioChannelSet::stereo();
        }
        if (!fx_->setBusesLayout(layout) || fx_->getTotalNumInputChannels() != channels ||
            fx_->getTotalNumOutputChannels() != channels)
            throw std::runtime_error("Effect does not support this output layout");
        const auto& params=fx_->getParameters();
        if (params.size()!=scan["parameters"].size() || params.size()>4096)
            throw std::runtime_error("Effect parameter count changed");
        fx_->setRateAndBufferSizeDetails(rate,block);
        if (auto* values=settings["changes"].getArray()) {
            for (const auto& change:*values) {
                const int index=static_cast<int>(change["index"]);
                const float v=static_cast<float>(change["value"]);
                if (!(v>=0 && v<=1) || index<0 || index>=params.size())
                    throw std::invalid_argument("Invalid parameter");
                params[index]->setValueNotifyingHost(v);
            }
        }
        work_.setSize(channels,block);
        midi_.ensureSize(4096);
        fx_->prepareToPlay(rate,block);
        try {
            playback_=std::make_unique<audio::MonitorPlayback>(rate,block,channels,fx_->getLatencySamples());
            fx_->addListener(this);
        } catch (...) {
            fx_->releaseResources();
            throw;
        }
    }

    ~MonitorPlugin() override {
        stop();
        fx_->removeListener(this);
        try { fx_->releaseResources(); }
        catch (...) { /* Destruction must not propagate a third-party exception. */ }
    }

    void start(audio::ListeningSlot& target) {
        if (started_) throw std::logic_error("Recreate the effect before restarting");
        started_=true;
        thread_=std::jthread([this](std::stop_token token){
            while (!token.stop_requested() && status()==Status::ready) {
                const bool done = playback_->work(work_.getArrayOfWritePointers(),[this](int count){
                    juce::AudioBuffer<float> view(work_.getArrayOfWritePointers(),channels_,count);
                    midi_.clear();
                    fx_->processBlock(view,midi_);
                    return view.getNumChannels()==channels_ && view.getNumSamples()==count;
                });
                if (!done) std::this_thread::sleep_for(std::chrono::microseconds(250));
            }
        });
        target.attach(*playback_);
        slot_=&target;
    }

    void stop() {
        if (slot_) slot_->invalidate();
        if (thread_.joinable()) {thread_.request_stop();thread_.join();}
        editor_.reset();
        if (slot_) slot_->detach(*playback_);
        slot_=nullptr;
    }

    [[nodiscard]] bool attached() const { return slot_ && slot_->attached(*playback_); }
    [[nodiscard]] Status status() const noexcept { return playback_->status(); }
    [[nodiscard]] auto delay() const noexcept { return playback_->delay(); }
    [[nodiscard]] auto rendered() const noexcept { return playback_->rendered(); }
    [[nodiscard]] double milliseconds() const noexcept { return 1000. * delay() / rate_; }
    [[nodiscard]] bool hasEditor() const noexcept {
        try { return fx_->hasEditor(); }
        catch (...) { return false; }
    }
    void bypass(bool on) { playback_->setBypass(on); }
    [[nodiscard]] float peakHold() const { return playback_->peakHold(); }
    void resetPeak() { playback_->resetPeak(); }

    bool showEditor() {
        if (!juce::Desktop::getInstance().getDisplays().getPrimaryDisplay()) return false;
        if (!editor_) {
            auto display=std::make_unique<Editor>(fx_->getName()+"  /  MONITOR FX");
            auto* component=fx_->createEditorAndMakeActive();
            if (!component) return false;
            display->setUsingNativeTitleBar(true);
            display->setContentOwned(component,true);
            display->centreWithSize(display->getWidth(),display->getHeight());
            editor_=std::move(display);
        }
        editor_->setVisible(true);
        editor_->toFront(true);
        return true;
    }

    void setParameter(int index,float v) noexcept try {
        const auto& params=fx_->getParameters();
        if (index >= 0 && index < params.size() && v >= 0 && v <= 1) {
            params[index]->beginChangeGesture();
            params[index]->setValueNotifyingHost(v);
            params[index]->endChangeGesture();
        }
    } catch (...) { playback_->fail(Status::pluginFailed); }
    [[nodiscard]] float parameter(int index) const noexcept try {
        const auto& params=fx_->getParameters();
        const auto v=index>=0 && index<params.size() ? params[index]->getValue() : 0.f;
        if (v>=0 && v<=1) return v;
        playback_->fail(Status::pluginFailed);
        return 0.f;
    } catch (...) { playback_->fail(Status::pluginFailed); return 0.f; }

    // Only after detach and worker shutdown. A session file never autoruns
    // external code. The resulting preset must be reopened explicitly.
    juce::var capture(const juce::var& previous) const {
        if (slot_) throw std::logic_error("Remove monitor FX before saving settings");
        auto result=previous.clone();
        auto* obj=result.getDynamicObject();
        auto* parameters=result["parameters"].getArray();
        if (!obj || !parameters || parameters->size()!=fx_->getParameters().size())
            throw std::runtime_error("Cannot capture this parameter layout");
        obj->removeProperty("state");
        juce::MemoryBlock state;
        fx_->getStateInformation(state);
        if (state.getSize() && state.getSize()<=12*1024*1024)
            obj->setProperty("state",juce::Base64::toBase64(state.getData(),state.getSize()));
        for (int i=0; i<parameters->size(); ++i)
            parameters->getReference(i).getDynamicObject()->setProperty("value",parameter(i));
        return result;
    }

private:
    void audioProcessorParameterChanged(juce::AudioProcessor*,int,float) override {}
    void audioProcessorChanged(juce::AudioProcessor*,const ChangeDetails& changes) override {
        if (changes.latencyChanged || changes.parameterInfoChanged)
            playback_->fail(Status::formatChanged);
    }
    double rate_;
    int channels_;
    juce::AudioPluginFormatManager manager_;
    std::unique_ptr<juce::AudioPluginInstance> fx_;
    std::unique_ptr<audio::MonitorPlayback> playback_;
    std::unique_ptr<Editor> editor_;
    juce::AudioBuffer<float> work_;
    juce::MidiBuffer midi_;
    bool started_{};
    std::jthread thread_;
    audio::ListeningSlot* slot_{};
};
} // namespace vitadaw::platform::juce_adapter
