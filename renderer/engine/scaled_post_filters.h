#pragma once
#include "world_mesh.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

namespace DarkRecomp::ScaledPostFilters {
using BlurRect=std::array<uint32_t,4>;
inline bool blurRectEmpty(const BlurRect& r) {return r[0]>=r[2] || r[1]>=r[3];}
inline bool blurRectOverlaps(const BlurRect& a,const BlurRect& b) {
    return !blurRectEmpty(a) && !blurRectEmpty(b) && a[0]<b[2] && b[0]<a[2] && a[1]<b[3] && b[1]<a[3];
}
inline BlurRect blurRectIntersection(const BlurRect& a,const BlurRect& b) {
    BlurRect r{(std::max)(a[0],b[0]),(std::max)(a[1],b[1]),(std::min)(a[2],b[2]),(std::min)(a[3],b[3])};
    return blurRectEmpty(r)?BlurRect{}:r;
}
inline void invalidateBlurRect(BlurRect& known,const BlurRect& written) {
    if(blurRectOverlaps(known,written))known={};
}
struct FlatPostQuad {
    BlurRect rectangle{};
    std::array<double,4> screen{};
    std::array<std::array<double,2>,4> uv{}; // x/y corner bits, not index order.
};
inline std::optional<FlatPostQuad> flatPostQuad(const Native::WorldDraw& draw,unsigned scale) {
    const auto& g=draw.geometry;const auto& o=draw.options;
    if(!g || g.vertices->vertexCount!=4 || g.indexCount!=6 ||
       g.firstIndex>g.indices->indices.size() || g.indices->indices.size()-g.firstIndex<6 ||
       o.weights || o.positionConversion || o.normal || o.tangents || o.vertexColor ||
       o.modes[0]!=0 || o.conversions[0] || o.matrices[0] || o.coordinates[0]>=8 ||
       !draw.viewport[2] || !draw.viewport[3] ||
       uint64_t(draw.viewport[0])+draw.viewport[2]>16384 ||
       uint64_t(draw.viewport[1])+draw.viewport[3]>16384 || draw.clipPlanes.enabledMask())return {};
    // Limit the proof to separable postprocess projections. A general matrix
    // can cancel huge float products into an apparently aligned double result.
    const auto& m=draw.constants.vectors;
    if(!scale || scale>3 || !m[0][0] || m[0][1] || m[0][2] || m[0][3] ||
       !m[1][1] || m[1][0] || m[1][2] || m[1][3] || m[3][0] || m[3][1] ||
       bool(m[3][2])==bool(m[3][3]))return {};
    const auto normalOrZero=[](float x) {return std::isfinite(x) && (x==0 || std::abs(x)>=0x1p-126f);};
    for(unsigned row=0;row<4;++row)for(float x:m[row])if(!normalOrZero(x))return {};
    for(float x:m[7])if(!normalOrZero(x))return {};
    std::vector<Native::WorldVertex> vertices;
    if(!Native::decodeWorldVertices(*g.vertices,vertices) || vertices.size()!=4)return {};
    FlatPostQuad result;
    std::array<std::array<double,2>,4> screen{};
    double commonW=0;std::array<double,2> screenError{};
    constexpr double epsilon=0x1p-23;
    for(unsigned v=0;v<4;++v) {
        std::array<double,4> clip{},clipError{};double depthMagnitude=0;
        for(unsigned row=0;row<4;++row)for(unsigned column=0;column<4;++column) {
            if(!normalOrZero(vertices[v].position[column]))return {};
            const float p=vertices[v].position[column]+m[7][column];
            if(!normalOrZero(p))return {};
            const double term=double(m[row][column])*p;
            if(term && (std::abs(term)<0x1p-126 || std::abs(term)>0x1.fffffep127))return {};
            clip[row]+=term;clipError[row]+=std::abs(term)*8*epsilon;
            if(row==2)depthMagnitude+=std::abs(term);
        }
        // Bound every float DP4 partial sum independently of depthDelta.
        // Even a zero depth delta cannot make 0 * infinity a valid clip depth.
        if(depthMagnitude>0x1p126)return {};
        if(!std::all_of(clip.begin(),clip.end(),[](double x){return std::isfinite(x);}) ||
           clip[3]<0x1p-12 || clip[3]>0x1p20 || clip[3]<=clipError[3])return {};
        if(v && clip[3]!=commonW)return {};
        commonW=clip[3];
        const double nativeZ=double(draw.depthRange[0])*clip[3]+double(draw.depthRange[1]-draw.depthRange[0])*clip[2];
        const double depthDelta=double(draw.depthRange[1]-draw.depthRange[0]);
        const double zError=std::abs(double(draw.depthRange[0]))*clipError[3]+std::abs(depthDelta)*clipError[2]+
            4*epsilon*(std::abs(double(draw.depthRange[0])*clip[3])+std::abs(depthDelta*clip[2]));
        if(!std::isfinite(nativeZ) || !std::isfinite(zError) || nativeZ-zError<0 ||
           nativeZ+zError>clip[3]-clipError[3])return {};
        for(unsigned c=0;c<2;++c) {
            double low=INFINITY,high=-INFINITY;
            for(int numerator:{-1,1})for(int denominator:{-1,1}) {
                const double ratio=(clip[c]+numerator*clipError[c])/(clip[3]+denominator*clipError[3]);
                low=(std::min)(low,ratio);high=(std::max)(high,ratio);
            }
            const double center=clip[c]/clip[3];
            const double error=(std::max)(center-low,high-center)*draw.viewport[c+2]*.5+8*epsilon*draw.viewport[c+2];
            screenError[c]=(std::max)(screenError[c],error);
        }
        screen[v]={draw.viewport[0]+(clip[0]/clip[3]+1)*draw.viewport[2]*.5,
                   draw.viewport[1]+(1-clip[1]/clip[3])*draw.viewport[3]*.5};
    }
    result.screen={screen[0][0],screen[0][1],screen[0][0],screen[0][1]};
    for(const auto& p:screen)for(unsigned c=0;c<2;++c) {
        result.screen[c]=(std::min)(result.screen[c],p[c]);
        result.screen[c+2]=(std::max)(result.screen[c+2],p[c]);
    }
    for(unsigned i=0;i<4;++i) {
        const double rounded=std::round(result.screen[i]);
        // Stay inside half the distance to the closest standard 8x-MSAA
        // sample (1/16 physical pixel from an integer boundary), including
        // the bounded float transform and viewport arithmetic above.
        if(std::abs(rounded-result.screen[i])+screenError[i%2]>=1.0/(32*scale) || rounded<draw.viewport[i%2] ||
           rounded>double(draw.viewport[i%2])+draw.viewport[i%2+2])return {};
        result.rectangle[i]=uint32_t(rounded);
    }
    if(blurRectEmpty(result.rectangle))return {};
    unsigned corners=0;std::array<unsigned,4> cornerByVertex{};
    for(unsigned v=0;v<4;++v) {
        unsigned corner=0;
        for(unsigned c=0;c<2;++c) {
            if(screen[v][c]==result.screen[c+2])corner|=1u<<c;
            else if(screen[v][c]!=result.screen[c])return {};
        }
        if(corners&(1u<<corner))return {};
        corners|=1u<<corner;cornerByVertex[v]=corner;
        for(unsigned c=0;c<2;++c) {
            const double uv=vertices[v].tex[o.coordinates[0]][c];
            if(!std::isfinite(uv) || uv<0 || uv>1)return {};
            result.uv[corner][c]=uv;
        }
    }
    std::array<unsigned,2> absent{};
    for(unsigned triangle=0;triangle<2;++triangle) {
        unsigned mask=0;
        for(unsigned n=0;n<3;++n) {
            const auto index=g.indices->indices[g.firstIndex+triangle*3+n];
            if(index>=4)return {};
            mask|=1u<<cornerByVertex[index];
        }
        if(std::popcount(mask)!=3)return {};
        absent[triangle]=std::countr_zero(15u^mask);
    }
    if((absent[0]^absent[1])!=3)return {};
    for(unsigned c=0;c<2;++c)
        if(result.uv[0][c]+result.uv[3][c]!=result.uv[1][c]+result.uv[2][c])return {};
    return result;
}
inline bool blurCopyFootprint(const FlatPostQuad& quad,const BlurRect& known,unsigned width,unsigned height,unsigned scale) {
    if(blurRectEmpty(known) || !width || !height || scale<2)return false;
    // Evaluate a conservative rectangle containing every covered physical
    // sample center. The 1/16 physical-pixel margin exceeds the projection
    // uncertainty admitted above. Expand bounded [0,1] UVs separately for
    // float interpolation, remap and normalized-coordinate arithmetic.
    const double inset=.4375/scale;
    const std::array<double,4> centers{quad.rectangle[0]+inset,quad.rectangle[1]+inset,
                                     quad.rectangle[2]-inset,quad.rectangle[3]-inset};
    std::array<double,2> low{INFINITY,INFINITY},high{-INFINITY,-INFINITY};
    for(unsigned corner=0;corner<4;++corner) {
        const double x=(centers[(corner&1)?2:0]-quad.screen[0])/(quad.screen[2]-quad.screen[0]);
        const double y=(centers[(corner&2)?3:1]-quad.screen[1])/(quad.screen[3]-quad.screen[1]);
        for(unsigned c=0;c<2;++c) {
            const double uv=quad.uv[0][c]+x*(quad.uv[1][c]-quad.uv[0][c])+y*(quad.uv[2][c]-quad.uv[0][c]);
            low[c]=(std::min)(low[c],uv);high[c]=(std::max)(high[c],uv);
        }
    }
    for(unsigned c=0;c<2;++c) {
        const double size=c?height:width;
        constexpr double uvError=32*0x1p-23;
        const double first=std::clamp(std::floor((low[c]-uvError)*size-.5),0.0,size-1);
        const double last=std::clamp(std::ceil((high[c]+uvError)*size-.5),0.0,size-1);
        if(first<known[c] || last>=known[c+2])return false;
    }
    return true;
}

} // namespace DarkRecomp::ScaledPostFilters
