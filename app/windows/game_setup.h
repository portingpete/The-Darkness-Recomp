#pragma once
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

inline bool completeDump(const std::filesystem::path& dir) {
    std::error_code ec;
    return std::filesystem::is_regular_file(dir / L"default.xex", ec) &&
        std::filesystem::is_directory(dir / L"Content", ec) &&
        std::filesystem::is_directory(dir / L"System", ec);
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
    std::ifstream input(file, std::ios::binary);
    std::string utf8;
    if (input && std::getline(input, utf8) && !utf8.empty()) {
        auto dir = file.parent_path() / std::u8string(utf8.begin(), utf8.end());
        if (completeDump(dir)) return dir.lexically_normal();
    }
    return {};
}

inline void rememberDump(const std::filesystem::path& file, const std::filesystem::path& dir) {
    auto relative = dir.lexically_relative(file.parent_path());
    const auto utf8 = (relative.empty() ? dir : relative).generic_u8string();
    // Use a private sibling so an interrupted setup leaves the previous choice intact.
    auto temp = file;
    temp += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    HANDLE output = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (output == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot save the dump path beside DarkRecomp.exe.");
    DWORD written = 0;
    const bool saved = WriteFile(output, utf8.data(), DWORD(utf8.size()), &written, nullptr) &&
        written == utf8.size() && FlushFileBuffers(output);
    CloseHandle(output);
    if (!saved || !MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temp.c_str());
        throw std::runtime_error("Cannot save the dump path beside DarkRecomp.exe.");
    }
}
}
