#pragma once
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <cstdio>

namespace DarkRecomp {

inline HRESULT createHardwareDevice(Microsoft::WRL::ComPtr<ID3D11Device>& device,
                                    Microsoft::WRL::ComPtr<ID3D11DeviceContext>& context,
                                    PFN_D3D11_CREATE_DEVICE create = D3D11CreateDevice) {
    constexpr D3D_FEATURE_LEVEL required = D3D_FEATURE_LEVEL_11_0;
    auto tryDevice = [&](IDXGIAdapter* adapter, D3D_DRIVER_TYPE driver) {
        return create(adapter, driver, nullptr, 0, &required, 1, D3D11_SDK_VERSION,
                      device.ReleaseAndGetAddressOf(), nullptr, context.ReleaseAndGetAddressOf());
    };
    // Keep Windows' GPU preference on hybrid systems when the default works.
    const HRESULT initial = tryDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE);
    if (SUCCEEDED(initial)) return initial;
    std::fprintf(stderr, "[Graphics] Default D3D11 feature level 11_0 device failed (HRESULT 0x%08X)\n",
                 unsigned(initial));

    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    HRESULT status = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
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
