#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace DarkRecomp {
inline bool captureOriginalBC() noexcept {
#if defined(_WIN32)
    static const bool enabled = [] {
#if defined(_MSC_VER)
        char value[2]{};
        size_t size = 0;
        return getenv_s(&size, value, sizeof(value), "DARK_BC_TEXTURES") == 0 &&
               size == sizeof(value) && value[0] == '1';
#else
        const char* value = std::getenv("DARK_BC_TEXTURES");
        return value && value[0] == '1' && !value[1];
#endif
    }();
    return enabled;
#else
    return true;
#endif
}

// Original, losslessly retained BC blocks, never recompressed RGBA pixels.
// Native fetch formats18/20 identify BC1/BC3; ColorImage::sourceCodec alone
// is deliberately insufficient to construct or select this representation.
enum class OriginalBCFormat : uint8_t { bc1=18,bc3=20 };
struct OriginalBCTexture {
    static constexpr uint32_t maxDimension=2048;
    static constexpr size_t maxBytes=64u*1024*1024;
    OriginalBCFormat format=OriginalBCFormat::bc1;
    uint32_t width=0,height=0,faces=1,firstMip=0;
    // Resource-relative mip indices. Each level is tightly packed row-major
    // blocks, face0..5 in order; absent leading levels remain empty.
    std::vector<std::vector<uint8_t>> levels;
    unsigned blockBytes() const noexcept {
        return format==OriginalBCFormat::bc1?8:format==OriginalBCFormat::bc3?16:0;
    }
    size_t levelFaceBytes(unsigned mip) const noexcept {
        if(mip>=12 || width>maxDimension || height>maxDimension)return 0;
        const uint64_t w=(std::max)(1u,width>>mip),h=(std::max)(1u,height>>mip);
        return size_t(((w+3)/4)*((h+3)/4)*blockBytes());
    }
    size_t bytes() const noexcept {
        size_t total=0;
        for(const auto& level:levels) {
            if(level.size()>maxBytes-total)return maxBytes+1;
            total+=level.size();
        }
        return total;
    }
    bool valid() const noexcept {
        if(!width || !height || width>maxDimension || height>maxDimension ||
           (faces!=1&&faces!=6) || (faces==6&&width!=height) || !blockBytes() ||
           levels.empty() || levels.size()>size_t(std::bit_width((std::max)(width,height))) ||
           firstMip>=levels.size())return false;
        for(unsigned mip=0;mip<levels.size();++mip) {
            const size_t expected=mip<firstMip?0:levelFaceBytes(mip)*faces;
            if(levels[mip].size()!=expected)return false;
        }
        return bytes()<=maxBytes;
    }
    bool matches(uint32_t w,uint32_t h,uint32_t f,uint32_t first,size_t count) const noexcept {
        return width==w&&height==h&&faces==f&&firstMip==first&&levels.size()==count&&valid();
    }
};

// Pixel transforms conventionally copy ColorImage before editing its vectors.
// Such a copy must lose the original-block proof even if it retains decoder
// provenance. ColorImage itself can keep aggregate/default-copy semantics.
// Moving transfers unchanged owned content; immutable shared_ptr reuse keeps it.
struct OriginalBCTextureCache {
    std::shared_ptr<const OriginalBCTexture> value;
    OriginalBCTextureCache()=default;
    OriginalBCTextureCache(const OriginalBCTextureCache&) noexcept {}
    OriginalBCTextureCache& operator=(const OriginalBCTextureCache&) noexcept {
        value.reset();return *this;
    }
    OriginalBCTextureCache(OriginalBCTextureCache&&) noexcept=default;
    OriginalBCTextureCache& operator=(OriginalBCTextureCache&&) noexcept=default;
    void reset() noexcept {value.reset();}
    size_t bytes() const noexcept {return value?value->bytes():0;}
};

namespace OriginalBCDetail {
inline std::atomic<size_t> retainedBytes{};
// Includes in-progress builders and published payloads, independent of the
// existing RGBA cache/queue budgets. Failure only disables optional BC reuse.
inline constexpr size_t byteBudget=256u*1024*1024;
class Reservation {
    size_t bytes_=0;
public:
    Reservation()=default;
    Reservation(const Reservation&)=delete;
    Reservation& operator=(const Reservation&)=delete;
    Reservation(Reservation&& other) noexcept:bytes_(std::exchange(other.bytes_,0)) {}
    Reservation& operator=(Reservation&& other) noexcept {
        if(this!=&other) {resize(0);bytes_=std::exchange(other.bytes_,0);}return *this;
    }
    ~Reservation() {resize(0);}
    bool resize(size_t bytes) noexcept {
        if(bytes>OriginalBCTexture::maxBytes)return false;
        if(bytes==bytes_)return true;
        if(bytes<=bytes_) {retainedBytes.fetch_sub(bytes_-bytes,std::memory_order_relaxed);bytes_=bytes;return true;}
        const auto extra=bytes-bytes_;auto current=retainedBytes.load(std::memory_order_relaxed);
        while(current<=byteBudget&&extra<=byteBudget-current) {
            if(retainedBytes.compare_exchange_weak(current,current+extra,std::memory_order_relaxed)) {
                bytes_=bytes;return true;
            }
        }
        return false;
    }
    size_t bytes() const noexcept {return bytes_;}
};
struct Owner {
    Reservation reservation;
    OriginalBCTexture texture; // Free blocks before releasing their budget.
    Owner(OriginalBCTexture&& data,Reservation&& held):reservation(std::move(held)),texture(std::move(data)) {}
};
} // namespace OriginalBCDetail

// Reserve bytes before copying blocks; ownership transfers with the immutable
// payload. This also bounds concurrent face/mip and prefix-assembly scratch.
struct OriginalBCTextureBuilder {
    OriginalBCDetail::Reservation reservation;
    OriginalBCTexture texture;
    bool append(unsigned mip,std::span<const uint8_t> blocks) noexcept {
        if(!prepared_&&!prepare())return false;
        if(!sameShape()||mip>=texture.levels.size())return false;
        const auto expected=mip<texture.firstMip?0:texture.levelFaceBytes(mip)*texture.faces;
        if(texture.levels[mip].size()!=expected||written_[mip]>expected||blocks.size()>expected-written_[mip])return false;
        std::copy(blocks.begin(),blocks.end(),texture.levels[mip].begin()+written_[mip]);
        written_[mip]+=blocks.size();return true;
    }
    // For a complete streamed resource, reserve the entire chain and its
    // owner before reading the guest. Each face is linearized straight into
    // its final storage. A failed read cannot publish a partially filled chain.
    template<class FillFace>
    std::shared_ptr<const OriginalBCTexture> fill(FillFace&& fillFace) {
        if(prepared_ || !prepare())return {};
        std::shared_ptr<OriginalBCDetail::Owner> owner;
        try {
            owner=std::make_shared<OriginalBCDetail::Owner>(std::move(texture),std::move(reservation));
        } catch(...) {return {};}
        auto& data=owner->texture;
        for(unsigned mip=data.firstMip;mip<data.levels.size();++mip) {
            const auto bytes=data.levelFaceBytes(mip);
            auto level=std::span<uint8_t>(data.levels[mip]);
            for(unsigned face=0;face<data.faces;++face)
                if(!fillFace(mip,face,level.subspan(face*bytes,bytes)))return {};
        }
        if(!data.valid() || data.bytes()!=owner->reservation.bytes())return {};
        return std::shared_ptr<const OriginalBCTexture>(std::move(owner),&data);
    }
    std::shared_ptr<const OriginalBCTexture> finish() noexcept {
        if(!prepared_||!sameShape()||!texture.valid()||texture.bytes()!=reservation.bytes())return {};
        for(unsigned mip=0;mip<texture.levels.size();++mip)
            if(written_[mip]!=texture.levels[mip].size())return {};
        try {
            auto owner=std::make_shared<OriginalBCDetail::Owner>(std::move(texture),std::move(reservation));
            const auto* data=&owner->texture;
            return std::shared_ptr<const OriginalBCTexture>(std::move(owner),data);
        } catch(...) {return {};}
    }
private:
    std::array<size_t,12> written_{};
    std::array<size_t,6> shape_{};
    bool prepared_=false;
    auto shape() const noexcept {
        return std::array<size_t,6>{unsigned(texture.format),texture.width,texture.height,texture.faces,
                                    texture.firstMip,texture.levels.size()};
    }
    bool sameShape() const noexcept {return shape_==shape();}
    bool prepare() noexcept {
        if(!texture.width||!texture.height||texture.width>OriginalBCTexture::maxDimension||
           texture.height>OriginalBCTexture::maxDimension||(texture.faces!=1&&texture.faces!=6)||
           (texture.faces==6&&texture.width!=texture.height)||!texture.blockBytes()||texture.levels.empty()||
           texture.levels.size()>size_t(std::bit_width((std::max)(texture.width,texture.height)))||
           texture.firstMip>=texture.levels.size())return false;
        size_t total=0;
        for(unsigned mip=0;mip<texture.levels.size();++mip) {
            if(!texture.levels[mip].empty())return false;
            const auto size=mip<texture.firstMip?0:texture.levelFaceBytes(mip)*texture.faces;
            if(size>OriginalBCTexture::maxBytes-total)return false;total+=size;
        }
        if(!reservation.resize(total))return false;
        try {
            // One exact-size allocation per level avoids growth-capacity
            // overhead and never exposes an unwritten level as valid proof.
            for(unsigned mip=texture.firstMip;mip<texture.levels.size();++mip)
                texture.levels[mip].resize(texture.levelFaceBytes(mip)*texture.faces);
            shape_=shape();prepared_=true;return true;
        } catch(...) {return false;}
    }
};
inline size_t originalBCTextureOwnedBytes() noexcept {
    return OriginalBCDetail::retainedBytes.load(std::memory_order_relaxed);
}

// Selectors are bits1..12 of the completed fetch word. Exponent bits remain
// independent and are applied by the existing per-binding shader sampleScale.
inline constexpr bool originalBCIdentitySelectors(uint32_t fetchWord3) noexcept {
    return ((fetchWord3>>1)&0xfffu)==0x688u;
}
} // namespace DarkRecomp
