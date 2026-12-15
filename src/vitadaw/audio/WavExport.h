#pragma once

#include "vitadaw/audio/OfflineRenderer.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace vitadaw::audio {

// Keep the original API and aggregate defaults for existing float WAV callers.
// AIFF is signed big-endian PCM. Float export preserves finite overs. Integer
// output saturates, and can apply triangular dither before quantization.
enum class ExportEncoding : std::uint8_t {
    wavFloat32, wavPcm16, wavPcm24, aiffPcm16, aiffPcm24
};

struct WavExportRequest {
    std::filesystem::path destination;
    OfflineRenderRequest render;
    ExportEncoding encoding{ExportEncoding::wavFloat32};
    bool dither{};
    // Empty = mix. Otherwise isolate one track through the current bus,
    // send and master graph. Existing mute and solo choices still apply.
    std::optional<tracks::TrackId> stem{};
};

// Export progress uses the nested render's total frame count. The terminal
// total/total callback is reserved for a completely finalized, published and
// directory-synced export; a completed DSP block alone is not completion.

enum class WavExportStatus : std::uint8_t {
    success,
    cancelled,
    invalidRequest,
    preparationFailed,
    destinationExists,
    temporaryCreationFailed,
    wavInitialisationFailed,
    wavWriteFailed,
    wavFinalizationFailed,
    publicationFailed,
};

struct WavExportResult {
    WavExportStatus status{WavExportStatus::invalidRequest};
    timeline::DeviceFrameCount renderedFrames;
    // Empty until no-replace publication has actually happened. A non-empty
    // value with a non-success status denotes a retained, uncommitted final
    // candidate after a later identity/durability failure; callers must never
    // infer completed export from this path alone.
    std::filesystem::path publishedFile;
    // A pathname observation cannot safely authorize unlink on the supported
    // filesystems. Temporaries are retained rather than risking deletion of a
    // replacement object, and are reported explicitly to the caller.
    std::filesystem::path retainedTemporaryFile;
    std::string errorMessage;
    std::string warningMessage;
    std::uint64_t clippedSamples{};

    [[nodiscard]] bool success() const noexcept {
        return status == WavExportStatus::success;
    }
};

// Captured on the control thread. A job owns its immutable audio resources,
// can outlive that adapter and can run repeatedly on one background worker.
using ExportSnapshot = std::function<WavExportResult(
    const WavExportRequest&, OfflineRenderCallbacks)>;

} // namespace vitadaw::audio
