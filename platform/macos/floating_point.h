#pragma once
#include <cstdint>

// The shared runtime uses MXCSR masks when temporarily changing host math
// modes. SIMDe only emulates rounding in getcsr/setcsr on ARM. Preserve actual
// FPCR flush/exception controls and FPSR status flags here as well.
inline uint32_t DarkMacGetMxcsr() noexcept {
    uint64_t control, status;
    __asm__ __volatile__("mrs %0, fpcr\n\tmrs %1, fpsr" : "=r"(control), "=r"(status));
    const uint32_t armRound = uint32_t(control >> 22) & 3;
    const uint32_t x86Round = ((armRound & 1) << 1) | ((armRound & 2) >> 1);
    uint32_t value = uint32_t(control) & 0xffff0000u;
    value |= x86Round << 13;
    if (control & (1u << 24))
        value |= 0x8040u;
    constexpr unsigned armBits[]{0, 7, 1, 2, 3, 4};
    for (unsigned x86 = 0; x86 < 6; ++x86) {
        const unsigned arm = armBits[x86];
        if (status & (uint64_t(1) << arm))
            value |= 1u << x86;
        if (!(control & (uint64_t(1) << (arm + 8))))
            value |= 1u << (x86 + 7);
    }
    return value;
}

inline void DarkMacSetMxcsr(uint32_t value) noexcept {
    uint64_t control, status;
    __asm__ __volatile__("mrs %0, fpcr\n\tmrs %1, fpsr" : "=r"(control), "=r"(status));
    // Upper bits carry additional ARM controls (including FZ16) unchanged
    // through shared code's x86 masks. Mapped rounding/FZ use the x86 fields.
    control = (control & 0xffffu) | (value & 0xffff0000u);
    control &= ~uint64_t((3u << 22) | (1u << 24) | 0x9f00u);
    const uint32_t x86Round = (value >> 13) & 3;
    const uint32_t armRound = ((x86Round & 1) << 1) | ((x86Round & 2) >> 1);
    control |= uint64_t(armRound) << 22;
    if (value & 0x8040u)
        control |= uint64_t(1) << 24;
    status &= ~uint64_t(0x9fu);
    constexpr unsigned armBits[]{0, 7, 1, 2, 3, 4};
    for (unsigned x86 = 0; x86 < 6; ++x86) {
        const unsigned arm = armBits[x86];
        if (value & (1u << x86))
            status |= uint64_t(1) << arm;
        if (!(value & (1u << (x86 + 7))))
            control |= uint64_t(1) << (arm + 8);
    }
    __asm__ __volatile__("msr fpcr, %0\n\tmsr fpsr, %1" : : "r"(control), "r"(status));
}
