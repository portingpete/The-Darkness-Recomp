#pragma once
#include "developer_weapon_assets.h"
#include <array>
#include <mutex>
#include <string_view>

namespace DarkRecomp::Native {
// Only failed, read-only disc opens can consult this cache. A real loose
// file, an installed replacement and the game's normal XDF reader win first.
class SceneTextureCache {
public:
    enum class Path { Other, Enter, Leave, Texture0, Texture1 };
    static Path classify(std::wstring_view relative) noexcept;
    static bool eligible(Path path, uint32_t status, uint32_t access, uint32_t disposition,
                         uint32_t options) noexcept;
    void opened(Path path);
    std::shared_ptr<const CachedWeaponFile> fallback(Path path,
        const std::filesystem::path& original, const std::filesystem::path& gameDirectory,
        const std::filesystem::path& cacheRoot) noexcept;
private:
    std::mutex mutex_;
    bool active_ = false;
    std::array<std::shared_ptr<const CachedWeaponFile>, 2> files_;
};

namespace SceneTextureDetail {
using DeveloperWeaponAssetDetail::File;
struct Mapping { uint32_t first, end, source, offset, limit; };
struct Table { const uint8_t* data; uint32_t bytes, size; };
extern "C" uint32_t dark_xdf_inflate(const uint8_t*, uint32_t, uint8_t*, uint32_t);
extern "C" uint32_t dark_xtc_map(const uint8_t*, uint32_t, uint32_t, const Table*, Mapping*, uint32_t);

// Every returned interval is backed by verified bytes. Work in a private
// builder until the complete set has passed overlap and identity checks.
void compact(File& file);
void collect(File& file, const std::filesystem::path& archive, uint64_t& version);
size_t completeImages(File& file, const std::filesystem::path& texture);
std::shared_ptr<const CachedWeaponFile> publish(const File& file, const std::filesystem::path& cacheRoot);
}
}
