#pragma once
#include "engine_preview_metal.h"
#import <Metal/Metal.h>
#include <string>
namespace DarkRecomp {
struct MetalFragmentBankTestAccess {
    using Bank = std::array<uint32_t, 256>;
    static_assert(sizeof(Bank) == 1024);
    struct Probe { std::string source; Bank bank; bool newEncoder = false; };
    struct Capture {
        id<MTLBuffer> bytes;
        size_t rowBytes = 0;
        std::vector<uint16_t> bindingBytes;
    };
    // A bounded raw uint4 fragment echo through the actual production bank
    // binder and normal command/encoder/retirement ownership. No frame IDs.
    static Capture encode(EnginePreviewMetal &, const std::vector<Probe> &);
};
}
