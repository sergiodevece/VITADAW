#pragma once
#include "vitadaw/history/UndoManager.h"
#include "vitadaw/audio/PreparedTemporalContext.h"
#include "vitadaw/waveform/WaveformCache.h"
#include <optional>

namespace vitadaw::application {
struct ProjectSession {
    explicit ProjectSession(timeline::SampleRate rate) : project(rate) {}
    project::ProjectState project;
    history::UndoManager history;
    std::filesystem::path projectFilePath;
    history::StateToken savedStateToken{history.currentStateToken()};
    bool loopEnabled{};
    bool metronomeEnabled{};
    audio::MetronomeLevelDb metronomeLevel{};
    waveform::WaveformCache waveforms;
    std::uint64_t appliedTemporalRevision{};
    std::optional<tracks::TrackId> armedTrack;
    std::optional<tracks::TrackId> secondArmedTrack;
    void reconcileArming() noexcept {
        if (armedTrack && (!project.findTrack(*armedTrack) || project.findTrack(*armedTrack)->midiRegion)) armedTrack.reset();
        if (!armedTrack || (secondArmedTrack && (!project.findTrack(*secondArmedTrack) || project.findTrack(*secondArmedTrack)->midiRegion)))
            secondArmedTrack.reset();
    }
    template<class Visitor>
    void visitExternalEdits(Visitor&& visit) const {
        const auto inspect = [&](const processors::InsertChain& chain) {
            for (const auto& state : chain.processors)
                if (auto edits = processors::externalEffectEdits(state)) visit(edits);
        };
        for (const auto& track : project.tracks()) inspect(track.inserts);
        for (const auto& bus : project.routing().buses()) inspect(bus.inserts);
        inspect(project.masterInserts());
    }
    [[nodiscard]] bool dirty() const noexcept {
        if (history.currentStateToken() != savedStateToken) return true;
        bool changed{};
        visitExternalEdits([&](const auto& edits) noexcept { changed |= edits->dirty(); });
        return changed;
    }
    void adopt(project::ProjectState& candidate, std::filesystem::path& path,
               waveform::WaveformCache& candidateWaveforms) noexcept {
        project.swap(candidate);
        projectFilePath.swap(path);
        waveforms.swap(candidateWaveforms);
        history.commitBarrier(); // New session identity, monotonic revision, no old Undo.
        savedStateToken = history.currentStateToken();
        loopEnabled = false;
        metronomeEnabled = false;
        metronomeLevel = {};
        appliedTemporalRevision = 0;
        armedTrack.reset();
        secondArmedTrack.reset();
    }
};
} // namespace vitadaw::application
