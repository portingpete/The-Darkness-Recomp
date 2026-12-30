#pragma once
// Each subresource has a known color and unique block bytes. The first
// endpoint is always selected, so these colors do not depend on rounding.
static std::shared_ptr<ColorImage> bcFixture(unsigned side,unsigned faces,unsigned levels,
                                             bool alpha,unsigned color) {
    auto image=std::make_shared<ColorImage>();
    image->width=image->height=side;image->faces=faces;
    image->authoredMips=true;image->mips.resize(levels-1);
    image->sourceCodec=alpha?4:0;
    OriginalBCTextureBuilder builder;
    auto& bc=builder.texture;
    bc.width=bc.height=side;bc.faces=faces;
    bc.format=alpha?OriginalBCFormat::bc3:OriginalBCFormat::bc1;
    bc.levels.resize(levels);
    const uint16_t endpoints[]{0xf800,0x07e0,0x001f};
    for(unsigned mip=0;mip<levels;++mip) {
        const auto size=(std::max)(1u,side>>mip);
        auto& rgba=mip?image->mips[mip-1]:image->pixels;
        for(unsigned face=0;face<faces;++face) {
            const unsigned channel=(color+mip+face)%3;
            const uint8_t opacity=alpha?uint8_t(120+face*11+mip):255;
            for(unsigned index=0;index<size*size;++index) {
                uint8_t pixel[]{0,0,0,opacity};pixel[channel]=255;
                rgba.insert(rgba.end(),pixel,pixel+4);
            }
            std::vector<uint8_t> bytes(bc.levelFaceBytes(mip));
            for(size_t offset=0;offset<bytes.size();offset+=bc.blockBytes()) {
                if(alpha)bytes[offset]=opacity;
                const auto pos=offset+(alpha?8:0);
                bytes[pos]=uint8_t(endpoints[channel]);bytes[pos+1]=uint8_t(endpoints[channel]>>8);
                bytes[pos+2]=uint8_t(1+offset+mip*13+face*17);
            }
            require(builder.append(mip,bytes),"BC fixture budget or dimensions invalid");
        }
    }
    image->originalBC.value=builder.finish();
    require(image->originalBC.value && image->valid(),"BC fixture incomplete");
    return image;
}

static void nativeBcContract(WorldRendererD3D11& renderer,ID3D11Device* device,ID3D11DeviceContext* context) {
    using Access=WorldImageBudgetTestAccess;
    Access::applyBudget(renderer,1);
    Access::applyBudget(renderer,1024*1024);
    for(bool alpha:{false,true}) {
        auto image=bcFixture(8,6,4,alpha,0);
        const auto& bc=*image->originalBC.value;
        auto packed=Native::compactWorldImage(image);
        require(packed!=image && packed->blocksOnly && packed->worldValid() && !packed->valid() &&
                packed->bytes()==bc.bytes() && packed->bytes()<image->bytes() &&
                packed->pixels.empty() && packed->mips.size()==3 && image->valid(),
                "Compact cache retained expanded pixels or changed a shared source");
        ColorImage restored;
        require(Native::expandWorldImage(*packed,restored) && restored.valid() &&
                !restored.blocksOnly && restored.faces==image->faces &&
                restored.pixels==image->pixels && restored.mips==image->mips &&
                restored.originalBC.value==image->originalBC.value,
                "BC fallback did not reconstruct every face and tail mip");
        const auto before=renderer.workCounters();
        require(renderer.preloadImage(packed) == bc.bytes(),"Compact preload byte count changed");
        const auto first=renderer.workCounters();
        const auto uploaded=first.since(before);
        require(uploaded.imageUploads==1 && uploaded.preloadUploads==1 &&
                uploaded.imageUploadBytes==bc.bytes() && uploaded.preloadBytes==bc.bytes() &&
                std::abs(uploaded.preloadMs-uploaded.imageUploadMs)<1e-6,
                "Speculative upload must be a subset of the same frame's image work");
        require(renderer.preloadImage(packed) == bc.bytes(),"Repeated preload lost its compact byte count");
        const auto repeat=renderer.workCounters().since(first);
        require(!repeat.imageUploads && !repeat.preloadUploads && !repeat.imageUploadBytes &&
                !repeat.preloadBytes && repeat.preloadMs==0 && repeat.imageUploadMs==0,
                "Repeated preload recorded a second upload on cache hit");
        auto unverified=std::make_shared<ColorImage>(*packed);
        require(!unverified->worldValid() && !renderer.preloadImage(unverified) &&
                !Native::expandWorldImage(*unverified,restored) && restored.valid(),
                "Copying a compact image without its proof exposed missing pixels");
        auto prompt=bcFixture(4,1,1,alpha,0);
        prompt->promptOrigin=1;
        require(Native::compactWorldImage(prompt)==prompt,"Compaction changed an authored prompt");
        const auto bytes=Access::residentBytes(renderer);
        require(renderer.preloadImage(image) == bc.bytes() && Access::residentBytes(renderer)==bytes+bc.bytes(),
                "Native BC residency did not count exact face/mip bytes");
        ComPtr<ID3D11Resource> resource;
        Access::view(renderer,image.get())->GetResource(&resource);
        ComPtr<ID3D11Texture2D> gpu;
        require(SUCCEEDED(resource.As(&gpu)),"BC view is not a texture");
        D3D11_TEXTURE2D_DESC desc{};gpu->GetDesc(&desc);
        require(desc.MipLevels==4 && desc.ArraySize==6 && desc.Usage==D3D11_USAGE_IMMUTABLE &&
                desc.Format==(alpha?DXGI_FORMAT_BC3_UNORM:DXGI_FORMAT_BC1_UNORM),
                "BC GPU texture format or shape changed");
        D3D11_SHADER_RESOURCE_VIEW_DESC bcView{};Access::view(renderer,image.get())->GetDesc(&bcView);
        require(bcView.Format==desc.Format && bcView.ViewDimension==D3D11_SRV_DIMENSION_TEXTURECUBE &&
                bcView.TextureCube.MostDetailedMip==0 && bcView.TextureCube.MipLevels==4,
                "BC cube view type, format or mip range changed");
        desc.Usage=D3D11_USAGE_STAGING;desc.BindFlags=0;desc.MiscFlags=0;
        desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        require(SUCCEEDED(device->CreateTexture2D(&desc,nullptr,&staging)),"BC staging texture failed");
        context->CopyResource(staging.Get(),gpu.Get());
        for(unsigned face=0;face<6;++face)for(unsigned mip=0;mip<4;++mip) {
            const auto index=D3D11CalcSubresource(mip,face,4);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            require(SUCCEEDED(context->Map(staging.Get(),index,D3D11_MAP_READ,0,&mapped)),"BC readback failed");
            const auto rows=((8u>>mip)+3)/4;
            const auto pitch=rows*bc.blockBytes();
            const auto expected=bc.levels[mip].data()+face*bc.levelFaceBytes(mip);
            bool match=mapped.RowPitch>=pitch;
            for(unsigned y=0;y<rows && match;++y)
                match=!std::memcmp(static_cast<const uint8_t*>(mapped.pData)+y*mapped.RowPitch,expected+y*pitch,pitch);
            context->Unmap(staging.Get(),index);
            require(match,"Original BC face, mip, pitch or block changed in the GPU upload");
        }
        auto changed=std::make_shared<ColorImage>(*image);
        changed->pixels.front()^=1;
        require(!changed->originalBC.value && renderer.preloadImage(changed),"Edited copy kept original blocks");
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        Access::view(renderer,changed.get())->GetDesc(&view);
        require(view.Format==DXGI_FORMAT_R8G8B8A8_UNORM,"Edited copy failed to use RGBA");
        auto mismatched=bcFixture(4,1,1,alpha,0);
        mismatched->sourceCodec=alpha?0:4;
        require(Native::compactWorldImage(mismatched)==mismatched,"A mismatched source lost its RGBA fallback");
        require(renderer.preloadImage(mismatched) == mismatched->bytes(),
                "Codec mismatch did not charge the decoded fallback");
        Access::view(renderer,mismatched.get())->GetDesc(&view);
        require(view.Format==DXGI_FORMAT_R8G8B8A8_UNORM,"Mismatched codec selected compressed sampling");
    }
    std::puts("NativeBC: exact BC1 and BC3 cube uploads, tail mips and transformed RGBA fallbacks passed.");
}
