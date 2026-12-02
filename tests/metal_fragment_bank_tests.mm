#include "renderer/metal/fragment_bank_test_access.h"
#include "renderer/metal/shader_translation.h"
#import <AppKit/AppKit.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
using namespace DarkRecomp;
namespace {
using Access = MetalFragmentBankTestAccess;
constexpr const char *declaration = "cbuffer FragmentConstants : register(b0) { float4 env[256]; }\n";
void require(bool value, const char *message) { if (!value) throw std::runtime_error(message); }
struct Policy {
    bool existed = std::getenv("DARK_METAL_COMPACT_FRAGMENT_BANK") != nullptr;
    std::string saved = existed ? std::getenv("DARK_METAL_COMPACT_FRAGMENT_BANK") : "";
    explicit Policy(const char *value) { setenv("DARK_METAL_COMPACT_FRAGMENT_BANK", value, 1); }
    ~Policy() { if (existed) setenv("DARK_METAL_COMPACT_FRAGMENT_BANK", saved.c_str(), 1);
                else unsetenv("DARK_METAL_COMPACT_FRAGMENT_BANK"); }
};
std::string staticSource() {
    std::string source = declaration;
    source += "uint4 pixelMain(float4 p:SV_Position):SV_Target{uint i=(uint)p.x+16*((uint)p.y%16);\n";
    for (unsigned row = 0; row < 64; ++row)
        source += "if(i==" + std::to_string(row) + ")return asuint(env[" + std::to_string(row) + "]);\n";
    return source + "return uint4(0,0,0,0);}";
}
std::string dynamicSource() {
    return std::string(declaration) +
           "uint4 pixelMain(float4 p:SV_Position):SV_Target{uint i=(uint)p.x+16*((uint)p.y%16);return asuint(env[i]);}";
}
std::string outOfBankSource() {
    return std::string(declaration) +
           "uint4 pixelMain(float4 p:SV_Position):SV_Target{uint i=(uint)p.x+16*((uint)p.y%16);"
           "if(i==0)return asuint(env[64]);if(i==1)return asuint(env[255]);return asuint(env[0]);}";
}
Access::Bank bank(uint32_t seed) {
    Access::Bank b;
    for (uint32_t n = 0; n != b.size(); ++n) b[n] = n * 0x9e3779b9u ^ seed;
    b[0] = 0x80000000; b[1] = 0x7fc12345; b[2] = 1; b[3] = 0xff800000;
    b[252] = 0x7fa12345; b[253] = 0; b[254] = 0x80000000; b[255] = 0xa5710000u ^ seed;
    return b;
}
void sourceQualification() {
    auto source = staticSource(), changed = source;
    require(Metal::Detail::compactFragmentBankSource(changed), "Known literal0..63 source must qualify");
    auto expected = source;
    expected.replace(expected.find("[256]"), 5, "[64]");
    require(changed == expected, "Qualification may change only the array extent");
    std::vector<std::string> unknown{dynamicSource(), outOfBankSource(),
        std::string(declaration) + "#define ALIAS env\nfloat4 pixelMain():SV_Target{return ALIAS[0];}",
        std::string(declaration) + "#define JOIN(a,b) a ## b\nfloat4 pixelMain():SV_Target{return JOIN(e,nv)[255];}",
        std::string(declaration) + "%:define JOIN(a,b) a %:%: b\nfloat4 pixelMain():SV_Target{return JOIN(e,nv)[255];}",
        std::string(declaration) + "?" "?=define JOIN(a,b) a ?" "?=?" "?= b\nfloat4 pixelMain():SV_Target{return JOIN(e,nv)[255];}",
        std::string(declaration) + "/* marker ?" "?/ inside comment */\nfloat4 pixelMain():SV_Target{return env[0];}",
        std::string(declaration) + "float4 pixelMain():SV_Target{return env[0x3f];}",
        std::string(declaration) + "#include <external>\nfloat4 pixelMain():SV_Target{return env[0];}",
        std::string(declaration) + "float4 pixelMain():SV_Target{return env[0]+(float4)sizeof(env);}"};
    for (const auto &input : unknown) {
        changed = input;
        require(!Metal::Detail::compactFragmentBankSource(changed) && changed == input,
                "Unknown/dynamic/out-of-bank source must remain unchanged, not rejected/reduced");
    }
    for (const auto &input : {dynamicSource(), outOfBankSource()}) {
        const auto original = Metal::translateHlsl(input, "pixelMain", false);
        const auto fallback = Metal::translateHlsl(input, "pixelMain", false, {.compactFragmentBank=true});
        require(original.source == fallback.source && fallback.fragmentBankBytes == 4096,
                "Fallback must preserve original compiled native source and full layout");
    }
    // A macro moving the bank to another register is not a proven b0 layout.
    const auto shifted = std::string("#define b0 b1\n") + declaration +
                         "float4 pixelMain():SV_Target{return env[0];}";
    const auto fallback = Metal::translateHlsl(shifted, "pixelMain", false, {.compactFragmentBank=true});
    require(fallback.fragmentBankBytes == 4096 &&
                fallback.source == Metal::translateHlsl(shifted, "pixelMain", false).source,
            "Unknown reflected register layout must recompile the untouched original source");
    const auto push = std::string("[[vk::push_constant]]\n") + declaration +
                      "float4 pixelMain():SV_Target{return env[0];}";
    const auto unknownStorage = Metal::translateHlsl(push, "pixelMain", false, {.compactFragmentBank=true});
    require(unknownStorage.fragmentBankBytes == 4096 &&
                unknownStorage.source == Metal::translateHlsl(push,"pixelMain",false).source,
            "Active push-constant env must not be mistaken for an optimized-out uniform bank");
}
void transport(const char *policy) {
    Policy setting(policy);
    NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0,0,16,16)];
    EnginePreviewMetal renderer((__bridge void *)view, 16, 16);
    const bool enabled = !std::strcmp(policy,"1");
    require(renderer.fragmentBankInfo().requested == enabled, "Compact bank exact1 constructor policy");
    setenv("DARK_METAL_COMPACT_FRAGMENT_BANK", enabled ? "0" : "1", 1);
    auto a = bank(17), b = a;
    b[255] ^= 0xff000000u; // Only last byte of vector63 differs.
    std::vector<Access::Probe> probes{{staticSource(),a}, {dynamicSource(),a}, {staticSource(),a},
        {staticSource(),a}, {outOfBankSource(),a}, {staticSource(),a},
        {staticSource(),b}, {staticSource(),b,true}};
    const auto expected = probes;
    const auto capture = Access::encode(renderer,probes);
    for (auto &p : probes) p.bank.fill(0xcccccccc);
    const auto info = renderer.fragmentBankInfo();
    if (enabled) {
        require(capture.bindingBytes == std::vector<uint16_t>{1024,4096,1024,1024,4096,1024,1024,1024} &&
                    info.compactCalls == 6 && info.fullCalls == 2 && info.compactUploads == 5 &&
                    info.compactHits == 1 && info.fullUploads == 2 && !info.fullHits &&
                    info.uploadedBytes == 5 * 1024 + 2 * 4096,
                "Actual1024/4096/1024 pipeline switches must rebind length-aware data; changedtail and encoder also upload");
    } else {
        require(capture.bindingBytes == std::vector<uint16_t>(8,4096) && !info.compactCalls &&
                    info.fullCalls == 8 && info.fullUploads == 3 && info.fullHits == 5 &&
                    info.uploadedBytes == 3 * 4096,
                "Disabled/invalid compact policy retains legacy full-bank cache behavior");
    }
    renderer.submitToGpu(); renderer.waitForGpu();
    const auto *pixels = static_cast<const uint32_t *>(capture.bytes.contents);
    for (size_t probe = 0; probe < expected.size(); ++probe)
        for (size_t cell = 0; cell < 256; ++cell)
            for (size_t lane = 0; lane < 4; ++lane) {
                uint32_t value = 0;
                if (probe == 4) value = cell < 2 ? 0 : expected[probe].bank[lane];
                else if (cell < 64) value = expected[probe].bank[cell * 4 + lane];
                const auto actual = pixels[(probe * 256 + cell) * 4 + lane];
                if (actual != value) {
                    std::fprintf(stderr,"Fragment bank probe%zu cell%zu lane%zu got=%08x expected=%08x\n",
                                 probe,cell,lane,actual,value);
                    throw std::runtime_error("Fragment bank raw first/last64 or zero-tail255 differs");
                }
            }
    std::vector<MetalFrameTimings> completions;
    renderer.takeCompletedTimings(completions);
    require(completions.empty(), "Raw fragment transport must not invent guest completion IDs");
}
}
int main() {
    @autoreleasepool {
        [NSApplication sharedApplication];
        try {
            sourceQualification();
            for (const char *policy : {"0","invalid","1"}) transport(policy);
            std::fprintf(stderr,"[MetalFragmentBankTests] PASS source/layout fallback, raw bits,64/256 switches,tail255zero,encoder/cache lengths\n");
            return 0;
        } catch (const std::exception &e) {
            std::fprintf(stderr,"[MetalFragmentBankTests] FAIL %s\n",e.what());
            return 1;
        }
    }
}
