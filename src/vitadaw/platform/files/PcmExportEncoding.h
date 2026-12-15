#pragma once

#include "vitadaw/audio/WavExport.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>

namespace vitadaw::platform::files {

// The size is known before streaming. There is no seek, header rewrite or
// intermediate float file. Both container sizes include any final pad byte,
// whereas the data chunk length excludes it.
struct PcmExportFormat {
    bool aiff{};
    std::uint32_t bytesPerSample{};

    static std::optional<PcmExportFormat> from(audio::ExportEncoding encoding) noexcept {
        using enum audio::ExportEncoding;
        switch (encoding) {
            case wavFloat32: return PcmExportFormat{false, 4};
            case wavPcm16:   return PcmExportFormat{false, 2};
            case wavPcm24:   return PcmExportFormat{false, 3};
            case aiffPcm16:  return PcmExportFormat{true, 2};
            case aiffPcm24:  return PcmExportFormat{true, 3};
        }
        return std::nullopt;
    }

    bool fits(std::uint64_t frames, std::uint32_t channels, std::uint32_t rate) const noexcept {
        constexpr auto limit = std::numeric_limits<std::uint32_t>::max();
        const auto align = bytesPerSample * channels;
        // The largest permitted payload is even, including optional padding.
        const auto maxPadded = (limit - (aiff ? 46U : 36U)) & ~1U;
        return channels >= 1 && channels <= 2 && rate > 0 && frames > 0 &&
               (aiff || rate <= limit / align) && frames <= maxPadded / align;
    }

    std::size_t headerBytes() const noexcept { return aiff ? 54 : 44; }

    std::array<std::byte, 54> header(std::uint32_t rate, std::uint32_t channels,
                                     std::uint32_t dataBytes) const noexcept {
        std::array<std::byte, 54> bytes{};
        const auto put = [&](int offset, std::uint64_t value, int size) {
            for (int i = 0; i < size; ++i)
                bytes[offset + (aiff ? size - i - 1 : i)] = static_cast<std::byte>((value >> (8 * i)) & 255U);
        };
        const auto padded = dataBytes + (dataBytes & 1U);
        const auto align = channels * bytesPerSample;
        if (aiff) {
            std::memcpy(bytes.data(), "FORM", 4);
            put(4, 46U + padded, 4);
            std::memcpy(bytes.data() + 8, "AIFFCOMM", 8);
            put(16, 18, 4);
            put(20, channels, 2);
            put(22, dataBytes / align, 4);
            put(26, bytesPerSample * 8, 2);
            // 80-bit extended positive integer rate, explicit leading bit.
            const auto exponent = std::bit_width(rate) - 1U;
            put(28, 16383U + exponent, 2);
            put(30, static_cast<std::uint64_t>(rate) << (63U - exponent), 8);
            std::memcpy(bytes.data() + 38, "SSND", 4);
            put(42, 8U + dataBytes, 4);
            // offset and blockSize are both zero.
        } else {
            std::memcpy(bytes.data(), "RIFF", 4);
            put(4, 36U + padded, 4);
            std::memcpy(bytes.data() + 8, "WAVEfmt ", 8);
            put(16, 16, 4);
            put(20, bytesPerSample == 4 ? 3 : 1, 2);
            put(22, channels, 2);
            put(24, rate, 4);
            put(28, rate * align, 4);
            put(32, align, 2);
            put(34, bytesPerSample * 8, 2);
            std::memcpy(bytes.data() + 36, "data", 4);
            put(40, dataBytes, 4);
        }
        return bytes;
    }
};

class PcmExportEncoder {
public:
    PcmExportEncoder(PcmExportFormat format, bool dither, std::uint64_t stem) noexcept
        : format_(format), dither_(dither) {
        // Separate deterministic sequences for stems. Never reset per block.
        seed_ ^= static_cast<std::uint32_t>(stem ^ (stem >> 32U));
        if (seed_ == 0) seed_ = 1;
    }

    bool encode(float sample, std::byte* output) noexcept {
        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
        if (!std::isfinite(sample)) return false;
        const auto size = format_.bytesPerSample;
        auto raw = std::bit_cast<std::uint32_t>(sample);
        if (size != 4) {
            const double scale = size == 2 ? 32768.0 : 8388608.0;
            const double value = static_cast<double>(sample) * scale;
            if (value < -scale || value > scale) ++clipped_;
            double noise{};
            if (dither_) {
                const auto a = uniform();
                noise = a - uniform(); // TPDF, two LSB peak-to-peak.
            }
            const auto quantized = std::clamp(std::round(value + noise), -scale, scale - 1.0);
            raw = static_cast<std::uint32_t>(static_cast<std::int32_t>(quantized));
        }
        for (std::uint32_t i = 0; i < size; ++i)
            output[format_.aiff ? size - i - 1 : i] = static_cast<std::byte>((raw >> (8 * i)) & 255U);
        return true;
    }

    std::uint64_t clippedSamples() const noexcept { return clipped_; }

private:
    double uniform() noexcept {
        seed_ ^= seed_ << 13U;
        seed_ ^= seed_ >> 17U;
        seed_ ^= seed_ << 5U;
        return static_cast<double>(seed_) * (1.0 / 4294967296.0);
    }

    PcmExportFormat format_;
    bool dither_;
    std::uint32_t seed_{0x95AE7B43U};
    std::uint64_t clipped_{};
};

} // namespace vitadaw::platform::files
