#pragma once

#include "vitadaw/audio/WavExport.h"

#include <atomic>
#include <filesystem>
#include <set>
#include <thread>
#include <vector>

namespace vitadaw::application {

// One frozen project per batch, one renderer at a time. Every destination is
// checked before the first file. Publication still enforces no-replace for
// races after this check. Earlier successes survive a cancellation or error.
class ExportBatch final {
public:
    struct Report {
        std::size_t published{};
        std::uint64_t clippedSamples{};
        std::filesystem::path failedPath;
        std::string error;
        bool unexpectedFailure{};
    };

    ExportBatch(audio::ExportSnapshot snapshot, std::vector<audio::WavExportRequest> requests)
        : total_(requests.size()),
          worker_([this, job = std::move(snapshot), files = std::move(requests)] {
              try {
                  execute(job, files);
              } catch (...) {
                  report_.unexpectedFailure = true;
              }
              complete_.store(true, std::memory_order_release);
          }) {}

    ~ExportBatch() {
        cancel();
        worker_.join();
    }
    ExportBatch(const ExportBatch&) = delete;
    ExportBatch& operator=(const ExportBatch&) = delete;

    void cancel() noexcept { cancel_.store(true, std::memory_order_relaxed); }
    double progress() const noexcept { return fraction_.load(std::memory_order_relaxed); }

    // Only the worker touches the report until the release/acquire handoff.
    [[nodiscard]] const Report* report() const noexcept {
        return complete_.load(std::memory_order_acquire) ? &report_ : nullptr;
    }

private:
    static bool cancelled(void* state) noexcept {
        return static_cast<ExportBatch*>(state)->cancel_.load(std::memory_order_relaxed);
    }
    static void update(void* state, timeline::DeviceFrameCount done,
                       timeline::DeviceFrameCount count) noexcept {
        auto& self = *static_cast<ExportBatch*>(state);
        if (count.value != 0 && self.total_ != 0) {
            const auto part = static_cast<double>(done.value) / count.value;
            self.fraction_.store((self.report_.published + part) / self.total_,
                                 std::memory_order_relaxed);
        }
    }

    void execute(const audio::ExportSnapshot& job,
                 const std::vector<audio::WavExportRequest>& files) {
        if (!job || files.empty()) {
            report_.error = "No audio to export";
            return;
        }
        std::set<std::filesystem::path> paths;
        for (const auto& file : files) {
            report_.failedPath = file.destination;
            std::error_code ec;
            const auto status = std::filesystem::symlink_status(file.destination, ec);
            if ((ec && ec != std::errc::no_such_file_or_directory) ||
                status.type() != std::filesystem::file_type::not_found ||
                !paths.insert(file.destination.lexically_normal()).second) {
                report_.error = "Name already in use or inaccessible. Choose another name.";
                return;
            }
        }
        for (const auto& file : files) {
            report_.failedPath = file.destination;
            if (cancelled(this)) {
                report_.error = "Export cancelled";
                return;
            }
            const auto result = job(file, {this, cancelled, update});
            if (!result.success()) {
                report_.error = result.errorMessage.empty() ? "Export failed" : result.errorMessage;
                return;
            }
            report_.clippedSamples += result.clippedSamples;
            ++report_.published;
        }
        report_.failedPath.clear();
    }

    const std::size_t total_;
    Report report_;
    std::atomic<double> fraction_{};
    std::atomic<bool> cancel_{}, complete_{};
    // Last member. The worker may start immediately.
    std::thread worker_;
};

} // namespace vitadaw::application
