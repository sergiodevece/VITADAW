#include "vitadaw/platform/juce/MidiHeritage.h"
#include "vitadaw/midi/MidiExport.h"
#include "vitadaw/audio/OfflineRenderer.h"
#include <iostream>
#include <string_view>

// Explicit opt-in only. Loads the pinned, hash-checked copy with no device,
// filesystem output, MIDI endpoint, or playback of musical material.
namespace vitadaw::platform::juce_adapter {
struct MidiHeritageProbe {
    static void shortLoop() {
        namespace m = ::vitadaw::midi;
        using D = processors::TemporalDiscontinuity;
        constexpr timeline::SampleRate rate{48000.};
        // 1024 ticks at 120 BPM. One technical A4 extends beyond the wrap.
        constexpr std::size_t period = 1600, passes = 4, capacity = 256;
        constexpr auto total = passes * period + m::externalDelay;
        static_assert(period < m::externalDelay);
        MidiHeritage host(rate.hertz(), {});
        auto port = std::make_shared<m::Port>();
        m::Region region;
        region.sound = m::Sound::heritage;
        region.notes.push_back({40, 1976, 69, 85, 1});
        region.liveGrant = 17;
        port->attach(region.liveGrant, host);
        m::Instrument instrument{m::prepare(region, {}, rate, port), rate};
        std::array<audio::DspFramePosition, capacity> positions{};
        std::array<float, capacity> l{}, r{};
        std::array<double, passes> energy{};
        // Stash the actual worker PCM in device order. Comparing both output
        // channels against that independent history catches lost and duplicated
        // samples without assuming a deterministic oscillator phase on retrigger.
        std::vector<std::array<float, 2>> generated(total);
        auto submitted = host.rendered();
        const auto initialMisses = host.misses();
        std::size_t orderedWraps{};
        for (std::size_t at = 0; at < total;) {
            const auto offset = at % period;
            const auto n = std::min({capacity, period - offset, total - at});
            for (std::size_t i = 0; i < n; ++i)
                positions[i] = {{static_cast<std::int64_t>(offset+i)}, {}};
            l.fill(0.f);
            r.fill(0.f);
            const auto transition = !at ? D::hardDiscontinuity : !offset ? D::loopWrap : D::continuous;
            instrument.render(l.data(), r.data(), positions.data(), n, transition);
            ++submitted;
            for (int step=0; step < 2000 && host.rendered() < submitted && !host.failed(); ++step)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (host.failed() || host.rendered() != submitted) throw std::runtime_error("Loop worker stalled");
            const auto& job = host.jobs_[(submitted-1) % MidiHeritage::queueSize];
            if (job.timing.loopWrap != (transition == D::loopWrap) || job.frames != n ||
                job.start != at + m::externalDelay) throw std::runtime_error("Loop restarted the device clock");
            orderedWraps += job.timing.loopWrap;
            for (std::size_t i = 0; i < n; ++i) {
                const auto t = at + i;
                generated[t] = {job.l[i], job.r[i]};
                const auto expected = t < m::externalDelay ? std::array<float,2>{}
                                                          : generated[t-m::externalDelay];
                if (l[i] != expected[0] || r[i] != expected[1])
                    throw std::runtime_error("In-flight PCM dropped at Heritage loop wrap");
                if (t >= m::externalDelay)
                    energy[(t-m::externalDelay)/period] += double(l[i])*l[i] + double(r[i])*r[i];
            }
            at += n;
        }
        if (host.misses() != initialMisses || instrument.failed() || orderedWraps != (total-1)/period)
            throw std::runtime_error("Loop scheduling error");
        for (auto sum : energy) if (!(sum > 1e-8)) throw std::runtime_error("Silent Heritage loop");
        instrument.reset();
        port->detach();
        std::cout << "PASS Heritage loop period=" << period << " delay=" << m::externalDelay
                  << " passes=" << passes << " alignedFrames=" << passes*period
                  << " orderedWraps=" << orderedWraps << " misses=0 maxAbsDifference=0" << std::endl;
    }
    static void run() {
        namespace m = ::vitadaw::midi;
        constexpr double rate = 48000.;
        constexpr int size = 256;
        constexpr int blocks = 20;
        constexpr int delay = m::externalDelay / size;
        auto host = std::make_unique<MidiHeritage>(rate, std::vector<std::uint8_t>{});
        auto state = host->capture();
        std::cout << "LAB-S1 version=0.1.3 state=" << state.size() << " parameters="
                  << host->synth_->getParameters().size() << " editor=" << host->synth_->hasEditor() << std::endl;
        {
            std::unique_ptr<juce::AudioProcessorEditor> editor{host->synth_->createEditorAndMakeActive()};
            if (!editor || editor->getWidth() <= 0 || editor->getHeight() <= 0)
                throw std::runtime_error("Native editor unavailable");
            std::cout << "nativeEditor=" << editor->getWidth() << "x" << editor->getHeight() << std::endl;
        }
        bool arp{}, latch{}, sync{};
        for (auto* p : host->synth_->getParameters()) {
            const auto name = p->getName(80);
            arp |= name == "ARP On";
            latch |= name == "ARP Latch";
            sync |= name == "ARP Sync";
            if (name.containsIgnoreCase("arp") || name.containsIgnoreCase("latch") ||
                name.containsIgnoreCase("sync") || name.containsIgnoreCase("hold"))
                std::cout << "parameter " << name << "=" << p->getValue() << std::endl;
        }
        if (!(arp && latch && sync)) throw std::runtime_error("Missing arp/latch/sync parameters");
        host->reset();
        audio::ProcessingPlanSpecification spec;
        spec.projectSampleRate = timeline::SampleRate{rate};
        auto& track = spec.tracks.emplace_back();
        track.id = {1};
        track.layout = media::AudioChannelLayout::stereo;
        track.destination = routing::OutputDestination::master();
        auto port = std::make_shared<m::Port>();
        m::Region region;
        region.sound = m::Sound::heritage;
        region.notes.push_back({40, 1976, 69, 85, 1}); // causal edges at 63 and 3088
        region.liveGrant = 13;
        track.midiSchedule = m::prepare(region, {}, spec.projectSampleRate, port);
        std::string message;
        if (m::captureForExport(spec, message) || message.find("disconnected") == std::string::npos)
            throw std::runtime_error("Disconnected capture should fail before WAV creation");
        port->attach(region.liveGrant+1, *host);
        if (m::captureForExport(spec, message) || message.find("disconnected")==std::string::npos)
            throw std::runtime_error("Previous approval cannot export the newer preset");
        port->attach(region.liveGrant, *host);
        if (!m::captureForExport(spec, message)) throw std::runtime_error(message);
        port->detach();
        if (track.midiSchedule->port || !track.midiSchedule->offline)
            throw std::runtime_error("Capture must isolate the live port");
        // Direct JUCE reference, independent of the worker and MIDI conversion.
        juce::AudioPluginFormatManager manager;
        auto format = std::make_unique<juce::VST3PluginFormat>();
        juce::OwnedArray<juce::PluginDescription> descriptions;
        format->findAllTypesForFile(descriptions, MidiHeritage::checkedPath());
        manager.addFormat(std::move(format));
        juce::String error;
        MidiHeritage::Clock clock;
        if (descriptions.size() != 1) throw std::runtime_error("Reference identity");
        auto direct = manager.createPluginInstance(*descriptions[0], rate, 1024, error);
        if (!direct) throw std::runtime_error(error.toStdString());
        direct->setPlayHead(&clock);
        direct->setNonRealtime(false);
        direct->setRateAndBufferSizeDetails(rate, 1024);
        direct->setStateInformation(state.data(), static_cast<int>(state.size()));
        direct->prepareToPlay(rate, 1024);
        double energyA{}, energyB{}, residual{}, peak{}, peakError{};
        std::array<juce::AudioBuffer<float>, blocks> reference;
        for (int i = 0; i < blocks + delay; ++i) {
            const auto t = i * size / rate;
            const m::Playhead timing{rate, t, t*2, 120., 4, 4};
            clock.set(timing);
            juce::MidiBuffer notes;
            m::Edge packet{};
            if (i == 0) {
                notes.addEvent(juce::MidiMessage::noteOn(1, 69, juce::uint8(85)), 63);
                packet = {63, {m::Message::Kind::on, 1, 69, 85}};
            } else if (i == 12) {
                notes.addEvent(juce::MidiMessage::noteOff(1, 69), 16);
                packet = {16, {m::Message::Kind::off, 1, 69, 0}};
            }
            std::array<float, size> l{}, r{};
            host->process(l.data(), r.data(), size, timing, {&packet, std::size_t(!notes.isEmpty())});
            if (i < blocks) {
                auto& buffer = reference[i];
                buffer.setSize(2, size);
                buffer.clear();
                direct->processBlock(buffer, notes);
            }
            for (int step=0; step < 2000 && host->rendered() <= std::uint64_t(i) && !host->failed(); ++step)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (host->failed() || host->rendered() <= std::uint64_t(i)) throw std::runtime_error("Worker stalled");
            for (int c = 0; c < 2; ++c) for (int j = 0; j < size; ++j) {
                const double a = c ? r[j] : l[j];
                if (i < delay && a != 0.) throw std::runtime_error("Bridge latency mismatch");
                const double b = i < delay ? 0. : reference[i-delay].getSample(c,j);
                energyA += a*a;
                energyB += b*b;
                residual += (a-b)*(a-b);
                peak = std::max(peak, std::abs(a));
                peakError = std::max(peakError, std::abs(a-b));
            }
        }
        std::cout << "sampleRate=" << rate << " block=" << size << " frames=" << size*blocks
                  << " delay=" << delay*size << " misses=" << host->misses()
                  << " peak=" << peak << " hostEnergy=" << energyA << " referenceEnergy=" << energyB
                  << " maxAbsDifference=" << peakError << " residualEnergy=" << residual << std::endl;
        host->reset();
        direct->setPlayHead(nullptr);
        direct->releaseResources();
        if (host->misses() || !(energyA > 1e-8 && energyB > 1e-8 && peakError < 4e-5))
            throw std::runtime_error("Direct comparison outside tolerance");
        const audio::OfflineRenderRequest request{{0}, {size*blocks}, timeline::SampleRate{rate}, 2, size};
        audio::OfflineRenderResult rendered;
        for (int pass = 1; pass <= 2; ++pass) {
            std::jthread render([&] { rendered = audio::renderOffline(spec, {}, request); });
            render.join();
            if (!rendered.success()) throw std::runtime_error(rendered.errorMessage);
            double diff{}, sum{};
            for (int c = 0; c < 2; ++c) for (int j = 0; j < size*blocks; ++j) {
                const double value = rendered.channels[c][j];
                sum += value*value;
                diff = std::max(diff, std::abs(value - reference[j/size].getSample(c, j%size)));
            }
            std::cout << "offlinePass=" << pass << " energy=" << sum << " maxAbsDifference=" << diff << std::endl;
            if (!(sum > 1e-8 && diff < 4e-5)) throw std::runtime_error("Offline mix differs from reference");
        }
        shortLoop();
        // Exercise the state codec silently. No arpeggio is played or printed.
        for (auto* p : host->synth_->getParameters()) {
            const auto name = p->getName(80);
            if (name == "ARP On" || name == "ARP Latch") p->setValueNotifyingHost(1.f);
            if (name == "ARP Sync") p->setValueNotifyingHost(0.f);
        }
        auto restored = std::make_unique<MidiHeritage>(rate, host->capture());
        for (auto* p : restored->synth_->getParameters()) {
            const auto name = p->getName(80);
            if (((name == "ARP On" || name == "ARP Latch") && p->getValue() < .5f) ||
                (name == "ARP Sync" && p->getValue() > .5f))
                throw std::runtime_error("ARP/Latch/Sync state round trip");
        }
        std::cout << "PASS ARP On/Latch/Sync state round trip" << std::endl;
    }
};
}
int main(int argc, char** argv) {
    if (argc != 2 || std::string_view(argv[1]) != "--verified-heritage") return 2;
    try {
        juce::ScopedJuceInitialiser_GUI gui;
        vitadaw::platform::juce_adapter::MidiHeritageProbe::run();
        std::cout << "PASS Heritage transport bridge" << std::endl;
    } catch (const std::exception& e) {std::cerr << "FAIL " << e.what() << std::endl; return 1;}
}
