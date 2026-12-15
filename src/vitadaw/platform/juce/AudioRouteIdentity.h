#pragma once

#include <juce_audio_devices/juce_audio_devices.h>
#if JUCE_MAC
#include <CoreAudio/CoreAudio.h>
#include <vector>
#endif

namespace vitadaw::platform::juce_adapter::detail {

// Control thread only. CoreAudio may assign another transient AudioObjectID
// after a USB replug. Keep the stable device UID in RAM, never in the project
// or diagnostic output. A non-unique or unresolvable name is not an identity.
inline juce::String routeIdentity(const juce::String& backend, const juce::String& name) {
    if (name.isEmpty()) return {};
#if JUCE_MAC
    if (backend == "CoreAudio") {
        const AudioObjectPropertyAddress devices{kAudioHardwarePropertyDevices,
            kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        UInt32 bytes{};
        if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &devices, 0,
                                         nullptr, &bytes) != noErr ||
            bytes == 0 || bytes % sizeof(AudioDeviceID) != 0) return {};
        std::vector<AudioDeviceID> ids(bytes / sizeof(AudioDeviceID));
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &devices, 0,
                                       nullptr, &bytes, ids.data()) != noErr ||
            bytes != ids.size() * sizeof(AudioDeviceID)) return {};
        const auto read = [](AudioDeviceID id, AudioObjectPropertySelector key) {
            const AudioObjectPropertyAddress address{key, kAudioObjectPropertyScopeGlobal,
                                                     kAudioObjectPropertyElementMain};
            CFStringRef value{};
            UInt32 size = sizeof(value);
            if (AudioObjectGetPropertyData(id, &address, 0, nullptr, &size, &value) != noErr ||
                value == nullptr) return juce::String{};
            const auto text = juce::String::fromCFString(value);
            CFRelease(value);
            return text;
        };
        juce::String uid;
        for (auto id : ids) {
            if (read(id, kAudioObjectPropertyName) != name) continue;
            if (uid.isNotEmpty()) return {};
            uid = read(id, kAudioDevicePropertyDeviceUID);
            if (uid.isEmpty()) return {};
        }
        return uid;
    }
#else
    juce::ignoreUnused(backend);
#endif
    // JUCE's generic backend API exposes names and type, but no stable UID.
    return name;
}
} // namespace vitadaw::platform::juce_adapter::detail
