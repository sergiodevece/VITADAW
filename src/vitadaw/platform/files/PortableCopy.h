#pragma once
#include "vitadaw/persistence/PersistenceResult.h"
#include "vitadaw/project/ProjectState.h"

namespace vitadaw::platform::files {
// Run on a worker with an owning snapshot captured on the control thread.
// destination is a NEW folder. The live document, path and undo token stay put.
[[nodiscard]] persistence::PersistenceResult savePortableCopy(
    project::ProjectState::DocumentData snapshot, const std::filesystem::path& destination);
}
