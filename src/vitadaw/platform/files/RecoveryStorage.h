#pragma once
#include "vitadaw/persistence/ProjectPersistence.h"
#include <filesystem>

namespace vitadaw::platform::files {
// Keep immutable local snapshots. Never automatically delete old files. Cap
// the number of directory entries inspected and reserve room for the largest
// valid next document. Limits are advisory across concurrent processes.
[[nodiscard]] inline persistence::PersistenceCode prepareRecoveryDirectory(
    const std::filesystem::path& directory) {
    namespace fs = std::filesystem;
    using Code = persistence::PersistenceCode;
    if (!directory.is_absolute()) return Code::schemaValidationFailed;
    std::error_code ec;
    fs::create_directories(directory, ec);
    if (ec || fs::symlink_status(directory, ec).type() != fs::file_type::directory || ec)
        return Code::permissionDenied;
    constexpr auto storageLimit = 256ULL * 1024 * 1024;
    std::uintmax_t remaining = storageLimit - persistence::maximumDocumentBytes;
    unsigned entries{}, snapshots{};
    for (fs::directory_iterator it{directory, ec}, end; !ec && it != end; it.increment(ec)) {
        if (++entries > 4096) return Code::capacityExceeded;
        if (it->path().extension() != ".autosave") continue;
        const auto status = it->symlink_status(ec);
        if (ec) return Code::ioError;
        if (!fs::is_regular_file(status)) continue;
        if (++snapshots >= 512) return Code::capacityExceeded;
        const auto size = it->file_size(ec);
        if (ec) return Code::ioError;
        if (size > remaining) return Code::capacityExceeded;
        remaining -= size;
    }
    return ec ? Code::ioError : Code::success;
}
} // namespace vitadaw::platform::files
