#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vitadaw::audio {

// Control/UI values only. Hardware negotiation never crosses the RT queue.
struct AudioDeviceConfiguration {
    std::string inputDeviceName;
    std::string outputDeviceName;
    double sampleRate{};
    std::uint32_t bufferSize{};
    std::uint32_t activeInputChannels{};
    std::uint32_t activeOutputChannels{};
    bool retryDisconnectedRoute{}; // Explicit Audio Settings request only.
    bool operator==(const AudioDeviceConfiguration&) const = default;
};

struct AudioDeviceCapabilities {
    std::vector<double> sampleRates;
    std::vector<std::uint32_t> bufferSizes;
    std::uint32_t inputChannels{};
    std::uint32_t outputChannels{};
    std::string errorMessage;
};

struct AudioDeviceConfigurationReadModel {
    AudioDeviceConfiguration effective;
    std::vector<std::string> inputDevices;
    std::vector<std::string> outputDevices;
    bool configurationAvailable{};
    bool canApply{};
    bool canRetry{};
    std::string diagnostic;
};

struct AudioDeviceConfigurationChangeResult {
    bool success{};
    std::string errorMessage;
    bool rolledBack{};
};

} // namespace vitadaw::audio
