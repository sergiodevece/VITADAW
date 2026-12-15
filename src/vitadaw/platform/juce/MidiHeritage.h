#pragma once
#include "vitadaw/midi/MidiPort.h"
#if defined(VITADAW_HERITAGE_BUNDLE) && JUCE_PLUGINHOST_VST3
#include <juce_audio_processors/juce_audio_processors.h>
#include "vitadaw/platform/files/ProjectFileIO.h"
#include <chrono>
#include <filesystem>
#include <mutex>

namespace vitadaw::platform::juce_adapter {

// Only an explicit UI action can create this class. Never discover arbitrary
// files, accept a project-supplied path, or fall back to another installed AU.
class MidiHeritage final : public ::vitadaw::midi::External {
    friend struct MidiHeritageProbe;
    using Edge = ::vitadaw::midi::Edge;
    using Message = ::vitadaw::midi::Message;
    using Playhead = ::vitadaw::midi::Playhead;
    static constexpr int block = 1024;
    static constexpr std::size_t queueSize = 128;
    static constexpr auto delay = ::vitadaw::midi::externalDelay;
    struct Clock : juce::AudioPlayHead {
        PositionInfo info;
        juce::Optional<PositionInfo> getPosition() const override { return info; }
        void set(Playhead p) {
            info.setIsPlaying(true);
            info.setBpm(p.bpm);
            info.setTimeSignature(TimeSignature{p.numerator, p.denominator});
            info.setTimeInSeconds(p.seconds);
            info.setTimeInSamples(std::llround(p.seconds * p.rate));
            info.setPpqPosition(p.quarterNote);
        }
    };
    struct View final : juce::DocumentWindow {
        View() : DocumentWindow("LAB-S1 Heritage  /  0.1.3", juce::Colour{0xff14191f}, closeButton) {}
        void closeButtonPressed() override { setVisible(false); }
    };
    struct Job {
        std::uint64_t epoch{}, start{};
        Playhead timing{};
        std::size_t frames{}, count{};
        std::array<Edge, ::vitadaw::midi::maxEdges> edges{};
        std::array<float, block> l{}, r{};
    };
    static juce::String checkedPath() {
        namespace fs = std::filesystem;
        const fs::path path{VITADAW_HERITAGE_BUNDLE};
        if (!path.is_absolute() || path.filename() != "LAB-S1.vst3" || fs::canonical(path) != path)
            throw std::runtime_error("Missing or redirected LAB-S1 custody bundle");
        const auto verify = [&](const char* name, std::uint64_t size, const char* hash) {
            auto file = path / "Contents" / name;
            if (!fs::is_regular_file(file) || fs::canonical(file) != file ||
                !files::verifyFingerprint(file, {hash, size}).success())
                throw std::runtime_error("Heritage integrity check failed");
        };
        verify("MacOS/LAB-S1", 15823696, "17941e9a8c73cb334d72930e79af345506e52797409e1007869406e9d4bb3da0");
        verify("Info.plist", 856, "1d9e4d55ba7c2990b8ab5d0f6126f34b1c762119f62d80339fe16def3b1e9798");
        verify("Resources/moduleinfo.json", 1056, "1af394011f04c10208cadfac88b3123e3999c00d7663f66e0294303e222c63b3");
        return path.string();
    }
public:
    explicit MidiHeritage(double rate, const std::vector<std::uint8_t>& state, bool offline=false)
        : rate_(rate), jobs_(offline ? 0 : queueSize) {
        if (!(rate >= 8000. && rate <= 192000.) || state.size() > ::vitadaw::midi::maxStateBytes)
            throw std::invalid_argument("Check device rate and LAB-S1 state");
        const auto path = checkedPath();
        auto format = std::make_unique<juce::VST3PluginFormat>();
        juce::OwnedArray<juce::PluginDescription> found;
        format->findAllTypesForFile(found, path);
        if (found.size() != 1 || !found[0]->isInstrument || found[0]->name != "LAB-S1" ||
            found[0]->version != "0.1.3" || found[0]->manufacturerName != "VITALAB Audio Pro" ||
            found[0]->fileOrIdentifier != path)
            throw std::runtime_error("Expected the verified LAB-S1 0.1.3 instrument");
        manager_.addFormat(std::move(format));
        juce::String error;
        synth_ = manager_.createPluginInstance(*found[0], rate, block, error);
        if (!synth_) throw std::runtime_error(error.toStdString());
        if (!synth_->acceptsMidi() || synth_->getTotalNumInputChannels() != 0 ||
            synth_->getTotalNumOutputChannels() != 2 || !synth_->hasEditor())
            throw std::runtime_error("Heritage requires MIDI, stereo output and native editor");
        synth_->setNonRealtime(offline);
        synth_->setPlayHead(&clock_);
        synth_->setRateAndBufferSizeDetails(rate, block);
        if (!state.empty()) synth_->setStateInformation(state.data(), static_cast<int>(state.size()));
        messages_.ensureSize(16384);
        synth_->prepareToPlay(rate, block);
        try {
            if (synth_->getLatencySamples() != 0) throw std::runtime_error("Unexpected Heritage latency");
            if (!offline) worker_ = std::jthread([this](std::stop_token token){ work(token); });
        } catch (...) {
            synth_->releaseResources();
            throw;
        }
    }
    ~MidiHeritage() override {
        worker_.request_stop();
        if (worker_.joinable()) worker_.join();
        view_.reset();
        try { synth_->setPlayHead(nullptr); synth_->releaseResources(); }
        catch (...) {}
    }
    bool owns(const juce::Component* c) const noexcept {
        return view_ && c && (c == view_.get() || view_->isParentOf(c));
    }
    void hide() { if (view_) view_->setVisible(false); }
    void show() {
        if (!view_) {
            auto window = std::make_unique<View>();
            auto* gui = synth_->createEditorAndMakeActive();
            if (!gui) throw std::runtime_error("Cannot open the native Heritage editor");
            window->setUsingNativeTitleBar(true);
            window->setContentOwned(gui, true);
            window->centreWithSize(window->getWidth(), window->getHeight());
            view_ = std::move(window);
        }
        view_->setVisible(true);
        view_->toFront(true);
    }
    [[nodiscard]] std::vector<std::uint8_t> capture() {
        std::lock_guard lock(control_);
        juce::MemoryBlock bytes;
        synth_->getStateInformation(bytes);
        if (!bytes.getSize() || bytes.getSize() > ::vitadaw::midi::maxStateBytes)
            throw std::runtime_error("Heritage state unavailable or too large");
        const auto* start = static_cast<const std::uint8_t*>(bytes.getData());
        return {start, start + bytes.getSize()};
    }
    [[nodiscard]] bool available() const noexcept override { return !failed(); }
    [[nodiscard]] std::shared_ptr<::vitadaw::midi::OfflineExternal> snapshot(double rate) override {
        auto* manager = juce::MessageManager::getInstanceWithoutCreating();
        if (!manager || !manager->isThisTheMessageThread() || !available()) return {};
        struct Offline final : ::vitadaw::midi::OfflineExternal {
            explicit Offline(double rate, const std::vector<std::uint8_t>& state)
                : clone(rate, state, true) {}
            MidiHeritage clone;
            Job job;
            double sampleRate() const noexcept override { return clone.rate_; }
            // prepareToPlay and setStateInformation acquire JUCE's message
            // lock. Both happen at snapshot creation on the UI. Stem workers
            // clear notes without re-entering the message loop, and offline
            // conversion to other sample rates uses the existing HQ resampler.
            bool begin(double frequency) noexcept override try {
                if (frequency != clone.rate_) return false;
                clone.flushVoices();
                return clone.synth_->getLatencySamples() == 0;
            } catch (...) { return false; }
            bool process(float* l, float* r, std::size_t frames, Playhead pos,
                         std::span<const Edge> list) noexcept override try {
                if (pos.rate != clone.rate_ || frames > block || list.size() > job.edges.size()) return false;
                job.frames = frames;
                job.timing = pos;
                job.count = list.size();
                std::copy(list.begin(), list.end(), job.edges.begin());
                clone.renderJob(job);
                for (std::size_t i = 0; i < frames; ++i) {
                    l[i] += job.l[i];
                    r[i] += job.r[i];
                }
                return true;
            } catch (...) { return false; }
        };
        // Creation and disposal stay on the UI thread, even if a background
        // export worker owns the final copy of a snapshot.
        return std::shared_ptr<Offline>(new Offline(rate, capture()), [](Offline* p) {
            auto* mm = juce::MessageManager::getInstanceWithoutCreating();
            if (mm && !mm->isThisTheMessageThread()) {
                auto owner = std::shared_ptr<Offline>(p);
                juce::MessageManager::callAsync([owner]{ (void)owner; });
            } else delete p;
        });
    }
    [[nodiscard]] bool failed() const noexcept { return failed_.load(); }
    [[nodiscard]] std::uint64_t misses() const noexcept { return misses_.load(); }
    [[nodiscard]] std::uint64_t rendered() const noexcept { return ready_.load(); }
    [[nodiscard]] double sampleRate() const noexcept { return rate_; }

    // Audio side only. A hard discontinuity retires in-flight output by generation.
    // Once a deadline has passed, stale audio is discarded instead of shifted.
    void reset() noexcept override {
        epoch_.fetch_add(1);
        frame_ = 0;
    }
    void process(float* l, float* r, std::size_t frames, Playhead pos,
                 std::span<const Edge> list) noexcept override {
        if (failed_.load() || !frames) return;
        if (rate_ != pos.rate || frames > block || list.size() > ::vitadaw::midi::maxEdges) {
            failed_.store(true);
            return;
        }
        const auto generation = epoch_.load();
        auto ready = ready_.load(std::memory_order_acquire);
        while (consumed_ != ready && jobs_[consumed_ % queueSize].epoch != generation) ++consumed_;
        const auto slot = queued_.load(std::memory_order_relaxed);
        if (slot - consumed_ >= queueSize) {
            misses_.fetch_add(1);
            reset();
            return;
        }
        auto& next = jobs_[slot % queueSize];
        next.epoch = generation;
        next.start = frame_ + delay;
        next.timing = pos;
        next.frames = frames;
        next.count = list.size();
        std::copy(list.begin(), list.end(), next.edges.begin());
        queued_.store(slot + 1, std::memory_order_release);
        ready = ready_.load(std::memory_order_acquire);
        const auto end = frame_ + frames;
        auto copied = std::max<std::uint64_t>(frame_, delay);
        while (consumed_ != ready) {
            auto& current = jobs_[consumed_ % queueSize];
            if (current.epoch != generation) { ++consumed_; continue; }
            if (current.start >= end) break;
            const auto stop = current.start + current.frames;
            for (auto i = std::max(frame_, current.start); i < std::min(end, stop); ++i) {
                l[i-frame_] += current.l[i-current.start];
                r[i-frame_] += current.r[i-current.start];
                ++copied;
            }
            if (stop > end) break;
            ++consumed_;
        }
        if (copied < end) misses_.fetch_add(1);
        frame_ = end;
    }
private:
    void flushVoices() {
        clock_.info.setIsPlaying(false);
        synth_->reset();
        // Reset any plugin-side latched keys on stop, seek and panic.
        messages_.clear();
        for (int c=1; c<=16; ++c) {
            messages_.addEvent(juce::MidiMessage::controllerEvent(c, 64, 0), 0);
            messages_.addEvent(juce::MidiMessage::allNotesOff(c), 0);
            messages_.addEvent(juce::MidiMessage::allSoundOff(c), 0);
        }
        juce::AudioBuffer<float> flush(2, 1);
        flush.clear();
        synth_->processBlock(flush, messages_);
    }
    void renderJob(Job& j) {
        // FIFO order puts the release after the last pre-wrap synth block
        // and before new note chase. Leave epoch, delay and ready PCM intact.
        if (j.timing.loopWrap) flushVoices();
        clock_.set(j.timing);
        messages_.clear();
        for (std::size_t i = 0; i < j.count; ++i) {
            const auto m = j.edges[i].message;
            const auto packet = m.kind == Message::Kind::on
                ? juce::MidiMessage::noteOn(m.channel, m.number, juce::uint8(m.value))
                : m.kind == Message::Kind::off ? juce::MidiMessage::noteOff(m.channel, m.number)
                : m.number == ::vitadaw::midi::pitchBend ? juce::MidiMessage::pitchWheel(m.channel, m.value)
                : juce::MidiMessage::controllerEvent(m.channel, m.number, m.value);
            messages_.addEvent(packet, static_cast<int>(j.edges[i].offset));
        }
        float* channels[]{j.l.data(), j.r.data()};
        juce::AudioBuffer<float> out(channels, 2, static_cast<int>(j.frames));
        out.clear();
        synth_->processBlock(out, messages_);
        if (synth_->getLatencySamples() != 0 || out.getNumChannels() != 2 ||
            out.getNumSamples() != static_cast<int>(j.frames)) throw std::runtime_error("Changed MIDI format");
        for (std::size_t i = 0; i < j.frames; ++i)
            if (!std::isfinite(j.l[i]) || !std::isfinite(j.r[i]))
                throw std::runtime_error("Invalid Heritage audio");
    }
    // Only the worker and UI may acquire control_. Plugin processing is never
    // called from the device callback, even for this pinned instrument.
    void work(std::stop_token token) noexcept try {
        std::uint64_t index{}, generation{};
        while (!token.stop_requested() && !failed_.load()) {
            if (generation != epoch_.load()) {
                std::lock_guard lock(control_);
                generation = epoch_.load();
                flushVoices();
            }
            if (index == queued_.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::microseconds(150));
                continue;
            }
            auto& j = jobs_[index % queueSize];
            // A new block may have entered after the epoch check. Reset before
            // touching it, never publish an unrendered slot as ready.
            if (j.epoch != generation && j.epoch == epoch_.load()) continue;
            if (j.epoch == generation) {
                std::lock_guard lock(control_);
                renderJob(j);
            }
            ready_.store(++index, std::memory_order_release);
        }
    } catch (...) { failed_.store(true); }

    double rate_;
    Clock clock_;
    juce::AudioPluginFormatManager manager_;
    std::unique_ptr<juce::AudioPluginInstance> synth_;
    std::unique_ptr<View> view_;
    juce::MidiBuffer messages_;
    std::vector<Job> jobs_;
    std::mutex control_;
    std::jthread worker_;
    std::atomic<bool> failed_{};
    std::atomic<std::uint64_t> queued_{}, ready_{}, epoch_{}, misses_{};
    std::uint64_t consumed_{}, frame_{};
};
} // namespace vitadaw::platform::juce_adapter
#endif
