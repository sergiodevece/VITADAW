#pragma once

#include <juce_core/juce_core.h>

#if JUCE_MAC
#include <CommonCrypto/CommonDigest.h>
#include <Security/Security.h>
#endif

namespace vitadaw::platform::host {

// The user still decides which developer to trust. Signature validation and
// the executable digest detect damaged / changed bundles between isolated
// scan and explicit activation. An ad hoc signature is not vendor attestation.
inline juce::String verifiedBundleDigest(const juce::File& bundle) {
#if JUCE_MAC
    if (!bundle.isDirectory() || bundle.isSymbolicLink()) return {};
    const auto path = bundle.getFullPathName().toStdString();
    auto url = CFURLCreateFromFileSystemRepresentation(nullptr,
        reinterpret_cast<const UInt8*>(path.data()), static_cast<CFIndex>(path.size()), true);
    if (!url) return {};
    SecStaticCodeRef code{};
    const auto created = SecStaticCodeCreateWithPath(url, kSecCSDefaultFlags, &code);
    CFRelease(url);
    if (created != errSecSuccess || !code) return {};
    CFDictionaryRef info{};
    const auto checked = SecStaticCodeCheckValidity(code,
        kSecCSStrictValidate | kSecCSCheckAllArchitectures | kSecCSNoNetworkAccess, nullptr);
    if (checked == errSecSuccess) SecCodeCopySigningInformation(code, kSecCSDefaultFlags, &info);
    CFRelease(code);
    if (!info) return {};
    auto file = static_cast<CFURLRef>(CFDictionaryGetValue(info, kSecCodeInfoMainExecutable));
    std::array<UInt8, 4096> name{};
    const bool found = file && CFURLGetFileSystemRepresentation(file, true, name.data(), name.size());
    CFRelease(info);
    if (!found) return {};
    const juce::File binary{juce::String::fromUTF8(reinterpret_cast<const char*>(name.data()))};
    if (!binary.isAChildOf(bundle) || binary.isSymbolicLink()) return {};
    juce::FileInputStream stream(binary);
    if (!stream.openedOk() || stream.getTotalLength() <= 0) return {};
    std::array<unsigned char, 65536> bytes;
    CC_SHA256_CTX hash;
    CC_SHA256_Init(&hash);
    const auto size = stream.getTotalLength();
    while (stream.getPosition() < size) {
        const auto n = stream.read(bytes.data(), static_cast<int>(bytes.size()));
        if (n <= 0) return {};
        CC_SHA256_Update(&hash, bytes.data(), static_cast<CC_LONG>(n));
    }
    if (stream.getPosition() != size || stream.getStatus().failed()) return {};
    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> digest{};
    CC_SHA256_Final(digest.data(), &hash);
    return juce::String::toHexString(digest.data(), static_cast<int>(digest.size()), 0);
#else
    juce::ignoreUnused(bundle);
    return {};
#endif
}
} // namespace vitadaw::platform::host
