#pragma once
#include "vitadaw/persistence/PersistenceResult.h"
#include "vitadaw/project/ProjectState.h"

namespace vitadaw::persistence {
inline constexpr std::size_t maximumDocumentBytes = 16 * 1024 * 1024;
inline constexpr std::size_t maximumDocumentMemory = 128 * 1024 * 1024;
struct ProjectDocument {
    static constexpr unsigned currentSchemaVersion = 5;
    unsigned schemaVersion{currentSchemaVersion};
    std::string writerAppVersion;
    project::ProjectState::DocumentData model;
};
struct DocumentResult {
    PersistenceResult result;
    std::unique_ptr<project::ProjectState> project;
};
struct SerializationResult {
    PersistenceResult result;
    std::string bytes;
};
// Only call on the control thread, with a detached copy. Discard on failure.
[[nodiscard]] bool capturePortableState(project::ProjectState::DocumentData&) noexcept;
enum class MediaPaths { withAbsoluteFallback, relativeOnly };
[[nodiscard]] SerializationResult serializeProject(const project::ProjectState& project,
                                                   const std::filesystem::path& destination,
                                                   MediaPaths paths = MediaPaths::withAbsoluteFallback);
[[nodiscard]] DocumentResult deserializeProject(std::string_view bytes);
} // namespace vitadaw::persistence
