#pragma once

static double otherworldHalf(uint16_t value) {
    const unsigned exponent=(value>>10)&31,mantissa=value&1023;
    return std::ldexp(double(exponent?1024+mantissa:mantissa),int(exponent?exponent:1)-25)*(value&0x8000?-1:1);
}
// Synthetic format54 sources first write FP16 surfaces, then resolve to
// RGB10/alpha2. Model both roundings independently of the renderer's helpers.
static double otherworldResolved54(double value,unsigned lane) {
    value=double(float(value));
    if(value!=0) {
        int exponent=0;std::frexp(value,&exponent);
        const double quantum=std::ldexp(1.0,(std::max)(exponent-11,-24));
        const double units=value/quantum;
        double rounded=std::floor(units);const double fraction=units-rounded;
        if(fraction>.5 || (fraction==.5 && std::fmod(rounded,2.0)!=0))++rounded;
        value=rounded*quantum;
    }
    const double maximum=lane==3?3.0:1023.0;
    const double code=std::round((std::clamp)(value,0.0,1.0)*maximum);
    return double(float(code/maximum));
}
static std::shared_ptr<StoredGeometry> otherworldQuad(bool atlas) {
    auto geometry=std::make_shared<StoredGeometry>();
    geometry->vertexCount=4;geometry->stride=36;geometry->formats[0]=3;
    geometry->formats[1]=geometry->formats[2]=geometry->formats[3]=2;
    geometry->vertices.resize(4*36);geometry->indices={0,1,2,0,2,3};
    const float uv[4][2]{{0,1},{0,0},{1,0},{1,1}};
    for(unsigned vertex=0;vertex<4;++vertex) {
        auto* bytes=geometry->vertices.data()+vertex*36;
        const float position[]{uv[vertex][0]*2-1,1-uv[vertex][1]*2,.5f};
        for(unsigned lane=0;lane<3;++lane)put(bytes+lane*4,std::bit_cast<uint32_t>(position[lane]));
        for(unsigned stream=0;stream<3;++stream)for(unsigned lane=0;lane<2;++lane) {
            const float coordinate=stream==2?uv[vertex][lane]*2-1:
                stream==1 && atlas?.5f+.5f*uv[vertex][lane]:uv[vertex][lane];
            put(bytes+12+stream*8+lane*4,std::bit_cast<uint32_t>(coordinate));
        }
    }
    return geometry;
}
static WorldDraw otherworldDraw(const std::shared_ptr<StoredGeometry>& geometry,
    const char* program,uint32_t target) {
    WorldDraw draw;draw.geometry={geometry,geometry,0,6};
    draw.targets={target,0,0,0,0};draw.viewport={0,0,64,24};
    draw.material=WorldMaterial::post;draw.fragmentName=program;
    draw.textureMask=worldFragmentTextureMask(program,0);
    draw.options.modes.fill(4);draw.options.modes[0]=0;
    draw.options.modes[std::strcmp(program,"WClientMod_OW1_1")==0?2:1]=0;
    for(unsigned stage=0;stage<8;++stage)draw.options.coordinates[stage]=uint8_t(stage);
    for(unsigned lane=0;lane<4;++lane)draw.constants.vectors[lane][lane]=1;
    for(auto& sampler:draw.samplers) {sampler.valid=true;sampler.address.fill(2);}
    put(draw.attributes.data()+92,0x01100000);draw.attributes[97]=8;
    return draw;
}

// The real sewer failure leaves a smaller camera view in the upper-left of
// the scene. Restore a GPU-resolved, nonuniform scene through the original
// second OW1 stage, using independent UVs for a poisoned effect atlas.
static void otherworldCompositeContract(WorldRendererD3D11& renderer,unsigned scale) {
    constexpr uint32_t width=64,height=24;
    using Rgba=std::array<uint8_t,4>;
    const Rgba scene[]{{8,20,4,224},{96,128,160,128},{192,32,64,0},{24,12,36,255}};
    const Rgba masks[]{{16,12,2,255},{32,160,48,64},{64,16,96,48},{8,24,12,160}};
    WorldClear clear;clear.viewport={0,0,width,height};clear.targets={3951,0,0,0,0};clear.flags=1;
    for(unsigned quadrant=0;quadrant<4;++quadrant) {
        const int32_t x=int32_t((quadrant%2)*width/2),y=int32_t((quadrant/2)*height/2);
        clear.rectangle=std::array<int32_t,4>{x,y,x+int32_t(width/2),y+int32_t(height/2)};
        for(unsigned lane=0;lane<4;++lane)clear.color[lane]=scene[quadrant][lane]/255.f;
        renderer.clear(clear);
    }
    WorldResolve sceneCopy;sceneCopy.targets=clear.targets;sceneCopy.viewport=clear.viewport;
    sceneCopy.rectangle={0,0,width,height};sceneCopy.destination={3952,0x3952000,width,height,54,0};
    require(renderer.resolve(sceneCopy),"OW1 scene GPU resolve rejected");
    clear.targets={3953,0,0,0,0};clear.rectangle.reset();clear.color={1,0,1,1};renderer.clear(clear);
    for(unsigned quadrant=0;quadrant<4;++quadrant) {
        const int32_t x=int32_t(width/2+(quadrant%2)*width/4),y=int32_t(height/2+(quadrant/2)*height/4);
        clear.rectangle=std::array<int32_t,4>{x,y,x+int32_t(width/4),y+int32_t(height/4)};
        for(unsigned lane=0;lane<4;++lane)clear.color[lane]=masks[quadrant][lane]/255.f;
        renderer.clear(clear);
    }
    WorldResolve maskCopy=sceneCopy;maskCopy.targets=clear.targets;
    maskCopy.destination={3954,0x3954000,width,height,54,0};
    require(renderer.resolve(maskCopy),"OW1 lower-right mask atlas resolve rejected");
    auto draw=otherworldDraw(otherworldQuad(true),"WClientMod_OW1_2",3955);
    require(draw.textureMask==3,"OW1 second stage lost its scene/mask bindings");
    draw.textureObjects[0]=sceneCopy.destination;draw.textureObjects[1]=maskCopy.destination;
    clear.targets=draw.targets;clear.rectangle.reset();clear.color={.75f,.125f,.625f,.875f};renderer.clear(clear);
    clear.rectangle=std::array<int32_t,4>{0,0,int32_t(width/2),int32_t(height/2)};
    clear.color={1,0,1,1};renderer.clear(clear);
    require(renderer.draw(draw),"Original sewer scene-minus-mask composite rejected");
    const auto pixels=renderer.readSurface(draw.targets[0],false);
    require(pixels.size()==size_t(width)*height*scale*scale*8,"OW1 composite native output extent differs");
    unsigned checks=0,clamped=0,positiveAlpha=0;
    for(unsigned y=0;y<height*scale;++y)for(unsigned x=0;x<width*scale;++x) {
        const unsigned quadrant=(y>=height*scale/2?2:0)+(x>=width*scale/2?1:0);
        uint16_t rgba[4];std::memcpy(rgba,pixels.data()+(size_t(y)*width*scale+x)*8,8);
        for(unsigned lane=0;lane<4;++lane) {
            const double expected=(std::max)(0.0,otherworldResolved54(scene[quadrant][lane]/255.0,lane)-
                otherworldResolved54(masks[quadrant][lane]/255.0,lane));
            const double actual=otherworldHalf(rgba[lane]);
            if(!std::isfinite(actual) || std::abs(actual-expected)>.002) {
                std::fprintf(stderr,"OtherworldComposite scale=%u pixel=%u,%u lane=%u actual=%g expected=%g\n",
                    scale,x,y,lane,actual,expected);
                require(false,"OW1 final composite lost full-screen coverage, atlas UVs, subtraction clamp or alpha");
            }
            ++checks;clamped+=expected==0;positiveAlpha+=lane==3 && expected>0;
        }
    }
    require(clamped>100*scale*scale && positiveAlpha>100*scale*scale,
        "OW1 subtraction fixture did not exercise clamping and positive alpha");
    std::printf("OtherworldComposite%u: %u full-output RGBA checks; poisoned half-view, resolved scene/atlas, subtraction clamp and alpha.\n",scale,checks);
}

// Independently reconstruct the view-space distance and four perturbed scene
// intensities. A stepped scene and varied noise make world coordinates, noise
// selection and both OffsetScale pairs observable; near/full/partial fades
// then feed the actual second stage through a resolved mask.
static void otherworldGrainContract(WorldRendererD3D11& renderer,unsigned scale) {
    constexpr uint32_t width=64,height=24;
    using Rgba=std::array<uint8_t,4>;
    const Rgba scene[]{{8,20,4,224},{96,128,160,128},{192,32,64,0},{24,12,36,255}};
    auto noise=std::make_shared<ColorImage>();noise->width=noise->height=4;
    for(unsigned y=0;y<4;++y)for(unsigned x=0;x<4;++x) {
        const Rgba color{uint8_t(32+(x*41+y*29)%192),uint8_t(24+(x*53+y*37)%208),
            uint8_t(40+(x*17+y*61)%176),uint8_t(16+(x*71+y*23)%224)};
        noise->pixels.insert(noise->pixels.end(),color.begin(),color.end());
    }
    WorldClear clear;clear.viewport={0,0,width,height};clear.targets={3961,0,0,0,0};clear.flags=1;
    for(unsigned quadrant=0;quadrant<4;++quadrant) {
        const int32_t x=int32_t((quadrant%2)*width/2),y=int32_t((quadrant/2)*height/2);
        clear.rectangle=std::array<int32_t,4>{x,y,x+int32_t(width/2),y+int32_t(height/2)};
        for(unsigned lane=0;lane<4;++lane)clear.color[lane]=scene[quadrant][lane]/255.f;
        renderer.clear(clear);
    }
    WorldResolve sceneCopy;sceneCopy.targets=clear.targets;sceneCopy.viewport=clear.viewport;
    sceneCopy.rectangle={0,0,width,height};sceneCopy.destination={3962,0x3962000,width,height,54,0};
    require(renderer.resolve(sceneCopy),"OW1 grain scene GPU resolve rejected");
    auto geometry=otherworldQuad(false);
    auto grain=otherworldDraw(geometry,"WClientMod_OW1_1",3963);
    require(grain.textureMask==7,"OW1 grain lost scene/noise/depth bindings");
    grain.textureObjects[0]=sceneCopy.destination;grain.textures[1]=noise;
    grain.fragmentConstants[0]={1.f/width,1.f/height,1.f/width,1.f/height};
    grain.fragmentConstants[1]={.17f,0,0,1.2f};
    grain.fragmentConstants[2]={1,1000,.001f,0};
    grain.fragmentConstants[3]={2000,1001,2000,1998};
    grain.fragmentConstants[4]={0,0,1,1};
    grain.fragmentConstants[5]={.25f,0,3,75};
    grain.fragmentConstants[6]={0,.3f,0,50};
    grain.fragmentConstants[7]={0,0,20,0};
    auto composite=otherworldDraw(geometry,"WClientMod_OW1_2",3967);
    composite.textureObjects[0]=sceneCopy.destination;
    unsigned checks=0,visible=0,partial=0,suppressed=0;
    double maximumMask=0;
    for(float requestedDistance:{15.f,21.f,40.f}) {
        WorldClear depth;depth.targets[4]=3964;depth.viewport=clear.viewport;depth.flags=16;
        depth.depth=float((1000.0/requestedDistance-1)/999.0);renderer.clear(depth);
        const auto depthBytes=renderer.readSurface(3964,true);
        uint32_t packed=0;std::memcpy(&packed,depthBytes.data(),4);
        const double storedDepth=double(float(double(packed&0xffffff)/0xffffff));
        const double distance=1000/(1+999*storedDepth);
        WorldResolve depthCopy;depthCopy.targets=depth.targets;depthCopy.viewport=depth.viewport;
        depthCopy.flags=4;depthCopy.rectangle={0,0,width,height};depthCopy.destination={3965,0x3965000,width,height,23,0,1};
        require(renderer.resolve(depthCopy),"OW1 grain floating-depth resolve rejected");
        grain.textureObjects[2]=depthCopy.destination;
        clear.targets=grain.targets;clear.rectangle.reset();clear.color={1,0,1,0};renderer.clear(clear);
        require(renderer.draw(grain),"Original sewer world-position/depth grain rejected");
        const auto maskPixels=renderer.readSurface(grain.targets[0],false);
        require(maskPixels.size()==size_t(width)*height*scale*scale*8,"OW1 grain output extent differs");
        WorldResolve maskCopy=sceneCopy;maskCopy.targets=grain.targets;
        maskCopy.destination={3966,0x3966000,width,height,54,0};
        require(renderer.resolve(maskCopy),"OW1 grain mask GPU resolve rejected");
        composite.textureObjects[1]=maskCopy.destination;
        clear.targets=composite.targets;clear.color={1,0,1,1};renderer.clear(clear);
        require(renderer.draw(composite),"OW1 second stage rejected its original resolved grain mask");
        const auto finalPixels=renderer.readSurface(composite.targets[0],false);
        require(finalPixels.size()==maskPixels.size(),"OW1 two-stage output extent differs");
        const double fade=(std::clamp)((distance-16)*.1,0.0,1.0);
        for(unsigned y=0;y<height*scale;++y)for(unsigned x=0;x<width*scale;++x) {
            const double u=(x+.5)/(width*scale),v=(y+.5)/(height*scale);
            bool stable=true;
            auto sampleNoise=[&](double nx,double ny) {
                // D3D11 guarantees 8-bit sub-texel precision (1/256 ~= 0.00391 texels),
                // so skip samples within 1/256 texel of a point-sampled texel edge.
                for(double coordinate:{nx,ny})if(coordinate>0 && coordinate<1)
                    stable&=std::abs(coordinate*4-std::round(coordinate*4))>.004;
                const unsigned ix=unsigned((std::clamp)(int(std::floor(nx*4)),0,3));
                const unsigned iy=unsigned((std::clamp)(int(std::floor(ny*4)),0,3));
                std::array<double,4> result{};
                for(unsigned lane=0;lane<4;++lane)result[lane]=noise->pixels[(iy*4+ix)*4+lane]/255.0;
                return result;
            };
            const double nx=.002*(.25*(2*u-1)*distance+3*distance+75);
            const double ny=.002*(.3*(2*v-1)*distance+50)+double(grain.fragmentConstants[1][0]);
            const double nz=.04*distance;
            const auto a=sampleNoise(nx,ny),b=sampleNoise(nx+.5,ny+.5);
            const auto c=sampleNoise(nz,ny),d=sampleNoise(nz-.5,ny-.5);
            double strength=0;
            constexpr double perturb[2][4]{{25,52,35,52},{25,12,15,12}};
            for(unsigned pair=0;pair<2;++pair)for(unsigned tap=0;tap<2;++tap) {
                const unsigned lane=tap*2;
                const double du=(pair?b[lane]+c[lane]:a[lane]+d[lane])-1;
                const double dv=(pair?b[lane+1]+c[lane+1]:a[lane+1]+d[lane+1])-1;
                const double su=u+du*perturb[pair][lane]/width;
                const double sv=v+dv*perturb[pair][lane+1]/height;
                stable&=std::abs(su-.5)>.0005 && std::abs(sv-.5)>.0005;
                const auto& texel=scene[(sv>=.5?2:0)+(su>=.5?1:0)];
                const double intensity=(otherworldResolved54(texel[0]/255.0,0)+
                    2*otherworldResolved54(texel[1]/255.0,1)+otherworldResolved54(texel[2]/255.0,2))/4;
                strength+=std::pow((std::clamp)(1-intensity*double(grain.fragmentConstants[1][3]),0.0,1.0),16);
            }
            if(!stable)continue; // Point-sample boundaries are sensitive to reciprocal rounding.
            const double expectedMask=.1*(std::min)(1.0,strength)*fade;
            const unsigned quadrant=(v>=.5?2:0)+(u>=.5?1:0);
            uint16_t mask[4],final[4];const size_t offset=(size_t(y)*width*scale+x)*8;
            std::memcpy(mask,maskPixels.data()+offset,8);std::memcpy(final,finalPixels.data()+offset,8);
            for(unsigned lane=0;lane<4;++lane) {
                const double maskExpected=lane==3?1:expectedMask;
                const double finalExpected=(std::max)(0.0,otherworldResolved54(scene[quadrant][lane]/255.0,lane)-
                    otherworldResolved54(maskExpected,lane));
                const double actualMask=otherworldHalf(mask[lane]),actualFinal=otherworldHalf(final[lane]);
                if(!std::isfinite(actualMask) || !std::isfinite(actualFinal) ||
                    std::abs(actualMask-maskExpected)>.003 || std::abs(actualFinal-finalExpected)>.003) {
                    std::fprintf(stderr,"OtherworldGrain scale=%u depth=%g pixel=%u,%u lane=%u mask=%g/%g final=%g/%g\n",
                        scale,distance,x,y,lane,actualMask,maskExpected,actualFinal,finalExpected);
                    require(false,"OW1 grain/composite differs from original world-noise, intensity power or distance fade");
                }
                checks+=2;
            }
            visible+=expectedMask>.01;partial+=fade>0 && fade<1 && expectedMask>.005;
            suppressed+=fade==0;maximumMask=(std::max)(maximumMask,expectedMask);
        }
    }
    require(visible>100*scale*scale && partial>100*scale*scale && suppressed>100*scale*scale && maximumMask>.08,
        "OW1 grain fixture failed to exercise visible noise and suppressed/partial/full distance fades");
    std::printf("OtherworldGrain%u: %u mask/final RGBA oracle checks; world-position noise, Xenon depth, near/partial/full fades and resolved two-stage alpha.\n",scale,checks);
}
// Captured sewer draws use a much stronger 1/PrevLevels than the varied-noise
// fixture above. Uniform scenes give an independent closed-form oracle while
// retaining the retail HDR resolve/fetch pair and intervening half-mask copy.
static void otherworldRetailIntensityContract(WorldRendererD3D11& renderer,unsigned scale) {
    constexpr uint32_t width=32,height=16;
    constexpr double nearPlane=1.8,farPlane=5000;
    // Model the two storage formats independently. Half writes round to nearest
    // even; a format26 resolve stores /16 in UNORM16, then fetch applies +4.
    auto halfStored=[](double value) {
        if(value==0)return 0.0;
        int exponent=0;std::frexp(value,&exponent);
        const double quantum=std::ldexp(1.0,(std::max)(exponent-11,-24));
        const double units=value/quantum;
        double rounded=std::floor(units);const double fraction=units-rounded;
        if(fraction>.5 || (fraction==.5 && std::fmod(rounded,2.0)!=0))++rounded;
        return rounded*quantum;
    };
    auto unormFetched=[](double value) {
        return double(float(std::round((std::clamp)(value/16,0.0,1.0)*65535)*16/65535));
    };
    auto geometry=otherworldQuad(false);
    auto halfGeometry=otherworldQuad(false),compositeGeometry=otherworldQuad(false);
    const float uv[4][2]{{0,1},{0,0},{1,0},{1,1}};
    for(unsigned vertex=0;vertex<4;++vertex) {
        auto* half=halfGeometry->vertices.data()+vertex*36;
        // Upper-left half of the full viewport, sampling the entire mask.
        put(half,std::bit_cast<uint32_t>(uv[vertex][0]-1));
        put(half+4,std::bit_cast<uint32_t>(1-uv[vertex][1]));
        auto* composite=compositeGeometry->vertices.data()+vertex*36;
        for(unsigned lane=0;lane<2;++lane)
            put(composite+20+lane*4,std::bit_cast<uint32_t>(uv[vertex][lane]*.5f));
    }
    auto noise=std::make_shared<ColorImage>();noise->width=noise->height=128;
    noise->pixels.resize(128*128*4);
    constexpr uint8_t noiseColor[]{32,97,151,229};
    for(size_t i=0;i<noise->pixels.size();++i)noise->pixels[i]=noiseColor[i%4];
    auto grain=otherworldDraw(geometry,"WClientMod_OW1_1",3973);
    grain.viewport={0,0,width,height};
    grain.textures[1]=noise;grain.textureObjects[1]={3977,0x3977000,128,128,6,0};
    grain.fragmentConstants[0]={1.f/width,1.f/height,1.f/width,1.f/height};
    // Exact captured env rows; the uniform scene removes noise-position
    // dependence from the oracle without replacing reconstruction or sampling.
    grain.fragmentConstants[1]={.22260286f,.19366449f,.15582201f,32.737038f};
    grain.fragmentConstants[2]={1.8f,5000,.0002f,.5251557f};
    grain.fragmentConstants[3]={10000,5001.8f,18000,9996.4f};
    grain.fragmentConstants[4]={0,0,.9336102f,.5251557f};
    grain.fragmentConstants[5]={-1,-0.0f,-4.371139e-8f,3368.1057f};
    grain.fragmentConstants[6]={4.371139e-8f,-0.0f,-1,1728.0996f};
    grain.fragmentConstants[7]={0,-1,0,-263.59442f};
    auto copy=otherworldDraw(halfGeometry,"MRenderXenon_Attrib_TexEnvMode01",3973);
    copy.viewport=grain.viewport;copy.material=WorldMaterial::fixed;
    copy.options.modes[1]=4;copy.constants.vectors[10]={1,1,1,1};
    // Mode01 with c0=0 multiplies sampled RGBA by VColor. Select the white
    // register explicitly; the default reference points at projection row0.
    copy.constants.references[0][2]=10;
    auto composite=otherworldDraw(compositeGeometry,"WClientMod_OW1_2",3973);
    composite.viewport=grain.viewport;
    for(auto* draw:{&grain,&copy,&composite}) {
        put(draw->attributes.data()+92,0x01100210);
        for(auto& sampler:draw->samplers) {
            sampler.valid=sampler.lodValid=true;
            sampler.minLinear=sampler.magLinear=sampler.mipLinear=true;
            sampler.address.fill(2);
        }
    }
    grain.samplers[1].address.fill(0); // Captured linear-wrap noise.
    grain.samplers[2].minLinear=grain.samplers[2].magLinear=grain.samplers[2].mipLinear=false;
    WorldClear clear;clear.viewport=grain.viewport;clear.targets={3971,0,0,0,0};clear.flags=1;
    WorldResolve sceneCopy;sceneCopy.targets=clear.targets;sceneCopy.viewport=clear.viewport;
    sceneCopy.rectangle={0,0,width,height};sceneCopy.destination={3972,0x3972000,width,height,26,4};
    sceneCopy.flags=0xF0000000;sceneCopy.exponent=-4;
    WorldResolve maskCopy=sceneCopy;maskCopy.targets=grain.targets;
    maskCopy.destination={3976,0x3976000,width,height,26,4};
    grain.textureObjects[0]=composite.textureObjects[0]=sceneCopy.destination;
    copy.textureObjects[0]=composite.textureObjects[1]=maskCopy.destination;
    WorldClear depth;depth.targets[4]=3974;depth.viewport=grain.viewport;depth.flags=16;
    WorldResolve depthCopy;depthCopy.targets=depth.targets;depthCopy.viewport=depth.viewport;
    depthCopy.flags=4;depthCopy.rectangle={0,0,width,height};
    depthCopy.destination={3975,0x3975000,width,height,23,0};
    grain.textureObjects[2]=depthCopy.destination;
    constexpr std::array<double,4> poison{.75,.125,.625,.875};
    unsigned checks=0,blackCases=0,positiveCases=0,hdrCases=0;
    for(float intensity:{.001f,.01f,.02f,.04f,.2f,2.f})for(float requestedDistance:{15.f,21.f,40.f}) {
        clear.targets=sceneCopy.targets;clear.color={intensity,intensity,intensity,1};renderer.clear(clear);
        require(renderer.resolve(sceneCopy),"OW1 retail intensity scene resolve rejected");
        const double scene=unormFetched(halfStored(intensity));
        depth.depth=float((nearPlane*farPlane/requestedDistance-nearPlane)/(farPlane-nearPlane));
        renderer.clear(depth);
        const auto depthBytes=renderer.readSurface(depth.targets[4],true);
        require(depthBytes.size()==size_t(width)*height*scale*scale*4,"OW1 retail depth extent differs");
        uint32_t packed=0;std::memcpy(&packed,depthBytes.data(),4);
        const double storedDepth=double(float(double(packed&0xffffff)/0xffffff));
        const double distance=nearPlane*farPlane/(nearPlane+(farPlane-nearPlane)*storedDepth);
        const double fade=(std::clamp)((distance-16)*.1,0.0,1.0);
        const double normalized=(std::clamp)(1-scene*double(grain.fragmentConstants[1][3]),0.0,1.0);
        const double mask=halfStored(.1*(std::min)(1.0,4*std::pow(normalized,16))*fade);
        const double copiedMask=halfStored(unormFetched(mask));
        const double final=halfStored((std::max)(0.0,scene-unormFetched(copiedMask)));
        require(renderer.resolve(depthCopy),"OW1 retail intensity depth resolve rejected");
        clear.targets=grain.targets;clear.color={.75f,.125f,.625f,.875f};renderer.clear(clear);
        require(renderer.draw(grain),"OW1 retail intensity grain rejected");
        const auto maskPixels=renderer.readSurface(grain.targets[0],false);
        require(renderer.resolve(maskCopy),"OW1 retail full mask resolve rejected");
        // Poisoning the surface makes half-view coverage independently visible.
        // The resolved mask remains the source of the original fixed copy.
        renderer.clear(clear);require(renderer.draw(copy),"OW1 retail half-mask copy rejected");
        const auto copyPixels=renderer.readSurface(copy.targets[0],false);
        auto halfResolve=maskCopy;halfResolve.rectangle={0,0,width/2,height/2};
        require(renderer.resolve(halfResolve),"OW1 retail partial mask resolve rejected");
        renderer.clear(clear);require(renderer.draw(composite),"OW1 retail intensity composite rejected");
        const auto finalPixels=renderer.readSurface(composite.targets[0],false);
        const size_t expectedBytes=size_t(width)*height*scale*scale*8;
        require(maskPixels.size()==expectedBytes && copyPixels.size()==expectedBytes && finalPixels.size()==expectedBytes,
            "OW1 retail intensity color extent differs");
        double maximumError=0;
        for(unsigned y=0;y<height*scale;++y)for(unsigned x=0;x<width*scale;++x)for(unsigned lane=0;lane<4;++lane) {
            const bool inHalf=x<width*scale/2 && y<height*scale/2;
            const double expected[]{lane==3?1:mask,inHalf?(lane==3?1:copiedMask):poison[lane],lane==3?0:final};
            const std::vector<uint8_t>* stages[]{&maskPixels,&copyPixels,&finalPixels};
            for(unsigned stage=0;stage<3;++stage) {
                uint16_t stored=0;std::memcpy(&stored,stages[stage]->data()+(size_t(y)*width*scale+x)*8+lane*2,2);
                const double actual=otherworldHalf(stored),error=std::abs(actual-expected[stage]);
                maximumError=(std::max)(maximumError,error);
                // Smaller than one logical UNORM16 step (16/65535), so losing
                // a resolve exponent, the half copy or an HDR lane cannot pass.
                if((stored&0x7c00)==0x7c00 || error>.00012) {
                    std::fprintf(stderr,"OtherworldRetailIntensity scale=%u intensity=%g depth=%g k=%g stage=%u pixel=%u,%u lane=%u actual=%.9g expected=%.9g scene=%.9g mask=%.9g final=%.9g\n",
                        scale,intensity,distance,double(grain.fragmentConstants[1][3]),stage,x,y,lane,actual,expected[stage],scene,mask,final);
                    require(false,"OW1 retail intensity differs from independent HDR/grain/half-copy oracle");
                }
                ++checks;
            }
        }
        blackCases+=intensity>0 && final==0;positiveCases+=final>0;hdrCases+=final>1;
        std::printf("OtherworldRetailIntensity: scale=%u intensity=%g depth=%g k=%g scene=%.9g mask=%.9g final=%.9g maxError=%.9g\n",
            scale,intensity,distance,double(grain.fragmentConstants[1][3]),scene,mask,final,maximumError);
    }
    require(blackCases && positiveCases && hdrCases==3,"OW1 retail fixture omitted clamped shadows, positive output or HDR preservation");
    std::printf("OtherworldRetailIntensity%u passed: %u mask/copy/final RGBA checks, 18 intensity/depth cases, retail HDR exponents and half-mask chain.\n",scale,checks);
}
static void otherworldContract(ID3D11Device* device,ID3D11DeviceContext* context) {
    for(unsigned scale:{1u,2u,3u}) {
        context->ClearState();WorldRendererD3D11 renderer(device,context,scale);
        otherworldCompositeContract(renderer,scale);
        otherworldGrainContract(renderer,scale);
        otherworldRetailIntensityContract(renderer,scale);
        context->ClearState();
    }
}
