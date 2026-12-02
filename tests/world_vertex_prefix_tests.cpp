#include "renderer/engine/world_vertex_prefix.h"
#include "engine_world_template.generated.h"
#include <algorithm>
#include <cctype>
#include <iostream>
#include <map>
#include <regex>
#include <stdexcept>
#include <string>
#include <vector>

using namespace DarkRecomp;
using namespace DarkRecomp::Native;
static void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
static WorldVertexOptions base() { WorldVertexOptions o; o.modes.fill(4); return o; }
using References = std::array<std::array<uint32_t,4>,9>;
static References references() {
    References r;
    for (auto& row : r) row = {12,16,20,UINT32_MAX};
    return r;
}
static std::string compact(std::string s) {
    s.erase(std::remove_if(s.begin(), s.end(), [](unsigned char c) { return std::isspace(c); }), s.end());
    return s;
}

// Independent oracle over the actual pinned template: evaluate its simple
// preprocessor conditions, then enumerate the resulting c[] address expressions.
// It does not use the production range plan or its supported-option switch.
static std::vector<uint64_t> actualReads(const WorldVertexOptions& o, const References& refs) {
    std::map<std::string,unsigned> macros{{"MWCOMP",o.weights},{"POSITION_TRANS",o.positionConversion},
        {"USE_NORMAL",o.normal},{"USE_TANGENTS",o.tangents},{"NORMALIZE_NORMAL",o.normalizeNormal},
        {"VERTEX_COLOR",o.vertexColor}};
    for (unsigned s=0;s<8;++s) {
        const auto n=std::to_string(s);
        macros["MODE_"+n]=o.modes[s]; macros["COORD_"+n]=o.coordinates[s];
        macros["CONVERT_"+n]=o.conversions[s]; macros["MATRIX_"+n]=o.matrices[s];
    }
    const auto condition=[&](std::string expression) {
        expression=compact(std::move(expression));
        bool inverse=expression.starts_with("!(") && expression.ends_with(')');
        if(inverse)expression=expression.substr(2,expression.size()-3);
        const auto equal=expression.find("==");
        const auto found=macros.find(expression.substr(0,equal));
        require(found!=macros.end(),"Unknown preprocessor condition in actual template");
        bool value=equal==std::string::npos ? bool(found->second) :
            found->second==unsigned(std::stoul(expression.substr(equal+2)));
        return value!=inverse;
    };
    std::vector<bool> enabled{true};
    std::vector<uint64_t> reads;
    std::string_view text=engineWorldTemplateSource;
    for(size_t p=0;p<text.size();) {
        const auto end=text.find('\n',p);
        const std::string line(text.substr(p,(end==std::string_view::npos?text.size():end)-p));
        p=end==std::string_view::npos?text.size():end+1;
        if(line.starts_with("#if ")) {enabled.push_back(enabled.back() && condition(line.substr(4)));continue;}
        if(line.starts_with("#endif")) {require(enabled.size()>1,"Unmatched template endif");enabled.pop_back();continue;}
        if(!enabled.back())continue;
        for(size_t pos=0;(pos=line.find("c[",pos))!=std::string::npos;) {
            const auto first=pos+2;size_t finish=first;unsigned depth=1;
            while(finish<line.size() && depth) {if(line[finish]=='[')++depth;else if(line[finish]==']')--depth;if(depth)++finish;}
            require(!depth,"Unclosed actual template constant expression");
            const auto expression=compact(line.substr(first,finish-first));pos=finish+1;
            if(expression=="256")continue;
            if(expression.starts_with("0+")) {reads.push_back(std::stoul(expression.substr(2)));continue;}
            static const std::regex indirect(R"(refs\[([0-8])\]\.([xyz])(?:\+([0-7]))?)");
            std::smatch match;
            require(std::regex_match(expression,match,indirect),"Unexpected/dynamic actual weights0 c[] expression");
            const unsigned row=unsigned(match[1].str()[0]-'0'),lane=unsigned(match[2].str()[0]-'x');
            const unsigned offset=match[3].matched?unsigned(match[3].str()[0]-'0'):0;
            reads.push_back(uint64_t(refs[row][lane])+offset);
        }
    }
    require(enabled.size()==1,"Unclosed template conditional");
    return reads;
}
static void verifyCoverage(const WorldVertexOptions& o,const References& refs) {
    const bool prefix64=worldVertexPrefix64(o,refs),prefix128=worldVertexPrefix128(o,refs);
    require(!prefix64 || prefix128,"The128-row proof rejected a64-row-qualified draw");
    if(!prefix128)return;
    const auto reads=actualReads(o,refs);
    require(!reads.empty(),"Oracle did not find actual constants");
    for(auto row:reads) {
        require(row<128,"128-row proof omitted an active original template address");
        if(prefix64)require(row<64,"64-row proof omitted an active original template address");
    }
}
static void boundaries() {
    auto o=base();auto r=references();
    require(worldVertexPrefix64(o,r),"Basic unskinned fixture should qualify");
    r[0][2]=63;require(worldVertexPrefix64(o,r),"Unconditional color63 is resident");verifyCoverage(o,r);
    r[0][2]=64;require(!worldVertexPrefix64(o,r),"Unconditional color64 must fall back");
    r=references();o.positionConversion=true;r[0][1]=62;
    require(worldVertexPrefix64(o,r),"Position conversion pair62..63 should qualify");verifyCoverage(o,r);
    r[0][1]=63;require(!worldVertexPrefix64(o,r),"Position pair63..64 must fall back");
    o=base();r=references();o.tangents=true;o.conversions[2]=true;r[3][0]=63;
    require(!worldVertexPrefix64(o,r),"Global tangent conversion must count even with void stage2");
    r[3][0]=62;require(worldVertexPrefix64(o,r),"Global tangent pair62..63 should qualify");verifyCoverage(o,r);
    o.conversions[3]=true;r[4][0]=63;require(!worldVertexPrefix64(o,r),"Global V tangent conversion must also count");
    o=base();r=references();o.normal=o.tangents=true;o.modes[1]=18;r[2][2]=56;
    require(worldVertexPrefix64(o,r),"Mode18 complete stage1 range56..63 should qualify");verifyCoverage(o,r);
    r[2][2]=57;require(!worldVertexPrefix64(o,r),"Mode18 +7 tail64 must fall back");
    o=base();r=references();o.modes[5]=17;r[6][2]=58;
    require(worldVertexPrefix64(o,r),"LightField range58..63 should qualify");verifyCoverage(o,r);
    r[6][2]=59;require(!worldVertexPrefix64(o,r),"LightField +5 tail64 must fall back");
    o=base();r=references();o.modes[0]=0;o.matrices[0]=true;r[1][1]=60;
    require(worldVertexPrefix64(o,r),"Matrix60..63 should qualify");verifyCoverage(o,r);
    r[1][1]=61;require(!worldVertexPrefix64(o,r),"Matrix final row64 must fall back");
    for(unsigned weight:{1u,4u,8u,9u,UINT32_MAX}) {o=base();o.weights=weight;require(!worldVertexPrefix64(o,references()),"Skinning/unknown weights must retain full bank");}
    o=base();r=references();r[0][2]=UINT32_MAX;
    require(!worldVertexPrefix64(o,r),"Wrapped scalar index must not qualify");
    r=references();o.positionConversion=true;r[0][1]=UINT32_MAX;
    require(!worldVertexPrefix64(o,r),"Wrapped range must not qualify");
    o=base();o.coordinates[7]=8;require(!worldVertexPrefix64(o,references()),"Unknown coordinate must retain full bank");
    o=base();o.modes[0]=255;require(!worldVertexPrefix64(o,references()),"Unknown mode must retain full bank");
    o=base();r=references();for(auto& row:r)row={UINT32_MAX,UINT32_MAX,UINT32_MAX,UINT32_MAX};r[0][2]=20;
    require(worldVertexPrefix64(o,r),"Unused public reference lanes do not become active reads");verifyCoverage(o,r);
}
static void boundaries128() {
    static_assert(worldVertexPrefixRows==64 && worldVertexPrefixBytes==1024);
    static_assert(worldVertexPrefixRows128==128 && worldVertexPrefixBytes128==2048);
    auto o=base();auto r=references();
    r[0][2]=127;require(worldVertexPrefix128(o,r) && !worldVertexPrefix64(o,r),"Unconditional color127 must fit128 only");verifyCoverage(o,r);
    r[0][2]=128;require(!worldVertexPrefix128(o,r),"Unconditional color128 must retain full bank");
    // Original descriptor builders place conversion pairs in76..93. Keep
    // their exact references and source addresses; this is no packing/remap.
    for(uint32_t first:{76u,78u,80u,82u,84u,86u,88u,90u,92u,93u,126u}) {
        o=base();r=references();o.positionConversion=true;r[0][1]=first;
        require(worldVertexPrefix128(o,r) && !worldVertexPrefix64(o,r),"Conversion pair inside128 should qualify unchanged");verifyCoverage(o,r);
    }
    r[0][1]=127;require(!worldVertexPrefix128(o,r),"Position conversion127..128 must retain full bank");
    o=base();r=references();o.tangents=true;o.conversions[2]=true;r[3][0]=126;
    require(worldVertexPrefix128(o,r),"Global U tangent126..127 must fit with void stage2");verifyCoverage(o,r);
    r[3][0]=127;require(!worldVertexPrefix128(o,r),"Global U tangent tail128 must retain full bank");
    r[3][0]=76;o.conversions[3]=true;r[4][0]=126;
    require(worldVertexPrefix128(o,r),"Global V tangent126..127 must fit with void stage3");verifyCoverage(o,r);
    r[4][0]=127;require(!worldVertexPrefix128(o,r),"Global V tangent tail128 must retain full bank");
    o=base();r=references();o.modes[0]=7;o.conversions[0]=true;r[1][0]=126;r[1][2]=127;
    require(worldVertexPrefix128(o,r),"Mode7 scalar127 and conversion126..127 must fit");verifyCoverage(o,r);
    r[1][0]=127;require(!worldVertexPrefix128(o,r),"Mode7 conversion tail128 must retain full bank");
    o=base();r=references();o.normal=o.tangents=true;o.modes[1]=18;r[2][2]=120;
    require(worldVertexPrefix128(o,r),"Mode18 stage1 full120..127 must fit");verifyCoverage(o,r);
    r[2][2]=121;require(!worldVertexPrefix128(o,r),"Mode18 +7 tail128 must retain full bank");
    o=base();r=references();o.normal=o.tangents=true;o.modes[5]=18;r[6][2]=125;
    require(worldVertexPrefix128(o,r),"Mode18 stage5 full125..127 must fit");verifyCoverage(o,r);
    r[6][2]=126;require(!worldVertexPrefix128(o,r),"Mode18 stage5 tail128 must retain full bank");
    o=base();r=references();o.modes[5]=17;r[6][2]=122;
    require(worldVertexPrefix128(o,r),"LightField122..127 must fit");verifyCoverage(o,r);
    r[6][2]=123;require(!worldVertexPrefix128(o,r),"LightField +5 tail128 must retain full bank");
    o=base();r=references();o.modes[0]=0;o.matrices[0]=true;r[1][1]=124;
    require(worldVertexPrefix128(o,r),"Matrix124..127 must fit");verifyCoverage(o,r);
    r[1][1]=125;require(!worldVertexPrefix128(o,r),"Matrix final row128 must retain full bank");
    for(unsigned weight:{1u,4u,8u,9u,UINT32_MAX}) {
        o=base();o.weights=weight;require(!worldVertexPrefix128(o,references()),"128 prefix must retain full skinned/unknown banks");
    }
    o=base();r=references();r[0][2]=UINT32_MAX;require(!worldVertexPrefix128(o,r),"128 scalar overflow must retain full bank");
    r=references();o.positionConversion=true;r[0][1]=UINT32_MAX;
    require(!worldVertexPrefix128(o,r),"128 range overflow must retain full bank");
    o=base();o.coordinates[7]=8;require(!worldVertexPrefix128(o,references()),"128 unknown coordinate must retain full bank");
    o=base();o.modes[0]=255;require(!worldVertexPrefix128(o,references()),"128 unknown mode must retain full bank");
    o=base();r=references();for(auto& row:r)row.fill(UINT32_MAX);r[0][2]=127;
    require(worldVertexPrefix128(o,r),"Unused reference components must not constrain128");verifyCoverage(o,r);
}
static void coverage() {
    constexpr unsigned modes[]{0,1,4,7,8,9,10,11,13,16,17,18,20,22,23,24,255};
    unsigned accepted=0;
    for(unsigned stage=0;stage<8;++stage)for(unsigned mode:modes)
    for(bool conversion:{false,true})for(bool matrix:{false,true})for(bool tangents:{false,true})
    for(bool position:{false,true}) {
        auto o=base();o.normal=true;o.tangents=tangents;o.normalizeNormal=true;o.vertexColor=position;
        o.positionConversion=position;o.modes[stage]=uint8_t(mode);o.conversions[stage]=conversion;o.matrices[stage]=matrix;
        const auto r=references();
        if(worldVertexPrefix128(o,r)) {verifyCoverage(o,r);++accepted;}
    }
    require(accepted>800,"Coverage fixtures did not exercise the supported combinations");
    // For every accepted baseline option, move each potential source row to
    // every boundary/overflow value independently. Whenever proof still passes,
    // the independent original-template oracle must retain all active reads.
    for(unsigned stage=0;stage<8;++stage)for(unsigned mode:modes) {
        auto o=base();o.normal=o.tangents=true;o.modes[stage]=uint8_t(mode);
        o.conversions.fill(true);o.matrices[stage]=mode!=18;
        for(unsigned ref=0;ref<9;++ref)for(unsigned lane=0;lane<3;++lane)
        for(uint32_t row:{0u,56u,58u,60u,62u,63u,64u,76u,93u,120u,122u,124u,126u,127u,128u,255u,UINT32_MAX}) {
            auto r=references();r[ref][lane]=row;verifyCoverage(o,r);
        }
    }
}
static void sourceCertificate() {
    require(WorldVertexPrefixDetail::templateHash(engineWorldTemplateSource),"Actual generated template is no longer exactly audited");
    auto changed=std::string(engineWorldTemplateSource);
    const auto p=changed.find("c[refs[2].z+7]");require(p!=std::string::npos,"Mode18 witness disappeared");
    changed.replace(p,std::string("c[refs[2].z+7]").size(),"c[refs[2].z+8]");
    require(!WorldVertexPrefixDetail::templateHash(changed),"Changed tail must invalidate the exact template certificate");
    require(!worldVertexPrefixSourceKnown(engineWorldTemplateSource),"Bare template without owned defines/wrapper is unqualified");
    require(!worldVertexPrefixSourceKnown("cbuffer Constants:register(b0){float4 c[64];};"),"Unknown arbitrary HLSL is unqualified");
    require(!worldVertexPrefixSourceKnown("#define MWCOMP 0\n"+std::string(engineWorldTemplateSource)),"Incomplete macro/wrapper proof must fall back");
}
int main() {
    try {boundaries();boundaries128();coverage();sourceCertificate();std::cout<<"World vertex64/128 prefix proofs passed\n";return 0;}
    catch(const std::exception& error) {std::cerr<<error.what()<<'\n';return 1;}
}
