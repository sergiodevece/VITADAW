#include "vitadaw/platform/juce/MidiMedia.h"
#include "vitadaw/platform/files/ProjectFileIO.h"
#include "vitadaw/platform/files/RecordingMediaIO.h"

#include <juce_audio_formats/juce_audio_formats.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <numbers>
#if defined(__APPLE__) || defined(__linux__)
#include <unistd.h>
#endif

namespace vitadaw::platform::juce_adapter::midi {
namespace {
constexpr std::size_t maxSmfBytes = 512 * 1024;
constexpr std::int64_t maxFrames = 24000000;

bool validKey(int key, int channel) {
    return key >= 0 && key <= 127 && channel >= 1 && channel <= 16;
}

struct Pairing {
    std::array<std::optional<Note>, 16 * 128> held{};
    Notes notes;

    bool add(Event e, bool live) {
        if (!validKey(e.key, e.channel) || e.velocity < 0 || e.velocity > 127 ||
            e.tick < 0 || e.tick > lastTick) return false;
        auto& current = held[(e.channel - 1) * 128 + e.key];
        if (current) {
            if ((e.velocity && !live) || notes.size() >= maxNotes) return false;
            current->end = e.tick;
            if (live && e.tick <= current->start) current->end = current->start + 1;
            notes.push_back(*current);
            current.reset();
        } else if (e.velocity == 0 && !live) {
            return false;
        }
        if (e.velocity) current = Note{e.tick, 0, e.key, e.velocity, e.channel};
        return true;
    }
};

// All bytes are staged in a sibling file. A successful link never replaces an
// existing export. A directory durability failure leaves the destination intact.
std::string publish(const std::filesystem::path& path, const juce::MemoryBlock& data) {
#if defined(__APPLE__) || defined(__linux__)
    auto pattern = (path.parent_path() / ".vitadaw-midi-XXXXXX").string();
    const auto fd = ::mkstemp(pattern.data());
    if (fd < 0) return "Cannot create a temporary file in this folder";
    struct Cleanup {
        const char* temporary;
        ~Cleanup() { ::unlink(temporary); }
    } cleanup{pattern.c_str()};
    files::RecordingFileHandle writer(fd);
    if (!writer.write(data.getData(), data.getSize(), false) || !writer.sync() || !writer.close())
        return "Writing or syncing the temporary file failed";
    const char* error{};
    if (!files::publishRecordingNoReplace(pattern, path, nullptr, error))
        return "Could not publish. Choose a writable folder and a new filename";
    if (!files::syncRecordingDirectory(path.parent_path(), nullptr, error))
        return "File published, but folder sync failed. Check the file before retrying";
    return {};
#else
    (void) path; (void) data;
    return "Exclusive MIDI export unsupported here";
#endif
}

std::string encode(const Notes& notes, const musical::MusicalTimeMap& map,
                   juce::MemoryBlock& bytes, const Controls& controls = {}) {
    if (notes.empty()) return "No notes to export";
    if (auto error = validate(notes); !error.empty()) return error;
    if (map.validate() != musical::Error::none) return "Invalid project tempo map";
    juce::MidiMessageSequence track;
    const auto events = orderedEvents(notes);
    Tick last = events.back().tick;
    if (controls.size() > ::vitadaw::midi::maxControls) return "Too many MIDI controls";
    for (const auto& c : controls) {
        if (!c.valid()) return "Invalid MIDI controller";
        last = std::max(last, c.tick);
    }
    for (const auto& event : map.tempo.events) {
        if (event.tick.value > last) break;
        const auto us = std::llround(60000000.0 / event.bpm.value);
        if (us <= 0 || us > 0xffffff) return "Tempo cannot be represented in SMF";
        track.addEvent(juce::MidiMessage::tempoMetaEvent(static_cast<int>(us)),
                       static_cast<double>(event.tick.value));
    }
    for (const auto& c : controls) {
        auto m = c.number == ::vitadaw::midi::pitchBend
            ? juce::MidiMessage::pitchWheel(c.channel, c.value)
            : juce::MidiMessage::controllerEvent(c.channel, c.number, c.value);
        track.addEvent(m, static_cast<double>(c.tick));
    }
    for (const auto& e : events) {
        auto m = e.velocity ? juce::MidiMessage::noteOn(e.channel, e.key, juce::uint8(e.velocity))
                            : juce::MidiMessage::noteOff(e.channel, e.key);
        track.addEvent(m, static_cast<double>(e.tick));
    }
    juce::MidiFile file;
    file.setTicksPerQuarterNote(static_cast<int>(quarter));
    file.addTrack(track);
    juce::MemoryOutputStream out(bytes, false);
    if (!file.writeTo(out, 0) || out.getDataSize() > maxSmfBytes) return "SMF encoding failed";
    return {};
}

// A frozen track is a normal WAV. Its last private RIFF chunk stores the SMF,
// covered by the same SHA-256, media relocation and read checks as its PCM.
std::span<const std::byte> embeddedSmf(std::span<const std::byte> bytes) {
    if (bytes.size() < 12 || std::memcmp(bytes.data(), "RIFF", 4) ||
        std::memcmp(bytes.data() + 8, "WAVE", 4) ||
        juce::ByteOrder::littleEndianInt(bytes.data() + 4) != bytes.size() - 8) return {};
    bytes = bytes.subspan(12);
    while (bytes.size() >= 8) {
        const std::size_t length = juce::ByteOrder::littleEndianInt(bytes.data() + 4);
        const auto padded = length + (length & 1);
        if (padded > bytes.size() - 8) return {};
        if (std::memcmp(bytes.data(), "VtMd", 4) == 0) return bytes.subspan(8, length);
        bytes = bytes.subspan(8 + padded);
    }
    return {};
}
} // namespace

std::vector<Event> orderedEvents(const Notes& notes) {
    std::vector<Event> events;
    events.reserve(notes.size() * 2);
    for (auto n : notes) {
        events.push_back({n.start, n.key, n.velocity, n.channel});
        events.push_back({n.end, n.key, 0, n.channel});
    }
    std::stable_sort(events.begin(), events.end(), [](const auto& a, const auto& b) {
        return a.tick == b.tick ? (a.velocity == 0 && b.velocity != 0) : a.tick < b.tick;
    });
    return events;
}

std::string validate(const Notes& notes) {
    if (notes.size() > maxNotes) return "Maximum 8192 notes";
    for (auto n : notes) {
        if (!validKey(n.key, n.channel) || n.velocity < 1 || n.velocity > 127 ||
            n.start < 0 || n.end <= n.start || n.end > lastTick)
            return "Note outside valid time, pitch, velocity or channel range";
    }
    std::array<bool, 16 * 128> on{};
    for (auto e : orderedEvents(notes)) {
        auto& active = on[(e.channel - 1) * 128 + e.key];
        if (e.velocity && active) return "Overlapping notes on the same key and channel";
        active = e.velocity != 0;
    }
    return {};
}

std::string edit(Notes& notes, int semitones, Tick snap) {
    if (auto e = validate(notes); !e.empty()) return e;
    if (snap < 0 || snap > lastTick || semitones < -127 || semitones > 127)
        return "Invalid edit";
    auto candidate = notes;
    for (auto& n : candidate) {
        n.key += semitones;
        if (snap) {
            const auto delta = (n.start + snap / 2) / snap * snap - n.start;
            n.start += delta;
            n.end += delta;
        }
    }
    if (auto e = validate(candidate); !e.empty()) return e;
    notes.swap(candidate);
    return {};
}

std::string capture(std::span<const Arrival> input, double stopSeconds,
                    const musical::PreparedMusicalTimeMap& map, Notes& notes) {
    const auto tick = [&](double s) -> Tick {
        if (!std::isfinite(s) || s < 0) return -1;
        const auto q = map.quarterNotePositionAt(timeline::Seconds{s});
        return q && q.value.value <= double(lastTick) / quarter
            ? std::llround(q.value.value * quarter) : -1;
    };
    if (input.size() > 2 * maxNotes || tick(stopSeconds) < 0) return "Take exceeds MIDI capacity";
    Pairing pairing;
    double previous = 0;
    for (const auto& e : input) {
        if (e.seconds < previous || e.seconds > stopSeconds ||
            !pairing.add({tick(e.seconds), e.key, e.velocity, e.channel}, true))
            return "MIDI timing, capacity or key error";
        previous = e.seconds;
    }
    for (auto& n : pairing.held) {
        if (n && !pairing.add({tick(stopSeconds), n->key, 0, n->channel}, true))
            return "Too many held notes";
    }
    if (pairing.notes.empty()) return "No MIDI notes received";
    if (auto e = validate(pairing.notes); !e.empty()) return e;
    notes.swap(pairing.notes);
    return {};
}

std::string load(const std::filesystem::path& path, Notes& notes, Controls* controls) {
    Controls parsed;
    const bool wave = juce::String(path.extension().string()).equalsIgnoreCase(".wav");
    const auto input = files::nativeProjectFileIO().read(path,
        wave ? maxFrames * 4 + maxSmfBytes + 4096 : maxSmfBytes);
    if (!input.result.success()) return "Cannot read file or size limit exceeded";
    auto bytes = std::span<const std::byte>{input.bytes};
    if (wave) bytes = embeddedSmf(bytes);
    if (bytes.size() < 14 || bytes.size() > maxSmfBytes || std::memcmp(bytes.data(), "MThd", 4))
        return "No supported MIDI data (SMF limit 512 KiB)";
    juce::MidiFile file;
    juce::MemoryInputStream stream(bytes.data(), bytes.size(), false);
    int type = -1;
    if (!file.readFrom(stream, false, &type) || (type != 0 && type != 1) ||
        file.getTimeFormat() <= 0 || file.getNumTracks() > 256)
        return "Expected SMF type 0 or 1 with a positive PPQ";
    Pairing pairing;
    for (int i = 0; i < file.getNumTracks(); ++i) {
        const auto* track = file.getTrack(i);
        if (!track || track->getNumEvents() == 0 ||
            !track->getEventPointer(track->getNumEvents() - 1)->message.isEndOfTrackMetaEvent())
            return "Truncated MIDI track";
        for (auto* holder : *track) {
            const auto& m = holder->message;
            const bool control = controls && (m.isController() || m.isPitchWheel());
            if (!control && !m.isNoteOn() && !m.isNoteOff()) continue;
            if (m.getRawDataSize() != 3) return "Incomplete MIDI event";
            const auto time = m.getTimeStamp() * quarter / file.getTimeFormat();
            if (control) {
                if (!(time >= 0 && time <= lastTick) || parsed.size() >= ::vitadaw::midi::maxControls)
                    return "Controller outside MIDI region bounds";
                parsed.push_back({std::llround(time),
                    m.isController() ? m.getControllerNumber() : ::vitadaw::midi::pitchBend,
                    m.isController() ? m.getControllerValue() : m.getPitchWheelValue(), m.getChannel()});
                if (!parsed.back().valid()) return "Invalid controller data";
                continue;
            }
            if (!(time >= 0 && time <= lastTick) ||
                !pairing.add({std::llround(time), m.getNoteNumber(),
                              m.isNoteOn() ? m.getVelocity() : 0, m.getChannel()}, false))
                return "Invalid or ambiguous note pair";
        }
        for (const auto& note : pairing.held) if (note) return "Note-on without note-off";
    }
    if (pairing.notes.empty()) return "No MIDI notes found";
    if (auto error = validate(pairing.notes); !error.empty()) return error;
    if (controls) controls->swap(parsed);
    notes.swap(pairing.notes);
    return {};
}

std::string exportSmf(const std::filesystem::path& path, const Notes& notes,
                      const musical::MusicalTimeMap& map, const Controls& controls) {
    juce::MemoryBlock smf;
    if (auto error = encode(notes, map, smf, controls); !error.empty()) return error;
    return publish(path, smf);
}

std::string print(const std::filesystem::path& path, const Notes& notes,
                  const musical::MusicalTimeMap& map,
                  const musical::PreparedMusicalTimeMap& timing) {
    juce::MemoryBlock smf;
    if (auto error = encode(notes, map, smf); !error.empty()) return error;
    const auto rate = timing.sampleRate().hertz();
    if (rate != std::round(rate)) return "Print requires an integer sample rate";
    struct Voice { int first, end; double omega, amplitude; };
    std::vector<Voice> voices;
    int frames{};
    std::int64_t work{};
    for (auto n : notes) {
        const auto start = timing.projectFrameAt(musical::MusicalTickPosition{n.start});
        const auto end = timing.projectFrameAt(musical::MusicalTickPosition{n.end});
        const auto hz = juce::MidiMessage::getMidiNoteInHertz(n.key);
        if (!start || !end || end.value.value > maxFrames || end.value.value - start.value.value < 3)
            return "Print requires notes of 3+ samples ending within 24 million frames";
        if (hz >= rate / 2) return "Key above the sample rate's Nyquist limit";
        work += end.value.value - start.value.value;
        if (work > 2 * maxFrames) return "Too many simultaneous voice frames";
        voices.push_back({int(start.value.value), int(end.value.value),
                          2 * std::numbers::pi * hz / rate, n.velocity * (0.18 / 127)});
        frames = std::max(frames, int(end.value.value));
    }
    juce::AudioBuffer<float> mono(1, frames);
    mono.clear();
    auto* out = mono.getWritePointer(0);
    for (auto voice : voices) {
        const double fade = std::min(rate * 0.005, (voice.end - voice.first) / 2.0);
        for (int i = voice.first; i < voice.end; ++i) {
            const auto edge = std::min(i - voice.first, voice.end - 1 - i);
            const auto envelope = std::min(1.0, edge / fade);
            out[i] += float(voice.amplitude * envelope * std::sin((i - voice.first) * voice.omega));
        }
    }
    const auto peak = mono.getMagnitude(0, frames);
    if (peak > 0.95f) mono.applyGain(0.95f / peak);
    juce::MemoryBlock wav;
    {
        std::unique_ptr<juce::OutputStream> sink = std::make_unique<juce::MemoryOutputStream>(wav, false);
        juce::WavAudioFormat format;
        auto writer = format.createWriterFor(sink, juce::AudioFormatWriterOptions{}
            .withSampleRate(rate).withNumChannels(1).withBitsPerSample(32));
        if (!writer || !writer->writeFromAudioSampleBuffer(mono, 0, frames))
            return "Cannot encode frozen WAV";
    }
    if (wav.getSize() < 12 || std::memcmp(wav.getData(), "RIFF", 4)) return "Invalid WAV encoder output";
    juce::MemoryOutputStream chunk(wav, true);
    if (!chunk.write("VtMd", 4) || !chunk.writeInt(int(smf.getSize())) ||
        !chunk.write(smf.getData(), smf.getSize()) ||
        ((smf.getSize() & 1) && !chunk.writeByte(0)) || !chunk.setPosition(4) ||
        !chunk.writeInt(int(chunk.getDataSize() - 8))) return "Cannot embed editable MIDI";
    chunk.flush();
    return publish(path, wav);
}
} // namespace vitadaw::platform::juce_adapter::midi
