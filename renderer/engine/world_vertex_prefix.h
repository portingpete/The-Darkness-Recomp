#pragma once
#include "world_mesh.h"
#include <array>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#endif

namespace DarkRecomp::Native {
inline constexpr unsigned worldVertexPrefixRows = 64;
inline constexpr unsigned worldVertexPrefixBytes = 1024;
inline constexpr unsigned worldVertexPrefixRows128 = 128;
inline constexpr unsigned worldVertexPrefixBytes128 = 2048;
static_assert(sizeof(EngineVector) == 16);
static_assert(sizeof(WorldVertexConstants::references) == 144);

// This certificate is deliberately independent of the D3D equality plan.
// The pinned VP template has 416 c[] reads: 48 fixed rows0..8, 260
// refs[k].xyz+literal0..7, and108 palette reads, ALL under MWCOMP1..8.
// These options/ranges cover the complete weights0 source, before varying DCE.
inline bool worldVertexPrefixOptionsKnown(const WorldVertexOptions& o) noexcept {
    if (o.weights != 0) return false;
    for (unsigned s = 0; s < 8; ++s) {
        if (o.coordinates[s] >= 8) return false;
        const unsigned mode = o.modes[s];
        switch (mode) {
            case 0: case 1: case 4: case 8: case 20: break;
            case 7: case 13: case 22: if (s != 0) return false; break;
            case 9: case 16: if (s < 3 || s > 5) return false; break;
            case 10: if (s != 1) return false; break;
            case 11: if (s != 3 || !o.normal) return false; break;
            case 17: if (s != 5) return false; break;
            case 18:
                if ((s != 1 && s != 5) || o.matrices[s] ||
                    o.modes[s + 1] != 4 || o.modes[s + 2] != 4) return false;
                break;
            case 23: if (s != 4 || !o.tangents) return false; break;
            case 24: if (s != 5 || !o.tangents) return false; break;
            default: return false;
        }
    }
    return true;
}

namespace WorldVertexPrefixDetail {
template<unsigned Rows>
inline bool rangesKnown(const WorldVertexOptions& o,
    const std::array<std::array<uint32_t, 4>, 9>& refs) noexcept {
    static_assert(Rows == worldVertexPrefixRows || Rows == worldVertexPrefixRows128);
    if (!worldVertexPrefixOptionsKnown(o)) return false;
    // Subtraction after first<Rows avoids both overflow and wrapped addresses.
    const auto take = [](uint32_t first, unsigned count) noexcept {
        return first < Rows && count <= Rows - first;
    };
    // Fixed0..3,7..8 are already inside the prefix; mode13 also uses4..5.
    // Constant color is read in BOTH VERTEX_COLOR branches.
    if (!take(refs[0][2], 1) || (o.positionConversion && !take(refs[0][1], 2))) return false;
    for (unsigned s = 0; s < 8; ++s) {
        const unsigned mode = o.modes[s];
        const auto& r = refs[s + 1];
        // Tangent input conversion happens globally even when MODE2/3 is void.
        const bool input = mode == 0 || mode == 7 || mode == 13 || mode == 22 ||
                           (o.tangents && (s == 2 || s == 3));
        if (input && o.conversions[s] && !take(r[0], 2)) return false;
        // Conservative: mspos/constant modes can omit this matrix in source,
        // but retaining its range cannot certify an unsafe prefix.
        if (mode != 4 && mode != 7 && o.matrices[s] && !take(r[1], 4)) return false;
        unsigned rows = 0;
        switch (mode) {
            case 1: rows = 4; break;
            case 10: rows = 3; break;
            case 18: rows = s == 1 ? 8 : 3; break; // stage1 includes +7.
            case 17: rows = 6; break;              // LightField includes +5.
            case 16: case 22: rows = 2; break;
            case 7: case 9: case 20: rows = 1; break;
        }
        if (rows && !take(r[2], rows)) return false;
    }
    return true;
}
} // namespace WorldVertexPrefixDetail

inline bool worldVertexPrefix64(const WorldVertexOptions& o,
    const std::array<std::array<uint32_t, 4>, 9>& refs) noexcept {
    return WorldVertexPrefixDetail::rangesKnown<worldVertexPrefixRows>(o, refs);
}
inline bool worldVertexPrefix128(const WorldVertexOptions& o,
    const std::array<std::array<uint32_t, 4>, 9>& refs) noexcept {
    return WorldVertexPrefixDetail::rangesKnown<worldVertexPrefixRows128>(o, refs);
}

namespace WorldVertexPrefixDetail {
inline bool space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}
inline std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    while (!s.empty() && space(s.back())) s.remove_suffix(1);
    return s;
}
inline bool identifierStart(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}
inline bool identifierPart(char c) noexcept { return identifierStart(c) || (c >= '0' && c <= '9'); }
inline int macroIndex(std::string_view name) noexcept {
    constexpr std::string_view fixed[]{"MWCOMP", "POSITION_TRANS", "USE_NORMAL", "USE_TANGENTS",
                                       "NORMALIZE_NORMAL", "VERTEX_COLOR", "USER_CLIP", "NATIVE_VARYING_MASK"};
    for (unsigned i = 0; i < 8; ++i) if (name == fixed[i]) return int(i);
    constexpr std::string_view stage[]{"MODE_", "COORD_", "CONVERT_", "MATRIX_"};
    for (unsigned i = 0; i < 4; ++i)
        if (name.size() == stage[i].size() + 1 && name.starts_with(stage[i]) &&
            name.back() >= '0' && name.back() <= '7') return 8 + 4 * (name.back() - '0') + int(i);
    return -1;
}
inline bool decimal(std::string_view value, unsigned& out) noexcept {
    if (value.empty() || (value.size() > 1 && value.front() == '0')) return false;
    out = 0;
    for (char c : value) {
        if (c < '0' || c > '9' || out > 511) return false;
        out = out * 10 + unsigned(c - '0');
    }
    return out <= 511;
}
inline bool templateHash(std::string_view s) noexcept {
#ifdef __APPLE__
    // Two explicit byte certificates, never generic input normalization:
    // generated raw helpers have120 CRLFs; C++ phase1 may expose their LF form.
    constexpr std::array<unsigned char, 32> raw{0xf3,0x3d,0xfd,0x45,0x4a,0x00,0x41,0xcc,0xd4,0x66,0x3b,0x71,0x4f,0x3b,0x4f,0x63,0x97,0xe4,0xd6,0x92,0xec,0x13,0xee,0x98,0x5f,0xb4,0x29,0x33,0x09,0x13,0xdd,0x47};
    constexpr std::array<unsigned char, 32> lf{0x2c,0x1e,0xd6,0xbf,0x4f,0xa5,0xc1,0x10,0x8c,0x0b,0xdd,0x49,0xe3,0xb7,0x21,0x04,0xf3,0x82,0xbb,0x8e,0x6c,0xa6,0x0a,0xa9,0x0d,0x0e,0x17,0xe3,0x76,0xe5,0x5c,0x02};
    if (s.size() != 27043 && s.size() != 26923) return false;
    std::array<unsigned char, 32> actual{};
    if (!CC_SHA256(s.data(), CC_LONG(s.size()), actual.data())) return false;
    return actual == (s.size() == 27043 ? raw : lf);
#else
    (void)s;
    return false;
#endif
}
} // namespace WorldVertexPrefixDetail

// Validate the WHOLE assembled HLSL, not a caller-supplied digest. The pinned
// template may be followed by the owned raster wrapper/output-only test seam.
// Unknown preprocessing, constant-bank aliases or source changes fall back.
// Exact reflected b0 float4[64]/1024 or float4[128]/2048, and b1 uint4[9]/144, remain a separate
// mandatory translation check before the Metal path may bind a short bank.
inline bool worldVertexPrefixSourceKnown(std::string_view source) noexcept {
    using namespace WorldVertexPrefixDetail;
    try {
        constexpr std::string_view marker = "// Generated from the hash-pinned original VP.xrg and Xenon helpers.\n";
        const auto at = source.find(marker);
        if (at == std::string_view::npos || source.find(marker, at + marker.size()) != std::string_view::npos) return false;
        size_t length = 0;
        for (size_t candidate : {size_t(27043), size_t(26923)})
            if (candidate <= source.size() - at && templateHash(source.substr(at, candidate))) { length = candidate; break; }
        if (!length) return false;
        std::string code(source.substr(0, at));
        code += '\n';
        const size_t suffix = code.size();
        code += source.substr(at + length);
        if (code.find('\\') != std::string::npos || code.find("??") != std::string::npos ||
            code.find("%:") != std::string::npos || code.find("[[") != std::string::npos) return false;
        // Remove comments without fusing tokens or directive lines.
        for (size_t i = 0; i < code.size();) {
            if (code[i] == '"' || code[i] == '\'') return false;
            if (code.compare(i, 2, "//") == 0) {
                const auto end = code.find('\n', i);
                const auto n = (end == std::string::npos ? code.size() : end) - i;
                code.replace(i, n, n, ' '); i += n;
            } else if (code.compare(i, 2, "/*") == 0) {
                const auto end = code.find("*/", i + 2);
                if (end == std::string::npos) return false;
                for (size_t j = i; j < end + 2; ++j) if (code[j] != '\n' && code[j] != '\r') code[j] = ' ';
                i = end + 2;
            } else ++i;
        }
        // Only these exact owned wrapper uniform declarations are permitted.
        constexpr std::string_view wrapperBanks[]{
            "cbuffer NativeViewport:register(b2){float4 nativeDepthRange;float4 nativePromptTransform;};",
            "cbuffer NativeUserClip:register(b3){float4 nativeClipPlanes[6];uint4 nativeClipControl;};",
            "cbuffer NativeCullRange:register(b4){uint nativeCullFirstIndex;uint3 nativeCullPadding;};"};
        for (auto declaration : wrapperBanks) {
            const auto p = code.find(declaration, suffix);
            if (p == std::string::npos || code.find(declaration, p + declaration.size()) != std::string::npos) return false;
            code.replace(p, declaration.size(), declaration.size(), ' ');
        }
        for (size_t p = 0; p < code.size();) {
            if (!identifierStart(code[p])) { ++p; continue; }
            const size_t first = p++;
            while (p < code.size() && identifierPart(code[p])) ++p;
            const std::string_view token(code.data() + first, p - first);
            for (auto forbidden : {"c", "refs", "Constants", "References", "b0", "b1", "cbuffer", "tbuffer", "ConstantBuffer", "uniform", "packoffset"})
                if (token == forbidden) return false;
        }
        std::array<bool, 40> seen{};
        std::array<unsigned, 40> values{};
        std::array<bool, 16> elseSeen{};
        unsigned depth = 0;
        for (size_t pos = 0; pos < code.size();) {
            const auto end = code.find('\n', pos);
            auto line = trim(std::string_view(code).substr(pos, (end == std::string::npos ? code.size() : end) - pos));
            const bool prefix = pos < suffix;
            pos = end == std::string::npos ? code.size() : end + 1;
            if (line.empty()) continue;
            if (line.front() != '#') { if (prefix || line.find('#') != std::string_view::npos) return false; continue; }
            line = trim(line.substr(1));
            const auto split = line.find_first_of(" \t\r");
            const auto directive = line.substr(0, split);
            auto rest = split == std::string_view::npos ? std::string_view{} : trim(line.substr(split));
            if (directive == "define") {
                if (!prefix) return false;
                const auto n = rest.find_first_of(" \t\r");
                if (n == std::string_view::npos) return false;
                const int index = macroIndex(rest.substr(0, n));
                unsigned value = 0;
                if (index < 0 || seen[index] || !decimal(trim(rest.substr(n)), value)) return false;
                seen[index] = true; values[index] = value;
            } else {
                if (prefix) return false;
                if (directive == "if") {
                    bool known = rest == "USER_CLIP == 1" || rest == "USER_CLIP == 2";
                    for (auto bit : {"1", "2", "4", "8", "16", "32", "64", "128", "256"})
                        known = known || rest == std::string("NATIVE_VARYING_MASK & ") + bit;
                    if (!known || depth == elseSeen.size()) return false;
                    elseSeen[depth++] = false;
                } else if (directive == "else") {
                    if (!rest.empty() || !depth || elseSeen[depth - 1]) return false;
                    elseSeen[depth - 1] = true;
                } else if (directive == "endif") {
                    if (!rest.empty() || !depth) return false;
                    --depth;
                } else return false;
            }
        }
        if (depth) return false;
        for (bool present : seen) if (!present) return false;
        if (values[0] || values[6] > 2 || values[7] > 511) return false;
        for (unsigned i = 1; i <= 5; ++i) if (values[i] > 1) return false;
        WorldVertexOptions o;
        o.positionConversion = values[1]; o.normal = values[2]; o.tangents = values[3];
        o.normalizeNormal = values[4]; o.vertexColor = values[5];
        for (unsigned s = 0; s < 8; ++s) {
            const unsigned i = 8 + 4 * s;
            if (values[i] > 255 || values[i + 1] > 7 || values[i + 2] > 1 || values[i + 3] > 1) return false;
            o.modes[s] = uint8_t(values[i]); o.coordinates[s] = uint8_t(values[i + 1]);
            o.conversions[s] = values[i + 2]; o.matrices[s] = values[i + 3];
        }
        return worldVertexPrefixOptionsKnown(o);
    } catch (...) {
        return false;
    }
}
} // namespace DarkRecomp::Native
