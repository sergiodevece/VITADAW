#include "vitadaw/platform/juce/MidiMedia.h"
#include "vitadaw/platform/juce/JuceAudioDeviceAdapter.h"
#include "vitadaw/application/DawApplication.h"

#include <juce_audio_formats/juce_audio_formats.h>
#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>

namespace {
using namespace vitadaw;
namespace midi = platform::juce_adapter::midi;
void expect(bool pass, const char* message) {
    if (!pass) throw std::runtime_error(message);
}
void ok(const std::string& error) {
    if (!error.empty()) throw std::runtime_error(error);
}
void test(const std::filesystem::path& dir) {
    using namespace midi;
    const timeline::SampleRate rate{48000};
    musical::MusicalTimeMap map;
    map.tempo.events.push_back({{2}, {quarter}, {60.0}});
    map.tempo.nextId = {3};
    auto compiled = musical::PreparedMusicalTimeMap::compile(map, rate);
    expect(bool(compiled), "tempo fixture");
    // Technical single-key probe across a tempo discontinuity.
    const Notes probe{{quarter / 2, quarter + quarter / 2, 69, 100, 16}};
    const auto& timing = *compiled.value;
    ok(validate(probe));
    expect(!validate({{0, 0, 0, 1, 1}}).empty(), "zero-length note");
    expect(!validate({{0, 1, 128, 1, 1}}).empty(), "key out of bounds");
    expect(!validate({{0, 1, 0, 0, 1}}).empty(), "zero velocity");
    expect(!validate({{0, 1, 0, 1, 17}}).empty(), "channel");
    expect(!validate({{0, lastTick + 1, 1, 1, 1}}).empty(), "time range");
    expect(!validate({probe[0], probe[0]}).empty(), "overlap");
    expect(!validate(Notes(maxNotes + 1, probe[0])).empty(), "event cap");
    const auto ordered = orderedEvents({{1, 2, 0, 1, 1}, {0, 1, 0, 1, 1}});
    expect(ordered.size() == 4 && ordered[1].velocity == 0 &&
           ordered[2].velocity == 1, "same-tick off before on");
    Notes edited = probe;
    expect(!edit(edited, 60, 0).empty() && edited == probe, "atomic transpose");
    edited[0].start += 69;
    ok(edit(edited, -1, quarter / 4));
    expect(edited[0].start == probe[0].start && edited[0].key == 68 &&
           edited[0].end == probe[0].end - 69, "quantize preserves duration");
    Notes recorded;
    const Arrival arrivals[]{{0.25, 69, 100, 16}, {1.0, 69, 0, 16}};
    ok(capture(arrivals, 1.01, timing, recorded));
    expect(recorded == probe, "recording follows tempo");
    ok(capture({arrivals, 1}, 1.0, timing, recorded));
    expect(recorded == probe, "stop closes held note");
    const Arrival bad[]{{NAN, 1, 1, 1}};
    expect(!capture(bad, 1.0, timing, recorded).empty() && recorded == probe,
           "nonfinite arrival fails transactionally");
    const auto smf = dir / "probe.mid", wav = dir / "probe.wav";
    ok(exportSmf(smf, probe, map));
    expect(!exportSmf(smf, edited, map).empty(), "MIDI no clobber");
    Notes read;
    ok(load(smf, read));
    expect(read == probe, "SMF 0 round trip");
    const auto ctl = dir / "controls.mid";
    const Controls expressive{{20, 64, 127, 16}, {123, 128, 12000, 16}, {15000, 64, 0, 16}};
    ok(exportSmf(ctl, probe, map, expressive));
    Controls restored;
    ok(load(ctl, read, &restored));
    expect(read == probe && restored == expressive, "SMF pitch wheel and sustain round trip");
    juce::FileInputStream stream{juce::File{smf.string()}};
    juce::MidiFile file;
    int type = -1;
    expect(file.readFrom(stream, false, &type) && type == 0 &&
           file.getTimeFormat() == quarter, "SMF format");
    file.convertTimestampTicksToSeconds();
    expect(std::abs(file.getLastTimestamp() - 1.0) < 1e-6, "exported tempo changes");
    // Type 1 with a different PPQ and explicit zero-velocity note-off.
    juce::MidiFile typeOne;
    typeOne.setTicksPerQuarterNote(480);
    juce::MidiMessageSequence events;
    events.addEvent(juce::MidiMessage::noteOn(16, 69, juce::uint8{100}), 240.0);
    events.addEvent(juce::MidiMessage::noteOn(16, 69, juce::uint8{0}), 720.0);
    typeOne.addTrack({});
    typeOne.addTrack(events);
    juce::MemoryOutputStream one;
    expect(typeOne.writeTo(one, 1), "SMF 1 fixture");
    const auto fixture = dir / "type1.mid";
    juce::File f{fixture.string()};
    expect(f.replaceWithData(one.getData(), one.getDataSize()), "write test fixture");
    ok(load(fixture, read));
    expect(read == probe, "type 1 and PPQ conversion");
    expect(f.replaceWithData(one.getData(), one.getDataSize() - 1) &&
           !load(fixture, read).empty() && read == probe, "truncated SMF rejected");
    ok(print(wav, probe, map, timing));
    expect(!print(wav, edited, map, timing).empty(), "print no clobber");
    ok(load(wav, read));
    expect(read == probe, "editable SMF survives WAV");
    platform::juce_adapter::JuceAudioDeviceAdapter engine;
    application::DawApplication app{engine, rate};
    const auto accepted = [&](commands::Command c) {
        const auto result = app.handle(c);
        expect(result.status == commands::CommandStatus::accepted, result.message.c_str());
    };
    accepted(commands::AddAudioTrack{"Keep"});
    accepted(commands::ImportAudioFile{wav, {0}, true});
    expect(app.project().tracks().size() == 2 && app.project().duration().value == 48000,
           "frozen track import and exact release frame");
    const auto session = dir / "probe.vitadaw";
    accepted(commands::SaveProjectAs{session});
    accepted(commands::LoadProject{session, false});
    ok(load(app.project().sources().at(0).media.originalPath, read));
    expect(read == probe, "reopen notes");
    const auto rendered = app.renderOffline({{0}, {48000}, rate, 2, 256});
    expect(rendered.success() && rendered.renderedFrames.value == 48000, "offline render");
    const auto& left = rendered.channels.at(0);
    expect(std::all_of(left.begin(), left.begin() + 12000, [](float s){ return s == 0.0f; }),
           "silence before onset");
    expect(*std::max_element(left.begin() + 12000, left.end()) > 0.01f &&
           std::all_of(left.begin(), left.end(), [](float s){ return std::isfinite(s) && std::abs(s) < 1.0f; }),
           "finite signal through project after reopen");
}
}

int main() {
    try {
        const auto dir = std::filesystem::temp_directory_path() /
            ("vitadaw-midi-" + juce::Uuid{}.toString().toStdString());
        expect(std::filesystem::create_directory(dir), "test directory");
        test(dir);
        std::filesystem::remove_all(dir);
        std::cout << "MIDI event, capture, SMF, freeze, persistence and offline tests passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "MIDI test failed: " << e.what() << '\n';
        return 1;
    }
}
