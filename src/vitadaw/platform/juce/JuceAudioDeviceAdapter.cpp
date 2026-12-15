#include "vitadaw/platform/juce/JuceAudioDeviceAdapter.h"
#include "vitadaw/midi/MidiExport.h"
#include "vitadaw/audio/AudioPreparationPolicy.h"
#include "vitadaw/audio/RecordingRecovery.h"
#include "vitadaw/platform/files/ProjectFileIO.h"
#include "vitadaw/platform/files/PcmExportEncoding.h"
#include "vitadaw/platform/files/RecordingReadback.h"
#include <atomic>
#include "vitadaw/platform/juce/RecordingInputSetupPolicy.h"
#include "vitadaw/platform/juce/AudioRouteIdentity.h"

#include <juce_audio_formats/juce_audio_formats.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <climits>
#include <cstdint>
#include <exception>
#include <cerrno>
#include <filesystem>
#include <fcntl.h>
#include <iomanip>
#include <limits>
#include <new>
#include <sstream>
#include <system_error>
#include <utility>
#include <vector>

#if defined(VITADAW_RECORDING_SERVICE_DIAGNOSTICS)
#include <chrono>
#include <cstdlib>
#include <thread>
#endif

#if defined(_WIN32)
#include <io.h>
#include <sys/stat.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace vitadaw::platform::juce_adapter {

namespace {
// Cadence at which the application timer in JuceApplication services
// serviceRecording(). It is a platform scheduling fact mirrored here for one
// purpose only: labelling late service in capture telemetry. It never gates
// capture, draining or any recording decision, so a different UI timer rate
// would change only the interpretation of a diagnostic counter.
constexpr double expectedRecordingServiceRateHz = 30.0;
// Fail safely before exhausting the last bit of space for headers and markers.
// A concurrent consumer of the same volume can still cause an earlier ENOSPC.
constexpr std::uintmax_t minimumRecordingFreeBytes = 16U * 1024U * 1024U;
bool recordingSpaceAvailable(const std::filesystem::path& directory) {
    std::error_code ec;
    const auto space = std::filesystem::space(directory, ec);
    return ec || space.available >= minimumRecordingFreeBytes;
}

// Callback-absence threshold for a capturing take (finding M-1, 0.8.3-C2-2).
// The watchdog compares the producer's accepted-frame count between two
// message-thread observations, so it can only fire after a REAL callback gap
// at least this long; a late message thread delays detection but cannot cause
// it. The 1 s floor keeps it far above callback jitter and short scheduling
// hiccups, which are continuity questions for C2-4 rather than liveness; ten
// device periods keep very large buffers (e.g. 8192 frames at 44.1 kHz,
// 186 ms per callback) from tripping it.
constexpr std::chrono::milliseconds recordingCallbackStallFloor{1000};
constexpr double recordingCallbackStallPeriods = 10.0;

std::chrono::steady_clock::duration recordingCallbackStallTimeout(
    const audio::RecordingSnapshot& capture) noexcept {
    // The preflight's device rate: known in "prepared", before begin() records
    // the rate the take actually starts with.
    const auto rate = capture.placement.deviceSampleRate.hertz();
    const auto frames = static_cast<double>(capture.placement.deviceBufferFrames);
    const std::chrono::steady_clock::duration floor = recordingCallbackStallFloor;
    if (!(rate > 0.0) || !(frames > 0.0)) return floor;
    const auto periods = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(recordingCallbackStallPeriods * frames / rate));
    return std::max(floor, periods);
}

#if defined(VITADAW_RECORDING_SERVICE_DIAGNOSTICS)
void logRecordingServiceDiagnostics(const juce::String& message) {
    juce::Logger::writeToLog("[VitaDAW recording diagnostics] " + message);
}

// One summary per finished take is appended here; nothing is written while a
// take is being measured. VITADAW_DIAG_SUMMARY_FILE overrides the location.
juce::File recordingServiceDiagnosticsFile() {
    if (const char* path = std::getenv("VITADAW_DIAG_SUMMARY_FILE");
        path != nullptr && *path != '\0')
        return juce::File::getCurrentWorkingDirectory().getChildFile(
            juce::String::fromUTF8(path));
#if JUCE_MAC
    return juce::File::getSpecialLocation(juce::File::userHomeDirectory)
        .getChildFile("Library/Logs/VitaDAW/recording-service-diagnostics.log");
#else
    return juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
        .getChildFile("VitaDAW/recording-service-diagnostics.log");
#endif
}
#endif

void closeDescriptor(int descriptor) noexcept {
#if defined(_WIN32)
    if (descriptor >= 0) static_cast<void>(::_close(descriptor));
#else
    if (descriptor >= 0) static_cast<void>(::close(descriptor));
#endif
}

} // namespace

namespace {

class OwnedDescriptorOutputStream final : public juce::OutputStream {
public:
    explicit OwnedDescriptorOutputStream(files::RecordingFileHandle& file) noexcept
        : file_(file) {}
    ~OwnedDescriptorOutputStream() override = default;

    void flush() override {
#if !defined(_WIN32)
        // The adapter calls fsync after the writer destructor has rewritten the
        // final header.  Calling it here would sync an earlier header instead.
#endif
    }
    bool setPosition(juce::int64 position) override {
        if (!file_.setPosition(position, file_.finalizing())) return false;
        position_ = position;
        return true;
    }
    juce::int64 getPosition() override { return position_; }
    bool write(const void* bytes, size_t count) override {
        if (!file_.write(bytes, count, file_.finalizing())) return false;
        position_ += static_cast<juce::int64>(count);
        return true;
    }

private:
    files::RecordingFileHandle& file_;
    juce::int64 position_{};
};

class PcmStreamWriter final {
public:
    PcmStreamWriter(JuceAudioDeviceAdapter::ExclusiveTemporaryFile&& temporary,
                    files::PcmExportFormat format, const audio::WavExportRequest& request,
                    std::uint32_t sampleRate, std::uint32_t channels,
                    std::uint32_t dataBytes, std::size_t blockCapacity,
                    files::RecordingIoFaultInjection* fileFaults,
                    bool failInitialisation, bool failWrite,
                    bool failFinalization)
        // release() occurs only while directly constructing this noexcept RAII
        // owner. If allocation of the writer itself fails, temporary still owns
        // the descriptor; if later construction throws, file_ closes it.
        : file_(temporary.release(), fileFaults), format_(format),
          encoder_(format, request.dither, request.stem ? request.stem->value : 0),
          blockCapacity_(blockCapacity), channelCount_(channels),
          needsPad_((dataBytes & 1U) != 0),
          failWrite_(failWrite), failFinalization_(failFinalization) {
        if (failInitialisation) throw std::bad_alloc{};
        const auto header = format.header(sampleRate, channels, dataBytes);
        if (!file_.write(header.data(), format.headerBytes(), false))
            fail("Audio export header write failed");
        else
            interleaved_.resize(blockCapacity * channels * format.bytesPerSample);
    }

    [[nodiscard]] std::uint64_t clippedSamples() const noexcept { return encoder_.clippedSamples(); }
    [[nodiscard]] bool ready() const noexcept { return error_ == nullptr; }
    [[nodiscard]] const char* error() const noexcept { return error_; }

    [[nodiscard]] bool write(audio::ConstAudioBlockView block) noexcept {
        if (!ready() || !block.isValid() ||
            block.channelCount != channelCount_ ||
            block.frameCount > blockCapacity_) {
            fail("Audio export received an invalid audio block");
            return false;
        }
        if (failWrite_) {
            fail("Injected audio export write failure");
            return false;
        }
        std::size_t byteOffset{};
        for (std::size_t frame = 0; frame < block.frameCount; ++frame) {
            for (std::size_t channel = 0; channel < block.channelCount; ++channel) {
                if (!encoder_.encode(block.channels[channel][frame], interleaved_.data() + byteOffset)) {
                    fail("Non-finite audio cannot be exported");
                    return false;
                }
                byteOffset += format_.bytesPerSample;
            }
        }
        if (!file_.write(interleaved_.data(), byteOffset, false)) {
            fail(file_.error() == nullptr ? "Audio export write failed"
                                          : file_.error());
            return false;
        }
        return true;
    }

    [[nodiscard]] bool finalize() noexcept {
        if (!ready()) return false;
        if (failFinalization_) {
            fail("Injected audio export finalization failure");
            return false;
        }
        const std::byte zero{};
        if (needsPad_ && !file_.write(&zero, 1, false)) {
            fail("Audio export final padding failed");
            return false;
        }
        file_.setFinalizing();
        if (!file_.sync()) {
            fail(file_.error() == nullptr ? "Audio export file fsync failed"
                                          : file_.error());
            return false;
        }
        if (!file_.close()) {
            fail(file_.error() == nullptr ? "Audio export file close failed"
                                          : file_.error());
            return false;
        }
        return true;
    }

private:
    void fail(const char* message) noexcept {
        if (error_ == nullptr) error_ = message;
    }

    files::RecordingFileHandle file_;
    files::PcmExportFormat format_;
    files::PcmExportEncoder encoder_;
    std::vector<std::byte> interleaved_;
    std::size_t blockCapacity_{};
    std::size_t channelCount_{};
    const char* error_{};
    bool needsPad_{};
    bool failWrite_{};
    bool failFinalization_{};
};

[[nodiscard]] std::optional<JuceAudioDeviceAdapter::FileIdentity> descriptorIdentity(
    int descriptor) noexcept {
    struct stat state {};
#if defined(_WIN32)
    if (::_fstat64(descriptor, &state) != 0) return std::nullopt;
#else
    if (::fstat(descriptor, &state) != 0) return std::nullopt;
#endif
    return JuceAudioDeviceAdapter::FileIdentity{
        static_cast<std::uint64_t>(state.st_dev), static_cast<std::uint64_t>(state.st_ino)};
}

[[nodiscard]] std::optional<JuceAudioDeviceAdapter::FileIdentity> pathnameIdentity(
    const std::filesystem::path& path) noexcept {
    struct stat state {};
#if defined(_WIN32)
    if (::_stat64(path.string().c_str(), &state) != 0) return std::nullopt;
#else
    if (::lstat(path.c_str(), &state) != 0) return std::nullopt;
#endif
    return JuceAudioDeviceAdapter::FileIdentity{
        static_cast<std::uint64_t>(state.st_dev), static_cast<std::uint64_t>(state.st_ino)};
}

} // namespace

JuceAudioDeviceAdapter::ExclusiveTemporaryFile::~ExclusiveTemporaryFile() noexcept {
    closeDescriptor(descriptor_);
}

JuceAudioDeviceAdapter::ExclusiveTemporaryFile::ExclusiveTemporaryFile(
    ExclusiveTemporaryFile&& other) noexcept
    : identity(other.identity), descriptor_(std::exchange(other.descriptor_, -1)) {}

JuceAudioDeviceAdapter::ExclusiveTemporaryFile&
JuceAudioDeviceAdapter::ExclusiveTemporaryFile::operator=(ExclusiveTemporaryFile&& other) noexcept {
    if (this == &other) return *this;
    closeDescriptor(descriptor_);
    descriptor_ = std::exchange(other.descriptor_, -1);
    identity = other.identity;
    return *this;
}

int JuceAudioDeviceAdapter::ExclusiveTemporaryFile::release() noexcept {
    return std::exchange(descriptor_, -1);
}

std::optional<JuceAudioDeviceAdapter::ExclusiveTemporaryFile>
JuceAudioDeviceAdapter::createExclusiveTemporaryFile(
    const std::filesystem::path& path, std::error_code& error) noexcept {
#if defined(_WIN32)
    const auto descriptor = ::_open(path.string().c_str(),
                                   _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                                   _S_IREAD | _S_IWRITE);
#else
    const auto descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
#endif
    if (descriptor < 0) {
        error = {errno, std::generic_category()};
        return std::nullopt;
    }
    const auto identity = descriptorIdentity(descriptor);
    if (!identity || !identity->valid()) {
        error = {errno != 0 ? errno : EIO, std::generic_category()};
        closeDescriptor(descriptor);
        return std::nullopt;
    }
    return ExclusiveTemporaryFile{descriptor, *identity};
}

bool JuceAudioDeviceAdapter::pathHasIdentity(
    const std::filesystem::path& path, FileIdentity identity) noexcept {
    const auto actual = pathnameIdentity(path);
    return actual && *actual == identity;
}

JuceAudioDeviceAdapter::RecoveryMetadataStatus
JuceAudioDeviceAdapter::persistInitialRecoveryMetadata(
    const std::filesystem::path& directory, const audio::RecordingRecoveryMarker& marker,
    audio::RecordingRecoveryMarkerWriteOptions options) {
    std::string error;
    if (audio::writeRecordingRecoveryMarker(directory, marker, error, options)) return {true, {}};
    return {false, "Recording started, but crash-recovery metadata could not be persisted: " + error};
}

bool JuceAudioDeviceAdapter::finalizeRecordingFile(std::string& error) noexcept {
    finishRecordingWriter();
    if (!recordingWriter_ || !recordingFile_) {
        error = "Recording writer is unavailable for finalization";
        return false;
    }
    // JUCE rewrites the WAV header in its writer destructor. Retain the FD in
    // RecordingFileHandle so its final bytes can be synced and close observed.
    recordingFile_->setFinalizing();
    recordingWriter_.reset();
    if (recordingFile_->error() != nullptr) {
        error = recordingFile_->error();
        return false;
    }
    if (!recordingFile_->sync()) {
        error = recordingFile_->error() == nullptr
                    ? "Recording file fsync failed" : recordingFile_->error();
        return false;
    }
    if (!recordingFile_->close()) {
        error = recordingFile_->error() == nullptr
                    ? "Recording file close failed" : recordingFile_->error();
        return false;
    }
    return true;
}

struct JuceAudioDeviceAdapter::PreparedAudio {
    // When non-empty these planes own the memory viewed by samples.
    std::array<std::shared_ptr<float[]>, 2> planes;
    juce::AudioBuffer<float> samples;
    timeline::SampleRate sourceSampleRate;
};

struct JuceAudioDeviceAdapter::PreparedProject {
    struct TrackResource {
        media::SourceId id;
        std::shared_ptr<const PreparedAudio> audio;
    };

    std::vector<TrackResource> resources;
    audio::ProcessingPlanSpecification specification;
    std::unique_ptr<audio::PreparedProcessingBundle> processing;
};

struct JuceAudioDeviceAdapter::PreparedJuceAudioFile final
    : audio::PreparedAudioFile {
    PreparedJuceAudioFile(audio::AudioFileMetadata metadata,
                          std::shared_ptr<const PreparedAudio> resource) noexcept
        : audio::PreparedAudioFile(metadata), audio(std::move(resource)) {}

    std::shared_ptr<const PreparedAudio> audio;
};

struct JuceAudioDeviceAdapter::PreparedJuceProcessingPlan final
    : audio::PreparedProcessingPlanChange {
    explicit PreparedJuceProcessingPlan(
        std::unique_ptr<PreparedProject> project) noexcept
        : preparedProject(std::move(project)) {}

    std::unique_ptr<PreparedProject> preparedProject;
};

struct JuceAudioDeviceAdapter::OfflineRenderSnapshot {
    audio::ProcessingPlanSpecification specification;
    std::vector<PreparedProject::TrackResource> resources;
    std::vector<audio::PreparedSourceView> sources;
};

JuceAudioDeviceAdapter::JuceAudioDeviceAdapter() = default;
JuceAudioDeviceAdapter::~JuceAudioDeviceAdapter() { shutdown(); }

void JuceAudioDeviceAdapter::beginDeviceReinitialisation() noexcept {
    detachAudioCallback(true);
    invalidateDeviceLatencyReadModel();
    const auto checkpoint = realtimeEngine_.temporalCheckpoint();
    closeDevice(false);
    static_cast<void>(realtimeEngine_.restoreTemporalCheckpoint(checkpoint));
    pendingLifecycleEvent_.store(PendingLifecycleEvent::none, std::memory_order_release);
    realtimeEngine_.deviceInitialisingPreservingTransport();
}

bool JuceAudioDeviceAdapter::initialise() {
#if defined(VITADAW_RECORDING_SERVICE_DIAGNOSTICS)
    announceRecordingServiceDiagnostics();
#endif
    beginDeviceReinitialisation();
    deviceManager_.addChangeListener(this);
    changeListenerRegistered_ = true;
    const auto error = deviceManager_.initialiseWithDefaultDevices(0, 2);
    if (error.isNotEmpty()) {
        realtimeEngine_.deviceErrorPreservingTransport();
        stateModel_.markError(error.toStdString());
        publishState();
        return false;
    }
    if (auto* device = deviceManager_.getCurrentAudioDevice()) {
        deviceSampleRate_ = timeline::SampleRate{
            device->getCurrentSampleRate()};
    }
    std::string preparationError;
    if (!reprepareForCurrentDevice(preparationError)) {
        realtimeEngine_.deviceErrorPreservingTransport();
        stateModel_.markError(std::move(preparationError));
        publishState();
        return false;
    }
    attachAudioCallback(true);
    refreshState();
    return stateModel_.state().status == audio::AudioDeviceStatus::active;
}

bool JuceAudioDeviceAdapter::reinitialise() { return initialise(); }
void JuceAudioDeviceAdapter::shutdown() noexcept {
    listening_.invalidate();
    midiPreview_.invalidate();
    if (loopbackProbe_.active()) {
        loopbackProbe_.cancel();
        serviceLoopbackLatencyTest();
    }
    static_cast<void>(shutdownRecording());
    closeDevice(true);
}

void JuceAudioDeviceAdapter::rememberCertifiedRoute(juce::AudioIODevice& device) {
    // Loopback temporarily narrows the active masks. Never make its probe the
    // target of an automatic reopen.
    if (reconnectPending_ || loopbackCheckpoint_ || certifiedDevice_ != &device ||
        (lastRoute_ && lastRoute_->generation == certifiedDeviceGeneration_)) return;
    auto* type = deviceManager_.getCurrentDeviceTypeObject();
    if (type == nullptr) { lastRoute_.reset(); return; }
    const auto setup = deviceManager_.getAudioDeviceSetup();
    lastRoute_ = ReconnectRoute{
        {setup, type, certifiedDeviceSampleRate_, certifiedDeviceBufferSize_,
         device.getActiveInputChannels(), device.getActiveOutputChannels()},
        detail::routeIdentity(type->getTypeName(), setup.inputDeviceName),
        detail::routeIdentity(type->getTypeName(), setup.outputDeviceName),
        certifiedDeviceGeneration_};
}

void JuceAudioDeviceAdapter::observeRemoval() {
    if (deviceManager_.getCurrentAudioDevice() || !lastRoute_) return;
    detachAudioCallback(true);
    if (!loopbackLatencyReadModel_.busy()) invalidateLoopbackCalibration();
    reconnectPending_ = true;
    attemptedSinceArrival_ = false;
}

audio::AudioDeviceConfigurationChangeResult JuceAudioDeviceAdapter::reconnect(bool manual) {
    // Message thread. One attempt per arrival, only after cleanup of the lost
    // take and the loopback probe. A manual retry cannot change the route.
    if (!reconnectPending_ || !lastRoute_ || deviceManager_.getCurrentAudioDevice() ||
        recordingWriter_ || recordingFile_ || recordingSnapshot().busy() ||
        pendingMonitoringPreflight_ || loopbackCheckpoint_ || loopbackProbe_.active() ||
        loopbackLatencyReadModel_.busy() ||
        pendingLifecycleEvent_.load(std::memory_order_acquire) != PendingLifecycleEvent::none)
        return {false, "No disconnected audio route is ready for retry"};
    const auto& wanted = lastRoute_->device;
    auto* type = deviceManager_.getCurrentDeviceTypeObject();
    if (type == nullptr || type != wanted.deviceType)
        return {false, "The original audio backend is unavailable"};
    const auto& input = wanted.setup.inputDeviceName;
    const auto& output = wanted.setup.outputDeviceName;
    if (output.isEmpty() || !type->getDeviceNames(false).contains(output) ||
        (input.isNotEmpty() && !type->getDeviceNames(true).contains(input))) {
        attemptedSinceArrival_ = false;
        return {false, "Waiting for the previous input and output devices"};
    }
    if (!manual && attemptedSinceArrival_) return {};
    attemptedSinceArrival_ = true;
    const auto identityMatches = [&] {
        return lastRoute_->outputIdentity.isNotEmpty() &&
            (input.isEmpty() || lastRoute_->inputIdentity.isNotEmpty()) &&
            detail::routeIdentity(type->getTypeName(), output) == lastRoute_->outputIdentity &&
            detail::routeIdentity(type->getTypeName(), input) == lastRoute_->inputIdentity;
    };
    const auto reject = [this](std::string reason) {
        detachAudioCallback(true);
        deviceManager_.closeAudioDevice();
        certifiedDeviceSampleRate_ = {};
        certifiedDeviceBufferSize_ = 0;
        certifiedDevice_ = nullptr;
        realtimeEngine_.deviceError();
        invalidateDeviceLatencyReadModel(reason);
        stateModel_.markError(reason);
        publishState();
        return audio::AudioDeviceConfigurationChangeResult{false, std::move(reason)};
    };
    try {
        if (!identityMatches()) return reject("Device identity changed or could not be verified");
        auto setup = wanted.setup;
        setup.useDefaultInputChannels = setup.useDefaultOutputChannels = false;
        setup.inputChannels = wanted.activeInputChannels;
        setup.outputChannels = wanted.activeOutputChannels;
        setup.sampleRate = wanted.sampleRate.hertz();
        setup.bufferSize = static_cast<int>(wanted.bufferSize);
        const auto error = deviceManager_.setAudioDeviceSetup(setup, false);
        if (error.isNotEmpty()) return reject(error.toStdString());
        auto* device = deviceManager_.getCurrentAudioDevice();
        const auto actual = deviceManager_.getAudioDeviceSetup();
        if (!device || !device->isOpen() || !device->isPlaying() ||
            type != deviceManager_.getCurrentDeviceTypeObject() ||
            actual.inputDeviceName != input || actual.outputDeviceName != output ||
            device->getCurrentSampleRate() != setup.sampleRate ||
            device->getCurrentBufferSizeSamples() != setup.bufferSize ||
            device->getActiveInputChannels() != setup.inputChannels ||
            device->getActiveOutputChannels() != setup.outputChannels || !identityMatches())
            return reject("Device format, identity or channel routing changed");
        std::string preparationError;
        if (!reprepareForCurrentDevice(preparationError)) return reject(std::move(preparationError));
        attachAudioCallback(true);
        if (!callbackRegistered_ || realtimeEngine_.deviceState() != audio::DeviceProcessingState::operational)
            return reject("Audio callback could not be restarted");
        refreshState();
        if (stateModel_.state().status != audio::AudioDeviceStatus::active)
            return reject("Audio device could not be revalidated");
        reconnectPending_ = false;
        return {true, {}};
    } catch (const std::exception& e) {
        return reject(e.what());
    }
}

void JuceAudioDeviceAdapter::pollDeviceLifecycle() {
    reclaimAcknowledgedProjects();
    const auto event = pendingLifecycleEvent_.exchange(PendingLifecycleEvent::none,
                                                        std::memory_order_acq_rel);
    if (event != PendingLifecycleEvent::none) observeRemoval();
    if (event == PendingLifecycleEvent::error) {
        failLoopbackForDeviceChange(true);
        // audioDeviceError may arrive on an unspecified JUCE thread. It only
        // publishes the event; serialised control-side cleanup first retires
        // the callback, proving the direct Core transition is quiescent.
        detachAudioCallback(true);
        clearMonitoringDemandForLoss();
        realtimeEngine_.deviceError();
        certifiedDeviceSampleRate_ = {};
        certifiedDeviceBufferSize_ = 0;
        certifiedDevice_ = nullptr;
        invalidateDeviceLatencyReadModel("Audio output device reported an error");
        stateModel_.markError("Audio output device reported an error");
        publishState();
        return;
    }
    if (event == PendingLifecycleEvent::stopped) {
        failLoopbackForDeviceChange(true);
        // JUCE has stopped the callback before this notification. This is the
        // loss (not controlled detach) path because detach uses the preserve
        // registration guard and suppresses the event.
        clearMonitoringDemandForLoss();
        realtimeEngine_.deviceStopped();
        certifiedDeviceSampleRate_ = {};
        certifiedDeviceBufferSize_ = 0;
        certifiedDevice_ = nullptr;
        invalidateDeviceLatencyReadModel("Audio output device stopped");
        stateModel_.markError("Audio output device stopped");
        publishState();
        return;
    }

    if (reconnectPending_) {
        static_cast<void>(reconnect(false));
        return;
    }
    auto* device = deviceManager_.getCurrentAudioDevice();
    if (device != nullptr) {
        const auto actualRate = timeline::SampleRate{device->getCurrentSampleRate()};
        const auto actualBuffer = static_cast<std::size_t>(
            std::max(0, device->getCurrentBufferSizeSamples()));
        const auto loopbackSetup = deviceManager_.getAudioDeviceSetup();
        const auto& loopbackConfiguration = loopbackLatencyReadModel_.configuration;
        const bool loopbackConfigurationDiverged = loopbackLatencyReadModel_.busy() &&
            (certifiedDeviceGeneration_ != loopbackConfiguration.generation ||
             device->getActiveInputChannels().countNumberOfSetBits() != 1 ||
             !device->getActiveInputChannels()[
                 static_cast<int>(loopbackConfiguration.inputChannel)] ||
             device->getActiveOutputChannels().countNumberOfSetBits() != 1 ||
             !device->getActiveOutputChannels()[
                 static_cast<int>(loopbackConfiguration.outputChannel)] ||
             loopbackSetup.inputDeviceName.toStdString() !=
                 loopbackConfiguration.inputDeviceName ||
             loopbackSetup.outputDeviceName.toStdString() !=
                 loopbackConfiguration.outputDeviceName);
        const bool configurationDiverged =
            !actualRate.isValid() || actualBuffer == 0 ||
            actualRate != certifiedDeviceSampleRate_ ||
            actualBuffer != certifiedDeviceBufferSize_ ||
            device != certifiedDevice_ ||
            loopbackConfigurationDiverged ||
            (preparedProject_ &&
             preparedProject_->specification.processingSampleRate != actualRate) ||
            (preparedTemporalContext_ &&
             preparedTemporalContext_->deviceSampleRate != actualRate);
        if (configurationDiverged) {
            failLoopbackForDeviceChange();
            deviceSampleRate_ = actualRate;
            const auto callbackWasRegistered = callbackRegistered_;
            detachAudioCallback(true);
            std::string error;
            if (!reprepareForCurrentDevice(error)) {
                clearMonitoringDemandForLoss();
                realtimeEngine_.deviceErrorPreservingTransport();
                certifiedDeviceSampleRate_ = {};
                certifiedDeviceBufferSize_ = 0;
                certifiedDevice_ = nullptr;
                invalidateDeviceLatencyReadModel(error);
                stateModel_.markError(std::move(error));
                publishState();
                return;
            }
            if (callbackWasRegistered) {
                attachAudioCallback(true);
            }
            refreshState();
            return;
        }
        if (realtimeEngine_.deviceState() == audio::DeviceProcessingState::operational &&
            stateModel_.state().status != audio::AudioDeviceStatus::active)
            refreshState();
    } else if (realtimeEngine_.deviceState() ==
                   audio::DeviceProcessingState::operational &&
               stateModel_.state().status != audio::AudioDeviceStatus::active) {
        refreshState();
    }
    // A confirmed device which no longer has the route that was opened for
    // monitoring is an input loss, not a reason to stop otherwise-valid
    // playback.  This check remains entirely on the control thread.
    if (monitoringInputDemand_) {
        if (device == nullptr || activeFoundationInputChannels(*device) == 0) {
            clearMonitoringDemandForLoss();
            // The output callback can still be running. It is the unique
            // writer of effective Monitoring state and consumes this request
            // at the start of its next block.
            realtimeEngine_.requestInputMonitoringLifecycleOff();
            refreshDeviceLatencyReadModel();
            stateModel_.markError("Audio input route for monitoring is unavailable");
            publishState();
        }
    }
}

const audio::AudioDeviceState& JuceAudioDeviceAdapter::state() const noexcept {
    return stateModel_.state();
}

void JuceAudioDeviceAdapter::setStateChangedCallback(StateChangedCallback callback) {
    stateChangedCallback_ = std::move(callback);
    publishState();
}

void JuceAudioDeviceAdapter::clearStateChangedCallback() noexcept {
    stateChangedCallback_ = nullptr;
}

audio::AudioFilePreparationResult JuceAudioDeviceAdapter::prepareWav(
    const std::filesystem::path& filePath) {
    return prepareWavForProject(filePath, 0);
}

audio::AudioFilePreparationResult JuceAudioDeviceAdapter::prepareWavForProject(
    const std::filesystem::path& filePath, std::size_t candidateBytes) {
    return decodeWav(filePath, candidateBytes, nullptr);
}
audio::AudioFilePreparationResult JuceAudioDeviceAdapter::prepareVerifiedWav(
    const std::filesystem::path& filePath, const media::MediaFingerprint& expected, std::size_t candidateBytes) {
    return decodeWav(filePath, candidateBytes, &expected);
}
std::optional<audio::AudioFilePreparationResult> JuceAudioDeviceAdapter::readStudioTake(
    const std::filesystem::path& path, std::size_t remainingBytes,
    const media::MediaFingerprint* expected, std::shared_ptr<float[]> adoptMono,
    std::size_t adoptFrames) {
    auto pcm = files::readFloatTake(path, remainingBytes, expected, std::move(adoptMono), adoptFrames);
    if (!pcm) return {};
    if (!pcm->result.success())
        return audio::AudioFilePreparationResult{nullptr,
            pcm->result.code == persistence::PersistenceCode::capacityExceeded ?
                "WAV exceeds the available 1 GiB playback budget" : "WAV verification failed",
            std::move(pcm->result)};
    auto prepared = std::make_shared<PreparedAudio>();
    prepared->planes = std::move(pcm->planes);
    prepared->sourceSampleRate = timeline::SampleRate{static_cast<double>(pcm->rate)};
    std::array<float*, 2> data{prepared->planes[0].get(), prepared->planes[1].get()};
    prepared->samples.setDataToReferTo(data.data(), static_cast<int>(pcm->channels),
                                       static_cast<int>(pcm->frames));
    auto peaks = waveform::prepareWaveform({{data[0], data[1]}, pcm->channels,
                                            {pcm->frames}, prepared->sourceSampleRate});
    const audio::AudioFileMetadata metadata{prepared->sourceSampleRate, pcm->channels,
        {pcm->frames}, {static_cast<double>(pcm->frames) / pcm->rate}};
    auto result = std::make_unique<PreparedJuceAudioFile>(metadata, std::move(prepared));
    result->media = {std::filesystem::absolute(path).lexically_normal(), {}, std::move(pcm->fingerprint)};
    result->waveform = std::move(peaks.prepared);
    result->waveformDiagnostic = std::move(peaks.diagnostic);
    return audio::AudioFilePreparationResult{std::move(result), {}};
}

audio::AudioFilePreparationResult JuceAudioDeviceAdapter::decodeWav(
    const std::filesystem::path& filePath, std::size_t candidateBytes, const media::MediaFingerprint* expected) {
    using namespace persistence;
    try {
        const auto nativePath = filePath.wstring();
        const juce::File file{juce::String(nativePath.c_str())};
        if (!file.hasFileExtension("wav")) {
            return {nullptr, "Only WAV files are supported", {},
                    audio::AudioFilePreparationFailure::unsupportedFormat};
        }
        const auto activeBytes = preparedBytes();
        if (activeBytes > preparationMemoryBudgetBytes || candidateBytes > preparationMemoryBudgetBytes - activeBytes)
            return {nullptr, {}, {PersistenceCode::capacityExceeded, PersistencePhase::prepare}};
        const auto retainedBytes = activeBytes + candidateBytes;
        // Avoid retaining a second encoded copy for long Studio recordings.
        if (auto take = readStudioTake(filePath, preparationMemoryBudgetBytes - retainedBytes, expected))
            return std::move(*take);
        auto encoded = files::nativeProjectFileIO().read(filePath, preparationMemoryBudgetBytes - retainedBytes);
        if (!encoded.result.success()) return {nullptr, {}, std::move(encoded.result)};
        const auto fingerprint = files::fingerprint(encoded.bytes);
        if (expected && *expected != fingerprint)
            return {nullptr, {}, {PersistenceCode::mediaChanged, PersistencePhase::media}};
        juce::WavAudioFormat wavFormat;
        auto inputStream = std::make_unique<juce::MemoryInputStream>(encoded.bytes.data(), encoded.bytes.size(), false);
        std::unique_ptr<juce::AudioFormatReader> reader{
            wavFormat.createReaderFor(inputStream.release(), true)};
        if (reader == nullptr || reader->lengthInSamples <= 0) {
            return {nullptr, "WAV is invalid or is not mono/stereo PCM or float", {},
                    audio::AudioFilePreparationFailure::decodeFailed};
        }
        if (reader->lengthInSamples > std::numeric_limits<int>::max()) {
            return {nullptr, "WAV file is too large to prepare safely", {},
                    audio::AudioFilePreparationFailure::capacityExceeded};
        }

        const auto frameCount = static_cast<std::uint64_t>(reader->lengthInSamples);
        const auto channelCount = static_cast<std::uint64_t>(reader->numChannels);
        const auto validation = audio::validatePreparationShape(
            timeline::SampleRate{reader->sampleRate}, channelCount, frameCount,
            retainedBytes + encoded.bytes.size(), preparationMemoryBudgetBytes);
        if (!validation.isValid()) {
            if (validation.error ==
                audio::PreparationValidationError::memoryBudgetExceeded) {
                return {nullptr,
                        "WAV exceeds the 1 GiB preparation memory budget", {},
                        audio::AudioFilePreparationFailure::capacityExceeded};
            }
            if (validation.error ==
                audio::PreparationValidationError::sizeOverflow) {
                return {nullptr,
                        "WAV decoded size overflows the platform size type", {},
                        audio::AudioFilePreparationFailure::capacityExceeded};
            }
            return {nullptr, "WAV has invalid sample rate, channels, or length", {},
                    audio::AudioFilePreparationFailure::decodeFailed};
        }

        auto prepared = std::make_shared<PreparedAudio>();
        prepared->sourceSampleRate = timeline::SampleRate{reader->sampleRate};
        prepared->samples.setSize(static_cast<int>(channelCount),
                                  static_cast<int>(frameCount), false, true, false);
        std::vector<float*> destinationChannels(static_cast<std::size_t>(channelCount));
        for (std::size_t channel = 0; channel < destinationChannels.size(); ++channel) {
            destinationChannels[channel] =
                prepared->samples.getWritePointer(static_cast<int>(channel));
        }
        if (!reader->read(destinationChannels.data(), static_cast<int>(channelCount),
                          0, static_cast<int>(frameCount))) {
            return {nullptr, "WAV samples could not be decoded", {},
                    audio::AudioFilePreparationFailure::decodeFailed};
        }
        for (const auto* samples : destinationChannels) {
            if (!audio::containsOnlyFiniteSamples(
                    {samples, static_cast<std::size_t>(frameCount)})) {
                return {nullptr, "WAV contains non-finite float samples", {},
                        audio::AudioFilePreparationFailure::decodeFailed};
            }
        }
        const audio::AudioFileMetadata metadata{
            prepared->sourceSampleRate, static_cast<std::uint32_t>(channelCount),
            {frameCount}, {static_cast<double>(frameCount) / reader->sampleRate}};

        waveform::PcmView waveformView;
        waveformView.channelCount = static_cast<std::uint32_t>(channelCount);
        waveformView.frameCount = {frameCount};
        waveformView.sampleRate = prepared->sourceSampleRate;
        for (std::uint32_t channel = 0; channel < waveformView.channelCount; ++channel)
            waveformView.channels[channel] = prepared->samples.getReadPointer(
                static_cast<int>(channel));
        auto waveformPreparation = waveform::prepareWaveform(waveformView);

        // Verify once more by streaming. PCM and fingerprint came from the same
        // immutable byte snapshot; replacing/changing the media during decode fails.
        auto verification = files::verifyFingerprint(filePath, fingerprint, &encoded.identity);
        if (!verification.success()) return {nullptr, {}, std::move(verification)};
        auto result = std::make_unique<PreparedJuceAudioFile>(metadata, std::move(prepared));
        result->media = {std::filesystem::absolute(filePath).lexically_normal(), {}, fingerprint};
        result->waveform = std::move(waveformPreparation.prepared);
        result->waveformDiagnostic = std::move(waveformPreparation.diagnostic);
        return {std::move(result), {}};
    } catch (const std::bad_alloc&) {
        return {nullptr, "Not enough memory to prepare WAV", {},
                audio::AudioFilePreparationFailure::capacityExceeded};
    } catch (const std::exception&) {
        return {nullptr, "Unexpected error while preparing WAV", {},
                audio::AudioFilePreparationFailure::preparationFailed};
    } catch (...) {
        return {nullptr, "Unknown error while preparing WAV", {},
                audio::AudioFilePreparationFailure::preparationFailed};
    }
}

bool JuceAudioDeviceAdapter::tryUpdateTrackMix(
    tracks::TrackId track, mixer::PreparedTrackMixState mix,
    audio::PreparedAudibilityState audibility) noexcept {
    if (preparedProject_ == nullptr || !track.isValid() || !mix.isValid()) {
        return false;
    }
    const auto planTrack = std::find_if(
        preparedProject_->specification.tracks.begin(),
        preparedProject_->specification.tracks.end(),
        [track](const auto& candidate) { return candidate.id == track; });
    if (planTrack == preparedProject_->specification.tracks.end() ||
        !realtimeEngine_.tryUpdateTrackMix(track, mix, audibility)) {
        return false;
    }
    planTrack->mix = mix;
    return true;
}

bool JuceAudioDeviceAdapter::tryUpdateBusMix(
    routing::BusId bus, mixer::PreparedBusMixState mix,
    audio::PreparedAudibilityState audibility) noexcept {
    if (preparedProject_ == nullptr || !bus.isValid() || !mix.isValid()) {
        return false;
    }
    const auto found = std::find_if(
        preparedProject_->specification.buses.begin(),
        preparedProject_->specification.buses.end(),
        [bus](const auto& candidate) { return candidate.id == bus; });
    if (found == preparedProject_->specification.buses.end() ||
        !realtimeEngine_.tryUpdateBusMix(bus, mix, audibility)) {
        return false;
    }
    found->mix = mix;
    return true;
}

bool JuceAudioDeviceAdapter::tryUpdateSendMix(
    routing::SendId send, mixer::PreparedSendMixState mix) noexcept {
    if (preparedProject_ == nullptr || !send.isValid() || !mix.isValid()) {
        return false;
    }
    const auto found = std::find_if(
        preparedProject_->specification.sends.begin(),
        preparedProject_->specification.sends.end(),
        [send](const auto& candidate) { return candidate.id == send; });
    if (found == preparedProject_->specification.sends.end() ||
        !realtimeEngine_.tryUpdateSendMix(send, mix)) {
        return false;
    }
    found->mix = mix;
    return true;
}

bool JuceAudioDeviceAdapter::tryUpdateMasterMix(
    mixer::PreparedMasterMixState mix) noexcept {
    if (!mix.isValid() || !realtimeEngine_.tryUpdateMasterMix(mix)) {
        return false;
    }
    masterMix_ = mix;
    if (preparedProject_ != nullptr) {
        preparedProject_->specification.masterMix = mix;
    }
    return true;
}

namespace {

processors::ProcessorState* findProcessorState(
    audio::ProcessingPlanSpecification& specification,
    processors::ProcessorInstanceId processor) noexcept {
    const auto findIn = [processor](processors::InsertChain& chain)
        -> processors::ProcessorState* {
        const auto found = std::find_if(
            chain.processors.begin(), chain.processors.end(),
            [processor](const auto& candidate) {
                return candidate.id == processor;
            });
        return found == chain.processors.end() ? nullptr : &*found;
    };
    for (auto& track : specification.tracks) {
        if (auto* found = findIn(track.inserts)) {
            return found;
        }
    }
    for (auto& bus : specification.buses) {
        if (auto* found = findIn(bus.inserts)) {
            return found;
        }
    }
    return findIn(specification.masterInserts);
}

} // namespace

bool JuceAudioDeviceAdapter::tryUpdateProcessorBypass(
    processors::ProcessorInstanceId processor, bool bypassed) noexcept {
    if (preparedProject_ == nullptr) {
        return false;
    }
    auto* state = findProcessorState(preparedProject_->specification,
                                     processor);
    if (state == nullptr ||
        !realtimeEngine_.tryUpdateProcessorBypass(processor, bypassed)) {
        return false;
    }
    state->bypassed = bypassed;
    return true;
}

bool JuceAudioDeviceAdapter::tryUpdateProcessorParameter(
    processors::ProcessorInstanceId processor,
    processors::ParameterId parameter, float desiredValue,
    float preparedValue) noexcept {
    if (preparedProject_ == nullptr || !std::isfinite(desiredValue) ||
        !std::isfinite(preparedValue)) {
        return false;
    }
    auto* state = findProcessorState(preparedProject_->specification,
                                     processor);
    if (state == nullptr) {
        return false;
    }
    const auto found = std::find_if(
        state->parameters.begin(), state->parameters.end(),
        [parameter](const auto& candidate) {
            return candidate.id == parameter;
        });
    if (found == state->parameters.end() ||
        !realtimeEngine_.tryUpdateProcessorParameter(
            processor, parameter, preparedValue)) {
        return false;
    }
    found->value = desiredValue;
    return true;
}

audio::StructuralPlanPreparationResult
JuceAudioDeviceAdapter::prepareProcessingPlan(
    const audio::ProcessingPlanSpecification& specification) {
    try {
        auto candidate = std::make_unique<PreparedProject>();
        if (preparedProject_ != nullptr) {
            candidate->resources = preparedProject_->resources;
        }
        std::string error;
        if (!prepareProjectPlan(*candidate, specification, error)) {
            return {nullptr, std::move(error)};
        }
        return {std::make_unique<PreparedJuceProcessingPlan>(
                    std::move(candidate)), {}};
    } catch (const std::bad_alloc&) {
        return {nullptr, "Not enough memory to prepare routing"};
    } catch (...) {
        return {nullptr, "Unexpected error while preparing routing"};
    }
}

bool JuceAudioDeviceAdapter::captureOfflineRenderSnapshot(
    OfflineRenderSnapshot& snapshot, std::string& errorMessage) const {
    try {
        if (preparedProject_ != nullptr) {
            snapshot.specification = preparedProject_->specification;
            if (!::vitadaw::midi::captureForExport(snapshot.specification, errorMessage)) return false;
            // Freeze each editor's native chunk and normalized values into the
            // control-side copy. The export job must not read live SDK state.
            const auto freeze = [&errorMessage](processors::InsertChain& chain) {
                for (auto& processor : chain.processors) {
                    if (processor.type.identifier == processors::externalEffectType &&
                        !processors::captureExternalEffectState(processor)) {
                        errorMessage = "Could not capture external insert #" +
                            std::to_string(processor.id.value) + " for export";
                        return false;
                    }
                }
                return true;
            };
            for (auto& track : snapshot.specification.tracks)
                if (!freeze(track.inserts)) return false;
            for (auto& bus : snapshot.specification.buses)
                if (!freeze(bus.inserts)) return false;
            if (!freeze(snapshot.specification.masterInserts)) return false;
            snapshot.resources = preparedProject_->resources;
        } else {
            snapshot.specification.projectSampleRate = projectSampleRate_;
            snapshot.specification.masterMix = masterMix_;
        }

        snapshot.sources.reserve(snapshot.specification.sources.size());
        for (const auto& sourceSpecification : snapshot.specification.sources) {
            const auto found = std::find_if(snapshot.resources.begin(),
                snapshot.resources.end(),
                [id = sourceSpecification.id](const auto& resource) {
                    return resource.id == id;
                });
            if (found == snapshot.resources.end() || found->audio == nullptr) {
                errorMessage = "Project source has no prepared PCM resource";
                return false;
            }
            audio::PreparedSourceView view;
            view.id = sourceSpecification.id;
            view.channelCount = static_cast<std::uint32_t>(
                found->audio->samples.getNumChannels());
            view.frameCount = {static_cast<std::uint64_t>(
                found->audio->samples.getNumSamples())};
            view.sampleRate = found->audio->sourceSampleRate;
            view.layout = sourceSpecification.layout;
            for (std::size_t channel = 0; channel < view.channelCount;
                 ++channel) {
                view.channels[channel] = found->audio->samples.getReadPointer(
                    static_cast<int>(channel));
            }
            snapshot.sources.push_back(view);
        }
        return true;
    } catch (const std::bad_alloc&) {
        errorMessage = "Not enough memory to snapshot the project for offline rendering";
    } catch (...) {
        errorMessage = "Project snapshot could not be prepared for offline rendering";
    }
    return false;
}

audio::OfflineRenderResult JuceAudioDeviceAdapter::renderOffline(
    const audio::OfflineRenderRequest& request,
    audio::OfflineRenderCallbacks callbacks) {
    OfflineRenderSnapshot snapshot;
    std::string error;
    if (!captureOfflineRenderSnapshot(snapshot, error)) {
        return {audio::OfflineRenderStatus::preparationFailed, {}, {},
                std::move(error)};
    }
    return audio::renderOffline(std::move(snapshot.specification), snapshot.sources,
                                request, callbacks);
}

audio::ExportSnapshot JuceAudioDeviceAdapter::captureExport(std::string& error) const {
    // All reads of adapter state occur on the application thread. The closure
    // owns the frozen specification and shared immutable PCM, never "this".
    OfflineRenderSnapshot snapshot;
    if (!captureOfflineRenderSnapshot(snapshot, error)) return {};
    return [snapshot = std::move(snapshot), faults = wavExportFaults_](
        const audio::WavExportRequest& request, audio::OfflineRenderCallbacks callbacks) {
        return exportSnapshot(snapshot, faults, request, callbacks);
    };
}

audio::WavExportResult JuceAudioDeviceAdapter::exportWav(
    const audio::WavExportRequest& request,
    audio::OfflineRenderCallbacks callbacks) {
    std::string error;
    auto job = captureExport(error);
    if (!job) return {audio::WavExportStatus::preparationFailed, {}, {}, {}, std::move(error), {}};
    return job(request, callbacks);
}

audio::WavExportResult JuceAudioDeviceAdapter::exportSnapshot(
    const OfflineRenderSnapshot& snapshot, const WavExportFaultInjection& faults,
    const audio::WavExportRequest& request, audio::OfflineRenderCallbacks callbacks) {
    audio::WavExportResult result;
    const auto format = files::PcmExportFormat::from(request.encoding);
    const auto extension = request.destination.extension();
    if (!format || (format->aiff ? extension != ".aif" && extension != ".aiff"
                                  : extension != ".wav") ||
        (request.dither && format->bytesPerSample == 4)) {
        result.errorMessage = "Export format, file extension or dither setting is invalid";
        return result;
    }

    auto specification = snapshot.specification;
    if (request.stem) {
        bool found{};
        for (auto& track : specification.tracks) {
            if (track.id == *request.stem) found = true;
            else track.mix.muted = true;
        }
        if (!found) {
            result.errorMessage = "Export track no longer exists";
            return result;
        }
        // Pre-fader taps precede mute. Isolate them explicitly as well.
        for (auto& send : specification.sends) {
            const auto* source = std::get_if<tracks::TrackId>(&send.source);
            if (source && *source != *request.stem) send.mix.muted = true;
        }
    }

    const auto totalFrames = audio::offlineRenderOutputFrameCount(
        request.render, snapshot.specification.projectSampleRate);
    if (!totalFrames) {
        result.errorMessage = "Invalid audio export range or configuration";
        return result;
    }
    const auto rate = request.render.sampleRate.hertz();
    if (!std::isfinite(rate) || rate < 1.0 || std::floor(rate) != rate ||
        rate > static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
        result.errorMessage = "Audio export requires an integral representable sample rate";
        return result;
    }
    const auto channelCount = request.render.outputChannelCount;
    const auto bytesPerFrame = channelCount * format->bytesPerSample;
    const auto totalFrameCount = static_cast<std::uint64_t>(*totalFrames);
    if (!format->fits(totalFrameCount, channelCount, static_cast<std::uint32_t>(rate))) {
        result.errorMessage = "Export exceeds the container size or byte rate limit";
        return result;
    }
    if (request.render.processingBlockSize > audio::defaultProcessingMemoryBudgetBytes / bytesPerFrame) {
        result.errorMessage = "Audio export block size exceeds the processing budget";
        return result;
    }

    std::error_code filesystemError;
    const auto directory = request.destination.parent_path();
    if (directory.empty() || !std::filesystem::is_directory(directory, filesystemError) ||
        filesystemError) {
        result.errorMessage = "Audio export destination directory is unavailable";
        return result;
    }
    if (std::filesystem::exists(request.destination, filesystemError)) {
        result.status = audio::WavExportStatus::destinationExists;
        result.errorMessage = "Audio export destination already exists and will not be replaced";
        return result;
    }
    if (filesystemError) {
        result.status = audio::WavExportStatus::temporaryCreationFailed;
        result.errorMessage = "Audio export destination could not be inspected";
        return result;
    }

    std::filesystem::path temporary;
    std::optional<ExclusiveTemporaryFile> exclusive;
    static std::atomic<std::uint64_t> nextNonce{1};
    for (;;) {
        const auto nonce = nextNonce.fetch_add(1, std::memory_order_relaxed);
        if (nonce == 0) {
            result.status = audio::WavExportStatus::temporaryCreationFailed;
            result.errorMessage = "Audio export temporary counter exhausted";
            return result;
        }
        temporary = directory / ("." + request.destination.filename().string() +
            ".export." + std::to_string(nonce) + ".part" + extension.string());
        exclusive = createExclusiveTemporaryFile(temporary, filesystemError);
        if (exclusive) break;
        if (filesystemError == std::errc::file_exists) {
            filesystemError.clear();
            continue;
        }
        result.status = audio::WavExportStatus::temporaryCreationFailed;
        result.errorMessage = "Audio export temporary could not be created";
        return result;
    }
    result.retainedTemporaryFile = temporary;
    const auto retainFailure = [&result](audio::WavExportStatus status,
                                         std::string message) {
        result.status = status;
        result.errorMessage = std::move(message) +
            (!result.publishedFile.empty()
                 ? "; published final retained after incomplete export"
                 : "") +
            "; export temporary retained as an ownership-safe orphan";
        return result;
    };

    files::RecordingIoFaultInjection fileFaults;
    fileFaults.failSync = faults.failFileSync;
    fileFaults.failClose = faults.failFileClose;
    std::unique_ptr<PcmStreamWriter> writer;
    try {
        writer = std::make_unique<PcmStreamWriter>(
            std::move(*exclusive), *format, request, static_cast<std::uint32_t>(rate), channelCount,
            static_cast<std::uint32_t>(totalFrameCount * bytesPerFrame),
            request.render.processingBlockSize, &fileFaults,
            faults.failInitialisation, faults.failWrite,
            faults.failFinalization);
    } catch (const std::bad_alloc&) {
        return retainFailure(audio::WavExportStatus::wavInitialisationFailed,
                             "Not enough memory to initialise audio export");
    } catch (...) {
        return retainFailure(audio::WavExportStatus::wavInitialisationFailed,
                             "Audio export writer could not be initialised");
    }
    if (!writer->ready()) {
        return retainFailure(audio::WavExportStatus::wavInitialisationFailed,
                             writer->error() == nullptr
                                 ? "Audio export writer could not be initialised"
                                 : writer->error());
    }

    struct ExportProgressBridge {
        audio::OfflineRenderCallbacks callbacks;

        static bool cancelled(void* context) noexcept {
            const auto& bridge = *static_cast<const ExportProgressBridge*>(context);
            return bridge.callbacks.cancellationRequested != nullptr &&
                   bridge.callbacks.cancellationRequested(bridge.callbacks.context);
        }

        static void reportRenderProgress(void* context,
                                         timeline::DeviceFrameCount completed,
                                         timeline::DeviceFrameCount total) noexcept {
            const auto& bridge = *static_cast<const ExportProgressBridge*>(context);
            if (bridge.callbacks.progress == nullptr) return;
            // Reserve the single terminal frame-count value for confirmed
            // finalization and publication. This remains monotonic and avoids
            // reporting 100% for a file which can still fail to commit.
            const auto visible = completed.value == total.value
                                     ? timeline::DeviceFrameCount{total.value - 1U}
                                     : completed;
            bridge.callbacks.progress(bridge.callbacks.context, visible, total);
        }
    } bridge{callbacks};

    const auto streamed = audio::renderOfflineBlocks(
        std::move(specification), snapshot.sources, request.render,
        {writer.get(), [](void* context, audio::ConstAudioBlockView block) noexcept {
             return static_cast<PcmStreamWriter*>(context)->write(block);
         }}, {&bridge, &ExportProgressBridge::cancelled,
              &ExportProgressBridge::reportRenderProgress});
    result.renderedFrames = streamed.renderedFrames;
    if (streamed.status == audio::OfflineRenderStatus::cancelled) {
        return retainFailure(audio::WavExportStatus::cancelled, "Audio export cancelled");
    }
    if (!streamed.success()) {
        if (streamed.status == audio::OfflineRenderStatus::consumerFailed) {
            return retainFailure(audio::WavExportStatus::wavWriteFailed,
                writer->error() == nullptr ? "Audio export write failed" : writer->error());
        }
        const auto status = streamed.status == audio::OfflineRenderStatus::invalidRequest
                                ? audio::WavExportStatus::invalidRequest
                                : audio::WavExportStatus::preparationFailed;
        return retainFailure(status, streamed.errorMessage.empty()
            ? "Audio export render failed" : streamed.errorMessage);
    }
    // This is the last cancellable boundary. Once finalization/publication has
    // started, cancellation cannot interrupt an ownership-critical operation.
    if (bridge.cancelled(&bridge)) {
        return retainFailure(audio::WavExportStatus::cancelled, "Audio export cancelled");
    }
    if (!writer->finalize()) {
        return retainFailure(audio::WavExportStatus::wavFinalizationFailed,
            writer->error() == nullptr ? "Audio export finalization failed" : writer->error());
    }
    if (!pathHasIdentity(temporary, exclusive->identity)) {
        return retainFailure(audio::WavExportStatus::publicationFailed,
                             "Audio export temporary was replaced before publication");
    }
    const char* storageError{};
    if (faults.failPublication ||
        !files::publishRecordingNoReplace(temporary, request.destination, nullptr, storageError)) {
        return retainFailure(audio::WavExportStatus::publicationFailed,
                             faults.failPublication
                                 ? "Injected audio export publication failure"
                                 : "Audio export final file could not be published");
    }
    result.publishedFile = request.destination;
    if (!pathHasIdentity(request.destination, exclusive->identity)) {
        return retainFailure(audio::WavExportStatus::publicationFailed,
                             "Audio export publication identity could not be verified");
    }
    if (faults.failDirectorySync ||
        !files::syncRecordingDirectory(directory, nullptr, storageError)) {
        return retainFailure(audio::WavExportStatus::publicationFailed,
                             faults.failDirectorySync
                                 ? "Injected audio export directory fsync failure"
                                 : "Audio export directory fsync failed");
    }
    result.clippedSamples = writer->clippedSamples();
    result.status = audio::WavExportStatus::success;
    result.warningMessage =
        "Audio export published; temporary retained as an ownership-safe orphan";
    if (callbacks.progress != nullptr) {
        callbacks.progress(callbacks.context, streamed.totalFrames, streamed.totalFrames);
    }
    return result;
}

audio::StructuralPlanPreparationResult
JuceAudioDeviceAdapter::prepareProcessingPlanWithAudio(
    const audio::ProcessingPlanSpecification& specification,
    media::SourceId source,
    audio::PreparedAudioFilePtr preparedAudio) {
    std::vector<audio::PreparedSourceAudio> resources;
    resources.push_back({source, std::move(preparedAudio)});
    return prepareProcessingPlanWithSources(specification, std::move(resources));
}

audio::StructuralPlanPreparationResult JuceAudioDeviceAdapter::prepareProcessingPlanWithSources(
    const audio::ProcessingPlanSpecification& specification,
    std::vector<audio::PreparedSourceAudio> sources) {
    try {
        auto candidate = std::make_unique<PreparedProject>();
        if (preparedProject_) candidate->resources = preparedProject_->resources;
        for (auto& source : sources) {
            auto* decoded = dynamic_cast<PreparedJuceAudioFile*>(source.audio.get());
            if (!decoded || !decoded->audio || !source.id.isValid())
                return {nullptr, "Invalid prepared audio source"};
            if (std::any_of(candidate->resources.begin(), candidate->resources.end(),
                            [&](const auto& resource) { return resource.id == source.id; }))
                return {nullptr, "SourceId is already prepared"};
            candidate->resources.push_back({source.id, std::move(decoded->audio)});
        }
        std::string error;
        if (!prepareProjectPlan(*candidate, specification, error)) {
            return {nullptr, std::move(error)};
        }
        return {std::make_unique<PreparedJuceProcessingPlan>(
                    std::move(candidate)), {}};
    } catch (const std::bad_alloc&) {
        return {nullptr, "Not enough memory to prepare imported source"};
    } catch (...) {
        return {nullptr, "Unexpected error while preparing imported source"};
    }
}

audio::StructuralPlanPreparationResult JuceAudioDeviceAdapter::prepareProjectReplacement(
    const audio::ProcessingPlanSpecification& specification,
    std::vector<audio::PreparedSourceAudio> resources) {
    try {
        auto candidate = std::make_unique<PreparedProject>();
        candidate->resources.reserve(resources.size());
        if (resources.size() != specification.sources.size()) return {nullptr, "Source count mismatch"};
        for (auto& resource : resources) {
            auto* decoded = dynamic_cast<PreparedJuceAudioFile*>(resource.audio.get());
            if (!decoded || !decoded->audio || !resource.id.isValid() ||
                std::any_of(candidate->resources.begin(), candidate->resources.end(),
                    [&](const auto& r) { return r.id == resource.id; }))
                return {nullptr, "Invalid replacement source"};
            candidate->resources.push_back({resource.id, std::move(decoded->audio)});
        }
        std::string error;
        if (!prepareProjectPlan(*candidate, specification, error)) return {nullptr, std::move(error)};
        return {std::make_unique<PreparedJuceProcessingPlan>(std::move(candidate)), {}};
    } catch (...) { return {nullptr, "Cannot prepare isolated project resources"}; }
}

bool JuceAudioDeviceAdapter::commitPreparedProcessingPlan(
    audio::PreparedProcessingPlanChangePtr prepared,
    audio::AudioFileCommitAction modelCommit) noexcept {
    auto* candidate = dynamic_cast<PreparedJuceProcessingPlan*>(prepared.get());
    if (candidate == nullptr || candidate->preparedProject == nullptr ||
        !modelCommit.isValid()) {
        return false;
    }
    return commitPreparedProject(candidate->preparedProject, modelCommit);
}

bool JuceAudioDeviceAdapter::commitPreparedProcessingPlanPreservingTransport(
    audio::PreparedProcessingPlanChangePtr prepared,
    audio::AudioFileCommitAction modelCommit) noexcept {
    auto* candidate = dynamic_cast<PreparedJuceProcessingPlan*>(prepared.get());
    if (candidate == nullptr || candidate->preparedProject == nullptr ||
        !modelCommit.isValid()) {
        return false;
    }
    return commitPreparedProject(candidate->preparedProject, modelCommit, true);
}

audio::TemporalContextPreparationResult
JuceAudioDeviceAdapter::prepareTemporalContext(
    const musical::MusicalTimeMap& map,
    std::optional<musical::MusicalLoopRange> loop,
    timeline::SampleRate projectRate, std::uint64_t revision) {
    return audio::prepareTemporalContext(
        map, loop, projectRate,
        deviceSampleRate_.isValid() ? deviceSampleRate_ : projectRate,
        revision);
}

bool JuceAudioDeviceAdapter::commitPreparedTemporalContext(
    std::unique_ptr<audio::PreparedTemporalContext> candidate,
    audio::AudioFileCommitAction modelCommit) noexcept {
    if (!candidate || !modelCommit.isValid()) return false;
    // A new application has a valid prepared musical context before its first
    // audio plan exists. Establish the empty portable engine at the project's
    // logical rate so this context is already certified if audio-device
    // initialisation happens before the first import.
    if (preparedProject_ == nullptr && !projectSampleRate_.isValid()) {
        realtimeEngine_.configure({candidate->projectSampleRate, {}, {}, {}, false});
        if (!realtimeEngine_.configureTemporalContext(candidate.get())) return false;
        projectSampleRate_ = candidate->projectSampleRate;
        preparedTemporalContext_.swap(candidate);
        modelCommit.execute();
        return true;
    }
    const auto callbackWasRegistered = callbackRegistered_;
    detachAudioCallback(true);
    const auto checkpoint = realtimeEngine_.temporalCheckpoint();
    if (!realtimeEngine_.canConfigureTemporalContext(candidate.get())) {
        if (callbackWasRegistered) {
            try { attachAudioCallback(true); }
            catch (...) { realtimeEngine_.deviceErrorPreservingTransport(); }
        }
        return false;
    }
    preparedTemporalContext_.swap(candidate);
    if (!realtimeEngine_.configureTemporalContext(preparedTemporalContext_.get()) ||
        !realtimeEngine_.restoreTemporalCheckpoint(checkpoint)) {
        preparedTemporalContext_.swap(candidate);
        static_cast<void>(realtimeEngine_.configureTemporalContext(
            preparedTemporalContext_.get()));
        static_cast<void>(realtimeEngine_.restoreTemporalCheckpoint(checkpoint));
        if (callbackWasRegistered) {
            try { attachAudioCallback(true); }
            catch (...) {
                realtimeEngine_.deviceError();
                pendingLifecycleEvent_.store(PendingLifecycleEvent::error,
                                             std::memory_order_release);
            }
        }
        return false;
    }
    modelCommit.execute();
    if (callbackWasRegistered) {
        try { attachAudioCallback(true); }
        catch (...) {
            realtimeEngine_.deviceError();
            pendingLifecycleEvent_.store(PendingLifecycleEvent::error,
                                         std::memory_order_release);
        }
    }
    return true;
}

bool JuceAudioDeviceAdapter::commitPreparedProjectAndTemporalContext(
    audio::PreparedProcessingPlanChangePtr project,
    std::unique_ptr<audio::PreparedTemporalContext> temporal,
    audio::AudioFileCommitAction modelCommit) noexcept {
    auto* projectCandidate = dynamic_cast<PreparedJuceProcessingPlan*>(project.get());
    if (!projectCandidate || !projectCandidate->preparedProject || !temporal ||
        !modelCommit.isValid() ||
        temporal->projectSampleRate != projectCandidate->preparedProject->processing->plan.projectSampleRate ||
        temporal->deviceSampleRate != projectCandidate->preparedProject->processing->plan.stereoProcessingFormat.sampleRate ||
        !audio::processingPlanSupportsClock(
            projectCandidate->preparedProject->processing->plan,
            temporal->exactClock)) return false;
    const auto callbackWasRegistered = callbackRegistered_;
    detachAudioCallback();
    preparedProject_.swap(projectCandidate->preparedProject);
    preparedTemporalContext_.swap(temporal);
    projectSampleRate_ = preparedProject_->specification.projectSampleRate;
    masterMix_ = preparedProject_->specification.masterMix;
    configureRealtimeEngine();
    realtimeEngine_.resetTemporalSessionState();
    listening_.invalidate();
    modelCommit.execute();
    if (callbackWasRegistered) {
        try { attachAudioCallback(); }
        catch (...) {
            realtimeEngine_.deviceError();
            pendingLifecycleEvent_.store(PendingLifecycleEvent::error,
                                         std::memory_order_release);
        }
    }
    return true;
}

audio::AudioControlRequestResult JuceAudioDeviceAdapter::tryRequestPlay() noexcept {
    return realtimeEngine_.tryRequestPlay();
}
audio::AudioControlRequestResult JuceAudioDeviceAdapter::tryRequestPause() noexcept {
    return realtimeEngine_.tryRequestPause();
}
audio::AudioControlRequestResult JuceAudioDeviceAdapter::tryRequestStop() noexcept {
    return realtimeEngine_.tryRequestStop();
}
audio::AudioControlRequestResult JuceAudioDeviceAdapter::tryRequestSeek(
    timeline::ProjectFramePosition position) noexcept {
    return realtimeEngine_.tryRequestSeek(position);
}
audio::AudioControlRequestResult JuceAudioDeviceAdapter::trySetLoopEnabled(bool enabled) noexcept {
    return realtimeEngine_.trySetLoopEnabled(enabled);
}
audio::AudioControlRequestResult JuceAudioDeviceAdapter::trySetMetronomeEnabled(bool enabled) noexcept {
    return realtimeEngine_.trySetMetronomeEnabled(enabled);
}
audio::AudioControlRequestResult JuceAudioDeviceAdapter::trySetMetronomeLevel(
    audio::MetronomeLevelDb level) noexcept {
    return realtimeEngine_.trySetMetronomeLevel(level);
}
audio::AudioControlRequestResult
JuceAudioDeviceAdapter::trySetInputMonitoringEnabled(bool enabled) noexcept {
    const auto request = realtimeEngine_.trySetInputMonitoringEnabled(enabled);
    if (!request.accepted) return request;
    if (enabled) {
        // prepareInputMonitoring has made the physical setup transactional;
        // acceptance of this bounded RT request commits that setup.
        monitoringInputDemand_ = true;
        pendingMonitoringPreflight_.reset();
        monitoringDiagnostic_.clear();
    } else {
        // Disable is intentionally only an RT-route transition.  Do not touch
        // AudioDeviceManager here: a Recording may still own the same input.
        monitoringInputDemand_ = false;
        monitoringInputChannels_ = 0;
    }
    return request;
}

int JuceAudioDeviceAdapter::activeFoundationInputChannels(
    juce::AudioIODevice& device) noexcept {
    const auto available = device.getInputChannelNames().size();
    const auto& active = device.getActiveInputChannels();
    int count{};
    for (; count < 2 && count < available; ++count) {
        if (!active[count]) break;
    }
    return count;
}

bool JuceAudioDeviceAdapter::restoreMonitoringPreflight(
    MonitoringPreflightRollback& rollback, std::string& errorMessage) noexcept {
    try {
        detachAudioCallback(true);
        const auto setupError = deviceManager_.setAudioDeviceSetup(rollback.setup, false);
        auto* device = deviceManager_.getCurrentAudioDevice();
        deviceSampleRate_ = timeline::SampleRate{
            device != nullptr ? device->getCurrentSampleRate() : 0.0};
        if (setupError.isNotEmpty() || !deviceSampleRate_.isValid() ||
            !reprepareForCurrentDevice(errorMessage) ||
            !realtimeEngine_.restoreTemporalCheckpoint(rollback.checkpoint)) {
            if (errorMessage.empty()) {
                errorMessage = setupError.isNotEmpty()
                    ? setupError.toStdString()
                    : "Previous audio configuration could not be restored";
            }
            return false;
        }
        if (rollback.callbackWasRegistered) attachAudioCallback(true);
        refreshState();
        return true;
    } catch (const std::exception& error) {
        errorMessage = error.what();
    } catch (...) {
        errorMessage = "Previous audio configuration could not be restored";
    }
    return false;
}

audio::InputMonitoringPreparationResult
JuceAudioDeviceAdapter::prepareInputMonitoring() {
    listening_.invalidate();
    if (!explicitInputDeviceName_.empty()) {
        auto* type = deviceManager_.getCurrentDeviceTypeObject();
        const auto selected = deviceManager_.getAudioDeviceSetup().inputDeviceName.toStdString();
        if (type == nullptr || !type->getDeviceNames(true).contains(explicitInputDeviceName_) ||
            selected != explicitInputDeviceName_) {
            monitoringDiagnostic_ = "The explicitly selected monitoring input is unavailable; apply Audio Settings again";
            return {false, monitoringDiagnostic_};
        }
    }
    // Repeated Enable requests never touch an already-certified input route.
    if (monitoringInputDemand_) {
        realtimeEngine_.notifyInputMonitoringHardwarePrepared();
        return {true, {}};
    }
    auto* device = deviceManager_.getCurrentAudioDevice();
    if (device == nullptr || realtimeEngine_.deviceState() !=
                                 audio::DeviceProcessingState::operational) {
        monitoringDiagnostic_ = "No operational audio device is available for input monitoring";
        return {false, monitoringDiagnostic_};
    }
    if (const auto active = activeFoundationInputChannels(*device); active > 0) {
        monitoringInputChannels_ = active;
        monitoringDiagnostic_.clear();
        realtimeEngine_.notifyInputMonitoringHardwarePrepared();
        return {true, {}};
    }

    auto* deviceType = deviceManager_.getCurrentDeviceTypeObject();
    if (deviceType == nullptr) {
        monitoringDiagnostic_ = "No audio input device type is available for input monitoring";
        return {false, monitoringDiagnostic_};
    }
    const auto previousSetup = deviceManager_.getAudioDeviceSetup();
    MonitoringPreflightRollback rollback{previousSetup,
                                          realtimeEngine_.temporalCheckpoint(),
                                          callbackRegistered_};
    const auto names = deviceType->getDeviceNames(true);
    const auto defaultIndex = deviceType->getDefaultDeviceIndex(true);
    const auto configure = [&](int requestedChannels, std::string& error) -> bool {
        const auto candidate = detail::makeRecordingInputSetup(
            previousSetup, names, defaultIndex, requestedChannels);
        if (!candidate.success()) {
            error = candidate.errorMessage;
            return false;
        }
        const auto setupError = deviceManager_.setAudioDeviceSetup(candidate.setup, false);
        if (setupError.isNotEmpty()) {
            error = setupError.toStdString();
            return false;
        }
        auto* configured = deviceManager_.getCurrentAudioDevice();
        if (configured == nullptr ||
            activeFoundationInputChannels(*configured) < requestedChannels) {
            error = "The selected audio input device does not provide the requested active input channels";
            return false;
        }
        deviceSampleRate_ = timeline::SampleRate{configured->getCurrentSampleRate()};
        if (!deviceSampleRate_.isValid() || !reprepareForCurrentDevice(error)) {
            if (error.empty()) error = "The input device has an invalid sample rate";
            return false;
        }
        monitoringInputChannels_ = requestedChannels;
        return true;
    };

    try {
        detachAudioCallback(true);
        std::string error;
        // Prefer the first stereo pair; retry a mono route transactionally.
        bool configured = configure(2, error);
        if (!configured) configured = configure(1, error);
        if (!configured) {
            std::string restoreError;
            if (!restoreMonitoringPreflight(rollback, restoreError)) {
                realtimeEngine_.deviceErrorPreservingTransport();
                error += "; rollback failed: " + restoreError;
            }
            monitoringInputChannels_ = 0;
            monitoringDiagnostic_ = "Audio inputs could not be activated for monitoring: " + error;
            return {false, monitoringDiagnostic_};
        }
        if (rollback.callbackWasRegistered) attachAudioCallback(true);
        pendingMonitoringPreflight_ = rollback;
        monitoringDiagnostic_.clear();
        realtimeEngine_.notifyInputMonitoringHardwarePrepared();
        refreshState();
        return {true, {}};
    } catch (const std::exception& error) {
        std::string restoreError;
        if (!restoreMonitoringPreflight(rollback, restoreError)) {
            realtimeEngine_.deviceErrorPreservingTransport();
        }
        monitoringInputChannels_ = 0;
        monitoringDiagnostic_ = std::string{"Audio inputs could not be activated for monitoring: "} + error.what();
        if (!restoreError.empty()) monitoringDiagnostic_ += "; rollback failed: " + restoreError;
        return {false, monitoringDiagnostic_};
    } catch (...) {
        std::string restoreError;
        static_cast<void>(restoreMonitoringPreflight(rollback, restoreError));
        monitoringInputChannels_ = 0;
        monitoringDiagnostic_ = "Audio inputs could not be activated for monitoring";
        return {false, monitoringDiagnostic_};
    }
}

void JuceAudioDeviceAdapter::cancelPreparedInputMonitoring() noexcept {
    if (!pendingMonitoringPreflight_) return;
    std::string error;
    auto rollback = std::move(*pendingMonitoringPreflight_);
    pendingMonitoringPreflight_.reset();
    if (!restoreMonitoringPreflight(rollback, error)) {
        realtimeEngine_.deviceErrorPreservingTransport();
        monitoringDiagnostic_ = "Input monitoring preflight rollback failed: " + error;
    }
    monitoringInputChannels_ = 0;
}

void JuceAudioDeviceAdapter::clearMonitoringDemandForLoss() noexcept {
    monitoringInputDemand_ = false;
    monitoringInputChannels_ = 0;
    pendingMonitoringPreflight_.reset();
}
bool JuceAudioDeviceAdapter::trySetMonitorGain(audio::MonitorGainDb gain) noexcept {
    return realtimeEngine_.trySetMonitorGain(gain);
}

audio::DeviceLatencyReadModel JuceAudioDeviceAdapter::deviceLatencyReadModel() const {
    return deviceLatencyReadModel_;
}

audio::LoopbackLatencyReadModel JuceAudioDeviceAdapter::loopbackLatencyReadModel() const {
    return loopbackLatencyReadModel_;
}

audio::LoopbackLatencyControlResult
JuceAudioDeviceAdapter::startLoopbackLatencyTest(audio::LoopbackLatencyRequest request) {
    listening_.invalidate();
    if (loopbackProbe_.active() || loopbackLatencyReadModel_.busy())
        return {false, "A physical loopback latency test is already running"};
    auto* device = deviceManager_.getCurrentAudioDevice();
    if (device == nullptr || device != certifiedDevice_ ||
        realtimeEngine_.deviceState() != audio::DeviceProcessingState::operational)
        return {false, "No certified operational audio device is available"};
    const auto transport = realtimeEngine_.projectedTransportSnapshot();
    if (transport.playback != transport::PlaybackState::stopped)
        return {false, "Stop Playback before running the loopback latency test"};
    if (realtimeEngine_.recordingSnapshot().busy() || recordingWriter_)
        return {false, "Stop Recording before running the loopback latency test"};
    if (monitoringInputDemand_ || transport.monitoringEnabled)
        return {false, "Disable Input Monitoring before running the loopback latency test"};
    const auto inputNames = discoverAvailableInputChannelNames();
    const auto outputNames = device->getOutputChannelNames();
    if (request.inputChannel >= static_cast<std::uint32_t>(inputNames.size()) ||
        request.outputChannel >= static_cast<std::uint32_t>(outputNames.size()))
        return {false, "The selected physical loopback channel is unavailable"};
    if (nextLoopbackSessionId_ == 0)
        return {false, "Loopback session counter exhausted"};

    LoopbackConfigurationCheckpoint checkpoint{
        {deviceManager_.getAudioDeviceSetup(),
         deviceManager_.getCurrentDeviceTypeObject(), certifiedDeviceSampleRate_,
         certifiedDeviceBufferSize_, device->getActiveInputChannels(),
         device->getActiveOutputChannels()},
        realtimeEngine_.temporalCheckpoint(), callbackRegistered_};
    audio::LoopbackLatencyReadModel initial;
    initial.sessionId = nextLoopbackSessionId_;
    initial.status = audio::LoopbackLatencyStatus::preparing;
    initial.diagnostic = "Preparing physical loopback route";
    const auto callbackWasRegistered = checkpoint.callbackWasRegistered;
    loopbackCheckpoint_.emplace(std::move(checkpoint));
    loopbackLatencyReadModel_ = std::move(initial);
    loopbackDeviceLost_ = false;
    ++nextLoopbackSessionId_;
    detachAudioCallback(true);

    const auto fail = [this](std::string message) {
        detachAudioCallback(true);
        if (loopbackProbe_.active()) loopbackProbe_.cancel();
        loopbackProbe_.reset();
        std::string restoreError;
        if (!restoreLoopbackConfiguration(restoreError) && !restoreError.empty())
            message += "; " + restoreError;
        loopbackLatencyReadModel_.status = audio::LoopbackLatencyStatus::failed;
        loopbackLatencyReadModel_.configurationStillCurrent = false;
        loopbackLatencyReadModel_.diagnostic = message;
        return audio::LoopbackLatencyControlResult{false, std::move(message)};
    };

    auto* deviceType = deviceManager_.getCurrentDeviceTypeObject();
    if (deviceType == nullptr) return fail("No audio device type is available");
    auto setup = loopbackCheckpoint_->device.setup;
    const auto inputDevices = deviceType->getDeviceNames(true);
    const auto outputDevices = deviceType->getDeviceNames(false);
    if (setup.inputDeviceName.isEmpty()) {
        const auto index = deviceType->getDefaultDeviceIndex(true);
        if (index < 0 || index >= inputDevices.size())
            return fail("No physical input device is available for loopback");
        setup.inputDeviceName = inputDevices[index];
    }
    if (setup.outputDeviceName.isEmpty()) {
        const auto index = deviceType->getDefaultDeviceIndex(false);
        if (index < 0 || index >= outputDevices.size())
            return fail("No physical output device is available for loopback");
        setup.outputDeviceName = outputDevices[index];
    }
    setup.inputChannels.clear();
    setup.inputChannels.setBit(static_cast<int>(request.inputChannel));
    setup.useDefaultInputChannels = false;
    setup.outputChannels.clear();
    setup.outputChannels.setBit(static_cast<int>(request.outputChannel));
    setup.useDefaultOutputChannels = false;
    const auto setupError = deviceManager_.setAudioDeviceSetup(setup, false);
    if (setupError.isNotEmpty())
        return fail("Physical loopback route could not be configured: " +
                    setupError.toStdString());
    device = deviceManager_.getCurrentAudioDevice();
    if (device == nullptr ||
        !device->getActiveInputChannels()[static_cast<int>(request.inputChannel)] ||
        !device->getActiveOutputChannels()[static_cast<int>(request.outputChannel)])
        return fail("The selected physical loopback route was not activated");

    deviceSampleRate_ = timeline::SampleRate{device->getCurrentSampleRate()};
    std::string preparationError;
    if (!deviceSampleRate_.isValid() || !reprepareForCurrentDevice(preparationError))
        return fail(preparationError.empty()
                        ? "Physical loopback route could not prepare Core"
                        : std::move(preparationError));
    refreshDeviceLatencyReadModel();

    audio::LoopbackLatencyConfiguration configuration;
    configuration.generation = certifiedDeviceGeneration_;
    configuration.deviceName = device->getName().toStdString();
    const auto effectiveSetup = deviceManager_.getAudioDeviceSetup();
    configuration.inputDeviceName = effectiveSetup.inputDeviceName.toStdString();
    configuration.outputDeviceName = effectiveSetup.outputDeviceName.toStdString();
    configuration.inputChannel = request.inputChannel;
    configuration.outputChannel = request.outputChannel;
    configuration.activeInputChannels.push_back(request.inputChannel);
    configuration.activeOutputChannels.push_back(request.outputChannel);
    configuration.inputCallbackOrdinal = 0;
    configuration.outputCallbackOrdinal = 0;
    configuration.inputChannelName = inputNames[static_cast<int>(request.inputChannel)].toStdString();
    configuration.outputChannelName = outputNames[static_cast<int>(request.outputChannel)].toStdString();
    configuration.sampleRateHz = certifiedDeviceSampleRate_.hertz();
    configuration.bufferSizeFrames = static_cast<std::uint32_t>(certifiedDeviceBufferSize_);
    configuration.reportedInputFrames = deviceLatencyReadModel_.inputLatencyFrames;
    configuration.reportedOutputFrames = deviceLatencyReadModel_.outputLatencyFrames;
    if (configuration.reportedInputFrames && configuration.reportedOutputFrames) {
        configuration.reportedRoundTripFrames =
            static_cast<std::uint64_t>(*configuration.reportedInputFrames) +
            static_cast<std::uint64_t>(*configuration.reportedOutputFrames);
    }
    if (!loopbackProbe_.prepare({configuration.sampleRateHz,
                                 certifiedDeviceBufferSize_,
                                 configuration.inputCallbackOrdinal,
                                 configuration.outputCallbackOrdinal}))
        return fail("Physical loopback buffers could not be prepared");
    loopbackLatencyReadModel_.configuration = std::move(configuration);
    loopbackLatencyReadModel_.status = audio::LoopbackLatencyStatus::running;
    loopbackLatencyReadModel_.configurationStillCurrent = true;
    loopbackLatencyReadModel_.diagnostic = "Connect the selected output to the selected input; measuring";
    try {
        if (callbackWasRegistered) attachAudioCallback(true);
    } catch (...) {
        return fail("Audio callback could not start the physical loopback test");
    }
    refreshState();
    return {true, {}};
}

bool JuceAudioDeviceAdapter::cancelLoopbackLatencyTest() noexcept {
    if (!loopbackProbe_.active()) return false;
    loopbackProbe_.cancel();
    return true;
}

void JuceAudioDeviceAdapter::serviceLoopbackLatencyTest() noexcept {
    if (!loopbackLatencyReadModel_.busy() || loopbackProbe_.active()) return;
    const auto terminal = loopbackProbe_.status();
    detachAudioCallback(true);
    audio::LoopbackLatencyReadModel result = std::move(loopbackLatencyReadModel_);
    try {
        if (terminal == audio::RealtimeLoopbackProbeStatus::captured) {
            result.status = audio::LoopbackLatencyStatus::analysing;
            result = audio::analyseLoopbackLatency(
                loopbackProbe_.capturedSamples(), loopbackProbe_.stimulus(),
                loopbackProbe_.emittedFrames(), loopbackProbe_.searchWindowFrames(),
                loopbackProbe_.preRollFrames(), std::move(result));
        } else if (terminal == audio::RealtimeLoopbackProbeStatus::cancelled) {
            result.status = audio::LoopbackLatencyStatus::cancelled;
            result.diagnostic = "Physical loopback latency test cancelled";
        } else if (terminal == audio::RealtimeLoopbackProbeStatus::configurationChanged) {
            result.status = audio::LoopbackLatencyStatus::invalidated;
            result.diagnostic = "Audio device configuration changed during the loopback test";
        } else if (terminal == audio::RealtimeLoopbackProbeStatus::inputClipped) {
            result.status = audio::LoopbackLatencyStatus::failed;
            result.diagnostic = "Physical loopback input clipped";
            for (auto& trial : result.trials) {
                trial.quality = audio::LoopbackTrialQuality::clipped;
                trial.peak = loopbackProbe_.terminalPeak();
                trial.clipped = true;
            }
        } else {
            result.status = audio::LoopbackLatencyStatus::failed;
            result.diagnostic = terminal == audio::RealtimeLoopbackProbeStatus::capacityExceeded
                ? "Loopback callback exceeded its prepared capacity"
                : "Audio device failed during the loopback test";
        }
    } catch (...) {
        result.status = audio::LoopbackLatencyStatus::failed;
        result.diagnostic = "Physical loopback analysis failed";
    }
    std::string restoreError;
    const auto deviceWasLost = loopbackDeviceLost_;
    bool restored{};
    if (deviceWasLost) {
        loopbackCheckpoint_.reset();
    } else {
        restored = restoreLoopbackConfiguration(restoreError);
    }
    if (!restored && !deviceWasLost) {
        result.status = audio::LoopbackLatencyStatus::failed;
        if (!result.diagnostic.empty()) result.diagnostic += "; ";
        result.diagnostic += restoreError.empty()
            ? "previous audio configuration could not be restored" : restoreError;
    }
    result.configurationStillCurrent = false;
    loopbackLatencyReadModel_ = std::move(result);
    loopbackProbe_.reset();
    loopbackDeviceLost_ = false;
}

bool JuceAudioDeviceAdapter::restoreLoopbackConfiguration(
    std::string& errorMessage) noexcept {
    if (!loopbackCheckpoint_) return true;
    auto checkpoint = std::move(*loopbackCheckpoint_);
    loopbackCheckpoint_.reset();
    detachAudioCallback(true);

    // AudioDeviceManager mutates its private default-channel counts whenever an
    // explicit setup is applied. The loopback route is deliberately explicit
    // and mono, so replaying a checkpoint with useDefaultOutputChannels=true
    // can otherwise reopen one output instead of the previously effective
    // stereo mask. Restore the effective checkpoint, not JUCE's mutable default
    // policy.
    auto restoreSetup = checkpoint.device.setup;
    restoreSetup.inputChannels = checkpoint.device.activeInputChannels;
    restoreSetup.outputChannels = checkpoint.device.activeOutputChannels;
    restoreSetup.useDefaultInputChannels = false;
    restoreSetup.useDefaultOutputChannels = false;
    const auto setupError = deviceManager_.setAudioDeviceSetup(restoreSetup, false);
    auto* restored = deviceManager_.getCurrentAudioDevice();
    deviceSampleRate_ = timeline::SampleRate{
        restored != nullptr ? restored->getCurrentSampleRate() : 0.0};
    const auto restoredSetup = deviceManager_.getAudioDeviceSetup();
    std::string preparationError;
    bool exact = true;
    if (setupError.isNotEmpty()) {
        errorMessage = "Loopback rollback failed: " + setupError.toStdString();
        exact = false;
    } else if (restored == nullptr) {
        errorMessage = "Loopback rollback failed: restored audio device is unavailable";
        exact = false;
    } else if (!restored->isOpen() || !restored->isPlaying()) {
        errorMessage = "Loopback rollback failed: restored audio device is not operational";
        exact = false;
    } else if (deviceManager_.getCurrentDeviceTypeObject() != checkpoint.device.deviceType) {
        errorMessage = "Loopback rollback failed: restored device context differs from checkpoint";
        exact = false;
    } else if (restoredSetup.inputDeviceName != checkpoint.device.setup.inputDeviceName) {
        errorMessage = "Loopback rollback failed: restored input device differs from checkpoint";
        exact = false;
    } else if (restoredSetup.outputDeviceName != checkpoint.device.setup.outputDeviceName) {
        errorMessage = "Loopback rollback failed: restored output device differs from checkpoint";
        exact = false;
    } else if (deviceSampleRate_ != checkpoint.device.sampleRate) {
        errorMessage = "Loopback rollback failed: restored sample rate differs from checkpoint";
        exact = false;
    } else if (restored->getCurrentBufferSizeSamples() <= 0 ||
               static_cast<std::size_t>(restored->getCurrentBufferSizeSamples()) !=
                   checkpoint.device.bufferSize) {
        errorMessage = "Loopback rollback failed: restored buffer differs from checkpoint";
        exact = false;
    } else if (restored->getActiveInputChannels() !=
               checkpoint.device.activeInputChannels) {
        errorMessage = "Loopback rollback failed: restored input mask differs from checkpoint";
        exact = false;
    } else if (restored->getActiveOutputChannels() !=
               checkpoint.device.activeOutputChannels) {
        errorMessage = "Loopback rollback failed: restored output mask differs from checkpoint";
        exact = false;
    }
    if (exact && !reprepareForCurrentDevice(preparationError)) {
        errorMessage = "Loopback rollback failed: " +
            (preparationError.empty() ? std::string{"Core could not be reprepared"}
                                      : preparationError);
        exact = false;
    }
    if (exact && !realtimeEngine_.restoreTemporalCheckpoint(checkpoint.temporal)) {
        errorMessage = "Loopback rollback failed: temporal checkpoint could not be restored";
        exact = false;
    }
    if (exact && checkpoint.callbackWasRegistered) {
        try {
            attachAudioCallback(true);
        } catch (...) {
            exact = false;
            errorMessage = "Loopback rollback failed: previous callback could not be restored";
        }
    }
    if (exact && checkpoint.callbackWasRegistered &&
        (!callbackRegistered_ || restored == nullptr || !restored->isPlaying() ||
         realtimeEngine_.deviceState() != audio::DeviceProcessingState::operational ||
         certifiedDevice_ != restored)) {
        errorMessage = "Loopback rollback failed: restored callback/Core state is not operational";
        exact = false;
    }
    if (exact) {
        refreshState();
        return true;
    }
    clearMonitoringDemandForLoss();
    realtimeEngine_.deviceErrorPreservingTransport();
    certifiedDeviceSampleRate_ = {};
    certifiedDeviceBufferSize_ = 0;
    certifiedDevice_ = nullptr;
    if (errorMessage.empty()) errorMessage = "Loopback rollback failed";
    invalidateDeviceLatencyReadModel(errorMessage);
    stateModel_.markError(errorMessage);
    publishState();
    return false;
}

void JuceAudioDeviceAdapter::failLoopbackForDeviceChange(bool deviceLost) noexcept {
    if (loopbackProbe_.active()) {
        loopbackDeviceLost_ = loopbackDeviceLost_ || deviceLost;
        if (deviceLost) loopbackProbe_.failDevice();
        else loopbackProbe_.invalidateConfiguration();
    }
}

audio::AudioDeviceConfigurationReadModel JuceAudioDeviceAdapter::audioDeviceConfiguration() {
    audio::AudioDeviceConfigurationReadModel result;
    if (auto* type = deviceManager_.getCurrentDeviceTypeObject()) {
        for (const auto& name : type->getDeviceNames(true)) result.inputDevices.push_back(name.toStdString());
        for (const auto& name : type->getDeviceNames(false)) result.outputDevices.push_back(name.toStdString());
    }
    const auto setup = deviceManager_.getAudioDeviceSetup();
    result.effective.inputDeviceName = setup.inputDeviceName.toStdString();
    result.effective.outputDeviceName = setup.outputDeviceName.toStdString();
    auto* device = deviceManager_.getCurrentAudioDevice();
    if (device != nullptr) {
        const auto rate = device->getCurrentSampleRate();
        const auto buffer = device->getCurrentBufferSizeSamples();
        result.effective.sampleRate = std::isfinite(rate) && rate > 0.0 ? rate : 0.0;
        result.effective.bufferSize = static_cast<std::uint32_t>(std::max(0, buffer));
        result.effective.activeInputChannels = static_cast<std::uint32_t>(device->getActiveInputChannels().countNumberOfSetBits());
        result.effective.activeOutputChannels = static_cast<std::uint32_t>(device->getActiveOutputChannels().countNumberOfSetBits());
        result.configurationAvailable = device->isOpen() && rate > 0.0 && std::isfinite(rate) && buffer > 0;
    }
    const auto stable = result.configurationAvailable && callbackRegistered_ && device->isPlaying() &&
        device == certifiedDevice_ && result.effective.sampleRate == certifiedDeviceSampleRate_.hertz() &&
        result.effective.bufferSize == certifiedDeviceBufferSize_ &&
        pendingLifecycleEvent_.load(std::memory_order_acquire) == PendingLifecycleEvent::none &&
        realtimeEngine_.deviceState() == audio::DeviceProcessingState::operational &&
        stateModel_.state().status == audio::AudioDeviceStatus::active;
    const auto stopped = realtimeEngine_.transportSnapshot().playback == transport::PlaybackState::stopped &&
        realtimeEngine_.projectedTransportSnapshot().playback == transport::PlaybackState::stopped;
    const auto recording = recordingSnapshot();
    result.canApply = stable && stopped && !recording.busy() &&
        recording.phase != audio::RecordingPhase::finalizing && !recordingWriter_ && !recordingFile_ &&
        !loopbackLatencyReadModel_.busy() && !loopbackProbe_.active() && !pendingMonitoringPreflight_;
    result.canRetry = reconnectPending_ && !device && !recordingWriter_ && !recordingFile_ &&
        !recording.busy() && !loopbackCheckpoint_ && !loopbackLatencyReadModel_.busy();
    if (result.canRetry) result.diagnostic = stateModel_.state().errorMessage +
        ". Reconnect the original interface, then retry if needed.";
    else if (!stable) result.diagnostic = "Audio device lifecycle is not stable";
    else if (!result.canApply) result.diagnostic = "Stop transport, Recording and loopback before applying Audio Settings";
    return result;
}

audio::AudioDeviceCapabilities JuceAudioDeviceAdapter::audioDeviceCapabilities(
    const std::string& input, const std::string& output) {
    audio::AudioDeviceCapabilities result;
    auto* type = deviceManager_.getCurrentDeviceTypeObject();
    if (type == nullptr || output.empty() || !type->getDeviceNames(false).contains(output) ||
        (!input.empty() && !type->getDeviceNames(true).contains(input))) {
        result.errorMessage = "The selected input/output device is unavailable";
        return result;
    }
    try {
        // Capability-only object: never open it, register a callback or change
        // the productive setup. CoreAudio supplies the pair's common rates.
        std::unique_ptr<juce::AudioIODevice> candidate{type->createDevice(output, input)};
        if (!candidate || candidate->getLastError().isNotEmpty()) {
            result.errorMessage = candidate ? candidate->getLastError().toStdString() : "Cannot inspect the selected devices";
            return result;
        }
        result.inputChannels = static_cast<std::uint32_t>(candidate->getInputChannelNames().size());
        result.outputChannels = static_cast<std::uint32_t>(candidate->getOutputChannelNames().size());
        for (const auto rate : candidate->getAvailableSampleRates())
            if (std::isfinite(rate) && rate > 0.0) result.sampleRates.push_back(rate);
        for (const auto size : candidate->getAvailableBufferSizes())
            if (size > 0) result.bufferSizes.push_back(static_cast<std::uint32_t>(size));
        std::sort(result.sampleRates.begin(), result.sampleRates.end());
        result.sampleRates.erase(std::unique(result.sampleRates.begin(), result.sampleRates.end()), result.sampleRates.end());
        std::sort(result.bufferSizes.begin(), result.bufferSizes.end());
        result.bufferSizes.erase(std::unique(result.bufferSizes.begin(), result.bufferSizes.end()), result.bufferSizes.end());
        if (result.sampleRates.empty() || result.bufferSizes.empty() || result.outputChannels == 0 ||
            (!input.empty() && result.inputChannels == 0))
            result.errorMessage = "The selected input/output combination has no compatible audio configuration";
    } catch (const std::exception& error) {
        result.errorMessage = error.what();
    }
    return result;
}

audio::AudioDeviceConfigurationChangeResult JuceAudioDeviceAdapter::applyAudioDeviceConfiguration(
    const audio::AudioDeviceConfiguration& request) {
    listening_.invalidate();
    if (request.retryDisconnectedRoute) return reconnect(true);
    const auto before = audioDeviceConfiguration();
    if (!before.canApply) return {false, before.diagnostic};
    if (request.inputDeviceName.empty()) return {false, "Select an input device"};
    const auto capabilities = audioDeviceCapabilities(request.inputDeviceName, request.outputDeviceName);
    if (!capabilities.errorMessage.empty()) return {false, capabilities.errorMessage};
    if (std::find(capabilities.sampleRates.begin(), capabilities.sampleRates.end(), request.sampleRate) == capabilities.sampleRates.end())
        return {false, "The selected sample rate is not supported by this input/output combination"};
    if (std::find(capabilities.bufferSizes.begin(), capabilities.bufferSizes.end(), request.bufferSize) == capabilities.bufferSizes.end() ||
        request.bufferSize > static_cast<std::uint32_t>(std::numeric_limits<int>::max()))
        return {false, "The selected buffer is not supported by this input/output combination"};
    auto setup = deviceManager_.getAudioDeviceSetup();
    setup.inputDeviceName = request.inputDeviceName;
    setup.outputDeviceName = request.outputDeviceName;
    setup.sampleRate = request.sampleRate;
    setup.bufferSize = static_cast<int>(request.bufferSize);
    setup.useDefaultInputChannels = setup.useDefaultOutputChannels = false;
    setup.inputChannels.clear();
    setup.outputChannels.clear();
    setup.inputChannels.setRange(0, static_cast<int>(std::min(2U, capabilities.inputChannels)), true);
    setup.outputChannels.setRange(0, static_cast<int>(std::min(2U, capabilities.outputChannels)), true);
    const auto admission = audioDeviceConfiguration();
    if (!admission.canApply) return {false, admission.diagnostic};
    return reconfigureAudioDevice(setup, true);
}

void JuceAudioDeviceAdapter::invalidateLoopbackCalibration() {
    if (loopbackLatencyReadModel_.sessionId == 0) return;
    loopbackLatencyReadModel_.status = audio::LoopbackLatencyStatus::invalidated;
    loopbackLatencyReadModel_.configurationStillCurrent = false;
    loopbackLatencyReadModel_.measuredRoundTripFrames.reset();
    loopbackLatencyReadModel_.minimumFrames.reset();
    loopbackLatencyReadModel_.maximumFrames.reset();
    loopbackLatencyReadModel_.jitterFrames.reset();
    loopbackLatencyReadModel_.residualFrames.reset();
    loopbackLatencyReadModel_.diagnostic = "Audio configuration changed; run a new loopback measurement";
}

audio::AudioDeviceBufferChangeResult
JuceAudioDeviceAdapter::setAudioBufferSize(std::size_t desiredFrames) {
    listening_.invalidate();
    const auto fail = [this](std::string message) {
        deviceLatencyReadModel_.lastBufferChangeError = message;
        return audio::AudioDeviceBufferChangeResult{false, std::move(message)};
    };
    auto* device = deviceManager_.getCurrentAudioDevice();
    if (device == nullptr || realtimeEngine_.deviceState() !=
                                 audio::DeviceProcessingState::operational)
        return fail("No operational audio device is available");
    if (desiredFrames == 0 || desiredFrames >
                                  static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail("Audio buffer size is invalid");

    const auto available = device->getAvailableBufferSizes();
    const auto requested = static_cast<int>(desiredFrames);
    if (available.isEmpty() || !available.contains(requested))
        return fail("The selected audio buffer size is not supported by this device");
    const auto currentRate = timeline::SampleRate{device->getCurrentSampleRate()};
    const auto currentBuffer = device->getCurrentBufferSizeSamples();
    if (!currentRate.isValid() || currentBuffer <= 0 || device != certifiedDevice_ ||
        currentRate != certifiedDeviceSampleRate_ ||
        static_cast<std::size_t>(currentBuffer) != certifiedDeviceBufferSize_)
        return fail("Audio device configuration is changing; try again when it is stable");

    auto candidate = deviceManager_.getAudioDeviceSetup();
    candidate.bufferSize = requested;
    const auto result = reconfigureAudioDevice(candidate, false);
    return {result.success, result.errorMessage};
}

audio::AudioDeviceConfigurationChangeResult JuceAudioDeviceAdapter::reconfigureAudioDevice(
    const juce::AudioDeviceManager::AudioDeviceSetup& candidate, bool explicitSelection) {
    auto* device = deviceManager_.getCurrentAudioDevice();
    const auto previousMonitoringChannels = monitoringInputChannels_;
    const DeviceConfigurationCheckpoint configurationCheckpoint{
        deviceManager_.getAudioDeviceSetup(), deviceManager_.getCurrentDeviceTypeObject(),
        certifiedDeviceSampleRate_,
        certifiedDeviceBufferSize_, device->getActiveInputChannels(),
        device->getActiveOutputChannels()};
    const auto checkpoint = realtimeEngine_.temporalCheckpoint();
    const auto callbackWasRegistered = callbackRegistered_;
    detachAudioCallback(true);

    const auto rollback = [this, &configurationCheckpoint, checkpoint,
                           callbackWasRegistered](std::string message) {
        // Failures after callback reattachment must retire it again before rollback.
        detachAudioCallback(true);
        try {
            const auto restoreError = deviceManager_.setAudioDeviceSetup(
                configurationCheckpoint.setup, false);
            auto* restored = deviceManager_.getCurrentAudioDevice();
            deviceSampleRate_ = timeline::SampleRate{
                restored != nullptr ? restored->getCurrentSampleRate() : 0.0};
            const auto restoredSetup = deviceManager_.getAudioDeviceSetup();
            std::string preparationError;
            bool restoredConfiguration = restoreError.isEmpty() && restored != nullptr &&
                restored->getCurrentBufferSizeSamples() > 0 &&
                static_cast<std::size_t>(restored->getCurrentBufferSizeSamples()) ==
                    configurationCheckpoint.bufferSize &&
                deviceSampleRate_ == configurationCheckpoint.sampleRate &&
                restored->getActiveInputChannels() ==
                    configurationCheckpoint.activeInputChannels &&
                restored->getActiveOutputChannels() ==
                    configurationCheckpoint.activeOutputChannels &&
                deviceManager_.getCurrentDeviceTypeObject() == configurationCheckpoint.deviceType &&
                restoredSetup.inputDeviceName == configurationCheckpoint.setup.inputDeviceName &&
                restoredSetup.outputDeviceName == configurationCheckpoint.setup.outputDeviceName &&
                reprepareForCurrentDevice(preparationError) &&
                realtimeEngine_.restoreTemporalCheckpoint(checkpoint);
            if (restoredConfiguration && callbackWasRegistered) {
                try {
                    attachAudioCallback(true);
                } catch (...) {
                    message += "; previous audio callback could not be restored";
                    clearMonitoringDemandForLoss();
                    realtimeEngine_.deviceErrorPreservingTransport();
                    certifiedDeviceSampleRate_ = {};
                    certifiedDeviceBufferSize_ = 0;
                    certifiedDevice_ = nullptr;
                    invalidateDeviceLatencyReadModel(message);
                    stateModel_.markError(message);
                    invalidateLoopbackCalibration();
                    publishState();
                    return audio::AudioDeviceConfigurationChangeResult{false, std::move(message)};
                }
            }
            if (restoredConfiguration) {
                refreshState();
                restoredConfiguration = stateModel_.state().status == audio::AudioDeviceStatus::active;
                if (restoredConfiguration) {
                    deviceLatencyReadModel_.lastBufferChangeError = message;
                    return audio::AudioDeviceConfigurationChangeResult{false, std::move(message), true};
                }
            }
            if (!preparationError.empty()) message += "; rollback failed: " + preparationError;
            else if (restoreError.isNotEmpty()) message += "; rollback failed: " + restoreError.toStdString();
            else message += "; rollback failed";
        } catch (const std::exception& error) {
            message += "; rollback failed: ";
            message += error.what();
        } catch (...) {
            message += "; rollback failed";
        }
        detachAudioCallback(true);
        clearMonitoringDemandForLoss();
        realtimeEngine_.deviceErrorPreservingTransport();
        certifiedDeviceSampleRate_ = {};
        certifiedDeviceBufferSize_ = 0;
        certifiedDevice_ = nullptr;
        invalidateDeviceLatencyReadModel(message);
        stateModel_.markError(message);
        publishState();
        invalidateLoopbackCalibration();
        return audio::AudioDeviceConfigurationChangeResult{false, std::move(message)};
    };

    try {
        const auto setupError = deviceManager_.setAudioDeviceSetup(candidate, false);
        if (setupError.isNotEmpty())
            return rollback("Audio configuration could not be applied: " + setupError.toStdString());
        device = deviceManager_.getCurrentAudioDevice();
        if (device == nullptr || device->getCurrentBufferSizeSamples() <= 0)
            return rollback("Audio device did not report a valid buffer size");
        const auto actualSetup = deviceManager_.getAudioDeviceSetup();
        if (actualSetup.inputDeviceName != candidate.inputDeviceName ||
            actualSetup.outputDeviceName != candidate.outputDeviceName ||
            device->getActiveOutputChannels().isZero() ||
            (explicitSelection && device->getActiveInputChannels().isZero()))
            return rollback("Audio device did not activate the selected input/output route");
        deviceSampleRate_ = timeline::SampleRate{device->getCurrentSampleRate()};
        std::string reprepareError;
        if (!deviceSampleRate_.isValid() || !reprepareForCurrentDevice(reprepareError)) {
            return rollback(reprepareError.empty()
                                ? "Audio configuration could not prepare Core"
                                : std::move(reprepareError));
        }
        try {
            if (callbackWasRegistered) attachAudioCallback(true);
        } catch (const std::exception& error) {
            return rollback(std::string{"Audio callback could not be restored: "} + error.what());
        } catch (...) {
            return rollback("Audio callback could not be restored");
        }
        if (!callbackRegistered_ || !device->isPlaying() ||
            realtimeEngine_.deviceState() != audio::DeviceProcessingState::operational)
            return rollback("The selected audio configuration did not start an operational callback");
        refreshState();
        if (actualSetup.inputDeviceName != configurationCheckpoint.setup.inputDeviceName ||
            actualSetup.outputDeviceName != configurationCheckpoint.setup.outputDeviceName ||
            deviceSampleRate_ != configurationCheckpoint.sampleRate ||
            static_cast<std::size_t>(device->getCurrentBufferSizeSamples()) != configurationCheckpoint.bufferSize)
            invalidateLoopbackCalibration();
        if (explicitSelection) {
            explicitInputDeviceName_ = actualSetup.inputDeviceName.toStdString();
            if (monitoringInputDemand_) monitoringInputChannels_ = activeFoundationInputChannels(*device);
        }
        return {true, {}};
    } catch (const std::exception& error) {
        monitoringInputChannels_ = previousMonitoringChannels;
        return rollback(std::string{"Audio configuration failed: "} + error.what());
    } catch (...) {
        monitoringInputChannels_ = previousMonitoringChannels;
        return rollback("Audio configuration failed");
    }
}
audio::RealtimeTransportSnapshot JuceAudioDeviceAdapter::transportSnapshot() const noexcept {
    return realtimeEngine_.transportSnapshot();
}
audio::RealtimeTransportSnapshot JuceAudioDeviceAdapter::projectedTransportSnapshot() noexcept {
    return realtimeEngine_.projectedTransportSnapshot();
}
mixer::MeterSnapshot JuceAudioDeviceAdapter::meterSnapshot() const noexcept {
    return realtimeEngine_.meterSnapshot();
}

audio::RecordingPreflightResult JuceAudioDeviceAdapter::prepareRecording(
    const audio::RecordingPreflightRequest& request) {
    if (listening_.reserved())
        return {{}, "Remove monitor FX before recording"};
    if (!request.track.isValid() || request.projectFile.empty() ||
        !request.projectFile.is_absolute()) {
        return {{}, "Save the project to an absolute path before recording"};
    }
    const auto placementProjectRate = request.projectSampleRate.isValid()
        ? request.projectSampleRate : projectSampleRate_;
    if (!placementProjectRate.isValid())
        return {{}, "Recording placement requires a valid project sample rate"};
    if (recordingWriter_ || realtimeEngine_.recordingSnapshot().busy())
        return {{}, "Another recording is already prepared or active"};
    const auto channels = static_cast<int>(media::channelCount(request.layout));
    if (channels < 1 || channels > 2)
        return {{}, "Only mono and stereo recording are supported"};
    auto* device = deviceManager_.getCurrentAudioDevice();
    if (device == nullptr)
        return {{}, "No audio device is available"};

    const auto callbackWasRegistered = callbackRegistered_;
    const auto previousSetup = deviceManager_.getAudioDeviceSetup();
    const auto checkpoint = realtimeEngine_.temporalCheckpoint();
    auto* deviceType = deviceManager_.getCurrentDeviceTypeObject();
    if (deviceType == nullptr)
        return {{}, "No audio input device type is available"};
    const auto inputDeviceNames = deviceType->getDeviceNames(true);
    if (!explicitInputDeviceName_.empty() &&
        (!inputDeviceNames.contains(explicitInputDeviceName_) || previousSetup.inputDeviceName.toStdString() != explicitInputDeviceName_))
        return {{}, "The explicitly selected recording input is unavailable; apply Audio Settings again"};
    const auto requestedInputChannels = std::max(
        channels, monitoringInputDemand_ ? std::max(1, monitoringInputChannels_) : 0);
    const auto inputSetup = detail::makeRecordingInputSetup(
        previousSetup, inputDeviceNames, deviceType->getDefaultDeviceIndex(true),
        requestedInputChannels);
    if (!inputSetup.success()) return {{}, inputSetup.errorMessage};

    detachAudioCallback(true);
    const auto setup = inputSetup.setup;
    const auto rollback = [&](std::string message) {
        const auto restoreError = deviceManager_.setAudioDeviceSetup(previousSetup, false);
        auto* restoredDevice = deviceManager_.getCurrentAudioDevice();
        deviceSampleRate_ = timeline::SampleRate{
            restoredDevice != nullptr ? restoredDevice->getCurrentSampleRate() : 0.0};
        std::string preparationError;
        const bool restored = restoreError.isEmpty() && deviceSampleRate_.isValid() &&
            reprepareForCurrentDevice(preparationError) &&
            realtimeEngine_.restoreTemporalCheckpoint(checkpoint);
        if (restored && callbackWasRegistered) {
            try { attachAudioCallback(true); }
            catch (...) {
                realtimeEngine_.deviceErrorPreservingTransport();
                return audio::RecordingPreflightResult{
                    {}, message + "; previous audio callback could not be restored"};
            }
        }
        if (restored) {
            refreshState();
            return audio::RecordingPreflightResult{{}, std::move(message)};
        }
        realtimeEngine_.deviceErrorPreservingTransport();
        if (!preparationError.empty())
            message += "; rollback failed: " + preparationError;
        else if (restoreError.isNotEmpty())
            message += "; rollback failed: " + restoreError.toStdString();
        else
            message += "; rollback failed";
        return audio::RecordingPreflightResult{{}, std::move(message)};
    };
    const auto setupError = deviceManager_.setAudioDeviceSetup(setup, false);
    if (setupError.isNotEmpty())
        return rollback("Audio inputs could not be activated: " + setupError.toStdString());
    device = deviceManager_.getCurrentAudioDevice();
    if (device == nullptr || !detail::recordingInputChannelsAreAvailableAndActive(
                                 static_cast<std::size_t>(device->getInputChannelNames().size()),
                                 device->getActiveInputChannels(), requestedInputChannels)) {
        return rollback("The selected audio input device does not provide the requested active input channels");
    }
    deviceSampleRate_ = timeline::SampleRate{
        device != nullptr ? device->getCurrentSampleRate() : 0.0};
    std::string reprepareError;
    if (!deviceSampleRate_.isValid() ||
        !reprepareForCurrentDevice(reprepareError)) {
        return rollback(reprepareError.empty()
                            ? "The input device has an invalid sample rate"
                            : std::move(reprepareError));
    }
    if (monitoringInputDemand_) {
        monitoringInputChannels_ = activeFoundationInputChannels(*device);
    }

    // This is the sole device-latency query for a take. It happens after the
    // successful device/Core certification and before beginRecord is exposed
    // to RT, then travels with the request without callback-side device access.
    audio::RecordingPlacementSnapshot placement;
    placement.projectSampleRate = placementProjectRate;
    placement.deviceSampleRate = deviceSampleRate_;
    placement.manualOffsetProjectFrames = request.manualOffsetProjectFrames;
    placement.deviceBufferFrames = static_cast<std::uint32_t>(
        std::max(0, device->getCurrentBufferSizeSamples()));
    const auto inputLatency = !device->getActiveInputChannels().isZero()
        ? device->getInputLatencyInSamples() : -1;
    if (inputLatency >= 0) {
        placement.reportedInputLatencyDeviceFrames = {
            static_cast<std::uint64_t>(inputLatency)};
        const auto converted = audio::convertRecordingLatencyToProjectFrames(
            *placement.reportedInputLatencyDeviceFrames, deviceSampleRate_,
            placementProjectRate);
        if (converted) {
            placement.latencyStatus = audio::RecordingLatencyStatus::reported;
            placement.reportedInputLatencyProjectFrames = *converted;
        } else {
            placement.latencyStatus = audio::RecordingLatencyStatus::invalid;
        }
    } else {
        placement.latencyStatus = audio::RecordingLatencyStatus::unavailable;
    }
    const auto effective = audio::computeEffectiveRecordingCompensation(
        placement.latencyStatus, placement.reportedInputLatencyProjectFrames,
        placement.manualOffsetProjectFrames);
    if (!effective)
        return rollback("Recording offset cannot be represented safely");
    placement.effectiveCompensationProjectFrames = *effective;

    try {
        const auto capacityDouble = std::ceil(
            deviceSampleRate_.hertz() * audio::recordingCaptureRingSeconds);
        if (capacityDouble <= 0.0 ||
            capacityDouble > static_cast<double>(std::numeric_limits<std::size_t>::max()) ||
            !realtimeEngine_.prepareRecordingCapture(
                static_cast<std::size_t>(capacityDouble))) {
            return rollback("The realtime recording buffer could not be prepared");
        }
        // Nominal writer backlog, expressed in device frames: one service
        // period plus the one callback a punctual service may still have to
        // absorb. It only labels late service in telemetry; it never gates
        // capture or draining.
        realtimeEngine_.setRecordingServiceBudgetFrames(
            static_cast<std::size_t>(
                std::ceil(deviceSampleRate_.hertz() / expectedRecordingServiceRateHz)) +
            placement.deviceBufferFrames);

        const auto audioDirectory = request.projectFile.parent_path() /
            (request.projectFile.stem().string() + " Audio");
        std::error_code filesystemError;
        std::filesystem::create_directories(audioDirectory, filesystemError);
        if (filesystemError)
            throw std::filesystem::filesystem_error(
                "create recording directory", audioDirectory, filesystemError);

        if (!recordingSpaceAvailable(audioDirectory))
            throw std::runtime_error("Less than 16 MiB free on the recording volume");
        const auto session = nextRecordingSession_;
        if (session == 0) throw std::runtime_error("Recording session counter exhausted");
        std::ostringstream name;
        name << "Recording " << std::setw(6) << std::setfill('0') << session;
        auto published = audioDirectory / (name.str() + ".wav");
        // Reserve a free *name family*. The final no-replace publications
        // still protect against a file appearing between Record and Stop.
        const auto occupied = [&] {
            for (const auto* suffix : {".wav", " Input 1.wav", " Input 2.wav"}) {
                const auto entry = std::filesystem::symlink_status(audioDirectory / (name.str() + suffix));
                if (entry.type() != std::filesystem::file_type::not_found) return true;
            }
            return false;
        };
        while (occupied()) {
            if (++nextRecordingSession_ == 0)
                throw std::runtime_error("Recording session counter exhausted");
            name.str({});
            name.clear();
            name << "Recording " << std::setw(6) << std::setfill('0')
                 << nextRecordingSession_;
            published = audioDirectory / (name.str() + ".wav");
        }
        std::filesystem::path temporary;
        for (;;) {
            if (nextRecordingTemporaryNonce_ == 0)
                throw std::runtime_error("Recording temporary counter exhausted");
            temporary = audioDirectory / ("." + name.str() + "." +
                                          std::to_string(nextRecordingTemporaryNonce_++) +
                                          ".part.wav");
            auto exclusive = createExclusiveTemporaryFile(temporary, filesystemError);
            if (exclusive) {
                // Publish cleanup metadata before allocation or writer setup can
                // throw.  The identity, not the pathname, authorizes cleanup.
                recordingTemporaryPath_ = temporary;
                recordingPublishedPath_ = published;
                recordingTemporaryIdentity_ = exclusive->identity;
                recordingRecoveryDirectory_ = audioDirectory;
                recordingRecoverySessionId_ = audio::makeRecordingRecoverySessionId();
                audio::RecordingRecoveryMarker marker;
                marker.sessionId = recordingRecoverySessionId_;
                marker.classification = audio::RecordingRecoveryClass::temporary;
                marker.temporaryName = temporary.filename();
                marker.publishedName = published.filename();
                marker.layout = request.layout;
                marker.deviceSampleRate = deviceSampleRate_;
                const auto recovery = persistInitialRecoveryMetadata(
                    audioDirectory, marker, recordingRecoveryMarkerWriteOptions_);
                recordingRecoveryMetadataAvailable_ = recovery.available;
                recordingRecoveryWarning_ = recovery.warning;
                auto file = std::make_unique<files::RecordingFileHandle>(
                    exclusive->release(), &recordingIoFaults_);
                std::unique_ptr<juce::OutputStream> stream =
                    std::make_unique<OwnedDescriptorOutputStream>(*file);
                juce::WavAudioFormat format;
                auto writer = format.createWriterFor(
                    stream, juce::AudioFormatWriterOptions{}
                                .withSampleRate(deviceSampleRate_.hertz())
                                .withNumChannels(channels)
                                .withBitsPerSample(32)
                                .withSampleFormat(
                                    juce::AudioFormatWriterOptions::SampleFormat::floatingPoint));
                if (!writer)
                    throw std::runtime_error("The WAV writer could not be created");
                recordingWriter_ = std::move(writer);
                recordingFile_ = std::move(file);
                break;
            }
            if (filesystemError == std::errc::file_exists) {
                filesystemError.clear();
                continue;
            }
            throw std::filesystem::filesystem_error(
                "create exclusive recording temporary", temporary, filesystemError);
        }
        recordingDrainBuffer_.setSize(channels, 8192, false, true, false);
        recordingWriterError_ = nullptr;
        recordingWrittenFrames_ = 0;
        recordingWorkerFinish_ = false;
        const audio::RecordingRequest prepared{
            nextRecordingSession_++, request.track, request.layout, placement};
        if (recordingFile_->error() != nullptr)
            throw std::runtime_error(recordingFile_->error());
        const auto checkpointFrames = static_cast<std::uint64_t>(
            std::ceil(deviceSampleRate_.hertz() * 5.0));
        recordingWorker_ = std::thread(&JuceAudioDeviceAdapter::runRecordingWriter, this,
                                       prepared.session, checkpointFrames);
        if (callbackWasRegistered) attachAudioCallback(true);
        refreshState();
        return {prepared, {}, recordingRecoveryWarning_};
    } catch (const std::exception& error) {
        if (callbackRegistered_) detachAudioCallback(true);
        finishRecordingWriter();
        recordingWriter_.reset();
        recordingFile_.reset();
        realtimeEngine_.resetRecordingCapture();
        const bool retainedTemporary = !recordingTemporaryPath_.empty();
        recordingTemporaryPath_.clear();
        recordingPublishedPath_.clear();
        recordingTemporaryIdentity_.reset();
        recordingPublishedIdentity_.reset();
        recordingRecoverySessionId_.clear();
        recordingRecoveryDirectory_.clear();
        recordingRecoveryMetadataAvailable_ = false;
        recordingRecoveryWarning_.clear();
        return rollback(std::string{error.what()} + (retainedTemporary
            ? "; recording temporary retained as an ownership-safe orphan"
            : ""));
    }
}

audio::AudioControlRequestResult JuceAudioDeviceAdapter::tryRequestRecord(
    audio::RecordingRequest request) noexcept {
    if (!recordingWriter_ || request.session == 0) return {};
#if defined(VITADAW_RECORDING_SERVICE_DIAGNOSTICS)
    // Taken before the request can reach the callback, so the first measured
    // gap measures timer latency, separately from the autonomous worker.
    const auto requested = RecordingServiceDiagnostics::Clock::now();
    const auto result = realtimeEngine_.tryRequestRecord(request);
    if (result.accepted) beginRecordingServiceDiagnostics(requested, request);
    return result;
#else
    return realtimeEngine_.tryRequestRecord(request);
#endif
}

bool JuceAudioDeviceAdapter::tryCancelRecording() noexcept {
    return realtimeEngine_.tryCancelRecording();
}

void JuceAudioDeviceAdapter::serviceRecording() noexcept {
    if (!recordingWriter_) return;
#if defined(VITADAW_RECORDING_SERVICE_DIAGNOSTICS)
    observeRecordingService(realtimeEngine_.recordingSnapshot());
#endif
    superviseRecordingCallbacks();
    // Ring service is independent of this timer. Only join a terminal take.
    if (realtimeEngine_.recordingSnapshot().terminal()) finishRecordingWriter();
}

void JuceAudioDeviceAdapter::finishRecordingWriter() noexcept {
    if (!recordingWorker_.joinable()) return;
    recordingWorkerFinish_.store(true, std::memory_order_release);
    recordingWorker_.join();
    stallRecordingWorkerForTest_ = false;
}

void JuceAudioDeviceAdapter::runRecordingWriter(audio::RecordingSessionId session,
                                                 std::uint64_t checkpointFrames) noexcept {
    const auto fail = [&](const char* reason) {
        recordingWriterError_.store(reason, std::memory_order_release);
        static_cast<void>(realtimeEngine_.failRecording(session, audio::RecordingFailure::writerFailed));
    };
    const auto channels = static_cast<std::size_t>(recordingDrainBuffer_.getNumChannels());
    const auto capacity = static_cast<std::size_t>(recordingDrainBuffer_.getNumSamples());
    std::array<float*, 2> output{};
    for (std::size_t channel = 0; channel < channels; ++channel)
        output[channel] = recordingDrainBuffer_.getWritePointer(static_cast<int>(channel));
    auto nextCheckpoint = checkpointFrames;
    try {
        for (;;) {
            // Load finish *before* draining. An acquire of the final stop
            // observes the callback's last published PCM via the control thread.
            const auto finishing = recordingWorkerFinish_.load(std::memory_order_acquire);
            const auto drained = stallRecordingWorkerForTest_ && !finishing ? 0 :
                realtimeEngine_.drainRecording({output.data(), channels, capacity});
            if (drained == 0) {
                if (finishing) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            if (!recordingWriter_->writeFromAudioSampleBuffer(
                    recordingDrainBuffer_, 0, static_cast<int>(drained)) || recordingFile_->error())
                return fail("The captured samples could not be written to WAV");
            recordingWrittenFrames_ += drained;

            // JUCE's WAV flush rewrites the provisional header and resumes
            // writing at the original file offset. The owned fd is synced here.
            if (!finishing && recordingWrittenFrames_ >= nextCheckpoint) {
                if (!recordingWriter_->flush() || recordingFile_->error() || !recordingFile_->sync())
                    return fail("Recording checkpoint failed");
                if (!recordingSpaceAvailable(recordingRecoveryDirectory_))
                    return fail("Less than 16 MiB free on the recording volume");
                nextCheckpoint = recordingWrittenFrames_ + checkpointFrames;
            }
        }
    } catch (...) {
        fail("Unexpected failure writing recorded audio");
    }
}

void JuceAudioDeviceAdapter::superviseRecordingCallbacks() noexcept {
    // A fresh read (a development stall may have run since this pass began).
    // Race-free in every phase since 0.8.3-C2-2b: request metadata is written
    // only by this thread, and what the callback also writes or reads is atomic.
    const auto capture = realtimeEngine_.recordingSnapshot();
    auto& watchdog = recordingCallbackWatchdog_;
    if (capture.phase != audio::RecordingPhase::prepared &&
        capture.phase != audio::RecordingPhase::capturing) {
        watchdog = {};
        return;
    }
    // Progress is any change of session, of phase (a prepared take is begun by
    // its first callback; no frame exists before that), or of accepted frames.
    // The deadline therefore starts at the first observation of a prepared
    // take, and again at every observed progress.
    const auto now = std::chrono::steady_clock::now();
    if (watchdog.session != capture.session || watchdog.phase != capture.phase ||
        watchdog.acceptedFrames != capture.acceptedDeviceFrames.value) {
        watchdog = {capture.session, capture.phase, capture.acceptedDeviceFrames.value, now};
        return;
    }
    if (now - watchdog.progressObserved < recordingCallbackStallTimeout(capture)) return;
    // Session-scoped terminal CAS: it acts only on this session, and only if it
    // is still active. If Stop, overflow, a cancel or a device event got there
    // first, it has no effect; a begin() still in progress on the callback
    // loses its publication and the take stays failed.
    static_cast<void>(realtimeEngine_.failRecording(
        capture.session, audio::RecordingFailure::deviceStalled));
    watchdog = {};
}

audio::RecordingSnapshot JuceAudioDeviceAdapter::recordingSnapshot() const noexcept {
    auto result = realtimeEngine_.recordingSnapshot();
    if (recordingWriterError_.load() && result.phase == audio::RecordingPhase::complete) {
        result.phase = audio::RecordingPhase::failed;
        result.failure = audio::RecordingFailure::writerFailed;
    }
    return result;
}

audio::RecordingFinalizationResult JuceAudioDeviceAdapter::finalizeRecording() {
    serviceRecording();
    const auto capture = recordingSnapshot();
    audio::RecordingFinalizationResult result;
    result.capture = capture;
    result.publishedFile = recordingPublishedPath_;
    result.warningMessage = recordingRecoveryWarning_;
    if (capture.terminal()) finishRecordingWriter();
    const auto* writerError = recordingWriterError_.load();
    if (capture.phase != audio::RecordingPhase::complete ||
        capture.acceptedDeviceFrames.value == 0 || writerError ||
        capture.acceptedDeviceFrames.value != recordingWrittenFrames_) {
        result.errorMessage = writerError ? writerError : "Capture did not complete successfully";
        return result;
    }
    std::string finalizationError;
    if (!finalizeRecordingFile(finalizationError)) {
        result.errorMessage = std::move(finalizationError);
        return result;
    }
    // Hard-link publication is an atomic no-replace operation in the sibling
    // directory. Unlike rename on POSIX, it cannot replace a file which
    // appeared after name selection.
    if (!recordingTemporaryIdentity_ ||
        !pathHasIdentity(recordingTemporaryPath_, *recordingTemporaryIdentity_)) {
        result.errorMessage = "The owned recording temporary was replaced before publication";
        return result;
    }
    const char* storageError{};
    if (!files::publishRecordingNoReplace(recordingTemporaryPath_, recordingPublishedPath_,
                                          &recordingIoFaults_, storageError)) {
        result.errorMessage = storageError == nullptr ? "The recorded WAV could not be published"
                                                      : storageError;
        return result;
    }
    if (!pathHasIdentity(recordingPublishedPath_, *recordingTemporaryIdentity_)) {
        result.errorMessage = "The recording publication identity could not be verified";
        return result;
    }
    recordingPublishedIdentity_ = recordingTemporaryIdentity_;
    // Persist the final path before the directory durability barrier. If that
    // barrier fails, this immutable marker still tells recovery to prefer the
    // no-replace published candidate over its retained temporary sibling.
    audio::RecordingRecoveryMarker closedMarker;
    closedMarker.sessionId = recordingRecoverySessionId_;
    closedMarker.classification = audio::RecordingRecoveryClass::closedUncommitted;
    closedMarker.temporaryName = recordingTemporaryPath_.filename();
    closedMarker.publishedName = recordingPublishedPath_.filename();
    closedMarker.layout = capture.layout;
    closedMarker.deviceSampleRate = capture.deviceSampleRate;
    closedMarker.acceptedFrames = capture.acceptedDeviceFrames;
    std::string markerError;
    if (recordingRecoveryMetadataAvailable_ &&
        !audio::writeRecordingRecoveryMarker(recordingRecoveryDirectory_, closedMarker, markerError))
        result.warningMessage = "Publication recovery marker could not be persisted: " + markerError;
    if (!files::syncRecordingDirectory(recordingPublishedPath_.parent_path(),
                                       &recordingIoFaults_, storageError)) {
        result.errorMessage = storageError == nullptr ? "Recording directory fsync failed"
                                                      : storageError;
        return result;
    }
    // POSIX has no atomic identity-conditioned unlink.  Retaining this hidden
    // temporary is safer than a check-then-unlink that could delete a pathname
    // replacement.  It is reported to the application as an orphan.
    if (!result.warningMessage.empty()) result.warningMessage += "; ";
    result.warningMessage +=
        "Recorded WAV published; temporary retained as an ownership-safe orphan";
    auto prepared = prepareWav(recordingPublishedPath_);
    if (!prepared.success()) {
        result.errorMessage = prepared.errorMessage.empty()
                                  ? "The recorded WAV could not be decoded"
                                  : std::move(prepared.errorMessage);
        result.errorMessage += ". WAV retained at " + recordingPublishedPath_.string();
        return result;
    }
    // Decoding is pathname-based. Reject a destination which changed while it
    // was being verified so ProjectState can never commit that replacement.
    if (!recordingPublishedIdentity_ ||
        !pathHasIdentity(recordingPublishedPath_, *recordingPublishedIdentity_)) {
        result.errorMessage = "The recorded WAV was replaced during verification";
        return result;
    }
    result.prepared = std::move(prepared.prepared);
    audio::RecordingRecoveryMarker marker;
    marker.sessionId = recordingRecoverySessionId_;
    marker.classification = audio::RecordingRecoveryClass::publishedFinal;
    marker.temporaryName = recordingTemporaryPath_.filename();
    marker.publishedName = recordingPublishedPath_.filename();
    marker.layout = capture.layout;
    marker.deviceSampleRate = capture.deviceSampleRate;
    marker.acceptedFrames = capture.acceptedDeviceFrames;
    marker.fingerprint = result.prepared->media.fingerprint;
    markerError.clear();
    if (recordingRecoveryMetadataAvailable_ &&
        !audio::writeRecordingRecoveryMarker(recordingRecoveryDirectory_, marker, markerError)) {
        result.warningMessage += "; recovery marker could not be updated: " + markerError;
    }
    return result;
}

audio::PairedRecordingFiles JuceAudioDeviceAdapter::splitStereoTake(
    audio::PreparedAudioFilePtr stereo) {
    // All disk I/O occurs after Stop. The original verified stereo recording
    // remains recoverable even if a channel cannot be published or adopted.
    // The model commits neither lane until both mono readbacks are identical.
    const auto fail = [](std::string message) {
        return audio::PairedRecordingFiles{nullptr, nullptr, std::move(message) +
            ". Stereo recording and any created files retained for recovery"};
    };
    const auto* take = dynamic_cast<const PreparedJuceAudioFile*>(stereo.get());
    if (!take || !take->audio || take->audio->samples.getNumChannels() != 2 ||
        !recordingPublishedIdentity_ || !pathHasIdentity(recordingPublishedPath_, *recordingPublishedIdentity_) ||
        take->media.originalPath != recordingPublishedPath_.lexically_normal())
        return fail("Dual mono requires the current verified stereo take");
    const auto& samples = take->audio->samples;
    const auto rate = take->audio->sourceSampleRate.hertz();
    const auto frames = static_cast<std::size_t>(samples.getNumSamples());
    constexpr files::PcmExportFormat format{false, 4};
    if (!(rate > 0) || rate > std::numeric_limits<std::uint32_t>::max() || std::floor(rate) != rate ||
        !format.fits(frames, 1, static_cast<std::uint32_t>(rate)))
        return fail("Unsupported dual mono recording format");
    const auto directory = recordingPublishedPath_.parent_path();
    const auto stem = recordingPublishedPath_.stem().string();
    std::array<std::filesystem::path, 2> paths;
    std::array<FileIdentity, 2> identities;
    std::array<audio::PreparedAudioFilePtr, 2> lanes;
    for (std::size_t i = 0; i < paths.size(); ++i) {
        paths[i] = directory / (stem + " Input " + std::to_string(i + 1) + ".wav");
        if (std::filesystem::symlink_status(paths[i]).type() != std::filesystem::file_type::not_found)
            return fail("A mono destination already exists");
    }

    const auto channelBytes = frames * sizeof(float);
    // Studio takes retain one float plane per channel. When the source was
    // decoded by JUCE instead, retain the conservative five-plane budget.
    const bool adopt = take->audio->planes[0] && take->audio->planes[1];
    const auto active = preparedBytes();
    if (active > preparationMemoryBudgetBytes ||
        channelBytes > (preparationMemoryBudgetBytes - active) / (adopt ? 2 : 5) ||
        (!adopt && format.headerBytes() > preparationMemoryBudgetBytes - active - 5 * channelBytes))
        return fail("Dual mono recording exceeds the 1 GiB audio preparation budget");
    std::error_code spaceError;
    const auto free = std::filesystem::space(directory, spaceError);
    if (!spaceError && free.available < 2 * channelBytes + minimumRecordingFreeBytes)
        return fail("Insufficient free space to create separate mono tracks");
    const char* storageError{};
    for (std::size_t i = 0; i < paths.size(); ++i) {
        const auto temporary = directory / ("." + paths[i].filename().string() + "." +
            recordingRecoverySessionId_ + ".part.wav");
        std::error_code error;
        auto file = createExclusiveTemporaryFile(temporary, error);
        if (!file) return fail("Cannot create mono temporary file");
        identities[i] = file->identity;
        constexpr std::size_t block = 8192;
        PcmStreamWriter writer{std::move(*file), format, {}, static_cast<std::uint32_t>(rate),
            1, static_cast<std::uint32_t>(channelBytes), block, &recordingIoFaults_, false, false, false};
        const auto* channel = samples.getReadPointer(static_cast<int>(i));
        for (std::size_t frame = 0; frame < frames; frame += block) {
            const auto* position = channel + frame;
            if (!writer.write({&position, 1, std::min(frames - frame, block)}))
                return fail("Cannot write mono recording");
        }
        if (!writer.finalize() || !pathHasIdentity(temporary, identities[i]) ||
            !files::publishRecordingNoReplace(temporary, paths[i], &recordingIoFaults_, storageError) ||
            !pathHasIdentity(paths[i], identities[i]))
            return fail("Cannot publish mono recording safely");
        // Verify every published channel before exposing the shared PCM. No
        // encoded or decoded full-channel replica is needed for Studio takes.
        auto verified = adopt
            ? readStudioTake(paths[i], channelBytes, nullptr, take->audio->planes[i], frames)
            : std::optional<audio::AudioFilePreparationResult>{prepareWavForProject(paths[i], (2 + i) * channelBytes)};
        if (!verified) return fail("Unexpected format during mono readback");
        auto& decoded = *verified;
        const auto* mono = dynamic_cast<const PreparedJuceAudioFile*>(decoded.prepared.get());
        if (!mono || !mono->audio || mono->audio->samples.getNumChannels() != 1 ||
            mono->audio->samples.getNumSamples() != samples.getNumSamples() ||
            !std::equal(channel, channel + frames, mono->audio->samples.getReadPointer(0)))
            return fail(decoded.errorMessage.empty() ? "Mono readback verification failed" : decoded.errorMessage);
        lanes[i] = std::move(decoded.prepared);
    }
    if (!files::syncRecordingDirectory(directory, &recordingIoFaults_, storageError) ||
        !pathHasIdentity(paths[0], identities[0]) || !pathHasIdentity(paths[1], identities[1]))
        return fail("Cannot verify recorded mono files");
    return {std::move(lanes[0]), std::move(lanes[1]), {}};
}

audio::RecordingCleanupResult JuceAudioDeviceAdapter::discardRecordingWithDiagnostics(
    bool removePublished, std::string primaryError) noexcept {
    audio::RecordingCleanupResult result;
    result.primaryError = std::move(primaryError);
    if (!recordingRecoveryMetadataAvailable_ && !recordingRecoveryWarning_.empty()) {
        if (!result.primaryError.empty()) result.primaryError += "; ";
        result.primaryError += recordingRecoveryWarning_;
    }
    const auto capture = realtimeEngine_.recordingSnapshot();
    if (capture.phase == audio::RecordingPhase::prepared ||
        capture.phase == audio::RecordingPhase::capturing)
        static_cast<void>(realtimeEngine_.failRecording(
            capture.session, audio::RecordingFailure::cancelled));
    if (recordingWriter_) {
        std::string closeError;
        if (!finalizeRecordingFile(closeError) && result.primaryError.empty())
            result.primaryError = std::move(closeError);
    }
    if (capture.failure == audio::RecordingFailure::writerFailed)
        if (const auto* cause = recordingWriterError_.load()) {
            if (!result.primaryError.empty()) result.primaryError += ": ";
            result.primaryError += cause;
        }
    // Never delete recording media by pathname: a prior identity observation is
    // not an atomic authorization for unlink on supported POSIX filesystems.
    // Retention is reported as an orphan instead of risking external deletion.
    const bool retainedTemporary = !recordingTemporaryPath_.empty();
    const bool retainedPublished = removePublished && recordingPublishedIdentity_.has_value();
    const auto session = recordingRecoverySessionId_;
    if (retainedTemporary) {
        result.retainedArtifacts.push_back({session, recordingTemporaryPath_,
            audio::RecordingRecoveryClass::temporary, false});
    }
    if (retainedPublished) {
        result.retainedArtifacts.push_back({session, recordingPublishedPath_,
            audio::RecordingRecoveryClass::publishedFinal, true});
    }
    recordingTemporaryPath_.clear();
    recordingPublishedPath_.clear();
    recordingTemporaryIdentity_.reset();
    recordingPublishedIdentity_.reset();
    recordingWriterError_ = nullptr;
    recordingFile_.reset();
    recordingRecoverySessionId_.clear();
    recordingRecoveryDirectory_.clear();
    recordingRecoveryMetadataAvailable_ = false;
    recordingRecoveryWarning_.clear();
#if defined(VITADAW_RECORDING_SERVICE_DIAGNOSTICS)
    finishRecordingServiceDiagnostics();
#endif
    realtimeEngine_.resetRecordingCapture();
    return result;
}

audio::RecordingCleanupResult JuceAudioDeviceAdapter::shutdownRecording() noexcept {
    const auto before = realtimeEngine_.recordingSnapshot();
    if (before.phase == audio::RecordingPhase::idle && !recordingWriter_) return {};
    // removeAudioCallback serialises with the final render before the non-RT
    // drain touches the ring. The adapter remains alive through this method.
    detachAudioCallback();
    static_cast<void>(realtimeEngine_.failRecording(before.session, audio::RecordingFailure::shutdown));
    serviceRecording(); // drain only frames the RT producer already published
    std::string finalizationError;
    const bool finishSucceeded = !recordingWriter_ || finalizeRecordingFile(finalizationError);
    const bool closed = finishSucceeded && !recordingWriterError_.load();
    if (recordingRecoveryMetadataAvailable_ && !recordingRecoverySessionId_.empty() &&
        !recordingRecoveryDirectory_.empty()) {
        audio::RecordingRecoveryMarker marker;
        marker.sessionId = recordingRecoverySessionId_;
        marker.classification = closed ? audio::RecordingRecoveryClass::closedUncommitted
                                       : audio::RecordingRecoveryClass::incomplete;
        marker.temporaryName = recordingTemporaryPath_.filename();
        marker.publishedName = recordingPublishedPath_.filename();
        marker.layout = before.layout;
        marker.deviceSampleRate = before.deviceSampleRate.isValid()
                                      ? before.deviceSampleRate : deviceSampleRate_;
        marker.acceptedFrames = before.acceptedDeviceFrames;
        std::string ignored;
        static_cast<void>(audio::writeRecordingRecoveryMarker(recordingRecoveryDirectory_, marker, ignored));
    }
    auto result = discardRecordingWithDiagnostics(
        true, closed ? "Recording cancelled during application shutdown" : finalizationError);
    for (auto& artifact : result.retainedArtifacts) {
        if (closed && artifact.classification == audio::RecordingRecoveryClass::temporary) {
            artifact.classification = audio::RecordingRecoveryClass::closedUncommitted;
            artifact.recoverable = true;
        }
    }
    return result;
}

bool JuceAudioDeviceAdapter::discardRecording(bool removePublished) noexcept {
    return discardRecordingWithDiagnostics(removePublished).clean();
}

void JuceAudioDeviceAdapter::confirmRecordingCommit() noexcept {
    finishRecordingWriter();
    recordingWriter_.reset();
    recordingFile_.reset();
    // See discardRecording: the successfully published final remains valid and
    // its hidden temporary is retained rather than deleted by pathname.
    recordingTemporaryPath_.clear();
    recordingPublishedPath_.clear();
    recordingTemporaryIdentity_.reset();
    recordingPublishedIdentity_.reset();
    recordingWriterError_ = nullptr;
    recordingRecoverySessionId_.clear();
    recordingRecoveryDirectory_.clear();
    recordingRecoveryMetadataAvailable_ = false;
    recordingRecoveryWarning_.clear();
#if defined(VITADAW_RECORDING_SERVICE_DIAGNOSTICS)
    finishRecordingServiceDiagnostics();
#endif
    realtimeEngine_.resetRecordingCapture();
}

#if defined(VITADAW_RECORDING_SERVICE_DIAGNOSTICS)
void JuceAudioDeviceAdapter::announceRecordingServiceDiagnostics() noexcept {
    if (recordingServiceDiagnosticsAnnounced_) return;
    recordingServiceDiagnosticsAnnounced_ = true;
    recordingServiceStallPlan_ = parseRecordingServiceStallPlan(
        std::getenv("VITADAW_DIAG_SERVICE_STALLS_MS"),
        std::getenv("VITADAW_DIAG_SERVICE_STALL_FIRST_MS"),
        std::getenv("VITADAW_DIAG_SERVICE_STALL_SPACING_MS"));
    try {
        juce::String plan;
        if (!recordingServiceStallPlan_.valid) {
            plan = "INVALID - ignored, no stall will be injected";
        } else if (recordingServiceStallPlan_.count == 0) {
            plan = "none";
        } else {
            for (std::size_t index = 0; index < recordingServiceStallPlan_.count; ++index)
                plan << (index == 0 ? "" : ",")
                     << static_cast<int>(recordingServiceStallPlan_.stallsMs[index]);
            plan << " ms, first after "
                 << static_cast<int>(recordingServiceStallPlan_.firstAfterMs)
                 << " ms, spacing "
                 << static_cast<int>(recordingServiceStallPlan_.spacingMs) << " ms";
        }
        logRecordingServiceDiagnostics(
            "DEVELOPMENT BUILD - service-latency diagnostics enabled; stall plan: " +
            plan + "; summaries appended to " +
            recordingServiceDiagnosticsFile().getFullPathName());
    } catch (...) {
    }
}

void JuceAudioDeviceAdapter::beginRecordingServiceDiagnostics(
    RecordingServiceDiagnostics::Clock::time_point requested,
    const audio::RecordingRequest& request) noexcept {
    JUCE_ASSERT_MESSAGE_THREAD
    announceRecordingServiceDiagnostics();
    recordingServiceDiagnostics_.begin(requested, request.session,
                                       request.placement.deviceSampleRate.hertz(),
                                       request.placement.deviceBufferFrames,
                                       1.0 / expectedRecordingServiceRateHz);
    recordingServiceStalls_.begin(recordingServiceStallPlan_);
}

void JuceAudioDeviceAdapter::observeRecordingService(
    const audio::RecordingSnapshot& snapshot) noexcept {
    if (!recordingServiceDiagnostics_.accepting()) return;
    JUCE_ASSERT_MESSAGE_THREAD
    using Clock = RecordingServiceDiagnostics::Clock;
    if (snapshot.phase == audio::RecordingPhase::capturing) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now() - recordingServiceDiagnostics_.anchor());
        if (const auto stall = recordingServiceStalls_.take(elapsed); stall != 0) {
            // Development-only stall of the UI timer. The worker keeps
            // draining the ring. The callback never calls serviceRecording().
            std::this_thread::sleep_for(std::chrono::milliseconds(stall));
            recordingServiceDiagnostics_.recordInjectedStall();
        }
    }
    // This gap now quantifies UI supervision latency only. Writer backlog
    // and capture drops are independent ring telemetry counters.
    recordingServiceDiagnostics_.recordService(Clock::now(), snapshot.phase,
                                               snapshot.failure);
}

void JuceAudioDeviceAdapter::finishRecordingServiceDiagnostics() noexcept {
    const auto ending = recordingSnapshot();
    const auto summary = recordingServiceDiagnostics_.finish(
        realtimeEngine_.recordingTelemetry(), ending.phase, ending.failure);
    if (!summary) return;
    // Formatting and the single append happen after the take has ended, so
    // they cannot perturb the interval they report.
    try {
        const juce::String text{formatRecordingServiceSummary(*summary)};
        logRecordingServiceDiagnostics("take finished\n" + text);
        const auto file = recordingServiceDiagnosticsFile();
        static_cast<void>(file.getParentDirectory().createDirectory());
        static_cast<void>(file.appendText(
            juce::Time::getCurrentTime().toISO8601(true) + "\n" + text + "\n"));
    } catch (...) {
        // Diagnostics must never disturb take cleanup.
    }
}
#endif

void JuceAudioDeviceAdapter::audioDeviceIOCallbackWithContext(
    const float* const* input, int inputChannels,
    float* const* output, int outputChannels, int frames,
    const juce::AudioIODeviceCallbackContext& context) noexcept {
    const audio::ConstAudioBlockView inputBlock{
        input, static_cast<std::size_t>(std::max(0, inputChannels)),
        static_cast<std::size_t>(std::max(0, frames))};
    const audio::AudioBlockView outputBlock{
        output, static_cast<std::size_t>(std::max(0, outputChannels)),
        static_cast<std::size_t>(std::max(0, frames))};
    if (loopbackProbe_.active()) {
        loopbackProbe_.processBlock(inputBlock, outputBlock);
        return;
    }
    // Copy the callback-scoped timestamp; never retain JUCE's pointer.
    const auto hostTime = context.hostTimeNs != nullptr
        ? std::optional<std::uint64_t>{*context.hostTimeNs} : std::nullopt;
    realtimeEngine_.processBlock(inputBlock, outputBlock, deviceSampleRate_, hostTime);
    // Audition is output-only, after capture and project rendering.
    midiPreview_.render(outputBlock,deviceSampleRate_.hertz());
    listening_.listen(output, outputChannels, frames, deviceSampleRate_.hertz());
}

void JuceAudioDeviceAdapter::audioDeviceAboutToStart(juce::AudioIODevice* device) noexcept {
    midiPreview_.invalidate();
    deviceSampleRate_ = timeline::SampleRate{
        device != nullptr ? device->getCurrentSampleRate() : 0.0};
    if (deviceSampleRate_.isValid()) {
        pendingLifecycleEvent_.store(PendingLifecycleEvent::none, std::memory_order_release);
        // JUCE also invokes this synchronously when merely adding a callback.
        // It only enters "initializing"; actual processing is confirmed by
        // isPlaying() after registration or by callback entry.
        if (preserveTransportDuringRegistration_.load(std::memory_order_acquire))
            realtimeEngine_.deviceInitialisingPreservingTransport();
        else
            realtimeEngine_.deviceInitialising();
    } else {
        realtimeEngine_.deviceError();
    }
}

void JuceAudioDeviceAdapter::audioDeviceStopped() noexcept {
    midiPreview_.invalidate();
    if (preserveTransportDuringRegistration_.load(std::memory_order_acquire))
        realtimeEngine_.deviceInitialisingPreservingTransport();
    // An uncontrolled stop is consumed by pollDeviceLifecycle() on the
    // serialised control side.  This callback must not mutate demand or RT
    // state because JUCE does not give it a general control-thread contract.
    if (!suppressLifecycleNotification_.load(std::memory_order_acquire)) {
        listening_.invalidate();
        pendingLifecycleEvent_.store(PendingLifecycleEvent::stopped,
                                     std::memory_order_release);
    }
}

void JuceAudioDeviceAdapter::audioDeviceError(const juce::String&) {
    listening_.invalidate();
    midiPreview_.invalidate();
    // This callback can run on an unspecified JUCE thread. Publish only a
    // bounded event; all optional/demand cleanup happens in polling.
    pendingLifecycleEvent_.store(PendingLifecycleEvent::error,
                                 std::memory_order_release);
}

void JuceAudioDeviceAdapter::changeListenerCallback(juce::ChangeBroadcaster* source) {
    if (source == &deviceManager_ && changeListenerRegistered_) {
        refreshState();
    }
}

void JuceAudioDeviceAdapter::closeDevice(bool publishClosedState) noexcept {
    lastRoute_.reset();
    reconnectPending_ = false;
    detachAudioCallback();
    if (changeListenerRegistered_) {
        deviceManager_.removeChangeListener(this);
        changeListenerRegistered_ = false;
    }
    suppressLifecycleNotification_.store(true, std::memory_order_release);
    deviceManager_.closeAudioDevice();
    suppressLifecycleNotification_.store(false, std::memory_order_release);
    // beginDeviceReinitialisation() uses closeDevice(false) as its controlled
    // quiescent handoff.  Preserve the demand there so a successful restart
    // can rearm Monitoring; a real close/loss always uses the full close path.
    if (publishClosedState) clearMonitoringDemandForLoss();
    if (publishClosedState) {
        certifiedDeviceSampleRate_ = {};
        certifiedDeviceBufferSize_ = 0;
        certifiedDevice_ = nullptr;
        invalidateDeviceLatencyReadModel();
    }
    realtimeEngine_.deviceUnavailable();
    if (publishClosedState) {
        realtimeEngine_.releasePreparedReferences();
        reclaimAcknowledgedProjects();
        preparedProject_.reset();
        preparedTemporalContext_.reset();
        projectSampleRate_ = {};
        configureRealtimeEngine();
        stateModel_.markClosed();
        publishState();
    }
}

void JuceAudioDeviceAdapter::refreshState() {
    auto* device = deviceManager_.getCurrentAudioDevice();
    if (device != nullptr && callbackRegistered_ && device->isPlaying()) {
        realtimeEngine_.deviceConsumerStarted();
    }
    if (device == nullptr || !callbackRegistered_ || !device->isPlaying() ||
        realtimeEngine_.deviceState() !=
            audio::DeviceProcessingState::operational) {
        const auto previous = stateModel_.state();
        const auto diagnostic = previous.status == audio::AudioDeviceStatus::error &&
                !previous.errorMessage.empty()
            ? previous.errorMessage
            : std::string{"No operational audio output device"};
        stateModel_.markError(diagnostic);
        invalidateDeviceLatencyReadModel(diagnostic);
        publishState();
        return;
    }
    rememberCertifiedRoute(*device);
    audio::AudioDeviceInfo info;
    info.inputDeviceName = deviceManager_.getAudioDeviceSetup().inputDeviceName.toStdString();
    info.outputDeviceName = device->getName().toStdString();
    info.sampleRate = device->getCurrentSampleRate();
    info.bufferSizeFrames =
        static_cast<std::uint32_t>(device->getCurrentBufferSizeSamples());
    info.availableOutputChannels =
        static_cast<std::uint32_t>(device->getOutputChannelNames().size());
    refreshDeviceLatencyReadModel();
    info.availableInputChannels = static_cast<std::uint32_t>(
        deviceLatencyReadModel_.inputChannelNames.size());
    stateModel_.markActive(std::move(info));
    publishState();
}

void JuceAudioDeviceAdapter::invalidateDeviceLatencyReadModel(std::string errorMessage) {
    deviceLatencyReadModel_ = {};
    deviceLatencyReadModel_.lastBufferChangeError = std::move(errorMessage);
}

void JuceAudioDeviceAdapter::refreshDeviceLatencyReadModel() {
    auto* device = deviceManager_.getCurrentAudioDevice();
    if (device == nullptr || device != certifiedDevice_ || !device->isOpen()) {
        invalidateDeviceLatencyReadModel();
        return;
    }
    const auto sampleRate = device->getCurrentSampleRate();
    const auto buffer = device->getCurrentBufferSizeSamples();
    if (!std::isfinite(sampleRate) || sampleRate <= 0.0 || buffer <= 0 ||
        timeline::SampleRate{sampleRate} != certifiedDeviceSampleRate_ ||
        static_cast<std::size_t>(buffer) != certifiedDeviceBufferSize_) {
        invalidateDeviceLatencyReadModel();
        return;
    }

    audio::DeviceLatencyReadModel model;
    model.configurationAvailable = true;
    model.confirmedBufferSizeFrames = static_cast<std::uint32_t>(buffer);
    model.sampleRateHz = sampleRate;
    const auto inputNames = discoverAvailableInputChannelNames();
    const auto outputNames = device->getOutputChannelNames();
    model.inputChannelNames.reserve(static_cast<std::size_t>(inputNames.size()));
    model.outputChannelNames.reserve(static_cast<std::size_t>(outputNames.size()));
    for (const auto& name : inputNames)
        model.inputChannelNames.push_back(name.toStdString());
    for (const auto& name : outputNames)
        model.outputChannelNames.push_back(name.toStdString());
    const auto sizes = device->getAvailableBufferSizes();
    for (const auto size : sizes) {
        if (size > 0 && static_cast<std::uint64_t>(size) <=
                            std::numeric_limits<std::uint32_t>::max())
            model.supportedBufferSizeFrames.push_back(static_cast<std::uint32_t>(size));
    }
    std::sort(model.supportedBufferSizeFrames.begin(),
              model.supportedBufferSizeFrames.end());
    model.supportedBufferSizeFrames.erase(
        std::unique(model.supportedBufferSizeFrames.begin(),
                    model.supportedBufferSizeFrames.end()),
        model.supportedBufferSizeFrames.end());

    const auto milliseconds = [sampleRate](std::uint32_t frames)
        -> std::optional<double> {
        const auto result = static_cast<double>(frames) / sampleRate * 1000.0;
        return std::isfinite(result) ? std::optional<double>{result} : std::nullopt;
    };
    if (!device->getActiveInputChannels().isZero()) {
        const auto latency = device->getInputLatencyInSamples();
        if (latency >= 0) {
            model.inputLatencyFrames = static_cast<std::uint32_t>(latency);
            model.inputLatencyMilliseconds = milliseconds(*model.inputLatencyFrames);
        }
    }
    if (!device->getActiveOutputChannels().isZero()) {
        const auto latency = device->getOutputLatencyInSamples();
        if (latency >= 0) {
            model.outputLatencyFrames = static_cast<std::uint32_t>(latency);
            model.outputLatencyMilliseconds = milliseconds(*model.outputLatencyFrames);
        }
    }
    if (model.inputLatencyFrames && model.outputLatencyFrames) {
        const auto total = static_cast<std::uint64_t>(*model.inputLatencyFrames) +
                           static_cast<std::uint64_t>(*model.outputLatencyFrames);
        const auto estimate = static_cast<double>(total) / sampleRate * 1000.0;
        if (std::isfinite(estimate))
            model.estimatedMonitoringLatencyMilliseconds = estimate;
    }
    deviceLatencyReadModel_ = std::move(model);
}

juce::StringArray
JuceAudioDeviceAdapter::discoverAvailableInputChannelNames() {
    auto* current = deviceManager_.getCurrentAudioDevice();
    if (current == nullptr) return {};
    auto names = current->getInputChannelNames();
    if (!names.isEmpty()) return names;

    // An output-only AudioDeviceManager setup may expose no input channels on
    // its current device object even though the selected device type has a
    // physical input device. Probe capability without opening it or changing
    // the productive setup; Monitoring remains a separate manual demand.
    auto* type = deviceManager_.getCurrentDeviceTypeObject();
    if (type == nullptr) return {};
    const auto inputDevices = type->getDeviceNames(true);
    if (inputDevices.isEmpty()) return {};
    const auto setup = deviceManager_.getAudioDeviceSetup();
    auto inputDeviceName = setup.inputDeviceName;
    if (inputDeviceName.isEmpty() || !inputDevices.contains(inputDeviceName)) {
        const auto index = type->getDefaultDeviceIndex(true);
        if (index < 0 || index >= inputDevices.size()) return {};
        inputDeviceName = inputDevices[index];
    }
    const auto outputDevices = type->getDeviceNames(false);
    auto outputDeviceName = setup.outputDeviceName;
    if (outputDeviceName.isEmpty() || !outputDevices.contains(outputDeviceName)) {
        const auto index = type->getDefaultDeviceIndex(false);
        if (index >= 0 && index < outputDevices.size())
            outputDeviceName = outputDevices[index];
    }
    try {
        std::unique_ptr<juce::AudioIODevice> capability{
            type->createDevice(outputDeviceName, inputDeviceName)};
        if (capability != nullptr)
            names = capability->getInputChannelNames();
    } catch (...) {
        return {};
    }
    return names;
}

void JuceAudioDeviceAdapter::publishState() {
    if (stateChangedCallback_) {
        stateChangedCallback_(stateModel_.state());
    }
}

void JuceAudioDeviceAdapter::detachAudioCallback(bool preserveTransport) noexcept {
    if (callbackRegistered_) {
        // removeAudioCallback serialises against the last render. Its stopped
        // notification must not erase the checkpoint we read AFTER removal.
        preserveTransportDuringRegistration_.store(preserveTransport, std::memory_order_release);
        suppressLifecycleNotification_.store(true, std::memory_order_release);
        deviceManager_.removeAudioCallback(this);
        suppressLifecycleNotification_.store(false, std::memory_order_release);
        preserveTransportDuringRegistration_.store(false, std::memory_order_release);
        callbackRegistered_ = false;
    }
}

void JuceAudioDeviceAdapter::attachAudioCallback(bool preserveTransport) {
    if (!callbackRegistered_ && deviceManager_.getCurrentAudioDevice() != nullptr) {
        preserveTransportDuringRegistration_.store(preserveTransport,
                                                    std::memory_order_release);
        try {
            deviceManager_.addAudioCallback(this);
        } catch (...) {
            preserveTransportDuringRegistration_.store(false,
                                                        std::memory_order_release);
            throw;
        }
        preserveTransportDuringRegistration_.store(false,
                                                    std::memory_order_release);
        callbackRegistered_ = true;
        auto* device = deviceManager_.getCurrentAudioDevice();
        if (device != nullptr && device->isPlaying() && deviceSampleRate_.isValid()) {
            realtimeEngine_.deviceConsumerStarted();
        }
    }
}

void JuceAudioDeviceAdapter::configureRealtimeEngine() noexcept {
    if (preparedProject_ == nullptr || preparedProject_->processing == nullptr) {
        realtimeEngine_.configure({projectSampleRate_, {}, {}, {}, false});
        if (auto* device = deviceManager_.getCurrentAudioDevice(); device != nullptr &&
            device->getCurrentBufferSizeSamples() > 0 &&
            !realtimeEngine_.prepareDeviceBlockCapacity(
                static_cast<std::size_t>(device->getCurrentBufferSizeSamples()))) {
            realtimeEngine_.deviceError();
            return;
        }
        if (deviceSampleRate_.isValid() && !realtimeEngine_.prepareLegacyDeviceRate(deviceSampleRate_))
            realtimeEngine_.deviceError();
        static_cast<void>(realtimeEngine_.configureTemporalContext(
            preparedTemporalContext_.get()));
        return;
    }
    realtimeEngine_.configure(preparedProject_->processing->plan,
                              preparedProject_->processing->runtime);
    static_cast<void>(realtimeEngine_.configureTemporalContext(
        preparedTemporalContext_.get()));
}

bool JuceAudioDeviceAdapter::prepareProjectPlan(
    PreparedProject& candidate,
    const audio::ProcessingPlanSpecification& specification,
    std::string& errorMessage) {
    auto effectiveSpecification = specification;
    effectiveSpecification.processingSampleRate =
        deviceSampleRate_.isValid() ? deviceSampleRate_
                                    : specification.projectSampleRate;
    effectiveSpecification.processingMode =
        processors::ProcessingMode::realtime;
    candidate.resources.erase(
        std::remove_if(candidate.resources.begin(), candidate.resources.end(),
                       [&effectiveSpecification](const auto& resource) {
                           return std::none_of(
                               effectiveSpecification.sources.begin(),
                               effectiveSpecification.sources.end(),
                               [&resource](const auto& source) {
                                   return source.id == resource.id;
                               });
                       }),
        candidate.resources.end());
    std::vector<audio::PreparedSourceView> sources;
    sources.reserve(effectiveSpecification.sources.size());
    for (const auto& sourceSpecification : effectiveSpecification.sources) {
        const auto resource = std::find_if(
            candidate.resources.begin(), candidate.resources.end(),
            [id = sourceSpecification.id](const auto& candidateResource) {
                return candidateResource.id == id;
            });
        if (resource == candidate.resources.end() || resource->audio == nullptr) {
            errorMessage = "Project source has no prepared PCM resource";
            return false;
        }
        const auto& source = *resource->audio;
        audio::PreparedSourceView view;
        view.id = sourceSpecification.id;
        view.channelCount = static_cast<std::uint32_t>(
            source.samples.getNumChannels());
        view.frameCount = {static_cast<std::uint64_t>(
            source.samples.getNumSamples())};
        view.sampleRate = source.sourceSampleRate;
        view.layout = sourceSpecification.layout;
        for (std::size_t channel = 0; channel < view.channelCount; ++channel) {
            view.channels[channel] =
                source.samples.getReadPointer(static_cast<int>(channel));
        }
        sources.push_back(view);
    }
    // The plan owns all callback scratch, including Monitoring's alias-safe
    // staging.  Bind its capacity to the current device buffer while the
    // callback is quiescent so a controlled buffer-size change never asks RT
    // to resize storage.
    std::size_t blockCapacity = audio::defaultProcessingBlockCapacity;
    if (auto* device = deviceManager_.getCurrentAudioDevice(); device != nullptr &&
        device->getCurrentBufferSizeSamples() > 0) {
        blockCapacity = static_cast<std::size_t>(device->getCurrentBufferSizeSamples());
    }
    auto prepared = audio::prepareProcessingPlanFromSources(
        effectiveSpecification, sources, blockCapacity);
    if (!prepared.success()) {
        errorMessage = std::move(prepared.errorMessage);
        return false;
    }
    candidate.specification = std::move(effectiveSpecification);
    candidate.processing = std::move(prepared.prepared);
    return true;
}

bool JuceAudioDeviceAdapter::reprepareForCurrentDevice(
    std::string& errorMessage) {
    // This entire operation runs with the callback quiescent. Preparation and
    // certification do not touch the live owners, clock, policies or revision.
    auto* currentDevice = deviceManager_.getCurrentAudioDevice();
    if (currentDevice != nullptr) {
        deviceSampleRate_ = timeline::SampleRate{currentDevice->getCurrentSampleRate()};
    }
    if (!deviceSampleRate_.isValid() ||
        (currentDevice != nullptr && currentDevice->getCurrentBufferSizeSamples() <= 0)) {
        errorMessage = "The current audio device configuration is invalid";
        return false;
    }
    const auto rate = projectSampleRate_.isValid() ? projectSampleRate_ : deviceSampleRate_;
    const auto checkpoint = realtimeEngine_.temporalCheckpoint();
    std::unique_ptr<PreparedProject> project;
    if (preparedProject_) {
        project = std::make_unique<PreparedProject>();
        project->resources = preparedProject_->resources;
        if (!prepareProjectPlan(*project, preparedProject_->specification, errorMessage)) return false;
    }
    std::unique_ptr<audio::PreparedTemporalContext> temporal;
    if (preparedTemporalContext_) {
        auto result = audio::prepareTemporalContext(preparedTemporalContext_->documentMap,
            preparedTemporalContext_->loop
                ? std::optional<musical::MusicalLoopRange>{preparedTemporalContext_->loop->musical}
                : std::nullopt,
            rate, deviceSampleRate_, preparedTemporalContext_->revision);
        if (!result.success()) { errorMessage = std::move(result.errorMessage); return false; }
        temporal = std::move(result.prepared);
    }
    const auto format = temporal ? temporal->exactClock
        : audio::exact::clockForPreparation(rate.hertz(), deviceSampleRate_.hertz());
    audio::exact::ProjectPhase certificate;
    if ((project && !audio::processingPlanSupportsClock(project->processing->plan, format)) ||
        !certificate.installPreparedFormat(format) ||
        !certificate.restore({{checkpoint.clock.position.value, checkpoint.clock.phase}})) {
        errorMessage = "Audio configuration cannot preserve the current fractional position; return to the project origin before changing sample rate";
        return false;
    }
    // No fallible preparation below. Retire ALL raw views while both old owners
    // still live; locals retain them until the new configuration is installed.
    realtimeEngine_.releasePreparedReferences();
    preparedProject_.swap(project);
    preparedTemporalContext_.swap(temporal);
    projectSampleRate_ = rate;
    configureRealtimeEngine();
    if (!realtimeEngine_.monitoringStagingPrepared()) {
        errorMessage = "Monitoring staging could not be prepared for the audio device buffer";
        return false;
    }
    const auto restored = realtimeEngine_.restoreTemporalCheckpoint(checkpoint);
    jassert(restored);
    static_cast<void>(restored);
    // Only a controlled and successful reprepare may preserve Monitoring.
    // Device error/stopped/close paths clear the demand before reaching here.
    realtimeEngine_.restoreInputMonitoringAfterControlledReconfigure(
        monitoringInputDemand_);
    if (auto* device = deviceManager_.getCurrentAudioDevice()) {
        certifiedDeviceSampleRate_ = timeline::SampleRate{device->getCurrentSampleRate()};
        certifiedDeviceBufferSize_ = static_cast<std::size_t>(
            std::max(0, device->getCurrentBufferSizeSamples()));
        certifiedDevice_ = device;
        ++certifiedDeviceGeneration_;
        if (certifiedDeviceGeneration_ == 0) ++certifiedDeviceGeneration_;
    } else {
        certifiedDeviceSampleRate_ = {};
        certifiedDeviceBufferSize_ = 0;
        certifiedDevice_ = nullptr;
    }
    return true;
}

void JuceAudioDeviceAdapter::reclaimAcknowledgedProjects() noexcept {
    const auto acknowledged = realtimeEngine_.acknowledgedLivePlan();
    for (auto& owner : retiredProjects_)
        if (owner.project && owner.ticket <= acknowledged) owner.project.reset();
}

bool JuceAudioDeviceAdapter::commitPreparedProject(
    std::unique_ptr<PreparedProject>& candidate,
    audio::AudioFileCommitAction modelCommit,
    bool preserveTransport) noexcept {
    if (candidate == nullptr || candidate->processing == nullptr ||
        !modelCommit.isValid()) {
        return false;
    }
    const auto& plan = candidate->processing->plan;
    if (preparedTemporalContext_ &&
        (preparedTemporalContext_->projectSampleRate != plan.projectSampleRate ||
         preparedTemporalContext_->deviceSampleRate != plan.stereoProcessingFormat.sampleRate ||
         !audio::processingPlanSupportsClock(plan, preparedTemporalContext_->exactClock)))
        return false;
    // A controlled shutdown can retain a running clock with no consumer.
    // In that narrow case a queued graph would have no one to acknowledge
    // it. Keep the clock and its exact pending wrap via the checkpoint path.
    const bool quiescent = !callbackRegistered_ &&
        realtimeEngine_.deviceState() == audio::DeviceProcessingState::initializing;
    if (preserveTransport && !quiescent && (realtimeEngine_.transportSnapshot().playing ||
                                            realtimeEngine_.projectedTransportSnapshot().playing)) {
        // A running consumer can also be the portable/manual callback. Never
        // detach, query a mutable clock checkpoint or reset command generation.
        reclaimAcknowledgedProjects();
        const auto free = std::find_if(retiredProjects_.begin(), retiredProjects_.end(),
            [](const auto& owner) { return !owner.project; });
        if (free == retiredProjects_.end()) return false;
        const auto ticket = realtimeEngine_.tryPublishLivePlan(
            *candidate->processing, preparedProject_ ? &preparedProject_->specification : nullptr,
            candidate->specification);
        if (!ticket) return false;

        // Publication cannot fail from here. The candidate already owns all
        // storage. Only the producer moves owners and commits the document.
        free->ticket = ticket;
        free->project = std::move(preparedProject_);
        preparedProject_ = std::move(candidate);
        masterMix_ = preparedProject_->specification.masterMix;
        modelCommit.execute();
        return true;
    }
    const auto callbackWasRegistered = callbackRegistered_;
    detachAudioCallback(true);
    const auto checkpoint = realtimeEngine_.temporalCheckpoint();
    if (preserveTransport) {
        audio::exact::ProjectPhase certificate;
        const auto format = preparedTemporalContext_ ? preparedTemporalContext_->exactClock
                                                    : candidate->processing->plan.exactClock;
        if (!audio::processingPlanSupportsClock(candidate->processing->plan, format) ||
            !certificate.installPreparedFormat(format) ||
            !certificate.restore({{checkpoint.clock.position.value, checkpoint.clock.phase}})) {
            if (callbackWasRegistered) {
                try { attachAudioCallback(true); }
                catch (...) { realtimeEngine_.deviceErrorPreservingTransport(); }
            }
            return false;
        }
    }
    preparedProject_.swap(candidate);
    projectSampleRate_ = preparedProject_->specification.projectSampleRate;
    masterMix_ = preparedProject_->specification.masterMix;
    configureRealtimeEngine();
    // Installing a project plan deliberately reconfigures the RT engine while
    // the callback is detached.  That reset is not a device/input loss: the
    // already-open physical route remains valid, and Monitoring's independent
    // control-side demand must therefore be restored after a successful plan
    // commit (including recording finalization).
    realtimeEngine_.restoreInputMonitoringAfterControlledReconfigure(
        monitoringInputDemand_);
    if (preserveTransport)
        realtimeEngine_.restoreTemporalCheckpoint(checkpoint);
    modelCommit.execute();
    if (callbackWasRegistered) {
        try {
            attachAudioCallback(preserveTransport);
        } catch (...) {
            realtimeEngine_.deviceError();
            pendingLifecycleEvent_.store(PendingLifecycleEvent::error,
                                         std::memory_order_release);
        }
    }
    return true;
}

std::size_t JuceAudioDeviceAdapter::preparedBytes() const noexcept {
    std::size_t bytes{};
    if (preparedProject_ == nullptr) {
        return bytes;
    }
    for (const auto& track : preparedProject_->resources) {
        bytes += static_cast<std::size_t>(track.audio->samples.getNumChannels()) *
                 static_cast<std::size_t>(track.audio->samples.getNumSamples()) *
                 sizeof(float);
    }
    return bytes;
}

} // namespace vitadaw::platform::juce_adapter
