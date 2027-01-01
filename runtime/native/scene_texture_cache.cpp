#include "scene_texture_cache.h"
#include "user_data_paths.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace DarkRecomp::Native {
namespace {
bool same(std::wstring_view left, std::wstring_view right) noexcept {
    if (left.size() != right.size()) return false;
    for (size_t i = 0; i < left.size(); ++i) {
        auto c = left[i];
        if (c >= L'A' && c <= L'Z') c += L'a' - L'A';
        if (c != right[i]) return false;
    }
    return true;
}
}
SceneTextureCache::Path SceneTextureCache::classify(std::wstring_view path) noexcept {
    if (same(path, L"content\\textures\\alltextures.000.xtc")) return Path::Texture0;
    if (same(path, L"content\\textures\\alltextures.001.xtc")) return Path::Texture1;
    if (same(path, L"content\\xdf\\ny1_butcher_precache.xdf")) return Path::Enter;
    constexpr std::wstring_view prefix = L"content\\xdf\\";
    if (same(path.substr(0, prefix.size()), prefix)) {
        for (std::wstring_view suffix : {L"_precache.xdf", L"_common.xdf", L"_load.xdf"})
            if (path.size() > prefix.size() + suffix.size() &&
                same(path.substr(path.size() - suffix.size()), suffix)) return Path::Leave;
    }
    return Path::Other;
}
bool SceneTextureCache::eligible(Path path, uint32_t status, uint32_t access,
                                 uint32_t disposition, uint32_t options) noexcept {
    // STATUS_OBJECT_NAME_NOT_FOUND on the retail asynchronous texture path.
    return (path == Path::Texture0 || path == Path::Texture1) &&
        status == 0xc0000034 && access == 0x80100080 && disposition == 1 && options == 0x48;
}
void SceneTextureCache::opened(Path path) {
    if (path != Path::Enter && path != Path::Leave) return;
    std::lock_guard lock(mutex_);
    active_ = path == Path::Enter;
    if (!active_) files_ = {};
}
std::shared_ptr<const CachedWeaponFile> SceneTextureCache::fallback(Path path,
    const std::filesystem::path& original, const std::filesystem::path& gameDirectory,
    const std::filesystem::path& cacheRoot) noexcept {
    if (path != Path::Texture0 && path != Path::Texture1) return {};
    try {
        std::lock_guard lock(mutex_);
        if (!active_ || classify(original.lexically_relative(gameDirectory).make_preferred().wstring()) != path)
            return {};
        std::error_code error;
        if (std::filesystem::exists(original, error) || error) return {};
        const bool secondary = path == Path::Texture1;
        auto& prepared = files_[secondary];
        if (prepared) return prepared;
        requireOrdinaryUserDataPath(cacheRoot, UserDataPathKind::Directory);
        const auto content = gameDirectory / L"Content";
        SceneTextureDetail::File file{
            secondary ? "textures\\alltextures.001.xtc" : "textures\\alltextures.000.xtc",
            secondary ? 147565524u : 1077792745u, {}};
        uint64_t version = 0;
        // The delivery crosses from Chinatown into Butcher. Include the two
        // adjacent maps and the shared directory only, without scanning saves
        // or treating arbitrary archive filenames as paths.
        for (const auto name : {L"GameContext_Create.XDF", L"NY1_Butcher_00001010_Load.XDF",
                 L"NY1_Butcher_Precache.XDF", L"NY1_Chinatown_00001010_Load.XDF",
                 L"NY1_Chinatown_Precache.XDF"}) {
            // Both load archives contain reads for stream 000 only.
            if (secondary && std::wstring_view(name).ends_with(L"_Load.XDF")) continue;
            auto archive = content / L"Xdf" / name;
            requireOrdinaryUserDataPath(archive, UserDataPathKind::File);
            SceneTextureDetail::collect(file, archive, version);
        }
        SceneTextureDetail::compact(file);
        const auto texture = content / L"Textures" /
            (secondary ? L"AllTextures.001.xtc" : L"AllTextures.000.xtc");
        const auto completed = SceneTextureDetail::completeImages(file, texture);
        prepared = SceneTextureDetail::publish(file, cacheRoot);
        std::fprintf(stderr, "[XDF] Recovered %s from %zu verified ranges (%zu streamed images).\n",
                     file.name.c_str(), prepared->ranges.size(), completed);
        return prepared;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[XDF] Cannot recover scene texture file: %s\n", e.what());
    } catch (...) {
        std::fprintf(stderr, "[XDF] Cannot recover scene texture file.\n");
    }
    return {};
}

void SceneTextureDetail::compact(File& file) {
    auto& segments = file.segments;
    std::sort(segments.begin(), segments.end(), [](const auto& a, const auto& b) {
        return a.offset < b.offset;
    });
    size_t used = 0;
    for (size_t i = 0; i < segments.size(); ++i) {
        auto& next = segments[i];
        if (next.bytes.empty() || next.offset > file.size || next.bytes.size() > file.size - next.offset)
            throw std::runtime_error("XDF range exceeds the logical texture file.");
        if (used) {
            auto& previous = segments[used - 1];
            const auto within = next.offset - previous.offset;
            if (within <= previous.bytes.size()) {
                const auto overlap = (std::min)(next.bytes.size(), previous.bytes.size() - within);
                if (overlap && std::memcmp(previous.bytes.data() + within, next.bytes.data(), overlap))
                    throw std::runtime_error("Conflicting XDF texture data.");
                previous.bytes.insert(previous.bytes.end(), next.bytes.begin() + overlap, next.bytes.end());
                continue;
            }
        }
        if (used != i) segments[used] = std::move(next);
        ++used;
    }
    segments.resize(used);
}
}
