#include "vitadaw/history/UndoManager.h"

#include <algorithm>
#include <cassert>
#include <limits>
#include <type_traits>

namespace vitadaw::history {

bool MixEdit::apply(project::ProjectState& project, bool forward) const noexcept {
    return std::visit([&](const auto& change) {
        const auto id = change.target;
        const auto& expected = forward ? change.before : change.after;
        const auto& next = forward ? change.after : change.before;
        using ID = std::decay_t<decltype(id)>;
        if constexpr (std::is_same_v<ID, tracks::TrackId>) {
            auto* t = project.findTrack(id);
            return t && t->mix == expected && project.setTrackMix(id, next);
        } else if constexpr (std::is_same_v<ID, routing::BusId>) {
            auto* b = project.findBus(id);
            return b && b->mix == expected && project.setBusMix(id, next);
        } else if constexpr (std::is_same_v<ID, routing::SendId>) {
            auto* s = project.findSend(id);
            return s && s->mix == expected && project.setSendMix(id, next);
        } else if constexpr (std::is_same_v<ID, processors::MasterTarget>) {
            return project.masterMix() == expected && project.setMasterMix(next);
        } else if constexpr (std::is_same_v<ID, processors::ProcessorInstanceId>) {
            auto* p = project.findProcessor(id);
            return p && p->bypassed == expected && project.setProcessorBypass(id, next);
        } else {
            auto* p = project.findProcessor(id.processor);
            if (!p) return false;
            for (const auto& param : p->parameters)
                if (param.id == id.parameter)
                    return param.value == expected &&
                           project.setProcessorParameter(id.processor, id.parameter, next);
            return false;
        }
    }, delta);
}

bool MixEdit::unchanged() const noexcept {
    return std::visit([](const auto& d) { return d.before == d.after; }, delta);
}

bool MixEdit::extendFrom(const MixEdit& prior) noexcept {
    if (!gesture || prior.gesture != gesture || prior.control != control) return false;
    return std::visit([&](auto& d) {
        const auto* previous = std::get_if<std::decay_t<decltype(d)>>(&prior.delta);
        if (!previous || previous->target != d.target || previous->after != d.before)
            return false;
        d.before = previous->before;
        return true;
    }, delta);
}


std::string_view UndoableOperation::label() const noexcept {
    constexpr std::string_view labels[]{"history.moveClip", "history.duplicateClip",
        "history.splitClip", "history.trimClipLeft", "history.trimClipRight",
        "history.deleteClip", "history.mix", "history.inserts",
        "history.routing", "history.tempo", "history.timeSignature",
        "history.loopRange", "history.addAudioTrack", "history.deleteAudioTrack",
        "history.reorderAudioTrack", "history.moveClips", "history.regionGain",
        "history.duplicateClips", "history.deleteClips", "history.recordAudio",
        "history.marker", "history.trackAutomation", "history.trackIdentity", "history.midi"};
    static_assert(std::size(labels) == std::variant_size_v<Payload>);
    if (const auto* audio = std::get_if<RecordAudio>(&payload); audio && audio->imported)
        return "history.importAudio";
    return labels[payload.index()];
}

std::size_t UndoableOperation::approximateMemoryBytes() const noexcept {
    const auto chainBytes = [](const processors::InsertChain& chain) {
        auto bytes = chain.processors.capacity() * sizeof(processors::ProcessorState);
        for (const auto& p : chain.processors)
            bytes += p.type.identifier.capacity() +
                     p.parameters.capacity() * sizeof(processors::ProcessorParameterState) +
                     p.serializedState.capacity();
        return bytes;
    };
    const auto routingBytes = [&](const routing::RoutingState::DocumentData& routes) {
        auto bytes = routes.buses.capacity() * sizeof(routing::AudioBus) +
                     routes.trackRoutes.capacity() * sizeof(routing::TrackRoute) +
                     routes.sends.capacity() * sizeof(routing::SendRoute);
        for (const auto& bus : routes.buses)
            bytes += bus.name.capacity() + chainBytes(bus.inserts);
        return bytes;
    };
    const auto midiBytes = [](const std::optional<midi::Region>& data) -> std::size_t {
        return data ? data->notes.capacity() * sizeof(midi::Note) +
            data->controls.capacity() * sizeof(midi::Control) +
            data->state.capacity() + data->inputId.capacity() : 0;
    };
    const auto trackBytes = [&](const project::ProjectState::TrackHistoryState& state) {
        std::size_t bytes = sizeof(state) + state.track.name.capacity() +
            state.track.clips.capacity() * sizeof(clips::AudioClip) +
            chainBytes(state.track.inserts) + midiBytes(state.track.midiRegion) +
            state.sends.capacity() * sizeof(project::ProjectState::IndexedSendRoute);
        if (state.track.automation) bytes += state.track.automation->pointBytes();
        return bytes;
    };
    return std::visit([&](const auto& edit) -> std::size_t {
        using T = std::decay_t<decltype(edit)>;
        if constexpr (std::is_same_v<T, InsertHistory>)
            return edit ? sizeof(InsertEdit) + chainBytes(edit->before) + chainBytes(edit->after) : 0;
        else if constexpr (std::is_same_v<T, RoutingHistory>)
            return edit ? sizeof(RoutingEdit) + routingBytes(edit->before) + routingBytes(edit->after) : 0;
        else if constexpr (std::is_same_v<T, MarkerEdit>)
            return edit.marker.name.capacity();
        else if constexpr (std::is_same_v<T, MidiEdit>)
            return midiBytes(edit.before) + midiBytes(edit.after);
        else if constexpr (std::is_same_v<T, AutomationEdit>)
            return (edit.before ? edit.before->pointBytes() : 0) +
                   (edit.after ? edit.after->pointBytes() : 0);
        else if constexpr (std::is_same_v<T, AddAudioTrack>)
            return edit.created ? trackBytes(*edit.created) : 0;
        else if constexpr (std::is_same_v<T, DeleteAudioTrack>)
            return edit.removed ? trackBytes(*edit.removed) : 0;
        else if constexpr (std::is_same_v<T, TrackIdentityEdit>)
            return edit.oldName.capacity() + edit.newName.capacity();
        else if constexpr (std::is_base_of_v<MoveClips,T>)
            return (edit.before.capacity() + edit.after.capacity()) *
                   sizeof(project::ProjectState::ClipHistoryState);
        else if constexpr (std::is_same_v<T, DuplicateClips>)
            return edit.created.capacity() *
                   sizeof(project::ProjectState::ClipHistoryState);
        else if constexpr (std::is_same_v<T, DeleteClips>)
            return edit.removed.capacity() *
                   sizeof(project::ProjectState::ClipHistoryState);
        else if constexpr (std::is_same_v<T, RecordAudio>) {
            const auto bytes = [](const media::MediaReference& media) {
                return media.originalPath.native().size() +
                    (media.projectRelativePath ? media.projectRelativePath->native().size() : 0) +
                    (media.fingerprint ? media.fingerprint->sha256.capacity() : 0);
            };
            return bytes(edit.first.source.media) +
                (edit.importedTrack ? trackBytes(*edit.importedTrack) : 0) +
                (edit.second ? sizeof(RecordedLane) + bytes(edit.second->source.media) : 0);
        }
        return 0;
    }, payload);
}

bool UndoableOperation::apply(project::ProjectState& candidate, bool forward) const {
    return std::visit([&](const auto& edit) {
        using T = std::decay_t<decltype(edit)>;
        if constexpr (std::is_same_v<T, MixEdit>) {
            return edit.apply(candidate, forward);
        } else if constexpr (std::is_same_v<T, InsertHistory>) {
            if (!edit) return false;
            processors::InsertChain* chain{};
            if (const auto* id = std::get_if<tracks::TrackId>(&edit->target)) {
                if (auto* t = candidate.findTrackMutable(*id)) chain = &t->inserts;
            } else if (const auto* id = std::get_if<routing::BusId>(&edit->target)) {
                if (auto* b = candidate.routing_.findBusMutable(*id)) chain = &b->inserts;
            } else chain = &candidate.masterInserts_;
            if (!chain || *chain != (forward ? edit->before : edit->after)) return false;
            *chain = forward ? edit->after : edit->before;
            return true;
        } else if constexpr (std::is_same_v<T, RoutingHistory>) {
            if (!edit) return false;
            auto& current = candidate.routing_;
            const auto& expected = forward ? edit->before : edit->after;
            const auto& desired = forward ? edit->after : edit->before;
            if (current.buses_ != expected.buses || current.trackRoutes_ != expected.trackRoutes ||
                current.sends_ != expected.sends || desired.nextBusId > current.nextBusId_ ||
                desired.nextSendId > current.nextSendId_) return false;
            // Keep the high-water marks even when undoing creation. Abandoning
            // a redo branch cannot give a future node a stale identity.
            current.buses_ = desired.buses;
            current.trackRoutes_ = desired.trackRoutes;
            current.sends_ = desired.sends;
            return true;
        } else if constexpr (std::is_same_v<T, TempoEdit> || std::is_same_v<T, SignatureEdit>) {
            auto map = candidate.musicalTime();
            if (!map.replace(forward ? edit.before : edit.after, forward ? edit.after : edit.before)) return false;
            candidate.setMusicalTime(std::move(map));
            return true;
        } else if constexpr (std::is_same_v<T, MidiEdit>) {
            const auto* track = candidate.findTrack(edit.track);
            return track && track->midiRegion == (forward ? edit.before : edit.after) &&
                   candidate.setMidiRegion(edit.track, forward ? edit.after : edit.before);
        } else if constexpr (std::is_same_v<T, AutomationEdit>) {
            auto* track = candidate.findTrackMutable(edit.track);
            const auto& target = forward ? edit.after : edit.before;
            if (!track || track->automation != (forward ? edit.before : edit.after) ||
                (target && !target->isValid())) return false;
            track->automation = target;
            return true;
        } else if constexpr (std::is_same_v<T, MarkerEdit>) {
            auto& list = candidate.markers_;
            if (!edit.marker.isValid()) return false;
            const auto frame = edit.marker.frame;
            const auto it = std::lower_bound(list.begin(), list.end(), frame.value,
                [](const auto& marker, auto position) { return marker.frame.value < position; });
            if (forward == edit.remove) {
                if (it == list.end() || *it != edit.marker) return false;
                list.erase(it);
            } else {
                if (list.size() >= timeline::maximumMarkers ||
                    (it != list.end() && it->frame == frame)) return false;
                list.insert(it, edit.marker);
            }
            return true;
        } else if constexpr (std::is_same_v<T, LoopRangeEdit>) {
            const auto& expected = forward ? edit.before : edit.after;
            if (candidate.loopRange() != expected) return false;
            candidate.setLoopRange(forward ? edit.after : edit.before);
            return true;
        } else if constexpr (std::is_same_v<T, AddAudioTrack>) {
            if (!edit.created) return false;
            if (forward) return candidate.restoreHistoryTrack(*edit.created);
            const auto removed = candidate.removeAudioTrack(edit.created->track.id);
            return removed && *removed == *edit.created;
        } else if constexpr (std::is_same_v<T, DeleteAudioTrack>) {
            if (!edit.removed) return false;
            if (!forward) return candidate.restoreHistoryTrack(*edit.removed);
            const auto removed = candidate.removeAudioTrack(edit.removed->track.id);
            return removed && *removed == *edit.removed;
        } else if constexpr (std::is_same_v<T, TrackIdentityEdit>) {
            auto* track = candidate.findTrackMutable(edit.track);
            if (!track || track->name != (forward ? edit.oldName : edit.newName) ||
                track->colour != (forward ? edit.oldColour : edit.newColour)) return false;
            track->name = forward ? edit.newName : edit.oldName;
            track->colour = forward ? edit.newColour : edit.oldColour;
            return true;
        } else if constexpr (std::is_same_v<T, ReorderAudioTrack>) {
            return candidate.reorderHistoryTrack(
                edit.track, forward ? edit.beforeIndex : edit.afterIndex,
                forward ? edit.afterIndex : edit.beforeIndex);
        } else if constexpr (std::is_base_of_v<MoveClips,T>) {
            return candidate.replaceHistoryClips(
                forward ? std::span<const project::ProjectState::ClipHistoryState>{edit.before}
                        : std::span<const project::ProjectState::ClipHistoryState>{edit.after},
                forward ? std::span<const project::ProjectState::ClipHistoryState>{edit.after}
                        : std::span<const project::ProjectState::ClipHistoryState>{edit.before});
        } else if constexpr (std::is_same_v<T, DuplicateClips>) {
            return forward
                ? candidate.restoreHistoryClips(edit.created)
                : candidate.deleteHistoryClips(edit.created);
        } else if constexpr (std::is_same_v<T, DeleteClips>) {
            return forward
                ? candidate.deleteHistoryClips(edit.removed)
                : candidate.restoreHistoryClips(edit.removed);
        } else if constexpr (std::is_same_v<T, RecordAudio>) {
            const auto applyLane = [&](const RecordedLane& lane) {
                return forward
                    ? candidate.restoreHistoryRecording(lane.track, lane.source, lane.clip)
                    : candidate.deleteHistoryRecording(lane.track, lane.source, lane.clip);
            };
            if (forward && edit.importedTrack && !candidate.restoreHistoryTrack(*edit.importedTrack))
                return false;
            if (!applyLane(edit.first) || (edit.second && !applyLane(*edit.second))) return false;
            if (!forward && edit.importedTrack) {
                const auto removed = candidate.removeAudioTrack(edit.first.track);
                return removed && *removed == *edit.importedTrack;
            }
            return true;
        } else if constexpr (std::is_same_v<T, MoveClip>) {
            return candidate.transferHistoryClip(
                forward ? edit.beforeTrack : edit.afterTrack,
                forward ? edit.before : edit.after,
                forward ? edit.afterTrack : edit.beforeTrack,
                forward ? edit.after : edit.before);
        } else {
        const auto matches = [&](const clips::AudioClip& expected) {
            const auto* track = candidate.findTrack(edit.track);
            return track != nullptr && std::any_of(track->clips.begin(), track->clips.end(),
                [&](const auto& clip) { return clip == expected; });
        };
        const auto restore = [&](const clips::AudioClip& clip) {
            return candidate.restoreHistoryClip(edit.track, clip);
        };
        const auto replace = [&](const clips::AudioClip& clip) {
            return candidate.replaceHistoryClip(edit.track, clip);
        };
        if constexpr (std::is_same_v<T, DuplicateClip>) {
            if (forward) return restore(edit.created);
            return matches(edit.created) && bool(candidate.deleteClip(edit.created.id));
        } else if constexpr (std::is_same_v<T, DeleteClip>) {
            if (!forward) return restore(edit.removed);
            return matches(edit.removed) && bool(candidate.deleteClip(edit.removed.id));
        } else if constexpr (std::is_same_v<T, SplitClip>) {
            if (forward) {
                if (!matches(edit.original) || candidate.findClip(edit.right.id)) return false;
                return replace(edit.left) && restore(edit.right);
            }
            if (!matches(edit.left) || !matches(edit.right)) return false;
            return bool(candidate.deleteClip(edit.right.id)) && replace(edit.original);
        } else {
            return matches(forward ? edit.before : edit.after) &&
                   replace(forward ? edit.after : edit.before);
        }
        }
    }, payload);
}

const HistoryEntry* UndoManager::undoEntry() const noexcept {
    return canUndo() ? &entries_[cursor_ - 1] : nullptr;
}
const HistoryEntry* UndoManager::redoEntry() const noexcept {
    return canRedo() ? &entries_[cursor_] : nullptr;
}
std::string_view UndoManager::undoLabel() const noexcept {
    return canUndo() ? undoEntry()->operation.label() : std::string_view{};
}
std::string_view UndoManager::redoLabel() const noexcept {
    return canRedo() ? redoEntry()->operation.label() : std::string_view{};
}
bool UndoManager::canCreateState() const noexcept {
    return nextToken_ != std::numeric_limits<std::uint64_t>::max() &&
           revision_ != std::numeric_limits<std::uint64_t>::max();
}
std::optional<UndoManager::PendingAppend> UndoManager::stage(UndoableOperation operation) const {
    const auto capacity = std::min(limits_.entries, maximumEntries);
    const auto byteCapacity = std::min(limits_.bytes, memoryBudget);
    if (capacity == 0 || byteCapacity < sizeof(HistoryEntry) ||
        !canCreateState()) return std::nullopt;
    HistoryEntry next{std::move(operation), current_, {nextToken_}};
    const auto nextBytes = next.approximateMemoryBytes();
    if (nextBytes > byteCapacity) return std::nullopt;
    auto retained = std::min(cursor_, capacity - 1);
    std::size_t retainedBytes{};
    for (std::size_t index = cursor_ - retained; index < cursor_; ++index)
        retainedBytes += entries_[index].approximateMemoryBytes();
    while (retained != 0 && retainedBytes > byteCapacity - nextBytes) {
        retainedBytes -= entries_[cursor_ - retained].approximateMemoryBytes();
        --retained;
    }
    PendingAppend result{{}, {nextToken_}};
    result.entries.reserve(retained + 1);
    const auto first = entries_.begin() + static_cast<std::ptrdiff_t>(cursor_ - retained);
    result.entries.insert(result.entries.end(), first,
                          entries_.begin() + static_cast<std::ptrdiff_t>(cursor_));
    result.entries.push_back(std::move(next));
    return result;
}
std::optional<UndoManager::PendingAppend> UndoManager::stageMix(MixEdit edit, StateToken saved) const {
    // Every drag sample is a real model change. Extend only the latest entry,
    // never through Save, Undo/Redo, a control change, or a new gesture.
    if (!canCreateState()) return std::nullopt;
    if (edit.gesture && canUndo() && !canRedo() && current_ != saved) {
        auto* prior = std::get_if<MixEdit>(&entries_.back().operation.payload);
        if (prior && edit.extendFrom(*prior))
            return PendingAppend{{},{nextToken_},std::move(edit)};
    }
    return stage(UndoableOperation{std::move(edit)});
}
void UndoManager::commit(PendingAppend&& pending) noexcept {
    if (pending.extension) {
        auto& last = entries_.back();
        if (pending.extension->unchanged()) {
            current_ = last.beforeStateToken;
            entries_.pop_back();
            --cursor_;
        } else {
            std::get<MixEdit>(last.operation.payload) = *pending.extension;
            last.afterStateToken = current_ = pending.token;
        }
        ++nextToken_;
        ++revision_;
        return;
    }
    entries_.swap(pending.entries);
    cursor_ = entries_.size();
    current_ = pending.token;
    ++nextToken_;
    ++revision_;
}
void UndoManager::commitUndo() noexcept {
    assert(canUndo());
    current_ = entries_[--cursor_].beforeStateToken;
    ++revision_;
}
void UndoManager::commitRedo() noexcept {
    assert(canRedo());
    current_ = entries_[cursor_++].afterStateToken;
    ++revision_;
}
void UndoManager::clearHistory() noexcept {
    entries_.clear();
    cursor_ = 0;
}
void UndoManager::commitBarrier() noexcept {
    assert(canCreateState());
    clearHistory();
    current_ = {nextToken_++};
    ++revision_;
}
} // namespace vitadaw::history
