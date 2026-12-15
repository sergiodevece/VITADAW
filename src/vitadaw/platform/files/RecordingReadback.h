#pragma once

#include "vitadaw/audio/AudioPreparationPolicy.h"
#include "vitadaw/platform/files/PcmExportEncoding.h"
#include "vitadaw/platform/files/ProjectFileIO.h"

#include <array>
#include <bit>
#include <cerrno>
#include <cstring>
#include <memory>
#include <optional>

#if defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace vitadaw::platform::files {

// Exact Studio WAV layouts only (JUCE's fixed JUNK pad, or VitaDAW's own
// 44-byte header). Other files still go through the general JUCE reader.
struct FloatTake {
    std::array<std::shared_ptr<float[]>, 2> planes;
    std::uint32_t channels{}, rate{};
    std::size_t frames{};
    media::MediaFingerprint fingerprint;
    persistence::PersistenceResult result;
};

// Solely off the audio thread. An adoption request compares the published mono
// against the original stereo channel, bit by bit. It never writes to that
// allocation. Independent plane lifetimes make the PCM accounting exact when a
// single channel is retained, undone, or shared by an export snapshot.
inline std::optional<FloatTake> readFloatTake(
    const std::filesystem::path& path, std::size_t remainingBytes,
    const media::MediaFingerprint* expected,
    std::shared_ptr<float[]> adoptMono = {}, std::size_t adoptFrames = 0) {
#if defined(__APPLE__)
    using namespace persistence;
    if constexpr (std::endian::native != std::endian::little) return {};
    struct Reader {
        int fd{};
        ~Reader() { if (fd >= 0) ::close(fd); }
        bool readExact(void* data, std::size_t n) const {
            auto* p = static_cast<std::byte*>(data);
            while (n > 0) {
                const auto bytes = ::read(fd, p, n);
                if (bytes < 0 && errno == EINTR) continue;
                if (bytes <= 0) return false;
                p += bytes;
                n -= static_cast<std::size_t>(bytes);
            }
            return true;
        }
    } reader{::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC)};
    struct stat st{};
    if (reader.fd < 0 || ::fstat(reader.fd, &st) || !S_ISREG(st.st_mode) ||
        st.st_size < 48 || static_cast<std::uint64_t>(st.st_size) > UINT32_MAX) return {};
    const FileReadIdentity identity{static_cast<std::uint64_t>(st.st_dev), st.st_ino,
        st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec, st.st_ctimespec.tv_sec, st.st_ctimespec.tv_nsec};
    std::array<std::byte, 104> header{};
    if (!reader.readExact(header.data(), 44)) return {};
    const auto u32 = [&](std::size_t pos) {
        std::uint32_t value{};
        std::memcpy(&value, header.data() + pos, sizeof(value));
        return value;
    };
    const bool padded = !std::memcmp(header.data() + 12, "JUNK", 4) && u32(16) == 52;
    if (padded && !reader.readExact(header.data() + 44, 60)) return {};
    const auto pad = padded ? 60U : 0U;
    const auto headerBytes = 44U + pad;
    const auto bytes = static_cast<std::uint32_t>(st.st_size);
    if (bytes <= headerBytes || std::memcmp(header.data(), "RIFF", 4) ||
        u32(4) != bytes - 8 || std::memcmp(header.data() + 8, "WAVE", 4)) return {};
    const auto payload = bytes - headerBytes;
    FloatTake take;
    take.channels = u32(20 + pad) >> 16;
    take.rate = u32(24 + pad);
    constexpr PcmExportFormat format{false, 4};
    if (take.channels < 1 || take.channels > 2 || payload % (take.channels * 4)) return {};
    take.frames = payload / (take.channels * 4);
    if (!format.fits(take.frames, take.channels, take.rate)) return {};
    const auto canonical = format.header(take.rate, take.channels, payload);
    if (std::memcmp(header.data() + 12 + pad, canonical.data() + 12, 32)) return {};

    const auto failed = [](PersistenceCode code) {
        FloatTake failure;
        failure.result = {code, PersistencePhase::media};
        return std::optional<FloatTake>{std::move(failure)};
    };
    if (adoptMono && (take.channels != 1 || take.frames != adoptFrames))
        return failed(PersistenceCode::mediaChanged);
    if (payload > remainingBytes) return failed(PersistenceCode::capacityExceeded);
    if (expected && expected->fileSizeBytes != bytes) return failed(PersistenceCode::mediaChanged);
    if (adoptMono) take.planes[0] = adoptMono;
    else for (unsigned c = 0; c < take.channels; ++c)
        take.planes[c] = std::make_shared_for_overwrite<float[]>(take.frames);

    // Hash the *same* bytes that are decoded. Recheck the file by pathname
    // afterwards including inode and modification/change timestamps.
    CC_SHA256_CTX hash;
    CC_SHA256_Init(&hash);
    CC_SHA256_Update(&hash, header.data(), headerBytes);
    std::array<float, 16 * 1024> scratch;
    for (std::size_t pos = 0; pos < take.frames;) {
        const auto count = std::min(take.frames - pos, scratch.size() / take.channels);
        const auto n = static_cast<CC_LONG>(count * take.channels * sizeof(float));
        if (!reader.readExact(scratch.data(), n)) return failed(PersistenceCode::ioError);
        CC_SHA256_Update(&hash, scratch.data(), n);
        if (!audio::containsOnlyFiniteSamples({scratch.data(), count * take.channels}))
            return failed(PersistenceCode::preparationFailed);
        if (adoptMono) {
            if (std::memcmp(scratch.data(), adoptMono.get() + pos, n))
                return failed(PersistenceCode::mediaChanged);
        } else {
            for (unsigned c = 0; c < take.channels; ++c)
                for (std::size_t i = 0; i < count; ++i)
                    take.planes[c][pos + i] = scratch[i * take.channels + c];
        }
        pos += count;
    }
    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> digest{};
    CC_SHA256_Final(digest.data(), &hash);
    constexpr char hex[] = "0123456789abcdef";
    take.fingerprint.fileSizeBytes = bytes;
    for (auto byte : digest) {
        take.fingerprint.sha256.push_back(hex[byte >> 4]);
        take.fingerprint.sha256.push_back(hex[byte & 15]);
    }
    if (expected && *expected != take.fingerprint) return failed(PersistenceCode::mediaChanged);
    take.result = verifyFingerprint(path, take.fingerprint, &identity);
    return take;
#else
    (void)path; (void)remainingBytes; (void)expected; (void)adoptMono; (void)adoptFrames;
    return {};
#endif
}

} // namespace vitadaw::platform::files
