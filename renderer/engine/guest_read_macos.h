#pragma once
#if defined(__APPLE__)
#include <algorithm>
#include <array>
#include <cstring>
#include <windows.h>
namespace DarkRecomp::Native {
inline bool readGuestMac(uint8_t *base, uint64_t address, void *output, size_t size) noexcept {
    return DarkMacReadGuestMemory(base, address, output, size);
}
inline bool equalGuestMac(uint8_t *base, uint64_t address, const void *expected, size_t size) noexcept {
    std::array<uint8_t, 16384> bytes;
    auto *source = static_cast<const uint8_t *>(expected);
    while (size) {
        const auto count = std::min(size, bytes.size());
        if (!readGuestMac(base, address, bytes.data(), count) || std::memcmp(source, bytes.data(), count))
            return false;
        address += count;
        source += count;
        size -= count;
    }
    return true;
}
} // namespace DarkRecomp::Native
#endif
