#pragma once
#include "windows.h"
#include <x86/sse.h>
#include <x86/sse2.h>
#include <x86/sse4.1.h>
#include "floating_point.h"
#undef _mm_getcsr
#undef _mm_setcsr
#define _mm_getcsr DarkMacGetMxcsr
#define _mm_setcsr DarkMacSetMxcsr
#ifndef _MM_ROUND_MASK
#define _MM_ROUND_MASK 0x6000
#define _MM_FLUSH_ZERO_MASK 0x8000
#define _MM_DENORMALS_ZERO_MASK 0x0040
#endif
constexpr unsigned _MCW_EM = 0x8001f;
inline int _controlfp_s(unsigned *current, unsigned, unsigned) {
    if (current)
        *current = 0;
    return 0;
}
