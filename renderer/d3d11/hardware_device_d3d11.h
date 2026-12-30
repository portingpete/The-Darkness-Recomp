#pragma once
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstdio>
#include <functional>
#include <stdexcept>

namespace DarkRecomp {

inline HRESULT createHardwareDevice(Microsoft::WRL::ComPtr<ID3D11Device>& device,
                                    Microsoft::WRL::ComPtr<ID3D11DeviceContext>& context,
                                    PFN_D3D11_CREATE_DEVICE create = D3D11CreateDevice,
                                    DXGI_GPU_PREFERENCE preference = DXGI_GPU_PREFERENCE_UNSPECIFIED,
                                    const std::function<void()>& prepareDisplay = {}) {
    constexpr D3D_FEATURE_LEVEL required = D3D_FEATURE_LEVEL_11_0;
    auto tryDevice = [&](IDXGIAdapter* adapter, D3D_DRIVER_TYPE driver, bool ranked = false) -> HRESULT {
        const auto result = create(adapter, driver, nullptr, 0, &required, 1, D3D11_SDK_VERSION,
                                   device.ReleaseAndGetAddressOf(), nullptr, context.ReleaseAndGetAddressOf());
        if (SUCCEEDED(result) && prepareDisplay) {
            // Device creation alone does not prove that this adapter can
            // present to the window. Drop the failed candidate before retry.
            try {
                prepareDisplay();
            } catch (const std::runtime_error& error) {
                if (!ranked) throw;
                std::fprintf(stderr, "[Graphics] Preferred display initialization failed: %s\n", error.what());
                context.Reset();
                device.Reset();
                return DXGI_ERROR_UNSUPPORTED;
            }
        }
        return result;
    };
    // The display-owning adapter on a hybrid laptop can be an iGPU that
    // supports FL11 yet cannot sustain the scene. Ask DXGI to rank adapters,
    // including external GPUs, before settling for that default. Some Wine
    // versions and older Windows drivers only expose the earlier factory.
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (preference != DXGI_GPU_PREFERENCE_UNSPECIFIED) {
        Microsoft::WRL::ComPtr<IDXGIFactory6> ranked;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory.As(&ranked))) {
            for (UINT index = 0; ; ++index) {
                Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
                if (FAILED(ranked->EnumAdapterByGpuPreference(index, preference, IID_PPV_ARGS(&adapter)))) break;
                DXGI_ADAPTER_DESC1 desc{};
                if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
                const HRESULT result = tryDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, true);
                std::fprintf(stderr, "[Graphics] Preference=%s rank=%u GPU=%ls HRESULT=0x%08X\n",
                    preference == DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE ? "high-performance" : "power-saving",
                    index, desc.Description, unsigned(result));
                if (SUCCEEDED(result)) return result;
            }
        }
        std::fprintf(stderr, "[Graphics] Preferred device unavailable, trying the system default\n");
    }
    const HRESULT initial = tryDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE);
    if (SUCCEEDED(initial)) return initial;
    std::fprintf(stderr, "[Graphics] Default D3D11 feature level 11_0 device failed (HRESULT 0x%08X)\n",
                 unsigned(initial));

    HRESULT status = factory ? S_OK : CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(status)) return status;
    HRESULT deviceError = initial;
    for (UINT index = 0; ; ++index) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        status = factory->EnumAdapters1(index, &adapter);
        if (status == DXGI_ERROR_NOT_FOUND) return deviceError;
        if (FAILED(status)) return status;
        DXGI_ADAPTER_DESC1 desc{};
        status = adapter->GetDesc1(&desc);
        if (FAILED(status)) {
            std::fprintf(stderr, "[Graphics] Adapter %u description failed (HRESULT 0x%08X)\n", index, unsigned(status));
            continue;
        }
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        status = tryDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN);
        std::fprintf(stderr, "[Graphics] Adapter %u GPU=%ls vendor=%04X device=%04X featureLevel=11_0 HRESULT=0x%08X\n",
                     index, desc.Description, desc.VendorId, desc.DeviceId, unsigned(status));
        if (SUCCEEDED(status)) return status;
        if (status != DXGI_ERROR_UNSUPPORTED) deviceError = status;
    }
}

}
