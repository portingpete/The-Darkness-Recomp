#pragma once
#include <windows.h>
#if defined(_WIN32)
#include <winioctl.h>
#endif
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace DarkRecomp::Native {
enum class UserDataPathKind { Any, Directory, File };
inline bool ordinaryUserDataAttributes(DWORD attributes) noexcept {
    return attributes != INVALID_FILE_ATTRIBUTES &&
        !(attributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE));
}
namespace UserDataDetail {
// The Linux wrapper owns this one top-level directory. Wine's drive links
// live inside it. Check its own attributes and never follow it into a prefix.
inline bool linuxRuntimeDirectory(bool wine, unsigned depth, const std::filesystem::path& path) {
    return wine && depth == 0 && path.filename() == L"linux-install";
}
#if defined(_WIN32)
inline bool underWine() noexcept {
    static const bool result = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
    return result;
}
// Wine synthesizes a mount tag at the Unix filesystem root and whenever
// st_dev changes (e.g. /home in Steam Runtime). A real Windows junction
// has reparse data. A Unix directory link has a different *name* tag,
// even when its target happens to be a mount point.
inline bool syntheticMount(bool wine, DWORD nameTag, DWORD handleTag, DWORD queryError) noexcept {
    return wine && nameTag == IO_REPARSE_TAG_MOUNT_POINT && handleTag == IO_REPARSE_TAG_MOUNT_POINT &&
           queryError == ERROR_NOT_A_REPARSE_POINT;
}
inline bool wineMountAncestor(const std::filesystem::path& directory, DWORD attributes) {
    if (!underWine() || attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DEVICE) ||
        !(attributes & FILE_ATTRIBUTE_DIRECTORY) || !(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    DWORD nameTag = IO_REPARSE_TAG_MOUNT_POINT;
    if (directory.has_relative_path()) {
        WIN32_FIND_DATAW entry{};
        const HANDLE search = FindFirstFileW(directory.c_str(), &entry);
        if (search == INVALID_HANDLE_VALUE) return false;
        FindClose(search);
        nameTag = entry.dwReserved0;
        if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            nameTag != IO_REPARSE_TAG_MOUNT_POINT) return false;
    } else {
        // FindFirstFileW cannot query a drive root. Exclude UNC/device paths.
        const auto drive = directory.root_name().native();
        if (drive.size() != 2 || drive[1] != L':') return false;
    }
    const HANDLE handle = CreateFileW(directory.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    FILE_ATTRIBUTE_TAG_INFO info{};
    DWORD error = ERROR_SUCCESS, returned = 0;
    unsigned char buffer[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
    if (GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &info, sizeof(info)) &&
        !DeviceIoControl(handle, FSCTL_GET_REPARSE_POINT, nullptr, 0, buffer, sizeof(buffer), &returned, nullptr))
        error = GetLastError();
    CloseHandle(handle);
    return syntheticMount(underWine(), nameTag, info.ReparseTag, error);
}
inline bool absentOnWine(const std::filesystem::path& path) {
    if (!underWine()) return true;
    // Wine reports a dangling symlink as "not found" to GetFileAttributesW,
    // but FindFirstFileW returns ERROR_NO_MORE_FILES rather than file/path
    // not found. Never create a destination through an ambiguous entry.
    WIN32_FIND_DATAW entry{};
    const HANDLE search = FindFirstFileW(path.c_str(), &entry);
    if (search != INVALID_HANDLE_VALUE) {
        FindClose(search);
        return false;
    }
    const DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}
#else
inline bool wineMountAncestor(const std::filesystem::path&, DWORD) { return false; }
inline bool absentOnWine(const std::filesystem::path&) { return true; }
#endif
}
// Inspect each existing ancestor without following reparse entries. Missing
// destinations are permitted. Only ancestors may be Wine filesystem mounts.
inline bool ordinaryUserDataPath(const std::filesystem::path& path,
                                UserDataPathKind kind = UserDataPathKind::Any) {
    if (!path.is_absolute()) return false;
    for (const auto& component : path) if (component == L"..") return false;
    const auto relative = path.relative_path();
    auto next = relative.begin();
    for (auto current = path.root_path();;) {
        while (next != relative.end() && (next->empty() || *next == L".")) ++next;
        const bool ancestor = next != relative.end();
        const DWORD attributes = GetFileAttributesW(current.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const DWORD error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return false;
            return UserDataDetail::absentOnWine(current);
        } else {
            if (!ordinaryUserDataAttributes(attributes) &&
                !(ancestor && UserDataDetail::wineMountAncestor(current, attributes))) return false;
            const bool directory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if ((ancestor || kind == UserDataPathKind::Directory) && !directory) return false;
            if (!ancestor && kind == UserDataPathKind::File && directory) return false;
        }
        if (!ancestor) break;
        current /= *next++;
    }
    return true;
}
inline void requireOrdinaryUserDataPath(const std::filesystem::path& path,
                                      UserDataPathKind kind = UserDataPathKind::Any) {
    if (!ordinaryUserDataPath(path, kind))
        throw std::runtime_error("User-data destination or ancestor is not an ordinary path");
}
inline void validateUserDataDirectory(const std::filesystem::path& root, bool profileRoot = true) {
    requireOrdinaryUserDataPath(root, UserDataPathKind::Directory);
    const DWORD rootAttributes = GetFileAttributesW(root.c_str());
    if (rootAttributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return;
        throw std::runtime_error("User-data root cannot be inspected");
    }
    if (!ordinaryUserDataAttributes(rootAttributes) || !(rootAttributes & FILE_ATTRIBUTE_DIRECTORY))
        throw std::runtime_error("User-data root is not an ordinary directory");
    std::vector<std::pair<std::filesystem::path, unsigned>> pending{{root, 0}};
    size_t visited = 0;
    while (!pending.empty()) {
        auto [directory, depth] = std::move(pending.back()); pending.pop_back();
        if (depth > 128) throw std::runtime_error("User-data validation depth exceeded");
        requireOrdinaryUserDataPath(directory, UserDataPathKind::Directory);
        for (const auto& entry : std::filesystem::directory_iterator(directory)) {
            if (++visited > 100000) throw std::runtime_error("User-data validation entry bound exceeded");
            const DWORD attributes = GetFileAttributesW(entry.path().c_str());
            if (!ordinaryUserDataAttributes(attributes))
                throw std::runtime_error("User-data directory contains a reparse or unreadable entry");
#if defined(_WIN32)
            if (profileRoot && UserDataDetail::linuxRuntimeDirectory(UserDataDetail::underWine(), depth, entry.path()))
                continue;
#endif
            if (attributes & FILE_ATTRIBUTE_DIRECTORY) pending.emplace_back(entry.path(), depth + 1);
        }
    }
}
inline std::filesystem::path userDataDirectoryArgument(std::wstring_view value) {
    if (value.empty() || value.starts_with(L"--"))
        throw std::runtime_error("--user-data-dir requires a directory");
    std::filesystem::path requested(value);
    for (const auto& component : requested)
        if (component == L"..") throw std::runtime_error("--user-data-dir cannot contain parent segments");
    auto root = std::filesystem::absolute(requested).lexically_normal();
    validateUserDataDirectory(root);
    return root;
}
// RecompLauncher translates this path for Proton. Never fall back to a shared
// profile on an invalid launcher path. An explicit CLI choice takes priority.
inline std::filesystem::path launcherUserDataDirectory(const std::filesystem::path& explicitRoot) {
    if (!explicitRoot.empty()) return explicitRoot;
#if defined(_WIN32)
    constexpr wchar_t variable[] = L"RECOMPLAUNCHER_DATA";
    const DWORD size = GetEnvironmentVariableW(variable, nullptr, 0);
    if (!size && GetLastError() == ERROR_ENVVAR_NOT_FOUND) return {};
    std::wstring value(size, L'\0');
    const DWORD length = GetEnvironmentVariableW(variable, value.data(), size);
    if (!length || length >= size)
        throw std::runtime_error("Cannot read RECOMPLAUNCHER_DATA.");
    value.resize(length);
    if (!std::filesystem::path(value).is_absolute())
        throw std::runtime_error("RECOMPLAUNCHER_DATA must be an absolute directory.");
    return userDataDirectoryArgument(value);
#else
    // POSIX paths use native UTF-8. The Mac Win32 shim does not expose
    // ERROR_ENVVAR_NOT_FOUND or set last-error for a missing variable.
    const char* value = std::getenv("RECOMPLAUNCHER_DATA");
    if (!value) return {};
    const std::filesystem::path root(value);
    if (!root.is_absolute())
        throw std::runtime_error("RECOMPLAUNCHER_DATA must be an absolute directory.");
    validateUserDataDirectory(root);
    return root;
#endif
}
enum class ProfileLayout { Automatic, Installed };
struct UserDataPaths {
    bool isolated = false;
    std::filesystem::path root, settings, saves, guestCache, menuCache, developerCache, shaderCache;
    ProfileLayout layout = ProfileLayout::Automatic;
};
// Callers retain their existing game spelling: native_main uses absolute(),
// while Memory uses its canonical directory. Omitted-flag behavior is unchanged.
inline UserDataPaths resolveUserDataPaths(const std::filesystem::path& gameDirectory,
                                         const std::filesystem::path& requestedRoot = {},
                                         ProfileLayout layout = ProfileLayout::Automatic) {
    UserDataPaths result;
    result.layout = layout;
    result.isolated = !requestedRoot.empty();
    const bool installed = layout == ProfileLayout::Installed;
    if (installed) {
        // The caller derives this directory from the executable. It contains
        // the bundled game as well as the profile, so check writable paths only.
        requireOrdinaryUserDataPath(requestedRoot, UserDataPathKind::Directory);
        result.root = requestedRoot;
    } else {
        result.root = result.isolated ? userDataDirectoryArgument(requestedRoot.wstring()) : gameDirectory.parent_path();
    }
    result.settings = result.root / L"DarkRecomp.settings.ini";
    result.saves = result.root / L"saves";
    const bool managed = result.isolated && !installed;
    const auto caches = result.root / (managed ? L"cache" : L"build_native/run");
    result.guestCache = caches / (managed ? L"guest" : L"cache");
    result.menuCache = caches / L"native-menu";
    result.developerCache = caches / L"developer-weapons";
    if (result.isolated) {
        result.shaderCache = installed ? result.root / L"build_native/Release/DarkRecompShaderCache" : caches / L"shaders";
        requireOrdinaryUserDataPath(result.settings, UserDataPathKind::File);
        for (const auto& directory : {result.saves, result.guestCache, result.menuCache, result.developerCache, result.shaderCache})
            requireOrdinaryUserDataPath(directory, UserDataPathKind::Directory);
    }
    return result;
}
// The prepare command validates the same managed destinations as play before
// initializing the launcher export. Play owns save-directory creation.
template<class VerifyGame, class InitializeProgress>
inline const char* prepareLauncherProfile(const std::filesystem::path& profile,
                                          VerifyGame&& verifyGame, InitializeProgress&& initializeProgress) {
    if (profile.empty())
        throw std::runtime_error("--prepare requires --user-data-dir or RECOMPLAUNCHER_DATA.");
    const auto paths = resolveUserDataPaths({}, profile);
    const char* revision = std::forward<VerifyGame>(verifyGame)();
    std::forward<InitializeProgress>(initializeProgress)(paths.root);
    return revision;
}
inline void prepareUserDataDirectory(const UserDataPaths& paths) {
    if (!paths.isolated) return;
    if (paths.layout == ProfileLayout::Installed) {
        requireOrdinaryUserDataPath(paths.settings, UserDataPathKind::File);
        for (const auto& directory : {paths.saves, paths.guestCache, paths.menuCache, paths.developerCache, paths.shaderCache})
            validateUserDataDirectory(directory, false);
        std::filesystem::create_directories(paths.saves);
        requireOrdinaryUserDataPath(paths.saves, UserDataPathKind::Directory);
        return;
    }
    validateUserDataDirectory(paths.root);
    std::filesystem::create_directories(paths.saves);
    validateUserDataDirectory(paths.root);
}
inline std::filesystem::path userDataCacheDirectory(const std::filesystem::path& gameDirectory,
                                                   const std::filesystem::path& requestedDirectory,
                                                   const std::filesystem::path& legacySuffix) {
    if (requestedDirectory.empty()) return gameDirectory.parent_path() / legacySuffix;
    requireOrdinaryUserDataPath(requestedDirectory, UserDataPathKind::Directory);
    return requestedDirectory;
}
}
