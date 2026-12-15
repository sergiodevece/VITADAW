#include "vitadaw/application/DawApplication.h"
#include "vitadaw/persistence/ProjectPersistence.h"
#include "vitadaw/audio/AudioPreparationPolicy.h"
#include <array>
#include <new>
#include <utility>
#include <vector>

namespace vitadaw::application {
using namespace persistence;

commands::CommandResult DawApplication::persistenceCommand(const commands::Command& command) {
    PersistenceResult result;
    try {
        if (transport_.playback != transport::PlaybackState::stopped)
            result = {PersistenceCode::transportMustBeStopped, PersistencePhase::validate};
        else if (const auto* load = std::get_if<commands::LoadProject>(&command))
            result = loadProject(*load);
        else if (const auto* save = std::get_if<commands::SaveProjectAs>(&command))
            result = saveProject(save->path, save->mode);
        else result = saveProject(session_.projectFilePath);
    } catch (const std::bad_alloc&) {
        result = {PersistenceCode::capacityExceeded, PersistencePhase::prepare};
    } catch (...) {
        result = {PersistenceCode::preparationFailed, PersistencePhase::prepare};
    }
    // No allocation after a successful disk/document commit.
    const auto status = result.success() ? commands::CommandStatus::accepted : commands::CommandStatus::rejected;
    return {status, {}, commands::CommandError::none, std::move(result)};
}

PersistenceResult DawApplication::saveProject(std::filesystem::path path,
                                               commands::SaveProjectAs::Mode mode) {
    using Mode = commands::SaveProjectAs::Mode;
    if (path.empty()) return {PersistenceCode::savePathRequired, PersistencePhase::validate};
    if (!path.is_absolute()) return {PersistenceCode::schemaValidationFailed, PersistencePhase::validate};
    path = path.lexically_normal();
    if ((mode == Mode::recoveryCopy) != (path.extension() == ".autosave") ||
        (mode == Mode::recoveryCopy && path == session_.projectFilePath))
        return {PersistenceCode::schemaValidationFailed, PersistencePhase::validate};
    for (const auto& source : session_.project.sources())
        if (source.media.originalPath == path)
            return {PersistenceCode::mediaChanged, PersistencePhase::validate};
    const auto token = session_.history.currentStateToken();
    // The encoder captures every live effect into a copy. Fence each permit
    // before encoding, so a change during capture or disk I/O remains dirty.
    // Failed writes and recovery copies never acknowledge an edit.
    std::vector<std::pair<std::shared_ptr<const processors::ExternalEffectEdits>,
                          std::uint64_t>> revisions;
    if (mode != Mode::recoveryCopy)
        session_.visitExternalEdits([&](const auto& edits) {
            revisions.emplace_back(edits, edits->revision());
        });
    auto encoded = serializeProject(session_.project, path);
    if (!encoded.result.success()) return std::move(encoded.result);
    // Path/token are fully staged before native replace. On durabilityUncertain
    // the new bytes may be visible, but session metadata deliberately stays put.
    auto result = mode == Mode::replace ? files_.replace(path, encoded.bytes)
                                        : files_.createExclusive(path, encoded.bytes);
    if (!result.success() || mode == Mode::recoveryCopy) return result;
    session_.projectFilePath.swap(path);
    session_.savedStateToken = token;
    for (const auto& [edits, captured] : revisions) edits->acknowledge(captured);
    return {};
}

PersistenceResult DawApplication::loadProject(const commands::LoadProject& request) {
    using Source = commands::LoadProject::Source;
    if (session_.dirty() && !request.discardUnsaved)
        return {PersistenceCode::unsavedChanges, PersistencePhase::validate};
    const bool blank = request.source == Source::emptySession;
    if ((blank ? !request.path.empty() : !request.path.is_absolute()) ||
        (!request.relinkDirectory.empty() && (blank || !request.relinkDirectory.is_absolute())))
        return {PersistenceCode::schemaValidationFailed, PersistencePhase::validate};
    if (!session_.history.canCreateState()) return {PersistenceCode::capacityExceeded, PersistencePhase::prepare};
    auto path = request.path.lexically_normal();
    const bool recovered = request.source == Source::recoveryCopy || path.extension() == ".autosave";
    bool relinked{};
    std::unique_ptr<project::ProjectState> incoming;
    if (blank) {
        incoming = std::make_unique<project::ProjectState>(session_.project.sampleRate());
    } else {
        auto read = files_.read(path, maximumDocumentBytes);
        if (!read.result.success()) return std::move(read.result);
        auto decoded = deserializeProject({reinterpret_cast<const char*>(read.bytes.data()), read.bytes.size()});
        if (!decoded.result.success()) return std::move(decoded.result);
        incoming = std::move(decoded.project);
    } // Release input bytes before decoding PCM.
    auto data = incoming->documentData();
    incoming.reset();
    if (musicalRevision_ == UINT64_MAX) return {PersistenceCode::capacityExceeded, PersistencePhase::prepare};
    auto musicalMap = musical::PreparedMusicalTimeMap::compile(data.musicalTime, data.settings.sampleRate, musicalRevision_ + 1);
    if (!musicalMap) return {PersistenceCode::semanticValidationFailed, PersistencePhase::prepare};
    auto temporal = audioEngine_.prepareTemporalContext(
        data.musicalTime, data.loopRange, data.settings.sampleRate,
        musicalRevision_ + 1);
    if (!temporal.success())
        return {PersistenceCode::semanticValidationFailed, PersistencePhase::prepare};
    auto loopView = temporal.prepared->loopView;
    std::vector<audio::PreparedSourceAudio> resources;
    waveform::WaveformCache candidateWaveforms;
    resources.reserve(data.sources.size());
    std::size_t candidateBytes{};
    constexpr std::size_t budget = audio::residentAudioBudgetBytes;
    for (auto& source : data.sources) {
        std::array<std::filesystem::path, 3> paths;
        if (source.media.projectRelativePath)
            paths[0] = (path.parent_path() / *source.media.projectRelativePath).lexically_normal();
        paths[1] = source.media.originalPath;
        // Only try a basename in the explicitly selected folder. Never scan
        // directories, trust a filename alone, or skip SHA/shape validation.
        const auto& original = paths[1].empty() ? paths[0] : paths[1];
        const auto name = original.filename();
        if (!request.relinkDirectory.empty() && !name.empty() && name != "." && name != "..")
            paths[2] = request.relinkDirectory / name;
        PersistenceResult failure{PersistenceCode::missingMedia, PersistencePhase::media};
        bool prepared{};
        for (const auto& mediaPath : paths) {
            if (mediaPath.empty()) continue;
            auto media = audioEngine_.prepareVerifiedWav(mediaPath, *source.media.fingerprint, candidateBytes);
            if (!media.success()) {
                if (media.result.code != PersistenceCode::fileNotFound) {
                    failure = media.result.success() ? PersistenceResult{PersistenceCode::mediaChanged, PersistencePhase::media}
                                                    : std::move(media.result);
                }
                continue;
            }
            const auto& metadata = media.prepared->metadata;
            if (media.prepared->media.fingerprint != source.media.fingerprint ||
                metadata.sourceSampleRate != source.sampleRate ||
                metadata.channelCount != media::channelCount(source.layout) ||
                metadata.sourceFrameCount != source.frameCount) {
                failure = {PersistenceCode::mediaChanged, PersistencePhase::media};
                continue;
            }
            const auto bytes = audio::validatePreparationShape(source.sampleRate,
                metadata.channelCount, source.frameCount.value,
                audioEngine_.preparedAudioBytes() + candidateBytes, budget);
            if (!bytes.isValid()) return {PersistenceCode::capacityExceeded, PersistencePhase::prepare};
            candidateBytes += static_cast<std::size_t>(source.frameCount.value) * metadata.channelCount * sizeof(float);
            if (mediaPath == paths[2] && mediaPath != paths[0] && mediaPath != paths[1])
                relinked = true;
            source.media.originalPath = mediaPath;
            if (media.prepared->waveform) {
                const auto waveformStored = candidateWaveforms.store(
                    source.id, media.prepared->waveform);
                if (waveformStored ==
                    waveform::WaveformCache::StoreResult::budgetExceeded)
                    candidateWaveforms.markError(
                        source.id, "Waveform cache budget exceeded");
                else if (waveformStored !=
                         waveform::WaveformCache::StoreResult::stored)
                    candidateWaveforms.markError(
                        source.id, "Waveform data was invalid");
            } else {
                candidateWaveforms.markError(
                    source.id, media.prepared->waveformDiagnostic);
            }
            resources.push_back({source.id, std::move(media.prepared)});
            prepared = true;
            break;
        }
        if (!prepared) {
            failure.entityKind = "source";
            failure.entityId = std::to_string(source.id.value);
            failure.path = original;
            return failure;
        }
    }
    auto candidate = project::ProjectState::fromDocumentData(std::move(data));
    if (!candidate) return {PersistenceCode::semanticValidationFailed, PersistencePhase::validate};
    auto plan = audioEngine_.prepareProjectReplacement(makePlanSpecification(*candidate), std::move(resources));
    if (!plan.success()) return {PersistenceCode::preparationFailed, PersistencePhase::prepare};
    // Recovery opens an untitled, dirty document. Save must never write the
    // checkpoint. A verified relink also needs an explicit save to persist.
    if (recovered) path.clear();
    struct Context {
        DawApplication* app;
        bool dirty;
        project::ProjectState* project;
        std::filesystem::path* path;
        std::unique_ptr<const musical::PreparedMusicalTimeMap>* musicalMap;
        std::optional<audio::PreparedLoopView>* loopView;
        audio::PreparedAudibilityState audibility;
        waveform::WaveformCache* waveforms;
    } context{this, recovered || relinked, candidate.get(), &path, &musicalMap.value, &loopView,
              resolveAudibility(*candidate), &candidateWaveforms};
    const audio::AudioFileCommitAction commit{&context, [](void* raw) noexcept {
        auto& c = *static_cast<Context*>(raw);
        c.app->session_.adopt(*c.project, *c.path, *c.waveforms);
        if (c.dirty) c.app->session_.savedStateToken = {}; // Tokens start at 1.
        c.app->musicalTime_.swap(*c.musicalMap);
        c.app->preparedLoopView_.swap(*c.loopView);
        ++c.app->musicalRevision_;
        c.app->audibility_ = c.audibility;
        c.app->lastCommittedUnappliedEarlyFrames_ = 0;
        c.app->recordingPhase_ = audio::RecordingPhase::idle;
        c.app->recordingError_.clear();
        c.app->activePunch_.reset();
        c.app->transport_.stopAndRewind();
        c.app->transport_.setDuration(c.app->session_.project.duration());
    }};
    if (!audioEngine_.commitPreparedProjectAndTemporalContext(
            std::move(plan.prepared), std::move(temporal.prepared), commit))
        return {PersistenceCode::preparationFailed, PersistencePhase::commit};
    pendingAudioCommandSequence_ = audioEngine_.transportSnapshot().lastProcessedCommandSequence;
    return {};
}
} // namespace vitadaw::application
