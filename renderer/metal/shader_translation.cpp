#include "shader_translation.h"
#include "renderer/engine/world_vertex_prefix.h"
#include <SPIRV/GlslangToSpv.h>
#include <cctype>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <iterator>
#include <mutex>
#include <optional>
#include <regex>
#include <spirv_msl.hpp>
#include <stdexcept>

namespace DarkRecomp::Metal {
bool Detail::compactFragmentBankSource(std::string &source) {
    constexpr std::string_view declaration =
        "cbuffer FragmentConstants : register(b0) { float4 env[256]; }";
    // These can change token/comment boundaries in preprocessing phases.
    // Reject before stripping comments, without assuming frontend support.
    if (source.find('\\') != std::string::npos || source.find("??") != std::string::npos ||
        source.find("%:") != std::string::npos) return false;
    // Comments cannot supply a declaration/access proof. Unknown strings,
    // includes or token pasting could introduce uninspected source: fall back.
    std::string code = source;
    for (size_t i = 0; i < code.size();) {
        if (code[i] == '"' || code[i] == '\'') return false;
        if (code.compare(i, 2, "//") == 0) {
            const auto end = code.find('\n', i);
            const auto length = (end == std::string::npos ? code.size() : end) - i;
            code.replace(i, length, length, ' '); i += length;
        } else if (code.compare(i, 2, "/*") == 0) {
            const auto end = code.find("*/", i + 2);
            if (end == std::string::npos) return false;
            const auto length = end + 2 - i;
            code.replace(i, length, length, ' '); i += length;
        } else ++i;
    }
    if (code.find("##") != std::string::npos || code.find("%:") != std::string::npos ||
        code.find("??") != std::string::npos || code.find('\\') != std::string::npos ||
        std::regex_search(code, std::regex(R"(#\s*(include|import)\b)")) ||
        std::regex_search(code, std::regex(R"(\[\s*\[)")) ||
        std::regex_search(code, std::regex(R"(#\s*(define|undef)\s+(cbuffer|float4|env|register|b0|FragmentConstants)\b)")))
        return false;
    const auto at = code.find(declaration);
    if (at == std::string::npos || code.find(declaration, at + declaration.size()) != std::string::npos ||
        source.compare(at, declaration.size(), declaration) != 0) return false;
    const std::regex identifier(R"(\benv\b)");
    for (auto it = std::sregex_iterator(code.begin(), code.end(), identifier);
         it != std::sregex_iterator(); ++it) {
        size_t p = size_t(it->position());
        if (p >= at && p < at + declaration.size()) continue;
        p += 3;
        const auto space = [&] { while (p < code.size() && std::isspace(static_cast<unsigned char>(code[p]))) ++p; };
        space(); if (p == code.size() || code[p++] != '[') return false;
        space();
        if (p == code.size() || !std::isdigit(static_cast<unsigned char>(code[p]))) return false;
        unsigned index = 0;
        while (p < code.size() && std::isdigit(static_cast<unsigned char>(code[p]))) {
            // Also reject ambiguous octal/oversized/macro expressions.
            if ((index == 0 && code[p] == '0' && p + 1 < code.size() && std::isdigit(static_cast<unsigned char>(code[p + 1]))) ||
                index > 63) return false;
            index = index * 10 + unsigned(code[p++] - '0');
        }
        space(); if (index >= 64 || p == code.size() || code[p] != ']') return false;
    }
    std::string changed = source;
    const auto extent = at + declaration.find("[256]") + 1;
    changed.replace(extent, 3, "64");
    source.swap(changed);
    return true;
}
uint8_t Detail::applyFragmentContractOffHelpers(std::string &source) {
    struct Helper {const char *name, *body;};
    constexpr Helper helpers[]{{"spvFAdd", "return fma(T(1), l, r);"},
                               {"spvFSub", "return fma(T(-1), r, l);"},
                               {"spvFMul", "return fma(l, r, T(0));"}};
    // Validate every shape before mutation. Neither matrix helpers nor other
    // optnone functions are eligible for this fragment-only policy.
    for (const auto &helper : helpers) {
        const std::regex identifier("\\b" + std::string(helper.name) + "\\s*\\(");
        if (!std::regex_search(source, identifier))
            continue;
        const std::string expected = "template<typename T>\n[[clang::optnone]] T " +
            std::string(helper.name) + "(T l, T r)\n{\n    " + helper.body + "\n}\n";
        const auto at = source.find(expected);
        const std::regex definition("\\b" + std::string(helper.name) + "\\s*\\([^)]*\\)\\s*\\{");
        const auto definitions = std::distance(std::sregex_iterator(source.begin(), source.end(), definition),
                                              std::sregex_iterator());
        if (at == std::string::npos || definitions != 1 ||
            source.find(expected, at + expected.size()) != std::string::npos)
            throw std::runtime_error("Unexpected SPIRV-Cross NoContraction helper shape: " +
                                     std::string(helper.name));
    }
    uint8_t count = 0;
    for (const auto &helper : helpers) {
        const std::string expected = "template<typename T>\n[[clang::optnone]] T " +
            std::string(helper.name) + "(T l, T r)\n{\n    " + helper.body + "\n}\n";
        const auto at = source.find(expected);
        if (at == std::string::npos)
            continue;
        const std::string replacement = "template<typename T>\ninline T " + std::string(helper.name) +
            "(T l, T r)\n{\n#pragma METAL fp contract(off)\n    " + helper.body + "\n}\n";
        source.replace(at, expected.size(), replacement);
        ++count;
    }
    return count;
}

TranslatedShader translateHlsl(std::string_view source, std::string_view entry, bool vertex,
                              TranslationOptions policy) {
    const std::string_view original = source;
    std::string compactSource;
    bool compact = false;
    bool vertexPrefix = false;
    if (!vertex && policy.compactFragmentBank) {
        compactSource.assign(source);
        compact = Detail::compactFragmentBankSource(compactSource);
        if (compact) source = compactSource;
    }
    const unsigned vertexPrefixRows = policy.vertexPrefix64 ? 64u : policy.vertexPrefix128 ? 128u : 0u;
    if (vertex && vertexPrefixRows && Native::worldVertexPrefixSourceKnown(source)) {
        constexpr std::string_view declaration = "cbuffer Constants : register(b0) { float4 c[256]; }";
        const auto at = source.find(declaration);
        if (at != std::string_view::npos && source.find(declaration, at + declaration.size()) == std::string_view::npos) {
            compactSource.assign(source);
            compactSource.replace(at + declaration.find("[256]") + 1, 3, std::to_string(vertexPrefixRows));
            source = compactSource;
            vertexPrefix = true;
        }
    }
    const auto originalLayout = [&] {
        auto legacy = policy;
        legacy.compactFragmentBank = false;
        legacy.vertexPrefix64 = false;
        legacy.vertexPrefix128 = false;
        return translateHlsl(original, entry, vertex, legacy);
    };
    if (vertex && policy.fragmentContractOffHelpers)
        throw std::runtime_error("Fragment contract-off helper policy cannot apply to a vertex shader");
    static std::once_flag initialize;
    std::call_once(initialize, [] {
        if (!glslang::InitializeProcess())
            throw std::runtime_error("glslang initialization failed");
    });
    const EShLanguage stage = vertex ? EShLangVertex : EShLangFragment;
    glslang::TShader shader(stage);
    const char *text = source.data();
    const int size = int(source.size());
    shader.setStringsWithLengths(&text, &size, 1);
    const std::string selectedEntry(entry);
    shader.setEntryPoint(selectedEntry.c_str());
    shader.setSourceEntryPoint(selectedEntry.c_str());
    shader.setEnvInput(glslang::EShSourceHlsl, stage, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    shader.setAutoMapBindings(true);
    shader.setAutoMapLocations(true);
    shader.setHlslIoMapping(true);
    constexpr auto messages = EShMessages(EShMsgSpvRules | EShMsgVulkanRules | EShMsgReadHlsl);
    if (!shader.parse(GetDefaultResources(), 100, false, messages)) {
        if (compact || vertexPrefix) return originalLayout();
        throw std::runtime_error("HLSL parse failed: " + std::string(shader.getInfoLog()));
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(messages)) {
        if (compact || vertexPrefix) return originalLayout();
        throw std::runtime_error("HLSL link failed: " + std::string(program.getInfoLog()));
    }
    std::vector<uint32_t> spirv;
    glslang::SpvOptions options;
    // HLSL legalization includes precise-safe dead-code elimination. The
    // original templates intentionally issue optional texture fetches before
    // variant-specific arithmetic; unused fetches must disappear before
    // reflection, matching D3DCompile's optimized executable bindings.
    options.disableOptimizer = false;
    glslang::GlslangToSpv(*program.getIntermediate(stage), spirv, &options);
    spirv_cross::CompilerMSL compiler(std::move(spirv));
    auto resources = compiler.get_shader_resources();
    TranslatedShader result;
    if (vertexPrefix) {
        bool layout = resources.push_constant_buffers.empty() && resources.storage_images.empty() &&
                      resources.atomic_counters.empty() && resources.shader_record_buffers.empty() &&
                      resources.subpass_inputs.empty() && resources.acceleration_structures.empty() &&
                      resources.gl_plain_uniforms.empty() && resources.tensors.empty() &&
                      resources.separate_images.empty() && resources.separate_samplers.empty() &&
                      resources.sampled_images.empty();
        unsigned banks = 0, references = 0;
        std::array<bool, 5> seen{};
        try {
            for (const auto &resource : resources.storage_buffers) {
                const auto binding = compiler.get_decoration(resource.id, spv::DecorationBinding);
                if (!compiler.has_decoration(resource.id, spv::DecorationBinding) ||
                    compiler.get_decoration(resource.id, spv::DecorationDescriptorSet) != 0 ||
                    !((binding == 16 && resource.name == "nativeCullVertices") ||
                      (binding == 17 && resource.name == "nativeCullIndices") ||
                      (binding == 30 && resource.name == "nativeVertexProbe"))) layout = false;
            }
            for (const auto &resource : resources.uniform_buffers) {
                const auto &type = compiler.get_type(resource.base_type_id);
                const auto binding = compiler.get_decoration(resource.id, spv::DecorationBinding);
                const bool bank = type.member_types.size() == 1 && compiler.get_member_name(resource.base_type_id, 0) == "c";
                const bool refs = type.member_types.size() == 1 && compiler.get_member_name(resource.base_type_id, 0) == "refs";
                if (!compiler.has_decoration(resource.id, spv::DecorationBinding) ||
                    compiler.get_decoration(resource.id, spv::DecorationDescriptorSet) != 0 ||
                    binding >= seen.size() || seen[binding]) {
                    layout = false; break;
                }
                seen[binding] = true;
                if (binding > 1) {
                    // Only the exact three owned raster-wrapper uniform
                    // blocks may accompany the original bank/references.
                    // An implicit $Globals/register(cN) alias is unknown.
                    const bool two = type.member_types.size() == 2;
                    const auto first = two ? compiler.get_member_name(resource.base_type_id, 0) : "";
                    const auto second = two ? compiler.get_member_name(resource.base_type_id, 1) : "";
                    const auto bytes = compiler.get_declared_struct_size(type);
                    layout &= !bank && !refs &&
                              ((binding == 2 && first == "nativeDepthRange" && second == "nativePromptTransform" && bytes == 32) ||
                               (binding == 3 && first == "nativeClipPlanes" && second == "nativeClipControl" && bytes == 112) ||
                               (binding == 4 && first == "nativeCullFirstIndex" && second == "nativeCullPadding" && bytes == 16));
                    continue;
                }
                if (!((bank && binding == 0 && ++banks == 1) || (refs && binding == 1 && ++references == 1))) {
                    layout = false; break;
                }
                const auto &array = compiler.get_type(type.member_types[0]);
                layout &= array.basetype == (bank ? spirv_cross::SPIRType::Float : spirv_cross::SPIRType::UInt) &&
                          array.width == 32 && array.vecsize == 4 && array.columns == 1 &&
                          array.array.size() == 1 && array.array_size_literal.size() == 1 &&
                          array.array_size_literal[0] && array.array[0] == (bank ? vertexPrefixRows : 9u) &&
                          compiler.get_declared_struct_size(type) == (bank ? vertexPrefixRows * 16u : 144u) &&
                          compiler.has_member_decoration(resource.base_type_id, 0, spv::DecorationOffset) &&
                          compiler.get_member_decoration(resource.base_type_id, 0, spv::DecorationOffset) == 0 &&
                          compiler.get_decoration(type.member_types[0], spv::DecorationArrayStride) == 16;
            }
        } catch (const std::exception &) { layout = false; }
        // Position always reads the bank. References may be wholly removed by
        // precise-safe DCE for a position-only, unconverted unskinned variant.
        if (!layout || banks != 1) return originalLayout();
        result.vertexBankBytes = uint16_t(vertexPrefixRows * 16u);
    }
    if (compact) {
        // Unknown storage/push layouts cannot be mistaken for an optimized-out
        // constant bank, even when uniform_buffers contains no binding0.
        bool layout = resources.push_constant_buffers.empty() && resources.storage_buffers.empty() &&
                      resources.storage_images.empty() && resources.atomic_counters.empty() &&
                      resources.shader_record_buffers.empty() && resources.subpass_inputs.empty() &&
                      resources.acceleration_structures.empty() && resources.gl_plain_uniforms.empty() &&
                      resources.tensors.empty();
        unsigned banks = 0;
        try {
            for (const auto &resource : resources.uniform_buffers) {
                if (!layout) break;
                const auto &type = compiler.get_type(resource.base_type_id);
                const bool env = type.member_types.size() == 1 &&
                                 compiler.get_member_name(resource.base_type_id, 0) == "env";
                const auto binding = compiler.get_decoration(resource.id, spv::DecorationBinding);
                if (binding != 0 && !env) continue;
                if (!env || !compiler.has_decoration(resource.id, spv::DecorationBinding) || binding != 0 ||
                    compiler.get_decoration(resource.id, spv::DecorationDescriptorSet) != 0 || ++banks > 1) {
                    layout = false; break;
                }
                const auto &array = compiler.get_type(type.member_types[0]);
                layout = array.basetype == spirv_cross::SPIRType::Float && array.width == 32 &&
                         array.vecsize == 4 && array.columns == 1 && array.array.size() == 1 &&
                         array.array_size_literal.size() == 1 && array.array_size_literal[0] &&
                         array.array[0] == 64 && compiler.get_declared_struct_size(type) == 1024 &&
                         compiler.has_member_decoration(resource.base_type_id, 0, spv::DecorationOffset) &&
                         compiler.get_member_decoration(resource.base_type_id, 0, spv::DecorationOffset) == 0 &&
                         compiler.get_decoration(type.member_types[0], spv::DecorationArrayStride) == 16;
                if (!layout) break;
            }
        } catch (const std::exception &) { layout = false; }
        if (!layout) {
            // Recompile the exact original declaration/source rather than
            // reject a shader whose layout could not be proven equivalent.
            return originalLayout();
        }
        // No remaining bank means the optimizer removed all env accesses;
        // its absence is also safe, while the host still binds the whole 1 KiB.
        result.fragmentBankBytes = 1024;
    }
    for (const auto &resource : resources.separate_images) {
        const auto slot = compiler.get_decoration(resource.id, spv::DecorationBinding);
        if (slot >= 16)
            throw std::runtime_error("Original texture binding exceeds native slot budget");
        result.textures |= 1u << slot;
        if (compiler.get_type(resource.type_id).image.dim == spv::DimCube)
            result.cubes |= 1u << slot;
    }
    if (vertex)
        for (const auto &input : resources.stage_inputs)
            result.attributes.push_back(
                {compiler.get_decoration(input.id, spv::DecorationLocation), input.name});
    if (vertex) {
        bool position = false;
        for (const auto &builtin : resources.builtin_outputs) {
            if (builtin.builtin != spv::BuiltInPosition)
                continue;
            const auto &resource = builtin.resource;
            const auto &type = compiler.get_type(resource.base_type_id);
            if (type.basetype == spirv_cross::SPIRType::Struct) {
                for (uint32_t member = 0; member < type.member_types.size(); ++member)
                    if (compiler.has_member_decoration(resource.base_type_id, member,
                                                       spv::DecorationBuiltIn) &&
                        compiler.get_member_decoration(resource.base_type_id, member,
                                                       spv::DecorationBuiltIn) == spv::BuiltInPosition) {
                        compiler.set_member_decoration(resource.base_type_id, member,
                                                       spv::DecorationInvariant);
                        position = true;
                    }
            } else {
                compiler.set_decoration(resource.id, spv::DecorationInvariant);
                position = true;
            }
        }
        if (!position)
            throw std::runtime_error("Translated vertex shader has no position output to make invariant");
    }
    // Stable locations are shared across independently compiled stages.
    // Original HLSL arrays arrive as tex[n]; sparse native outputs use texN.
    auto varyingLocation = [](std::string_view name) -> std::optional<unsigned> {
        if (name == "color" || name.ends_with(".color") || name.ends_with("_color"))
            return 8;
        const auto tex = name.rfind("tex");
        if (tex == std::string_view::npos || (tex && name[tex - 1] != '.' && name[tex - 1] != '_'))
            return {};
        size_t begin = tex + 3;
        if (begin == name.size())
            return 0;
        const bool bracket = name[begin] == '[';
        if (bracket)
            ++begin;
        size_t end = begin;
        unsigned index = 0;
        while (end < name.size() && std::isdigit(static_cast<unsigned char>(name[end]))) {
            index = index * 10 + unsigned(name[end++] - '0');
            if (index > 7)
                return {};
        }
        if (end == begin || end + (bracket ? 1 : 0) != name.size() || (bracket && name[end] != ']'))
            return {};
        return index;
    };
    for (const auto &resource : vertex ? resources.stage_outputs : resources.stage_inputs)
        if (const auto location = varyingLocation(resource.name))
            compiler.set_decoration(resource.id, spv::DecorationLocation, *location);
    if (!vertex) {
        const auto active = compiler.get_shader_resources(compiler.get_active_interface_variables());
        for (const auto &input : active.stage_inputs) {
            const auto location = varyingLocation(input.name);
            if (!location) {
                result.varyingMask = 0x1ff;
                break;
            }
            const auto &type = compiler.get_type(input.type_id);
            unsigned count = 1;
            for (size_t axis = 0; axis < type.array.size(); ++axis) {
                if (!type.array_size_literal[axis] || !type.array[axis] || type.array[axis] > 8 ||
                    count > 9 / type.array[axis]) {
                    count = 10;
                    break;
                }
                count *= type.array[axis];
            }
            if (*location + count > 9) {
                result.varyingMask = 0x1ff;
                break;
            }
            result.varyingMask |= uint16_t(((1u << count) - 1) << *location);
        }
    }
    spirv_cross::CompilerMSL::Options msl;
    msl.platform = spirv_cross::CompilerMSL::Options::macOS;
    msl.set_msl_version(2, 3);
    msl.enable_decoration_binding = true;
    compiler.set_msl_options(msl);
    try { result.source = compiler.compile(); }
    catch (const std::exception &) {
        if (compact || vertexPrefix) return originalLayout();
        throw;
    }
    if (policy.fragmentContractOffHelpers)
        result.contractOffHelperCount = Detail::applyFragmentContractOffHelpers(result.source);
    if (vertex && result.source.find("[[position, invariant]]") == std::string::npos)
        throw std::runtime_error("Translated Metal vertex position lost its invariant attribute");
    result.entry = compiler.get_cleansed_entry_point_name(
        selectedEntry, vertex ? spv::ExecutionModelVertex : spv::ExecutionModelFragment);
    return result;
}
} // namespace DarkRecomp::Metal
