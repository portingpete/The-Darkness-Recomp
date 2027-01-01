#pragma once
#include "native_launch_paths.h"
#include "runtime/native/profile_file.h"
#include <windows.h>
#include <commdlg.h>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>

namespace DarkRecomp {
inline bool hasGameProfile(const std::filesystem::path& root) {
    std::error_code ec;
    return std::filesystem::is_regular_file(root / L"DarkRecomp.settings.ini", ec) ||
        std::filesystem::is_regular_file(root / L"saves/achievements.dat", ec) ||
        std::filesystem::is_directory(root / L"saves/00000001_DEFAULT", ec);
}

inline std::optional<std::filesystem::path> chooseDump() {
    wchar_t file[32768]{};
    OPENFILENAMEW dialog{sizeof(dialog)};
    dialog.lpstrTitle = L"Select default.xex in your extracted Xbox 360 game";
    dialog.lpstrFilter = L"Original game executable\0default.xex\0";
    dialog.lpstrFile = file;
    dialog.nMaxFile = DWORD(std::size(file));
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_DONTADDTORECENT;
    if (GetOpenFileNameW(&dialog)) return std::filesystem::path(file).parent_path();
    if (CommDlgExtendedError()) throw std::runtime_error("Could not open the game file picker.");
    return std::nullopt;
}

inline std::filesystem::path rememberedDump(const std::filesystem::path& file) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec) ||
        std::filesystem::file_size(file, ec) > 4 * 32768 || ec) return {};
    std::ifstream input(file, std::ios::binary);
    std::string utf8;
    if (!std::getline(input, utf8)) return {};
    if (!utf8.empty() && utf8.back() == '\r') utf8.pop_back();
    if (utf8.empty() || utf8.find('\0') != std::string::npos) return {};
    try {
        auto dir = normalizeGameDirectory(file.parent_path() / std::u8string(utf8.begin(), utf8.end()));
        if (completeDump(dir)) return dir;
    } catch (const std::system_error&) {
        // An invalid UTF-8 selection should reopen setup.
    }
    return {};
}

// The settings window must edit the same profile that the game will open.
// An inferred portable profile does not relocate the saved game selection.
struct GameSetup {
    std::filesystem::path bin, requestedProfile;

    std::filesystem::path locationFile() const {
        return (requestedProfile.empty() ? bin : requestedProfile) / L"DarkRecomp.dump-path";
    }
    std::filesystem::path installedGame() const {
        auto selected = rememberedDump(locationFile());
        return selected.empty() ? findInstalledGameDirectory(bin / L"DarkRecomp.exe") : selected;
    }
    std::filesystem::path installedProfile() const {
        const auto release = releaseDirectory(bin);
        if (!requestedProfile.empty())
            throw std::runtime_error("Use --installed-profile without --user-data-dir or RECOMPLAUNCHER_DATA.");
        if (bin != release / L"build_native/Release" || !hasGameProfile(release))
            throw std::runtime_error("Cannot find an existing save profile in the installed release.");
        return release;
    }
    std::filesystem::path profileFor(const std::filesystem::path& game) const {
        if (!requestedProfile.empty()) return requestedProfile;
        const auto release = releaseDirectory(bin);
        const auto portable = release / L"user-data";
        if (std::filesystem::equivalent(game.parent_path(), release)) return {};
        // Preserve an existing profile beside an external dump. Once a
        // portable profile exists it takes priority on every subsequent run.
        if (hasGameProfile(portable) || !hasGameProfile(game.parent_path())) return portable;
        return {};
    }
};

inline void rememberDump(const std::filesystem::path& file, const std::filesystem::path& dir) {
    auto relative = dir.lexically_relative(file.parent_path());
    const auto utf8 = (relative.empty() ? dir : relative).generic_u8string();
    if (Native::writeProfileFile(file, {{utf8.data(), utf8.size()}}) != ERROR_SUCCESS)
        throw std::runtime_error("Cannot save the selected dump path.");
}
}
