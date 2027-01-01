#pragma once
#include "runtime/native/user_data_paths.h"
#include <windows.h>
#include <cstdio>
#include <filesystem>
#include <stdexcept>

namespace DarkRecomp {
// DXVK reads its environment during DLL initialization. Set defaults for the
// optional Windows backend or Proton before loading either module. Respect paths already
// supplied by a launcher, as well as DXVK_LOG_PATH=none.
inline void configureDxvkStorage(const std::filesystem::path& directory) {
    const auto absent = [](const wchar_t* name) {
        return !GetEnvironmentVariableW(name, nullptr, 0) && GetLastError() == ERROR_ENVVAR_NOT_FOUND;
    };
    const bool logs = absent(L"DXVK_LOG_PATH");
    const bool shaders = absent(L"DXVK_SHADER_CACHE_PATH");
    if (!logs && !shaders) return;
    Native::requireOrdinaryUserDataPath(directory, Native::UserDataPathKind::Directory);
    std::filesystem::create_directories(directory);
    Native::requireOrdinaryUserDataPath(directory, Native::UserDataPathKind::Directory);
    if ((logs && !SetEnvironmentVariableW(L"DXVK_LOG_PATH", directory.c_str())) ||
        (shaders && !SetEnvironmentVariableW(L"DXVK_SHADER_CACHE_PATH", directory.c_str())))
        throw std::runtime_error("Cannot set the portable DXVK storage directory.");
}

// The executable delay-loads D3D11 and DXGI. Opt-in only, from a fixed
// folder beside the executable. Keep these modules for the process lifetime
// so D3D objects and the delay-load table never outlive their entry points.
inline void selectDxvk(const std::filesystem::path& bin, const std::filesystem::path& cache) {
    const auto dir = bin / L"dxvk";
    const auto dxgi = dir / L"dxgi.dll";
    const auto d3d = dir / L"d3d11.dll";
    if (!std::filesystem::is_regular_file(dxgi) || !std::filesystem::is_regular_file(d3d))
        throw std::runtime_error("--graphics dxvk requires the x64 DXVK pair in dxvk/ beside DarkRecomp.exe.");
    if (GetModuleHandleW(L"dxgi.dll") || GetModuleHandleW(L"d3d11.dll"))
        throw std::runtime_error("A graphics module is already loaded. Cannot safely select DXVK.");
    configureDxvkStorage(cache);
    const auto load = [](const std::filesystem::path& path, const char* entry) {
        const auto module = LoadLibraryExW(path.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module || module != GetModuleHandleW(path.filename().c_str()) || !GetProcAddress(module, entry))
            throw std::runtime_error("Cannot initialize the local DXVK pair. Check both x64 DLLs or omit --graphics dxvk.");
    };
    load(dxgi, "CreateDXGIFactory1");
    load(d3d, "D3D11CreateDevice");
    std::fprintf(stderr, "[Graphics] Selected DXVK from %ls\n", dir.c_str());
}
}
