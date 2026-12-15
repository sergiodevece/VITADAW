#pragma once
#include "vitadaw/audio/PreparedProcessingPlan.h"
#include "vitadaw/midi/MidiInstrument.h"

namespace vitadaw::midi {
// Called on the serial UI thread, before the export closure can be moved to a
// background job. Never retain the live port or borrow the live instrument in
// the offline engine. The file writer will not be opened on an absent grant.
inline bool captureForExport(audio::ProcessingPlanSpecification& spec, std::string& error) {
    try {
        for (auto& track : spec.tracks) {
            if (!track.midiSchedule) continue;
            const auto& original = *track.midiSchedule;
            if (original.sound != Sound::heritage || original.muted) continue;
            const auto device = original.port ? original.port->controlExternal(original.grant) : nullptr;
            if (!device || !device->available()) {
                error = "LAB-S1 is disconnected on track " + std::to_string(track.id.value) +
                        ". Load the verified instrument or mute its MIDI region before export.";
                return false;
            }
            auto frozen = std::make_shared<Schedule>(original);
            frozen->port.reset();
            frozen->offline = device->snapshot(original.projectRate.hertz());
            if (!frozen->offline) {
                error = "Could not capture a separate LAB-S1 for offline rendering";
                return false;
            }
            track.midiSchedule = std::move(frozen);
        }
        return true;
    } catch (const std::exception& e) {
        error = std::string("LAB-S1 export capture failed. ") + e.what();
    } catch (...) {
        error = "LAB-S1 export capture failed";
    }
    return false;
}
inline bool renderFailed(const audio::PreparedProcessingPlan& plan) noexcept {
    return std::any_of(plan.tracks.begin(), plan.tracks.end(), [](const auto& track) {
        return track.instrument && track.instrument->failed();
    });
}
} // namespace vitadaw::midi
