#pragma once
#include "renderer/engine/simple_mesh.h"
#include "renderer/engine/display_gamma.h"
#include "world_renderer.h"
#include "smaa_d3d11.h"
#include "runtime/native/power_ring.h"
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <filesystem>
#include <functional>
#include <unordered_map>

namespace DarkRecomp {
// Window-thread-only diagnostic renderer for the verified engine text subset.
// Keeps an owned target so window presentation cannot discard its contents.
class EnginePreviewD3D11 {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    Ptr<ID3D11Device> device_;
    Ptr<ID3D11DeviceContext> context_;
    Ptr<IDXGISwapChain> swapChain_;
    Ptr<ID3D11Texture2D> target_, staging_;
    Ptr<ID3D11RenderTargetView> rtv_;
    Ptr<ID3D11ShaderResourceView> presentationSource_;
    Ptr<ID3D11RenderTargetView> presentationTarget_;
    Ptr<ID3D11VertexShader> presentationVs_;
    Ptr<ID3D11PixelShader> presentationPs_, antialiasingPs_;
    std::unique_ptr<SmaaD3D11> smaa_;
    Ptr<ID3D11Buffer> presentationConstants_;
    Ptr<ID3D11Buffer> displayGammaBuffer_;
    Ptr<ID3D11ShaderResourceView> displayGammaView_, calibratedSource_;
    Ptr<ID3D11Texture2D> calibrated_,calibratedStaging_;
    Ptr<ID3D11RenderTargetView> calibratedTarget_;
    Ptr<ID3D11PixelShader> displayGammaPs_;
    Ptr<ID3D11PixelShader> gammaTablePs_,applyGammaTablePs_;
    Ptr<ID3D11RenderTargetView> gammaTableTarget_;
    Ptr<ID3D11ShaderResourceView> gammaTableView_;
    bool gammaTableDirty_=true;
    std::shared_ptr<const Native::DisplayGamma> displayGamma_;
    bool highPrecisionDisplay_=false,calibrationDirty_=true,stretchToFill_=false;
    void updateCalibratedImage(ID3D11RenderTargetView* output = nullptr,bool useGammaTable = false);
    Ptr<ID3D11VertexShader> vs_;
    Ptr<ID3D11PixelShader> ps_, videoPs_, colorPs_;
    Ptr<ID3D11InputLayout> layout_;
    Ptr<ID3D11Buffer> constants_;
    // Reused dynamic uploads for immediate GUI meshes. Per-frame immutable
    // buffer creation stalled the render thread; DISCARD mapping reuses the
    // same driver allocation without kernel transitions or fragmentation.
    Ptr<ID3D11Buffer> dynamicVB_, dynamicIB_;
    Ptr<ID3D11BlendState> blend_;
    Ptr<ID3D11DepthStencilState> depth_;
    Ptr<ID3D11RasterizerState> raster_;
    Ptr<ID3D11SamplerState> sampler_;
    Ptr<ID3D11SamplerState> subtitleSampler_;
    Ptr<ID3D11SamplerState> fpsOverlaySampler_;
    struct Overlay {
        Ptr<ID3D11Texture2D> texture;
        Ptr<ID3D11ShaderResourceView> view;
        uint32_t width = 0, height = 0;
        bool dirty = false;
    } fpsOverlay_, ringOverlay_;
    Native::PowerRingView ringView_;
    std::string fpsOverlayText_;
    void drawOverlay(ID3D11Texture2D* back, uint32_t backWidth, uint32_t backHeight, Overlay& overlay);
    struct CachedImage { std::shared_ptr<const AlphaImage> image; Ptr<ID3D11ShaderResourceView> view; };
    std::unordered_map<const AlphaImage*, CachedImage> textures_;
    struct CachedColor { std::shared_ptr<const ColorImage> image; Ptr<ID3D11ShaderResourceView> view; uint64_t used = 0; size_t bytes = 0; Ptr<ID3D11SamplerState> sampler; };
    std::unordered_map<const ColorImage*, CachedColor> colorTextures_;
    CachedColor& colorImage(const std::shared_ptr<const ColorImage>& image);
    struct FailedSubtitle { std::weak_ptr<const void> source; unsigned factor = 0; };
    std::array<FailedSubtitle,16> failedSubtitles_{};
    unsigned failedSubtitleNext_ = 0;
    size_t colorBytes_ = 0;
    uint64_t colorUse_ = 0;
    std::shared_ptr<const VideoFrame> videoImage_;
    Ptr<ID3D11ShaderResourceView> videoY_, videoUV_;
    Ptr<ID3D11Texture2D> videoTexY_, videoTexUV_;
    uint32_t videoWidth_ = 0, videoHeight_ = 0;
    void uploadVideoFrame(const VideoFrame& video);
    uint32_t width_ = 0, height_ = 0;
    DXGI_FORMAT targetFormat_ = DXGI_FORMAT_UNKNOWN;
    ID3D11ShaderResourceView* directWorldSource_ = nullptr;
    Native::WorldTexture pendingWorldPresent_{};
    bool targetMaterialized_ = false;
    void materializeWorldTarget();
    bool worldPresented_=false,frameOpen_=false,inspectionPending_=false,targetCleared_=false;
    Native::PromptRenderSource framePromptSource_=Native::PromptRenderSource::KeyboardMouse;
    std::unique_ptr<WorldRendererD3D11> world_;
public:
    // Output dimensions are physical pixels; scale applies to guest world commands.
    EnginePreviewD3D11(ID3D11Device*, ID3D11DeviceContext*, IDXGISwapChain*,
                       uint32_t renderWidth = 0, uint32_t renderHeight = 0, uint32_t scale = 1,
                       bool highPrecisionDisplay = false, bool stretchToFill = false,
                       const std::function<void()>& startup = {}, unsigned shaderWorkers = 3);
    // Window-thread-only, after the last part of a frame. Logical guest extents
    // must stay fixed; all old targets remain usable if preparing a resize fails.
    bool resizeRenderTarget(uint32_t width,uint32_t height,uint32_t scale);
    uint32_t renderWidth() const {return width_;}
    uint32_t renderHeight() const {return height_;}
    uint32_t renderScale() const {return world_->renderScale();}
    void releaseDisplayTarget();
    void render(const std::vector<SimpleMesh>& meshes,Native::PreviewFramePart part={});
    void setFpsOverlayText(std::string_view text);
    bool setPowerRing(Native::PowerRingView view) {
        if (view == ringView_) return false;
        ringView_ = view;
        ringOverlay_.dirty = true;
        return true;
    }
    void copyToDisplay();
    bool frameInProgress() const {return frameOpen_;}
    bool worldPresented() const {return !frameOpen_ && worldPresented_;}
    void inspectNextWorldFrame() {inspectionPending_=true;}
    void setDiagnostics(bool enabled) {if(world_)world_->setDiagnostics(enabled);}
    void printPerformance() const {if(world_)world_->printPerformance();}
    WorldRendererD3D11::WorkCounters workCounters() const {return world_?world_->workCounters():WorldRendererD3D11::WorkCounters{};}
    size_t textureBudget() const {return world_->textureBudget();}
    // Between complete frames only; optional preloading cannot change bindings.
    size_t preloadImage(const std::shared_ptr<const ColorImage>& image);
    void configureTextureMods(const TextureMods::Config&);
    void stopTextureMods() noexcept {if(world_)world_->stopTextureMods();}
    uint32_t readPixel(uint32_t x, uint32_t y);
    void saveBmp(const std::filesystem::path& path);
    // Optional F8 evidence must not terminate gameplay or replace an existing capture.
    bool trySaveShadowCapture(const std::filesystem::path& path) noexcept;
};
}
