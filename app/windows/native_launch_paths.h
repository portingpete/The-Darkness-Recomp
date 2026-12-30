#pragma once
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <cwchar>

namespace DarkRecomp {
// Quote one Windows command-line argument, including trailing backslashes.
inline std::wstring quotePathArgument(const std::filesystem::path& path) {
    std::wstring result = L"\"";
    size_t slashes = 0;
    for (wchar_t c : path.wstring()) {
        if (c == L'\\') { ++slashes; continue; }
        result.append(c == L'\"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        result += c;
    }
    result.append(slashes * 2, L'\\');
    return result + L'\"';
}

inline std::filesystem::path releaseDirectory(const std::filesystem::path& binaryDirectory) {
    const auto build = binaryDirectory.parent_path();
    return build.filename() == L"build_native" ? build.parent_path() : binaryDirectory;
}

inline std::filesystem::path normalizeGameDirectory(const std::filesystem::path& directory) {
    // A trailing separator adds an empty final component. Do not let it move
    // legacy saves and settings one level into the game dump.
    auto path = directory.lexically_normal();
    if (!path.has_filename() && path != path.root_path()) path = path.parent_path();
    return path;
}

inline bool completeDump(const std::filesystem::path& dir) {
    std::error_code ec;
    return std::filesystem::is_regular_file(dir / L"default.xex", ec) &&
        std::filesystem::is_directory(dir / L"Content", ec) &&
        std::filesystem::is_directory(dir / L"System", ec);
}

inline std::filesystem::path gameDirectoryArgument(std::wstring_view option,
                                                   const std::filesystem::path& supplied) {
    if (supplied.empty() || supplied.native().starts_with(L"--"))
        throw std::runtime_error("Missing game path.");
    const bool executable = !_wcsicmp(supplied.filename().c_str(), L"default.xex");
    if (option == L"--rom" && !executable)
        throw std::runtime_error("--rom requires the extracted default.xex.");
    const auto path = std::filesystem::absolute(supplied);
    return normalizeGameDirectory(
        (option == L"--rom" || (option == L"--game" && executable)) ? path.parent_path() : path);
}

// Releases keep the EXE in build_native/Release and Darkness at the release
// root. Resolve from the EXE so desktop and Steam launches do not depend on cwd.
inline std::filesystem::path findInstalledGameDirectory(const std::filesystem::path& executable) {
    auto directory = std::filesystem::absolute(executable).parent_path();
    for (unsigned depth = 0; depth < 4; ++depth) {
        const auto game = directory / L"Darkness";
        if (completeDump(game)) return game;
        const auto parent = directory.parent_path();
        if (parent == directory) break;
        directory = parent;
    }
    throw std::runtime_error("Cannot find a complete Darkness folder (default.xex, Content and System) near DarkRecomp.exe. "
        "Keep the extracted release folder layout, copy your game dump into Darkness, "
        "or specify --game-dir <directory>.");
}
}
