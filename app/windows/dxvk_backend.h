#pragma once
#include <windows.h>
#include <cstdio>
#include <filesystem>
#include <stdexcept>

namespace DarkRecomp {
// The executable delay-loads D3D11 and DXGI. Opt-in only, from a fixed
// folder beside the executable. Keep these modules for the process lifetime
// so D3D objects and the delay-load table never outlive their entry points.
inline void selectDxvk(const std::filesystem::path& bin) {
    const auto dir = bin / L"dxvk";
    const auto dxgi = dir / L"dxgi.dll";
    const auto d3d = dir / L"d3d11.dll";
    if (!std::filesystem::is_regular_file(dxgi) || !std::filesystem::is_regular_file(d3d))
        throw std::runtime_error("--graphics dxvk requires the x64 DXVK pair in dxvk/ beside DarkRecomp.exe.");
    if (GetModuleHandleW(L"dxgi.dll") || GetModuleHandleW(L"d3d11.dll"))
        throw std::runtime_error("A graphics module is already loaded. Cannot safely select DXVK.");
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
