#pragma once
#include "renderer/engine/world_mesh.h"
#include "renderer/engine/texture_demand_history.h"
#include "constant_ring_buffer.h"
#include "gpu_pass_profiler.h"
#include "streaming_geometry_ring.h"
#include "transient_geometry_buffers.h"
#include "descriptor_cache.h"
#include "world_vertex_metadata.h"
#include "world_constant_ranges.h"
#include "msaa_depth_transfer.h"
#include "texture_mods.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <string_view>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace DarkRecomp {
class WorldVertexShaderD3D11 {
    template<class T> using Ptr=Microsoft::WRL::ComPtr<T>;
    Native::WorldVertexOptions options_;
    Ptr<ID3DBlob> code_;
    Ptr<ID3D11VertexShader> shader_;
    Ptr<ID3D11InputLayout> layout_;
    Ptr<ID3D11InputLayout> packedSkinLayout_;
    Ptr<ID3D11Buffer> constants_, references_;
    std::optional<Native::WorldVertexConstants> uploadedConstants_;
    WorldConstantRanges constantRanges_=WorldConstantRanges::full();
    uint32_t cachedTailRow_=256u,cachedUploadBytes_=4096u;
    bool cachedSparse_=false;
    ConstantRingBuffer::Slice ringSlice_{};
    bool vectorsUploaded_=false,referencesUploaded_=false;
    // False after a planned upload: DISCARD left rows outside the plan undefined.
    bool vectorRowsComplete_=false;
    bool compiled_=false;
    UINT packedStride_=0;
    uint16_t lastDiffRow_=0xFFFFu;
    uint64_t constantUploadCount_=0,constantCompareCalls_=0,constantCompareReadBytes_=0;
    uint64_t constantPlansBuilt_=0,referenceUploadCount_=0;
public:
    WorldVertexShaderD3D11(ID3D11Device*,const Native::WorldVertexOptions&,bool rasterize=false,
                         unsigned userClip=0,bool positionOnly=false,unsigned materialVaryings=0);
    bool bind(ID3D11DeviceContext*,const Native::WorldVertexConstants&,std::span<const Native::WorldVertex>,
              const std::array<std::array<float,2>,8>* indexBounds=nullptr,bool alreadyBound=false,
              ConstantRingBuffer* ring=nullptr,ConstantRingBuffer::Slice* outDeferredBind=nullptr);
    ID3DBlob* bytecode() const {return code_.Get();}
    bool compiled() const {return compiled_;}
    UINT packedStride() const {return packedStride_;}
    ID3D11InputLayout* skinLayout(bool packed) const {return packed?packedSkinLayout_.Get():layout_.Get();}
    // The skinning check bind() makes, for a stream with these index bounds.
    bool indexBoundsValid(const Native::WorldVertexConstants&,const std::array<std::array<float,2>,8>&) const;
    uint64_t constantUploadCount() const {return constantUploadCount_;}
    uint64_t constantCompareCalls() const {return constantCompareCalls_;}
    uint64_t constantCompareReadBytes() const {return constantCompareReadBytes_;}
    uint64_t constantPlansBuilt() const {return constantPlansBuilt_;}
    uint64_t referenceUploadCount() const {return referenceUploadCount_;}
};
// Compatible views of completed engine storage share retained contents, even
// when their transient surface objects differ. Resolved textures remain owned
// by the engine's destination textures for later composition/presentation.
class WorldRendererD3D11 {
    friend class EnginePreviewD3D11;
    friend struct WorldImageBudgetTestAccess;
public:
    // Cumulative render-thread totals for the opt-in frame timeline. Callers
    // difference two snapshots; printPerformance never resets these.
    struct WorkCounters {
        uint64_t draws=0,imageUploads=0,imageUploadBytes=0,geometryUploads=0,geometryUploadBytes=0;
        uint64_t transientUploadBytes=0,surfaceCreates=0,vertexShaders=0,vertexShaderCompiles=0,uploadDeferred=0;
        double imageUploadMs=0,geometryUploadMs=0,transientUploadMs=0,surfaceMs=0,decodeMs=0;
    };
private:
    template<class T> using Ptr=Microsoft::WRL::ComPtr<T>;
    struct StringHash {
        using is_transparent=void;
        size_t operator()(std::string_view key) const noexcept {return std::hash<std::string_view>{}(key);}
    };
    struct StringEqual {
        using is_transparent=void;
        bool operator()(std::string_view left,std::string_view right) const noexcept {return left==right;}
    };
    template<class T> using StringCache=std::unordered_map<std::string,T,StringHash,StringEqual>;
    Ptr<ID3D11Device> device_;
    Ptr<ID3D11DeviceContext> context_;
    std::unique_ptr<TextureMods::Worker> textureMods_;
    bool textureModsStopped_=false;
    uint32_t scale_;
    uint32_t subtitleRenderHeight_ = 0;
    struct FailedSubtitle { std::weak_ptr<const ColorImage> source; unsigned factor = 0; };
    std::array<FailedSubtitle,16> failedSubtitles_{};
    unsigned failedSubtitleNext_ = 0;
    unsigned sampleCount_=1;
    unsigned requestedSampleCount_=0;
    std::unique_ptr<MsaaDepthTransferD3D11> msaaDepthTransfer_;
    TransientGeometryBuffers transientBuffers_;
    ConstantRingBuffer constantRing_;
    StreamingGeometryRing vbRing_,ibRing_;
    class StaticBufferArena {
        template<class T> using Ptr=Microsoft::WRL::ComPtr<T>;
        struct Page {
            Ptr<ID3D11Buffer> buffer;
            uint32_t capacity=0,cursor=0,liveBytes=0;
        };
        std::vector<Page> pages_;
        UINT bindFlags_=0;
        uint32_t pageSize_=0,stride_=0,maxSingleBytes_=0,activePage_=UINT32_MAX;
        size_t maxTotalBytes_=0,totalAllocatedBytes_=0;
    public:
        struct Allocation {
            ID3D11Buffer* buffer=nullptr;
            uint32_t pageIndex=UINT32_MAX,byteOffset=0,alignedBytes=0;
        };
        void init(UINT flags,uint32_t pageBytes,uint32_t elementStride,uint32_t maxSingle,size_t maxTotalBytes=0) noexcept {
            bindFlags_=flags;
            stride_=elementStride?elementStride:4u;
            pageSize_=(pageBytes/stride_)*stride_;
            maxSingleBytes_=(maxSingle/stride_)*stride_;
            maxTotalBytes_=maxTotalBytes;
        }
        bool enabled() const noexcept {return pageSize_!=0;}
        bool owns(const ID3D11Buffer* buf) const noexcept {
            if(!buf)return false;
            for(const auto& p:pages_)if(p.buffer.Get()==buf)return true;
            return false;
        }
        void clear() noexcept {
            pages_.clear();
            activePage_=UINT32_MAX;
            totalAllocatedBytes_=0;
        }
        bool canAllocate(uint32_t bytes) const noexcept {
            if(!bytes || bytes>maxSingleBytes_ || !pageSize_)return false;
            const uint32_t align=(stride_==2u)?4u:stride_;
            const uint32_t aligned=((bytes+align-1u)/align)*align;
            if(aligned>pageSize_)return false;
            if(activePage_<pages_.size()) {
                const auto& page=pages_[activePage_];
                if(page.buffer && page.cursor+aligned<=page.capacity)return true;
            }
            for(const auto& p:pages_) {
                if(p.buffer && p.liveBytes==0)return true;
            }
            return !maxTotalBytes_ || totalAllocatedBytes_+pageSize_<=maxTotalBytes_;
        }
        Allocation allocate(ID3D11Device* device,ID3D11DeviceContext* context,const void* data,uint32_t bytes) {
            if(!device || !context || !data || !bytes || bytes>maxSingleBytes_ || !pageSize_)return {};
            const uint32_t align=(stride_==2u)?4u:stride_;
            const uint32_t aligned=((bytes+align-1u)/align)*align;
            if(aligned>pageSize_)return {};
            auto tryPage=[&](uint32_t pIdx) -> Allocation {
                auto& page=pages_[pIdx];
                if(!page.buffer || page.cursor+aligned>page.capacity)return {};
                const uint32_t offset=page.cursor;
                D3D11_BOX box{offset,0,0,offset+bytes,1,1};
                context->UpdateSubresource(page.buffer.Get(),0,&box,data,0,0);
                page.cursor+=aligned;
                page.liveBytes+=aligned;
                activePage_=pIdx;
                return {page.buffer.Get(),pIdx,offset,aligned};
            };
            if(activePage_<pages_.size()) {
                if(auto alloc=tryPage(activePage_);alloc.buffer)return alloc;
            }
            for(uint32_t i=0;i<uint32_t(pages_.size());++i) {
                auto& p=pages_[i];
                if(p.buffer && p.liveBytes==0) {
                    p.cursor=0;
                    if(auto alloc=tryPage(i);alloc.buffer)return alloc;
                }
            }
            if(maxTotalBytes_ && totalAllocatedBytes_+pageSize_>maxTotalBytes_)return {};
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth=pageSize_;desc.BindFlags=bindFlags_;desc.Usage=D3D11_USAGE_DEFAULT;
            Ptr<ID3D11Buffer> buf;
            if(FAILED(device->CreateBuffer(&desc,nullptr,&buf)) || !buf)return {};
            totalAllocatedBytes_+=pageSize_;
            uint32_t idx=UINT32_MAX;
            for(uint32_t i=0;i<uint32_t(pages_.size());++i) {
                if(!pages_[i].buffer) {idx=i;break;}
            }
            if(idx==UINT32_MAX) {
                idx=uint32_t(pages_.size());
                pages_.emplace_back();
            }
            pages_[idx].buffer=std::move(buf);
            pages_[idx].capacity=pageSize_;
            pages_[idx].cursor=0;
            pages_[idx].liveBytes=0;
            return tryPage(idx);
        }
        Ptr<ID3D11Buffer> release(uint32_t pageIndex,uint32_t alignedBytes) noexcept {
            if(pageIndex>=pages_.size())return {};
            auto& page=pages_[pageIndex];
            page.liveBytes=page.liveBytes>=alignedBytes?(page.liveBytes-alignedBytes):0;
            if(page.liveBytes==0) {
                if(pageIndex==activePage_)page.cursor=0;
                else {
                    totalAllocatedBytes_=totalAllocatedBytes_>=page.capacity?(totalAllocatedBytes_-page.capacity):0;
                    page.capacity=0;page.cursor=0;
                    return std::move(page.buffer);
                }
            }
            return {};
        }
    };
    class BatchIndexRing {
        template<class T> using Ptr=Microsoft::WRL::ComPtr<T>;
        ID3D11DeviceContext* context_=nullptr;
        Ptr<ID3D11Buffer> buffer_;
        uint32_t capacity_=0,offset_=0;
        uint64_t generation_=1;
    public:
        BatchIndexRing()=default;
        BatchIndexRing(ID3D11Device* device,ID3D11DeviceContext* context,uint32_t capacityBytes)
            :context_(context),capacity_(capacityBytes),offset_(capacityBytes) {
            if(!device || !context || capacityBytes==0)return;
            const D3D11_BUFFER_DESC desc{capacityBytes,D3D11_USAGE_DYNAMIC,D3D11_BIND_INDEX_BUFFER,D3D11_CPU_ACCESS_WRITE,0,0};
            if(FAILED(device->CreateBuffer(&desc,nullptr,&buffer_)))buffer_.Reset();
        }
        bool enabled() const noexcept {return buffer_!=nullptr;}
        ID3D11Buffer* buffer() const noexcept {return buffer_.Get();}
        uint64_t generation() const noexcept {return generation_;}
        uint32_t* map(uint32_t indexCount,uint32_t& outStartIndex) {
            const uint32_t bytes=indexCount*4u;
            if(!buffer_ || !indexCount || bytes>capacity_)return nullptr;
            D3D11_MAP mode=D3D11_MAP_WRITE_NO_OVERWRITE;
            if(offset_+bytes>capacity_) {mode=D3D11_MAP_WRITE_DISCARD;offset_=0;++generation_;}
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if(FAILED(stallProfileMap(context_,buffer_.Get(),0,mode,0,&mapped,"BatchIndexRing::Map")))return nullptr;
            outStartIndex=offset_>>2;
            offset_+=bytes;
            return reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mapped.pData)+(outStartIndex<<2));
        }
        void unmap() noexcept {context_->Unmap(buffer_.Get(),0);}
    };
    StaticBufferArena vbArena_,ibArena_,batchIbArena_;
    struct PackedPage { Ptr<ID3D11Buffer> buffer; UINT surfaceOffset=0,skinOffset=0; };
    std::unordered_map<ID3D11Buffer*,PackedPage> packedPages_;
    std::vector<Native::EngineVector> packedPositions_;
    std::vector<std::array<Native::EngineVector,6>> packedSurfaceVertices_;
    std::vector<std::array<Native::EngineVector,5>> packedSkinVertices_;
    void uploadPackedVertices(ID3D11Buffer*,UINT,std::span<const Native::WorldVertex>);
    void releaseVertexAllocation(uint32_t pageIndex,uint32_t alignedBytes) noexcept;
    void bindWorldVertices(ID3D11Buffer*,UINT);
    BatchIndexRing batchIbRing_;
    struct Geometry {std::shared_ptr<const Native::StoredGeometry> source; WorldVertexMetadata metadata; std::array<uint8_t,16> formats{}; Ptr<ID3D11Buffer> buffer; ID3D11Buffer* rawBuffer=nullptr; uint64_t used=0;UINT transientCapacity=0;UINT vbOffset=0;INT baseVertex=0;uint32_t arenaPage=UINT32_MAX,arenaBytes=0;uint64_t ringGeneration=0;
        size_t bytes() const {return arenaBytes?arenaBytes:(transientCapacity?transientCapacity:size_t(metadata.count)*sizeof(Native::WorldVertex));}};
    struct SubrangeMax {uint32_t first=0,count=0;uint16_t maxIdx=0;bool valid=false;};
    struct Indices {std::shared_ptr<const Native::StoredGeometry> source; Ptr<ID3D11Buffer> buffer; ID3D11Buffer* rawBuffer=nullptr; uint64_t used=0;uint16_t maximum=0;UINT transientCapacity=0;UINT ibOffset=0;UINT baseIndex=0;uint32_t arenaPage=UINT32_MAX,arenaBytes=0;uint64_t ringGeneration=0;uint32_t indexSize=0;bool eyeLayers=false;
        std::array<SubrangeMax,16> subrangeMax_{};uint8_t subrangeNext_=0;
        size_t bytes() const {return arenaBytes?arenaBytes:(transientCapacity?transientCapacity:size_t(indexSize)*sizeof(uint16_t));}};
    // Guest dimensions and ownership stay logical; only GPU storage is scaled.
    struct Surface {uint32_t width=0,height=0; DXGI_FORMAT format=DXGI_FORMAT_UNKNOWN; UINT arraySize=0;
        Ptr<ID3D11Texture2D> texture; std::array<Ptr<ID3D11RenderTargetView>,6> faces; Ptr<ID3D11RenderTargetView> color; Ptr<ID3D11DepthStencilView> depth; Ptr<ID3D11ShaderResourceView> view;
        // Original shaders still consume single-sample textures. Geometry writes
        // matching multisample color/depth attachments, resolved on demand.
        Ptr<ID3D11Texture2D> multisample;
        Ptr<ID3D11DepthStencilView> singleDepth;
        Ptr<ID3D11ShaderResourceView> stencilView,multisampleDepthView,multisampleStencilView;
        bool resolveDirty=false,stencilDirty=false;
        bool cleanColor=false,cleanDepth=false,cleanStencil=false;
        std::array<float,4> clearedColor{};
        float clearedDepth=0;
        uint8_t clearedStencil=0;
        // Bloom filters are authored in guest texels. Cache an area-averaged
        // logical view; resolves dirty only the destination texels they write.
        Ptr<ID3D11Texture2D> logicalTexture;
        Ptr<ID3D11ShaderResourceView> logicalView;
        Ptr<ID3D11RenderTargetView> logicalTarget;
        std::array<uint32_t,4> logicalDirty{};
        // Only a completed, opaque snapped Gaussian establishes this region.
        // Mixed atlas data and copied padding remain outside the proof.
        std::array<uint32_t,4> logicalBlurRegion{};
        // Screen-space depth fog: a depth-read-only view of `depth` (its
        // stencil stays writable) and the copy made at a draw's
        // fogDepthSnapshot, each tied to the object it was created for.
        Ptr<ID3D11DepthStencilView> fogReadOnlyDepth;
        ID3D11DepthStencilView* fogReadOnlyFor=nullptr;
        Ptr<ID3D11Texture2D> fogSnapshot;
        Ptr<ID3D11ShaderResourceView> fogSnapshotView;
        ID3D11Texture2D* fogSnapshotFor=nullptr;
    };
    std::unordered_map<const Native::StoredGeometry*,Geometry> geometry_,immediateGeometry_;
    std::unordered_map<const Native::StoredGeometry*,Indices> indices_,immediateIndicesMap_;
    struct GeomFastEntry {
        const Native::StoredGeometry* key=nullptr;
        Geometry* val=nullptr;
        uint64_t ringGeneration=0;
    };
    struct IdxFastEntry {
        const Native::StoredGeometry* key=nullptr;
        Indices* val=nullptr;
        uint64_t ringGeneration=0;
    };
    static constexpr size_t kImageFastSize=8192;
    static constexpr unsigned kImageFastShift=51;
    static constexpr size_t kGeomFastSize=4096;
    static constexpr unsigned kGeomFastShift=52;
    static constexpr size_t kIdxFastSize=16384;
    static constexpr unsigned kIdxFastShift=50;
    std::vector<GeomFastEntry> geomFast_;
    std::vector<IdxFastEntry> idxFast_;
    static size_t fastPtrHash(const void* p,unsigned shift) noexcept {
        return size_t((reinterpret_cast<uintptr_t>(p)*11400714819323198485ull)>>shift);
    }
    const Native::StoredGeometry* lastGeomKey_=nullptr;
    Geometry* lastGeomVal_=nullptr;
    const Native::StoredGeometry* lastIdxKey_=nullptr;
    Indices* lastIdxVal_=nullptr;
    size_t geometryBytes_=0,indexBytes_=0;
    uint64_t resourceUse_=0,vertexUploads_=0,indexUploads_=0;
    // Page-in pacing: cap fresh STORED geometry/index decode+upload bytes per
    // frame so a dense first-sight area spreads across frames instead of
    // freezing one for tens of ms (an 81ms single render was measured on a
    // ~25MB page-in). Deferred draws are rejected for this frame only; the
    // engine resubmits them in later snapshots. Transient immediate snapshots
    // are exempt: they are small, steady per-frame churn, and deferring them
    // cannot amortize (they are re-created every frame, so a starved tail
    // could never catch up). Stored uploads amortize across frames, and the
    // first upload of a frame always proceeds, so a single huge mesh can
    // never starve. Small scenes (every GPU contract) never reach the budget
    // and render pixel-identically. Render thread only: no locking needed.
    static constexpr size_t kFrameUploadBudgetBytes = 4 * 1024 * 1024;
    size_t frameUploadBytes_ = 0;
    uint64_t budgetDeferred_ = 0;
    // Worst-single-upload tripwire (per 5s report window; reset each print).
    // Clock reads happen only on cache-miss paths, so steady-state cost is
    // zero. Decode tracks CPU conversion; upload tracks GPU creation/transfer
    // with the slowest site named (vertex/index/image/surface).
    double worstDecodeMs_ = 0; size_t worstDecodeBytes_ = 0;
    double worstUploadMs_ = 0; size_t worstUploadBytes_ = 0;
    const char* worstUploadKind_ = "";
    void noteWorstUpload(double ms, size_t bytes, const char* kind);
    WorkCounters workTotals_;
    DescriptorCache<D3D11_DEPTH_STENCIL_DESC,Ptr<ID3D11DepthStencilState>> depthStates_;
    DescriptorCache<D3D11_BLEND_DESC,Ptr<ID3D11BlendState>> blendStates_;
    DescriptorCache<D3D11_RASTERIZER_DESC,Ptr<ID3D11RasterizerState>> rasterStates_;
    DescriptorCache<D3D11_SAMPLER_DESC,Ptr<ID3D11SamplerState>> samplerStates_;
    StringCache<std::unique_ptr<WorldVertexShaderD3D11>> shaders_;
    uint64_t vertexShaderCompileCount_=0;
    std::unordered_map<uint64_t,Surface> surfaces_;
    struct Image {
        std::shared_ptr<const ColorImage> source;
        Ptr<ID3D11ShaderResourceView> view;
        uint64_t used=0;
        size_t bytes=0;
        TextureReuse<unsigned> reuse;
        void hit(uint64_t serial,unsigned frame) noexcept {used=serial;reuse.hit(frame);}
    };
    std::unordered_map<const ColorImage*,Image> images_;
    TextureDemandHistory imageDemandHistory_;
    size_t imageBytes_=0;
    size_t imageBudget_=512*1024*1024;
    size_t imageHardwareBudget_=512*1024*1024;
    uint64_t imageDedicatedBytes_=0,imageSharedBytes_=0,nextImageBudgetSample_=0;
    bool imageUnifiedMemory_=false;
    bool applyImageBudget(size_t);
    void refreshImageBudget();
    uint64_t imageUploads_=0,profileDraws_=0;
    double profileTextures_=0,profileGeometry_=0,profileBinding_=0,profileStates_=0,profileSubmit_=0;
    enum FragmentFeature : uint16_t {
        kFeatShadowProj8      = 1u << 0,
        kFeatBloomFilter      = 1u << 1,
        kFeatGaussClamped     = 1u << 2,
        kFeatFinal5           = 1u << 3,
        kFeatCCFuserSpatial   = 1u << 4,
        kFeatRadialBlur       = 1u << 5,
        kFeatSurfaceFiltering = 1u << 6,
        kFeatTexEnv01Any      = 1u << 7,
        kFeatTexEnv01Flags0   = 1u << 8,
        kFeatDarknessArm      = 1u << 9,
        kFeatEyeGlow          = 1u << 10,
    };
    struct FragmentProgram {
        Ptr<ID3D11PixelShader> shader,opaqueShader,fastUnitShader;
        unsigned textures=0,cubes=0;
        unsigned fragmentConstantBlocks=16;
        unsigned rasterVariant=0;
        uint16_t features=0;
        uint8_t colorLookupSlotMask=0;
        GpuPassBucket bucket=GpuPassBucket::OtherWorld;
        bool fastUnitRequiresAdditiveRgb=false;
        bool distanceLimitedLight=false;
        bool hasShaderDiscard=false;
    };
    StringCache<FragmentProgram> fragments_;
    // Last-draw lookup cache (render thread only, like every other member).
    // Consecutive draws usually repeat the previous material/shader; a
    // component comparison then skips the snprintf + string-hash lookups.
    // Safe: fragments_ is fully populated in the constructor and never
    // mutated later (a cached miss can never go stale), and unordered_map
    // rehash preserves element references (a cached program pointer never
    // dangles). shaders_ DOES insert on miss, so its entry refreshes on
    // every miss path below. No invalidation is needed in beginFrame,
    // invalidateBindings, clear or resolve.
    // Direct-mapped 256-entry cache for fragment lookups and 32-entry MRU for vertex shaders.
    struct FragmentMemo {std::string name;unsigned flags=0;const FragmentProgram* program=nullptr;bool found=false;bool valid=false;};
    std::array<FragmentMemo,256> fragmentMemo_{};
    std::string lastFragmentKey_;
    struct ShaderMemo {Native::WorldVertexOptions options{};unsigned rasterVariant=0;WorldVertexShaderD3D11* shader=nullptr;bool valid=false;};
    std::array<ShaderMemo,32> shaderMemo_{};
    unsigned shaderMemoCursor_=0;
    uint64_t instanceId_=0;
    std::unordered_map<uint64_t,Surface> resolved_;
    // Per-draw shortcuts of draw() (render thread only, like every member).
    // drawDepth_ counts draw() frames (the fog verification replays draws).
    // While it is nonzero, a view or sampler that a cache gives up moves to
    // these lists and is released when the outermost draw() returns: the raw
    // pointers a draw has already chosen stay valid until the context holds
    // its own references, without an AddRef/Release pair per slot.
    unsigned drawDepth_=0;
    std::vector<Ptr<ID3D11ShaderResourceView>> retiredViews_;
    std::vector<Ptr<ID3D11SamplerState>> retiredSamplers_;
    void retireSamplerStates();
    // Last sampler chosen per slot; emptied whenever samplerStates_ is.
    struct SamplerMemo {Native::WorldSampler source;ID3D11SamplerState* state=nullptr;};
    std::array<SamplerMemo,16> samplerMemo_{};
    ID3D11SamplerState* slotSampler(unsigned slot,const Native::WorldSampler&);
    struct ImageFastEntry {
        const ColorImage* key=nullptr;
        Image* entry=nullptr;
        ID3D11ShaderResourceView* view=nullptr;
        uint8_t faces=0,firstMip=0,promptOrigin=0;
    };
    std::vector<ImageFastEntry> imageFast_;
    struct ImageMemo {const ColorImage* source=nullptr;Image* entry=nullptr;};
    std::array<ImageMemo,16> imageMemo_{};
    ID3D11ShaderResourceView* slotImage(unsigned slot,const std::shared_ptr<const ColorImage>&);
    // One bit per hashed key ever inserted into resolved_ (never erased one
    // by one): a clear bit proves a texture is not a resolve destination.
    uint64_t resolvedFilter_=0;
    static uint64_t resolvedBit(uint64_t key) noexcept {return uint64_t(1)<<((key*0x9E3779B97F4A7C15ull)>>58);}
    // Depth-stencil, blend and rasterizer state of the last accepted draw,
    // keyed by the attribute bytes 92..147, render scale and sample count
    // they are built from. Refreshed together, so a cache that was emptied
    // meanwhile has already been repopulated with these objects.
    struct StateMemo {
        bool valid=false;unsigned scale=0,samples=0;
        std::array<uint8_t,56> attributes{};
        D3D11_DEPTH_STENCIL_DESC depth{};D3D11_BLEND_DESC blend{};D3D11_RASTERIZER_DESC raster{};
        ID3D11DepthStencilState* depthState=nullptr;ID3D11BlendState* blendState=nullptr;ID3D11RasterizerState* rasterState=nullptr;
    } stateMemo_;
    // Last color (0) and depth (1) target nodes of surfaces_. Map nodes stay
    // put until the map is swapped (sample count or render scale change).
    struct SurfaceMemo {uint64_t key=0;Surface* surface=nullptr;};
    std::array<SurfaceMemo,2> surfaceMemo_{};
    // beginFrame(): keys of the immediate (single-frame) geometry draw() has
    // uploaded and that may still be cached, and the frame counter that
    // spaces out the walk over the complete caches.
    std::vector<const Native::StoredGeometry*> immediateVertices_,immediateIndices_;
    unsigned orphanSweep_=0;
    uint64_t presentCount_=0;
    bool inspectFrame_=false;
    bool diagnostics_=false;
    unsigned inspection_=0;
    std::unordered_set<std::string> inspectedPrograms_;
    // Bounded opt-in smoke evidence (task 54). Untouched on normal runs:
    // every use is gated by inspectFrame_, set only by an explicit
    // inspectNextFrame() call. Caps: inspections 1..16 emit (matching the
    // render-trace requestedInspection<16 bound), at most 128 blended-draw
    // records per inspection, then a single truncation marker.
    unsigned smokeRecords_=0;
    bool smokeTruncated_=false;
    unsigned smokeDrawOrdinal_=0;
    bool captureFrame_=false;
    bool captureFinalComposite_=false;
    unsigned captureFullColorResolves_=0;
    unsigned captureCommand_=0,captureShadowPasses_=0,captureReflectionPasses_=0;
    size_t captureGpuBytes_=0;
    void captureShadow(const Native::WorldDraw&,unsigned command,unsigned ordinal,unsigned pass,bool after,
        const std::array<ID3D11ShaderResourceView*,16>&) noexcept;
    // Explicit reflection diagnostics share the bounded inspection readbacks.
    bool reflectionProbe_=false;
    void captureReflectionDraw(const Native::WorldDraw&,unsigned command,unsigned ordinal,unsigned pass,
        bool after) noexcept;
    void captureTextureReadback(ID3D11Texture2D*,unsigned command,unsigned ordinal,unsigned pass,
        std::string_view stage,std::string_view role,uint64_t key,unsigned slot) noexcept;
    void captureFinalCompositeDraw(const Native::WorldDraw&,unsigned command,unsigned ordinal,
        bool after) noexcept;
    // Explicit issue42 diagnostics. Read once at construction; ordinary runs
    // never capture or bypass these original Other World passes.
    bool otherWorldProbe_=false,otherWorldBypass_=false;
    unsigned otherWorldPhase_=0,otherWorldGrainDraw_=0,otherWorldCopyDraw_=0,otherWorldBypassLogs_=0;
    uint64_t otherWorldSurface_=0,otherWorldMask_=0;
    void captureOtherWorldDraw(const Native::WorldDraw&,unsigned command,unsigned ordinal,unsigned pass,
        bool after,bool bypassed=false) noexcept;
    void smokeEvidence(const Native::WorldDraw&,uint32_t,unsigned);
    Ptr<ID3D11Buffer> fragmentConstants_,textureScales_,colorLookupConstants_,transferConstants_,viewportConstants_,bloomConstants_,shadowConstants_;
    // Only raster variants with active original user planes read this buffer.
    // Ordinary draws retain their existing viewport upload and output layout.
    struct ClipConstants {
        std::array<Native::EngineVector,6> planes{};
        std::array<uint32_t,4> control{};
    };
    Ptr<ID3D11Buffer> clipConstants_;
    ClipConstants uploadedClip_{};
    bool clipUploaded_=false,clipBufferBound_=false;
    std::array<Native::EngineVector,2> uploadedViewport_{};
    std::array<Native::EngineVector,256> uploadedFragment_{};
    std::array<Native::EngineVector,16> uploadedScales_{};
    std::array<uint8_t,32> uploadedAlpha_{};
    float boundEyeProjection_=0;
    float eyeProjection(const Native::WorldDraw&,const Native::WorldGeometry&) const noexcept;
    std::array<uint8_t,16> uploadedColorLookup_{};
    std::array<uint8_t,16> uploadedBloom_{};
    std::array<uint8_t,16> uploadedShadow_{};
    ConstantRingBuffer::Slice psFragmentSlice_{},psScalesSlice_{},psUnitScalesSlice_{},psAlphaSlice_{},vsViewportSlice_{};
    unsigned uploadedFragmentBlocks_=0;
    bool viewportUploaded_=false,pixelConstantsUploaded_=false;
    bool psFragmentBound_=false,psScalesBound_=false,psScalesIsUnit_=false,psAlphaBound_=false,vsViewportBound_=false;
    bool bindingsValid_=false;
    bool shortPathEyeGlow_=false;
    // Set by a draw() that ended with every binding of its WorldDraw in place
    // and nothing that depends on its geometry beyond the vertex and index
    // buffers. A repeat of that WorldDraw drawn right after it (engine_preview
    // passes `continues`) needs only its own geometry (drawRepeat).
    const Native::WorldDraw* shortPathDraw_=nullptr;
    std::array<uint8_t,16> shortPathFormats_{};
    GpuPassBucket shortPathBucket_=GpuPassBucket::OtherWorld;
    GpuPassBucket lastDrawBucket_=GpuPassBucket::OtherWorld;
    GpuPassProfiler gpuPassProfiler_;
    static GpuPassBucket classifyFragment(std::string_view name) noexcept;
    uint64_t shortPathDraws_=0,shortPathChecks_=0,shortPathMismatches_=0,shortPathRejected_=0;
    struct DeferredDraw {
        bool deferred=false;
        bool isStatic=false;
        ID3D11Buffer* vb=nullptr;
        UINT vbOffset=0;
        INT baseVertex=0;
        ID3D11Buffer* ib=nullptr;
        UINT ibOffset=0;
        UINT baseIndex=0;
        UINT count=0;
        const uint16_t* srcIndices=nullptr;
    };
    struct RunKeyItem {
        const Native::StoredGeometry* vertices=nullptr;
        const Native::StoredGeometry* indices=nullptr;
        uint32_t firstIndex=0,indexCount=0;
    };
    struct CachedRunCall {
        ID3D11Buffer* vb=nullptr;
        UINT vbOffset=0;
        INT baseVertex=0;
        ID3D11Buffer* ib=nullptr;
        UINT ibOffset=0;
        UINT startIndex=0,indexCount=0;
        DXGI_FORMAT ibFormat=DXGI_FORMAT_R16_UINT;
        bool isContiguous=false,isRebased=false;
    };
    struct RunCacheSlot {
        uint64_t hash=0;
        uint32_t evictionGen=0;
        uint32_t keyBegin=0;
        uint32_t callBegin=0;
        uint16_t repeatCount=0;
        uint8_t callCount=0;
        uint8_t state=0;
    };
    static_assert(sizeof(RunCacheSlot)==24);
    struct alignas(64) RunCacheBucket {
        RunCacheSlot ways[2]{};
        uint8_t victim=0;
    };
    static_assert(sizeof(RunCacheBucket)==64);
    static constexpr size_t kRunCacheBuckets=8192;
    std::vector<DeferredDraw> pendingBatch_;
    std::vector<RunCacheBucket> runCacheBuckets_;
    std::vector<RunKeyItem> runKeyPool_;
    std::vector<CachedRunCall> runCallPool_;
    std::vector<CachedRunCall> runCallsScratch_;
    std::vector<uint32_t> rebaseScratch_;
    uint64_t staticEvictionGen_=1,runCacheEvictionGen_=1,runCacheHits_=0,runCachePromotes_=0,runCacheResets_=0;
    uint32_t batchIbArenaFullMisses_=0;
    void resetRunBatchCache() noexcept;
    ID3D11Buffer* pendingVB_=nullptr;
    UINT pendingVBOffset_=0;
    uint32_t pendingIndices_=0;
    bool pendingContiguous_=true;
    uint64_t repeatBatchRuns_=0,repeatBatchDraws_=0,repeatBatchCalls_=0;
    uint64_t repeatBatchContiguous_=0,repeatBatchRebased_=0,repeatBatchIndices_=0;
    bool drawImpl(const Native::WorldDraw&,const Native::WorldGeometry* repeat,bool continues,DeferredDraw* deferOut);
    bool drawRepeat(const Native::WorldDraw&,const Native::WorldGeometry&);
    bool pixelBuffersBound_=false;
    WorldVertexShaderD3D11* boundVertex_=nullptr;
    ID3D11Buffer* boundVB_=nullptr;
    ID3D11Buffer* boundIB_=nullptr;
    UINT boundVBOffset_=0,boundIBOffset_=0;
    DXGI_FORMAT boundIBFormat_=DXGI_FORMAT_UNKNOWN;
    ID3D11RenderTargetView* boundColor_=nullptr;
    ID3D11DepthStencilView* boundDepth_=nullptr;
    ID3D11DepthStencilState* boundDepthState_=nullptr;
    ID3D11BlendState* boundBlend_=nullptr;
    ID3D11RasterizerState* boundRaster_=nullptr;
    ID3D11PixelShader* boundPixel_=nullptr;
    unsigned boundStencil_=0;
    D3D11_RECT boundScissor_{};
    D3D11_VIEWPORT boundViewport_{};
    std::array<ID3D11ShaderResourceView*,16> boundViews_{};
    std::array<ID3D11SamplerState*,16> boundSamplers_{};
    Ptr<ID3D11VertexShader> transferVertex_;
    // Screen-space depth fog (renderer/engine/screen_fog.h): one pixel shader
    // per XREngine_DepthFog flag variant, for single-sample and multisample
    // depth.
    std::array<std::array<Ptr<ID3D11PixelShader>,2>,4> screenFogPixel_;
    Ptr<ID3D11Buffer> screenFogConstants_;
    uint64_t screenFogPasses_=0,screenFogMissingSnapshots_=0;
    void snapshotFogDepth(const Native::WorldDraw&);
    bool drawScreenFog(const Native::WorldDraw&,unsigned fragmentFlags,const D3D11_DEPTH_STENCIL_DESC&,UINT stencilReference,
                       const D3D11_RASTERIZER_DESC&,ID3D11RenderTargetView* color,bool ignoreStencil);
    // DARK_SCREEN_FOG_VERIFY=1: the color and depth-stencil targets before a
    // sampled fog run and its per-object result, compared at the run's last
    // draw with a replay of what the screen-space mode would have queued.
    Ptr<ID3D11Texture2D> fogVerifyBefore_,fogVerifyOriginal_,fogVerifyStencil_;
    ID3D11Texture2D* fogVerifyFor_=nullptr;
    ID3D11Texture2D* fogVerifyStencilFor_=nullptr;
    std::vector<Native::WorldDraw> fogVerifyStay_;
    bool fogVerifyOpen_=false,fogVerifySampled_=false,fogVerifyReplay_=false;
    uint64_t fogVerifyRuns_=0,fogVerifyReports_=0;
    void beginFogVerify(const Native::WorldDraw&);
    void finishFogVerify(const Native::WorldDraw&,unsigned fragmentFlags,const D3D11_DEPTH_STENCIL_DESC&,UINT stencilReference,
                         const D3D11_RASTERIZER_DESC&,ID3D11RenderTargetView* color);
    Ptr<ID3D11PixelShader> transferPixel_;
    Ptr<ID3D11PixelShader> logicalPixel_;
    Ptr<ID3D11PixelShader> occlusionNullPixel_;
    ID3D11ShaderResourceView* logicalBloomView(Surface&);
    Ptr<ID3D11DepthStencilState> transferDepth_;
    Ptr<ID3D11RasterizerState> transferRaster_;
    Ptr<ID3D11SamplerState> wrapSampler_,cubeSampler_;
    Ptr<ID3D11VertexShader> clearVertex_;
    Ptr<ID3D11PixelShader> clearPixel_;
    Ptr<ID3D11Buffer> clearConstants_;
    Ptr<ID3D11RasterizerState> clearRaster_;
    std::array<Ptr<ID3D11DepthStencilState>,4> clearDepthStates_;
    bool clearReady_=false;
    uint64_t fullClearRegions_=0,partialClearRegions_=0,emptyClearRegions_=0;
    void initializePartialClear();
    std::array<Ptr<ID3D11Query>,5> queries_;
    std::array<bool,5> queryPending_{};
    std::array<uint64_t,5> drawOrdinals_{},queryOrdinals_{};
    struct HistogramQuery {std::shared_ptr<Native::WorldQuery> source;Ptr<ID3D11Query> query;std::vector<Ptr<ID3D11Query>> segments;uint32_t scale=1,samples=1;};
    HistogramQuery activeHistogram_;
    std::vector<HistogramQuery> pendingHistograms_;
    std::vector<Ptr<ID3D11Query>> histogramQueryPool_;
    Ptr<ID3D11Query> acquireHistogramQuery();
    void releaseHistogramQuery(Ptr<ID3D11Query>&&) noexcept;
    bool pauseHistogram();
    void resumeHistogram();
    Ptr<ID3D11Buffer> alphaTestConstants_;
    void requireResizeBoundary() const;
    Ptr<ID3D11Texture2D> resizedTexture(ID3D11Texture2D*,uint32_t width,uint32_t height);
    Surface resizedSurface(Surface&,uint32_t scale);
    void attachMultisample(Surface&,unsigned samples,bool retained);
    void synchronizeSurface(Surface&,bool stencil=false);
    Surface& surface(uint64_t storageKey,uint32_t width,uint32_t height,bool depth);
    std::vector<uint8_t> readSurfaceKey(uint64_t storageKey,bool depth);
    Image* cachedImage(const std::shared_ptr<const ColorImage>&,bool speculative=false);
    ID3D11ShaderResourceView* image(const std::shared_ptr<const ColorImage>&);
    void recordFastImageHit(Image& entry) noexcept;
    ID3D11SamplerState* sampler(const Native::WorldSampler&);
    void transfer(ID3D11ShaderResourceView*,ID3D11RenderTargetView*,const std::array<uint32_t,4>& source,
                  const std::array<uint32_t,2>& offset,float scale);
    Native::PromptRenderSource promptSource_ = Native::PromptRenderSource::KeyboardMouse;
    bool bloom_ = true;
    bool lowSurfaceDetail_ = false;
    bool motionBlur_ = true;
    uint64_t motionMapColorKey_ = 0;
    bool motionMapSkipped_ = false;
    struct ResolveProfileEntry {
        uint32_t count = 0;
        uint64_t pixels = 0;
        uint32_t destFmt = 0;
        uint16_t width = 0, height = 0;
        uint8_t depth = 0, expNonZero = 0, faces = 0, fullRect = 0, clearFlags = 0;
    };
    mutable std::unordered_map<uint64_t, ResolveProfileEntry> resolveProfile_;
    struct DepthPrepassProfile {
        uint64_t depthMatNoFrag = 0;
        uint64_t depthMatWithFrag = 0;
        uint64_t colorMask0NoFrag = 0;
        uint64_t colorMask0FragOpaque = 0;
        uint64_t colorMask0FragAlphaOrClip = 0;
        uint64_t colorMask0Stencil = 0;
        uint64_t colorMask0Hist = 0;
    };
    mutable DepthPrepassProfile depthPrepassProfile_{};
    mutable std::unordered_map<std::string, uint32_t> colorMask0FragNames_;
public:
    WorldRendererD3D11(ID3D11Device*,ID3D11DeviceContext*,uint32_t scale=1,
                       const std::function<void()>& startup = {});
    ~WorldRendererD3D11();
    // Cold compiler preflight, including MSAA even when AA is off. No device
    // or persistent shader cache; usable with the target Wine/Proton compiler.
    static void validateScreenFogShaderCompiler();
    // Render-thread-only, between completed frames. Preserves retained GPU
    // contents and pending measurements; failed allocation leaves the old scale.
    bool setRenderScale(uint32_t scale);
    uint32_t renderScale() const {return scale_;}
    void setSubtitleRenderHeight(uint32_t height) noexcept {subtitleRenderHeight_=height;}
    // Render-thread-only at a completed-frame boundary. Unsupported sample
    // counts fall back to the next lower count supported by both attachments.
    bool setSampleCount(unsigned samples);
    unsigned sampleCount() const {return sampleCount_;}
    void inspectNextFrame();
    void endFrame();
    void setDiagnostics(bool enabled) {diagnostics_=enabled;}
    void setPromptSource(Native::PromptRenderSource source) {promptSource_=source;}
    void setPromptSource(bool keyboardMouse) {setPromptSource(keyboardMouse?Native::PromptRenderSource::KeyboardMouse:Native::PromptRenderSource::Controller);}
    GpuPassProfiler& gpuPassProfiler() noexcept {return gpuPassProfiler_;}
    void printPerformance();
    void beginFrame();
    // Required after external code changes the shared immediate context.
    void invalidateBindings() {
        bindingsValid_=false;shortPathDraw_=nullptr;shortPathEyeGlow_=false;
        boundVB_=nullptr;boundVBOffset_=0;boundIB_=nullptr;boundIBOffset_=0;boundIBFormat_=DXGI_FORMAT_UNKNOWN;
        psFragmentBound_=false;psScalesBound_=false;psAlphaBound_=false;vsViewportBound_=false;
        pixelBuffersBound_=false;clipBufferBound_=false;
    }
    uint64_t shortPathDraws() const {return shortPathDraws_;}
    uint64_t runCacheHitCount() const {return runCacheHits_;}
    size_t packedVertexPageCount() const noexcept {return packedPages_.size();}
    size_t textureBudget() const {return imageBudget_;}
    // Render-thread-only optional upload of a complete authored image. Device
    // initialization leaves current immediate-context bindings unchanged.
    bool preloadImage(const std::shared_ptr<const ColorImage>&);
    // Startup-only optional pack/dump configuration. Empty leaves the original
    // path without a worker. Stop is explicit because normal process shutdown
    // does not unwind the original guest's live workers.
    void configureTextureMods(const TextureMods::Config&);
    void stopTextureMods() noexcept;
    uint64_t imageUploadCount() const {return imageUploads_;}
    size_t vertexShaderCount() const {return shaders_.size();}
    uint64_t vertexShaderCompileCount() const {return vertexShaderCompileCount_;}
    WorkCounters workCounters() const {
        auto out=workTotals_;
        out.imageUploads=imageUploads_;out.vertexShaders=shaders_.size();
        out.vertexShaderCompiles=vertexShaderCompileCount_;out.uploadDeferred=budgetDeferred_;
        return out;
    }
    // repeat: draw with this geometry instead of the draw's own (SimpleMesh::repeat).
    bool draw(const Native::WorldDraw&,const Native::WorldGeometry* repeat=nullptr,bool continues=false);
    bool drawWorldRun(const Native::WorldDraw&,const Native::WorldGeometry* anchorRepeat,
                      const SimpleMesh* repeats,size_t repeatCount,bool anchorContinues=false);
    void clear(const Native::WorldClear&);
    bool resolve(const Native::WorldResolve&);
    bool tryDirectPresent(const Native::WorldTexture&,uint32_t expectedWidth,uint32_t expectedHeight,DXGI_FORMAT expectedFormat,ID3D11ShaderResourceView*& outView);
    bool present(const Native::WorldTexture&,ID3D11Texture2D*,bool countPresent=true);
    void histogram(const std::shared_ptr<Native::WorldQuery>&,bool begin);
    void pollHistograms();
    // Explicit diagnostic readbacks. Identity-only calls address synthetic
    // commands; guest commands must use their owned completed binding.
    // Returns physical GPU pixels (logical width/height multiplied by scale).
    std::vector<uint8_t> readSurface(uint32_t identity,bool depth);
    std::vector<uint8_t> readSurface(const Native::WorldSurfaceTargets&,unsigned slot);
};
}
