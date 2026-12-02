#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
namespace DarkRecomp::Metal {
struct VertexAttribute {
    uint32_t location;
    std::string name;
};
struct TranslatedShader {
    std::string source, entry;
    std::vector<VertexAttribute> attributes;
    uint32_t textures = 0, cubes = 0;
    uint16_t varyingMask = 0; // tex0..7 and color8, from active fragment inputs.
    uint8_t contractOffHelperCount = 0;
    uint16_t fragmentBankBytes = 4096;
    uint16_t vertexBankBytes = 4096;
};
struct TranslationOptions {
    bool fragmentContractOffHelpers = false;
    bool compactFragmentBank = false;
    // Caller must also prove this draw's complete active constant ranges fit
    // rows0..63. Translation independently certifies source and actual layout.
    bool vertexPrefix64 = false;
    // Separate caller proof for rows0..127. If both are requested,64 wins;
    // the backend selects one already-proven width before translation.
    bool vertexPrefix128 = false;
};
// Compile original native HLSL into real MSL, retaining register and varying
// locations. Compiler failures carry the complete original shader diagnostic.
TranslatedShader translateHlsl(std::string_view source, std::string_view entry, bool vertex,
                              TranslationOptions options = {});
namespace Detail {
// Internal lowering pass, exposed for malformed-output regressions. Accepts
// only the exact pinned SPIRV-Cross scalar/vector helper definitions.
uint8_t applyFragmentContractOffHelpers(std::string &source);
// Conservative source proof: unknown syntax/accesses leave source unchanged.
bool compactFragmentBankSource(std::string &source);
}
} // namespace DarkRecomp::Metal
