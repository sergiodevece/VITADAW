#pragma once

#include "vitadaw/audio/AudioPreparationPolicy.h"
#include "vitadaw/audio/RecordingRecovery.h"
#include "vitadaw/platform/files/PcmExportEncoding.h"
#include "vitadaw/platform/files/RecordingMediaIO.h"
#include "vitadaw/platform/files/ProjectFileIO.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#if defined(__APPLE__)
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace vitadaw::platform::files::capture_recovery {

struct Part {
    std::filesystem::path folder;
    std::string source, marker;
    std::uint64_t device{}, inode{}, bytes{}, frames{};
    std::int64_t modified{}, nanos{}, changed{}, changedNanos{};
    std::uint32_t rate{}, channels{};
    std::optional<media::MediaFingerprint> fingerprint;
    bool operator==(const Part&) const = default;
};
struct Result {
    std::vector<Part> candidates;
    std::filesystem::path output;
    std::string error;
};

#ifdef __APPLE__
namespace detail {
struct Descriptor {
    explicit Descriptor(int descriptor) : fd(descriptor) {}
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    ~Descriptor() { if (fd >= 0) ::close(fd); }
    int fd;
};
inline bool regular(int fd, struct stat& st) {
    return fd >= 0 && !::fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0;
}
inline bool readExact(int fd, void* dst, std::size_t count) {
    auto* p = static_cast<std::byte*>(dst);
    while (count != 0) {
        const auto n = ::read(fd, p, count);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        count -= static_cast<std::size_t>(n);
    }
    return true;
}
constexpr int readFlags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
inline std::optional<Part> inspect(int root, const std::filesystem::path& directory,
                                  const std::string& markerName, Descriptor& source, bool publishedTake = false) {
    // All reads remain relative to one directory descriptor. Neither a marker
    // nor the hidden source can follow a symlink outside the authorized folder.
    const std::string suffix = publishedTake ? "-published.recovery" : "-temporary.recovery";
    if (!markerName.starts_with(".vitadaw-recording-") ||
        !markerName.ends_with(suffix) ||
        markerName.find('/') != std::string::npos ||
        markerName.find('\0') != std::string::npos) return {};
    Descriptor marker{::openat(root, markerName.c_str(), readFlags)};
    struct stat st{};
    if (!regular(marker.fd, st) || st.st_size > static_cast<off_t>(audio::maximumRecordingRecoveryMarkerBytes)) return {};
    std::string bytes(static_cast<std::size_t>(st.st_size), '\0');
    if (!readExact(marker.fd, bytes.data(), bytes.size()) || bytes.find('\0') != std::string::npos) return {};
    const auto parsed = audio::parseRecordingRecoveryMarker(bytes).marker;
    const auto kind = publishedTake ? audio::RecordingRecoveryClass::publishedFinal
                                    : audio::RecordingRecoveryClass::temporary;
    if (!parsed || parsed->classification != kind ||
        markerName != ".vitadaw-recording-" + parsed->sessionId + suffix ||
        parsed->temporaryName.has_parent_path() || parsed->publishedName.has_parent_path() ||
        !parsed->deviceSampleRate.isValid()) return {};
    const auto name = (publishedTake ? parsed->publishedName : parsed->temporaryName).string();
    if (publishedTake) {
        if (!name.starts_with("Recording ") || !name.ends_with(".wav") || !parsed->fingerprint)
            return {};
    } else if (!name.starts_with(".Recording ") || !name.ends_with(".part.wav")) return {};
    source.fd = ::openat(root, name.c_str(), readFlags);
    if (!regular(source.fd, st) || st.st_size <= 104 || st.st_size > UINT32_MAX) return {};
    // Published takes retain the same inode as their hidden safety link.
    struct stat published{};
    if (!publishedTake && !parsed->publishedName.empty() &&
        !::fstatat(root, parsed->publishedName.c_str(), &published, AT_SYMLINK_NOFOLLOW) &&
        published.st_dev == st.st_dev && published.st_ino == st.st_ino) return {};
    // Recognize only our exact JUCE padded float32 format. Ignore the two
    // length fields which may be zero, stale or torn after an interruption.
    std::array<std::byte,104> header{};
    if (!readExact(source.fd, header.data(), header.size())) return {};
    if (std::memcmp(header.data(), "RIFF", 4) ||
        std::memcmp(header.data()+8, "WAVEJUNK\x34\0\0\0", 12)) return {};
    std::uint32_t rate{};
    std::memcpy(&rate, header.data()+84, 4);
    if (rate == 0 || double(rate) != parsed->deviceSampleRate.hertz()) return {};
    const auto channels = media::channelCount(parsed->layout);
    constexpr PcmExportFormat format{false,4};
    const auto frames = (static_cast<std::uint64_t>(st.st_size)-104)/(channels*4);
    if (!format.fits(frames, channels, rate)) return {};
    if (publishedTake && (parsed->acceptedFrames.value != frames ||
        parsed->fingerprint->fileSizeBytes != static_cast<std::uint64_t>(st.st_size))) return {};
    const auto canonical = format.header(rate,channels,static_cast<std::uint32_t>(frames*channels*4));
    if (std::memcmp(header.data()+72, canonical.data()+12, 28)) return {};
    return Part{directory,name,markerName,static_cast<std::uint64_t>(st.st_dev),st.st_ino,
        static_cast<std::uint64_t>(st.st_size),frames,st.st_mtimespec.tv_sec,st.st_mtimespec.tv_nsec,
        st.st_ctimespec.tv_sec,st.st_ctimespec.tv_nsec,rate,channels,parsed->fingerprint};
}
} // namespace detail
#endif

inline Result scan(const std::filesystem::path& folder, bool publishedTakes = false) {
    Result result;
#ifdef __APPLE__
    using namespace detail;
    if (!folder.is_absolute()) return {{}, {}, "Choose the project's Audio folder."};
    Descriptor dir{::open(folder.c_str(), readFlags | O_DIRECTORY)};
    if (dir.fd < 0) return {{}, {}, "Cannot open the selected audio folder."};
    struct Enumeration {
        DIR* handle;
        ~Enumeration() { ::closedir(handle); }
    };
    auto* handle = ::fdopendir(dir.fd);
    if (!handle) return {{}, {}, "Cannot read this folder."};
    dir.fd = -1;
    Enumeration entries{handle};
    std::size_t count{};
    for (;;) {
        errno = 0;
        const auto* entry = ::readdir(handle);
        if (!entry) {
            if (errno) result.error = "Unable to finish reading the selected folder.";
            break;
        }
        if (++count > 4096 || result.candidates.size() >= 256)
            return {{}, {}, "Too many entries for a safe scan. Use a smaller copy of the Audio folder."};
        Descriptor source{-1};
        if (auto part = inspect(::dirfd(handle),folder,entry->d_name,source,publishedTakes))
            result.candidates.push_back(std::move(*part));
    }
    std::sort(result.candidates.begin(), result.candidates.end(),
              [](const auto& a, const auto& b){ return a.modified > b.modified; });
    if (result.candidates.empty() && result.error.empty())
        result.error = publishedTakes
            ? "No recorded Studio originals with published metadata found in this folder."
            : "No unpublished Studio WAV with matching recovery metadata found in this folder.";
#else
    (void)folder; (void)publishedTakes;
    result.error = "Recording recovery requires macOS.";
#endif
    return result;
}

// Do not hash the entire recording library. The selected original alone is
// checked against its publication identity and SHA before Finder reveals it.
inline Result locateOriginal(const Part& part) {
#ifdef __APPLE__
    using namespace detail;
    if (!part.folder.is_absolute() || !part.fingerprint) return {{}, {}, "Invalid original."};
    Descriptor dir{::open(part.folder.c_str(), readFlags | O_DIRECTORY)};
    Descriptor source{-1}, recheck{-1};
    const auto path = part.folder / part.source;
    const FileReadIdentity identity{part.device,part.inode,part.modified,part.nanos,part.changed,part.changedNanos};
    if (dir.fd < 0 || inspect(dir.fd, part.folder, part.marker, source, true) != part ||
        !verifyFingerprint(path, *part.fingerprint, &identity).success() ||
        inspect(dir.fd, part.folder, part.marker, recheck, true) != part)
        return {{}, {}, "The take no longer matches the original recording. Check its location or a backup."};
    return {{},path,{}};
#else
    (void)part;
    return {{}, {}, "Recording lookup requires macOS."};
#endif
}

inline Result recover(const Part& part) {
#ifdef __APPLE__
    using namespace detail;
    if (!part.folder.is_absolute()) return {{}, {}, "Invalid source folder."};
    Descriptor dir{::open(part.folder.c_str(), readFlags | O_DIRECTORY)};
    Descriptor source{-1};
    if (dir.fd < 0 || inspect(dir.fd, part.folder, part.marker, source) != part)
        return {{}, {}, "The take changed. Stop recording before recovery and rescan."};
    const auto destination = "Recovered " + part.source.substr(1,part.source.size()-10) + ".wav";
    struct stat probe{};
    if (!::fstatat(dir.fd, destination.c_str(), &probe, AT_SYMLINK_NOFOLLOW) || errno != ENOENT)
        return {{}, {}, "The recovery destination already exists or is inaccessible."};
    std::error_code ec;
    const auto space = std::filesystem::space(part.folder, ec);
    if (!ec && space.available < part.bytes + 16 * 1024 * 1024)
        return {{}, {}, "Insufficient free space to copy the take."};
    const auto temp = ".vitadaw-rescue-" + audio::makeRecordingRecoverySessionId() + ".tmp";
    RecordingFileHandle output{::openat(dir.fd, temp.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW |
                                             O_EXCL | O_CREAT, 0600)};
    struct stat owned{};
    if (output.descriptor() < 0 || ::fstat(output.descriptor(), &owned))
        return {{}, {}, "Cannot create a separate recovery copy."};
    constexpr PcmExportFormat format{false,4};
    const auto length = static_cast<std::uint32_t>(part.frames*part.channels*4);
    const auto header = format.header(part.rate,part.channels,length);
    if (!output.write(header.data(),format.headerBytes(),false))
        return {{}, {}, "Unable to write the recovery header."};
    std::array<float,16384> samples;
    for (std::size_t remaining = length; remaining != 0;) {
        const auto count = std::min(remaining, sizeof(samples));
        if (!readExact(source.fd, samples.data(), count) ||
            !audio::containsOnlyFiniteSamples({samples.data(),count/sizeof(float)}) ||
            !output.write(samples.data(),count,false))
            return {{}, {}, "Damaged samples or a read/write error prevented recovery."};
        remaining -= count;
    }
    Descriptor recheck{-1};
    if (!output.sync() || !output.close() ||
        inspect(dir.fd, part.folder, part.marker, recheck) != part ||
        ::fstatat(dir.fd,temp.c_str(),&probe,AT_SYMLINK_NOFOLLOW) ||
        probe.st_ino != owned.st_ino || probe.st_dev != owned.st_dev ||
        probe.st_size != static_cast<off_t>(length) + 44 ||
        ::linkat(dir.fd,temp.c_str(),dir.fd,destination.c_str(),0) ||
        ::fstatat(dir.fd,destination.c_str(),&probe,AT_SYMLINK_NOFOLLOW) ||
        probe.st_ino != owned.st_ino || probe.st_dev != owned.st_dev)
        return {{}, {}, "Could not safely finish the copy. Original WAV preserved."};
    // Keep the hidden staging link. No deletion by path or replacement.
    if (::fsync(dir.fd)) return {{}, {}, "Copy published. Folder sync uncertain. Check the destination."};
    return {{},part.folder/destination,{}};
#else
    (void)part;
    return {{}, {}, "Recording recovery requires macOS."};
#endif
}

} // namespace vitadaw::platform::files::capture_recovery
