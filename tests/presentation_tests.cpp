#include "renderer/d3d11/display_context_d3d11.h"
#include "renderer/d3d11/hardware_device_d3d11.h"
#include <dxgi1_5.h>
#include <cstdio>
#include <stdexcept>

using Display=DarkRecomp::CDisplayContextD3D11;
static void require(bool value,const char* message) {
    if(!value)throw std::runtime_error(message);
}

namespace {
bool rejectDefault, rejectAll, rejectExplicit, defaultWorked;
unsigned defaultAttempts, explicitAttempts;
HRESULT WINAPI testDeviceCreation(IDXGIAdapter* adapter, D3D_DRIVER_TYPE driver, HMODULE software,
                                  UINT flags, const D3D_FEATURE_LEVEL* levels, UINT count, UINT sdk,
                                  ID3D11Device** device, D3D_FEATURE_LEVEL* selected,
                                  ID3D11DeviceContext** context) {
    require(count == 1 && levels[0] == D3D_FEATURE_LEVEL_11_0, "Changed renderer feature level");
    if (adapter) {
        ++explicitAttempts;
        require(driver == D3D_DRIVER_TYPE_UNKNOWN, "Wrong driver type for an explicit adapter");
        ComPtr<IDXGIAdapter1> adapter1;
        DXGI_ADAPTER_DESC1 desc{};
        require(SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(&adapter1))) &&
                SUCCEEDED(adapter1->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE),
                "Fallback tried a software adapter");
        if (rejectExplicit) return DXGI_ERROR_UNSUPPORTED;
    } else {
        ++defaultAttempts;
        require(driver == D3D_DRIVER_TYPE_HARDWARE, "Default adapter must use the hardware driver");
        if (rejectDefault) return DXGI_ERROR_UNSUPPORTED;
    }
    if (rejectAll) return DXGI_ERROR_UNSUPPORTED;
    const HRESULT result = D3D11CreateDevice(adapter, driver, software, flags, levels, count, sdk, device, selected, context);
    if (!adapter) defaultWorked = SUCCEEDED(result);
    return result;
}

void hardwareFallbackContract() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    require(SUCCEEDED(DarkRecomp::createHardwareDevice(device, context, testDeviceCreation)) &&
            device && context && defaultAttempts == 1 && (defaultWorked == (explicitAttempts == 0)),
            "Working default adapter should be used immediately");
    rejectDefault = true;
    explicitAttempts = 0;
    require(SUCCEEDED(DarkRecomp::createHardwareDevice(device, context, testDeviceCreation)) &&
            device && context && defaultAttempts == 2 && explicitAttempts > 0,
            "Unable to recover using an enumerated hardware adapter");
    rejectAll = true;
    explicitAttempts = 0;
    require(DarkRecomp::createHardwareDevice(device, context, testDeviceCreation) == DXGI_ERROR_UNSUPPORTED &&
            !device && !context && defaultAttempts == 3 && explicitAttempts > 0,
            "Exhausted hardware adapters should report device creation failure");
    rejectAll = rejectDefault = false;
    ComPtr<IDXGIFactory6> ranked;
    ComPtr<IDXGIAdapter1> best;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&ranked))) &&
        SUCCEEDED(ranked->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                    IID_PPV_ARGS(&best)))) {
        defaultAttempts = explicitAttempts = 0;
        require(SUCCEEDED(DarkRecomp::createHardwareDevice(device, context, testDeviceCreation,
                          DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE)) && explicitAttempts && device && context,
                "Preferred hardware enumeration skipped a working adapter");
        DXGI_ADAPTER_DESC1 desc{};
        constexpr D3D_FEATURE_LEVEL required = D3D_FEATURE_LEVEL_11_0;
        if (SUCCEEDED(best->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            SUCCEEDED(D3D11CreateDevice(best.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                      &required, 1, D3D11_SDK_VERSION, nullptr, nullptr, nullptr))) {
            ComPtr<IDXGIDevice> actual;
            ComPtr<IDXGIAdapter> chosen;
            DXGI_ADAPTER_DESC selected{};
            require(!defaultAttempts && SUCCEEDED(device.As(&actual)) && SUCCEEDED(actual->GetAdapter(&chosen)) &&
                    SUCCEEDED(chosen->GetDesc(&selected)) &&
                    selected.AdapterLuid.HighPart == desc.AdapterLuid.HighPart &&
                    selected.AdapterLuid.LowPart == desc.AdapterLuid.LowPart, "Did not use DXGI's preferred GPU");
        }
        const bool preferredWorked = defaultAttempts == 0;
        if (defaultWorked) {
            rejectExplicit = true;
            defaultAttempts = explicitAttempts = 0;
            require(SUCCEEDED(DarkRecomp::createHardwareDevice(device, context, testDeviceCreation,
                              DXGI_GPU_PREFERENCE_MINIMUM_POWER)) && explicitAttempts && defaultAttempts == 1,
                    "Preferred-adapter failure lost the working default path");
            rejectExplicit = false;
        }
        if (defaultWorked && preferredWorked) {
            defaultAttempts = explicitAttempts = 0;
            unsigned rejectedDisplays = 0, acceptedDisplays = 0;
            const auto result = DarkRecomp::createHardwareDevice(device, context, testDeviceCreation,
                DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, [&] {
                    if (!defaultAttempts) {
                        ++rejectedDisplays;
                        throw std::runtime_error("Simulated preferred swap-chain failure");
                    }
                    ++acceptedDisplays;
                });
            require(SUCCEEDED(result) && rejectedDisplays && acceptedDisplays == 1 &&
                    defaultAttempts == 1 && device && context,
                    "Preferred device lost the working system display after presentation failure");
        }
    }
}
}
struct Window {
    HWND handle=CreateWindowExW(0,L"STATIC",L"DarkRecomp presentation contract",
        WS_OVERLAPPEDWINDOW,0,0,128,128,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    Window(){require(handle!=nullptr,"Cannot create presentation test window");}
    ~Window(){DestroyWindow(handle);}
};
static bool supportedByChain(IDXGISwapChain* chain) {
    ComPtr<IDXGIFactory5> factory;
    BOOL supported=FALSE;
    return SUCCEEDED(chain->GetParent(IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,&supported,sizeof(supported))) && supported;
}
static void descriptor(Display& display,UINT flags,unsigned width,unsigned height) {
    DXGI_SWAP_CHAIN_DESC desc{};
    require(SUCCEEDED(display.GetSwapChain()->GetDesc(&desc)),"Cannot read live swap chain description");
    require(desc.Flags==flags,"Swap chain creation/resize lost presentation flags");
    require(desc.BufferDesc.Width==width && desc.BufferDesc.Height==height,"Wrong resized dimensions");
    require(desc.Windowed && desc.SwapEffect==DXGI_SWAP_EFFECT_FLIP_DISCARD && desc.BufferCount==2,
            "Presentation changed fullscreen mode, flip policy or buffer count");
}
static void presentModes(Display& display,unsigned& accepted,unsigned& occluded) {
    // Real DXGI validates flags. A sync interval >0 combined with the tearing
    // present flag is illegal, so exercise both modes on the SAME live chain.
    for(unsigned interval:{0u,1u,2u,0u,1u,0u}) {
        display.Clear(Display::ClearColor,0,1,0,1,0);
        uint32_t color=0;
        require(display.ReadbackCenterPixel(color) && color==0xFF00FF00,"Presentation lost rendered contents");
        const auto status=display.Present(interval);
        require(SUCCEEDED(status),"Present rejected a sync/tearing flag combination");
        if(status==S_OK)++accepted;
        else if(status==DXGI_STATUS_OCCLUDED)++occluded;
        require(display.GetDevice()->GetDeviceRemovedReason()==S_OK,"Presentation removed the graphics device");
    }
}
static void exercise(bool enableTearing) {
    Window first,second;
    Display display(enableTearing);
    require(FAILED(display.Present(0)),"Uninitialized presentation reported success");
    display.Init(first.handle,64,64);
    const bool available=supportedByChain(display.GetSwapChain());
    const UINT flags=enableTearing && available?DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING:0;
    unsigned accepted=0,occluded=0;
    descriptor(display,flags,64,64);presentModes(display,accepted,occluded);
    for(unsigned size:{96u,80u,80u,64u}) {
        display.Resize(size,size);descriptor(display,flags,size,size);
        presentModes(display,accepted,occluded);
    }
    auto* original=display.GetDevice();
    bool rejected=false;
    try{display.Init(second.handle,0,64);}catch(const std::invalid_argument&){rejected=true;}
    require(rejected && display.GetDevice()==original,"Failed initialization replaced live display resources");
    descriptor(display,flags,64,64);presentModes(display,accepted,occluded);
    // Initialization builds a new chain before destroying the old one. Flags
    // must be published after DestroyLocked clears the previous chain's state.
    display.Init(second.handle,72,72);descriptor(display,flags,72,72);
    presentModes(display,accepted,occluded);
    display.Destroy();require(FAILED(display.Present(0)),"Destroyed presentation reported success");
    display.Init(first.handle,64,64);descriptor(display,flags,64,64);
    presentModes(display,accepted,occluded);
    std::printf("PresentationContract requested=%u supported=%u swapFlags=0x%X accepted=%u occluded=%u; resize, reinit, pixels and VSync toggles passed.\n",
        unsigned(enableTearing),unsigned(available),flags,accepted,occluded);
}
int main() {
    try {
        hardwareFallbackContract();
        exercise(true);exercise(false);
        std::puts("Hidden-window GPU contracts validate API behavior, not monitor VRR activation or visible smoothness.");
        return 0;
    }catch(const std::exception& error){std::fprintf(stderr,"Presentation contract: %s\n",error.what());return 1;}
}
