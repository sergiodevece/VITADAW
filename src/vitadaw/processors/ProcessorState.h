#pragma once

#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <string>
#include <vector>

namespace vitadaw::processors {

struct ProcessorInstanceId {
    std::uint64_t value{};

    [[nodiscard]] constexpr bool isValid() const noexcept { return value != 0; }
    auto operator<=>(const ProcessorInstanceId&) const = default;
};

struct ParameterId {
    std::uint32_t value{};

    [[nodiscard]] constexpr bool isValid() const noexcept { return value != 0; }
    auto operator<=>(const ParameterId&) const = default;
};

inline constexpr ParameterId gainParameterId{1};
inline constexpr const char* internalGainProcessorType = "internal.gain";

struct ProcessorType {
    std::string identifier;

    [[nodiscard]] bool isValid() const noexcept { return !identifier.empty(); }
    bool operator==(const ProcessorType&) const = default;
};

struct ProcessorParameterState {
    ParameterId id;
    float value{};

    bool operator==(const ProcessorParameterState&) const = default;
};

// Optional capability of a native permit. The listener only bumps an atomic
// counter. No document, device, editor or history access is needed on its thread.
class ExternalEffectEdits {
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
    mutable std::atomic<std::uint64_t> revision_{}, saved_{};
public:
    void noteEdit() const noexcept { revision_.fetch_add(1, std::memory_order_release); }
    [[nodiscard]] std::uint64_t revision() const noexcept {
        return revision_.load(std::memory_order_acquire);
    }
    void acknowledge(std::uint64_t captured) const noexcept {
        saved_.store(captured, std::memory_order_release);
    }
    [[nodiscard]] bool dirty() const noexcept {
        return saved_.load(std::memory_order_acquire) != revision();
    }
};

class ExternalEffectPermit;
inline constexpr const char* externalEffectType = "external.effect.v1";
inline constexpr std::size_t maximumExternalParameters = 4096;
inline constexpr std::size_t maximumExternalStateBytes = 1024 * 1024;

struct ProcessorState {
    ProcessorInstanceId id;
    ProcessorType type;
    std::vector<ProcessorParameterState> parameters;
    std::vector<std::uint8_t> serializedState;
    bool bypassed{};

    // Session-local capability, shared by live plans and undo history only.
    // Never serialized. A saved ID or descriptor cannot grant permission.
    std::shared_ptr<const ExternalEffectPermit> externalPermit{};

    bool operator==(const ProcessorState&) const = default;
};

// All views alias the supplied ProcessorState. The envelope contains no
// executable path and is never passed to a native format on deserialization.
struct ExternalEffectData {
    std::string_view format, name, identity;
    std::span<const std::uint8_t> chunk;
};

[[nodiscard]] ExternalEffectData externalEffectData(const ProcessorState&) noexcept;
[[nodiscard]] std::string externalEffectName(const ProcessorState&);
[[nodiscard]] bool validExternalEffectState(const ProcessorState&) noexcept;
[[nodiscard]] bool captureExternalEffectState(ProcessorState&) noexcept;
[[nodiscard]] std::shared_ptr<const ExternalEffectEdits> externalEffectEdits(
    const ProcessorState&) noexcept;
[[nodiscard]] std::vector<std::uint8_t> packExternalEffect(
    std::string_view format, std::string_view name, std::string_view identity,
    std::span<const std::uint8_t> chunk);

struct InsertChain {
    std::vector<ProcessorState> processors;

    bool operator==(const InsertChain&) const = default;
};

} // namespace vitadaw::processors
