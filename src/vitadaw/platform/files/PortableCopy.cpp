#include "vitadaw/platform/files/PortableCopy.h"
#include "vitadaw/platform/files/ProjectFileIO.h"
#include "vitadaw/persistence/ProjectPersistence.h"
#ifdef __APPLE__
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace vitadaw::platform::files {
namespace {
namespace fs = std::filesystem;
using Code = persistence::PersistenceCode;
using Phase = persistence::PersistencePhase;
using Result = persistence::PersistenceResult;
#ifdef __APPLE__
struct Descriptor {
    int fd;
    ~Descriptor() { if (fd >= 0) ::close(fd); }
};
struct Owned {
    fs::path name;
    struct stat identity{};
    bool bind() noexcept {
        return !::lstat(name.c_str(), &identity);
    }
    bool matches() const noexcept {
        struct stat st{};
        return !::lstat(name.c_str(), &st) && st.st_dev == identity.st_dev &&
               st.st_ino == identity.st_ino && st.st_mode == identity.st_mode;
    }
};
// Private staging directory in the same parent. Never remove by recursively
// walking an arbitrary path. An unexpected replacement must survive cleanup.
struct Staging {
    Owned directory, audio, project;
    std::vector<Owned> files;
    bool published{};
    ~Staging() {
        if (published || !directory.matches()) return;
        if (project.matches()) ::unlink(project.name.c_str());
        if (audio.matches()) {
            for (const auto& file : files)
                if (file.matches()) ::unlink(file.name.c_str());
            ::rmdir(audio.name.c_str());
        }
        ::rmdir(directory.name.c_str());
    }
};
Result copyWav(const media::MediaReference& media, Owned& target) {
    const auto& original = media.originalPath;
    const auto& hash = *media.fingerprint;
    Descriptor input{::open(original.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC)};
    if (input.fd < 0)
        return {errno == ENOENT ? Code::missingMedia : Code::ioError, Phase::media, original};
    struct stat st{};
    if (::fstat(input.fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<std::uint64_t>(st.st_size) != hash.fileSizeBytes)
        return {Code::mediaChanged, Phase::media, original};
    Descriptor output{::open(target.name.c_str(), O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL, 0600)};
    if (output.fd < 0 || ::fstat(output.fd, &target.identity))
        return {Code::ioError, Phase::tempCreate};
    std::array<std::byte,65536> bytes;
    auto remaining = hash.fileSizeBytes;
    while (remaining) {
        const auto n = ::read(input.fd, bytes.data(), std::min<std::uint64_t>(remaining,bytes.size()));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return {Code::ioError, Phase::read, original};
        for (ssize_t offset = 0; offset < n;) {
            const auto wrote = ::write(output.fd, bytes.data()+offset, n-offset);
            if (wrote < 0 && errno == EINTR) continue;
            if (wrote <= 0) return {Code::ioError, Phase::write};
            offset += wrote;
        }
        remaining -= n;
    }
    struct stat after{};
    if (::fstat(input.fd,&after) || after.st_size != st.st_size ||
        after.st_mtimespec.tv_sec != st.st_mtimespec.tv_sec ||
        after.st_mtimespec.tv_nsec != st.st_mtimespec.tv_nsec)
        return {Code::mediaChanged, Phase::media, original};
    if (::fsync(output.fd) || ::fcntl(output.fd,F_FULLFSYNC))
        return {Code::ioError, Phase::flush};
    const int status = ::close(output.fd);
    output.fd = -1;
    if (status || !target.matches()) return {Code::ioError, Phase::flush};
    auto result = verifyFingerprint(target.name, hash);
    if (!result.success()) result.path = original;
    return result;
}
#endif
} // namespace

Result savePortableCopy(project::ProjectState::DocumentData snapshot, const fs::path& destination) {
#ifdef __APPLE__
    const auto name = destination.filename();
    if (!destination.is_absolute() || name.empty() || name.native().front()=='.' ||
        destination.lexically_normal()!=destination || destination.native().find('\0')!=std::string::npos)
        return {Code::schemaValidationFailed,Phase::validate};
    const auto parent = destination.parent_path();
    const auto document = name.string()+".vitadaw";
    struct stat existing{};
    if (!::lstat(destination.c_str(),&existing)) return {Code::destinationExists,Phase::validate};
    if (errno!=ENOENT) return {Code::permissionDenied,Phase::validate};
    Descriptor parentDir{::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    if (parentDir.fd<0) return {Code::permissionDenied,Phase::tempCreate};
    std::error_code ec;
    auto available = fs::space(parent,ec).available;
    if (ec) return {Code::ioError,Phase::validate};
    struct Item { media::MediaReference source; fs::path relative; };
    std::vector<Item> items;
    items.reserve(snapshot.sources.size());
    for (auto& s : snapshot.sources) {
        if (!s.media.fingerprint || !s.media.originalPath.is_absolute() ||
            s.media.originalPath.native().find('\0')!=std::string::npos)
            return {Code::missingMedia,Phase::media,s.media.originalPath};
        const auto size = s.media.fingerprint->fileSizeBytes;
        if (size>available) return {Code::capacityExceeded,Phase::validate};
        available -= size;
        auto file = s.media.originalPath.filename().string();
        if (file.size()>160 || file.empty()) file = "Source.wav";
        auto relative = fs::path("Audio") / (std::to_string(s.id.value)+" "+file);
        items.push_back({s.media,relative});
        s.media.originalPath = destination / relative;
        s.media.projectRelativePath = relative;
    }
    auto copy = project::ProjectState::fromDocumentData(std::move(snapshot));
    if (!copy) return {Code::semanticValidationFailed,Phase::validate};
    auto encoded = persistence::serializeProject(*copy,destination/document,
                                                persistence::MediaPaths::relativeOnly);
    if (!encoded.result.success()) return std::move(encoded.result);
    if (encoded.bytes.size()>available) return {Code::capacityExceeded,Phase::validate};
    auto pattern=(parent/".vitadaw-copy-XXXXXX").string();
    Staging stage;
    if (!::mkdtemp(pattern.data())) return {Code::ioError,Phase::tempCreate};
    stage.directory.name = pattern;
    if (!stage.directory.bind()) return {Code::ioError,Phase::tempCreate};
    stage.audio.name=stage.directory.name/"Audio";
    if (::mkdir(stage.audio.name.c_str(),0700) || !stage.audio.bind())
        return {Code::ioError,Phase::tempCreate};
    Descriptor audioDir{::open(stage.audio.name.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW)};
    if (audioDir.fd<0) return {Code::ioError,Phase::tempCreate};
    stage.files.reserve(items.size());
    for (const auto& item : items) {
        auto& file = stage.files.emplace_back(Owned{stage.directory.name/item.relative});
        auto result = copyWav(item.source,file);
        if (!result.success()) return result;
    }
    if (::fsync(audioDir.fd)) return {Code::ioError,Phase::flush};
    stage.project.name = stage.directory.name/document;
    auto result = nativeProjectFileIO().createExclusive(stage.project.name,encoded.bytes);
    if (!result.success()) return result;
    if (!stage.project.bind() || !stage.audio.matches() || !stage.directory.matches())
        return {Code::ioError,Phase::replace};
    for (const auto& file : stage.files)
        if (!file.matches()) return {Code::mediaChanged,Phase::replace};
    // Exclusive rename is the only publication point. No allocations after it.
    if (::renamex_np(stage.directory.name.c_str(),destination.c_str(),RENAME_EXCL))
        return {errno==EEXIST ? Code::destinationExists : Code::atomicReplaceFailed,Phase::replace};
    stage.published = true;
    if (::fsync(parentDir.fd)) return {Code::durabilityUncertain,Phase::durability};
    return {};
#else
    (void)snapshot; (void)destination;
    return {Code::unsupportedBackend, Phase::tempCreate};
#endif
}
} // namespace vitadaw::platform::files
