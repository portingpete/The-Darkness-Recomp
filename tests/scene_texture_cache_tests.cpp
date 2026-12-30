#include "runtime/native/scene_texture_cache.h"
#include <windows.h>
#include <winternl.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>

namespace {
using namespace DarkRecomp::Native;
using SceneTextureDetail::File;
using Path = SceneTextureCache::Path;
using Bytes = std::vector<uint8_t>;
namespace fs = std::filesystem;
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
template<class F> void rejected(F action, const char* message) {
    try { action(); } catch (const std::runtime_error&) { return; }
    throw std::runtime_error(message);
}
void put(Bytes& b, size_t at, uint32_t n) {
    for (size_t i = 0; i != 4; ++i) b.at(at+i) = uint8_t(n >> (8*i));
}
void append(Bytes& b, uint32_t n) {
    b.resize(b.size()+4);
    put(b,b.size()-4,n);
}
void add(Bytes& b, const Bytes& v) {
    b.insert(b.end(),v.begin(),v.end());
}

// One stored block. Synthetic records need no compressor or game data.
Bytes payload(const Bytes& data) {
    check(data.size() <= 65535, "fixture too big");
    Bytes z{0x78,1,1};
    uint32_t n = uint32_t(data.size());
    append(z,n | ((~n) << 16));
    add(z,data);
    uint32_t a = 1, b = 0;
    for (auto c : data) {
        a = (a+c)%65521;
        b = (b+a)%65521;
    }
    for (auto i : {b,a}) {
        z.push_back(uint8_t(i >> 8));
        z.push_back(uint8_t(i));
    }
    return z;
}
constexpr uint32_t primarySize = 1077792745, secondarySize = 147565524;
using Segment = DeveloperWeaponAssetDetail::Segment;
Bytes makeArchive(std::initializer_list<Segment> records, uint32_t identity, bool secondary) {
    const std::string name = secondary ? "Textures/ALLTEXTURES.001.xtc" : "Textures/ALLTEXTURES.000.xtc";
    const auto nominal = secondary ? secondarySize : primarySize;
    Bytes b,raw;
    append(b,0x101); append(b,uint32_t(name.size()+1));
    b.insert(b.end(),name.begin(),name.end()); b.push_back(0);
    const auto count=uint32_t(records.size());
    for (auto value : {1u,0u,0u,count-1,nominal,identity,1u,count}) append(b,value);
    uint32_t position=0;
    for (const auto& entry : records) {
        ++position;
        for (auto value : {position==count?UINT32_MAX:position,0u,uint32_t(entry.bytes.size()),
                           entry.offset,uint32_t(raw.size())}) append(b,value);
        add(raw,entry.bytes);
    }
    add(b,payload(raw));
    return b;
}
Bytes directory(uint32_t nominal) {
    Bytes data;
    for (auto offset : {48u,144u,264u}) {
        const auto start=data.size();
        data.resize(start+74);
        put(data,start+8,1);
        data[start+12]='T';
        put(data,start+20,1);
        put(data,start+24,0x300);
        put(data,start+52,offset);
    }
    const auto footer=data.size();
    data.resize(footer+96);
    put(data,footer+40,3);
    put(data,footer+80,nominal-uint32_t(data.size()));
    put(data,footer+84,uint32_t(footer));
    put(data,footer+88,3);
    return data;
}
Bytes metadata(uint32_t length) {
    Bytes out;
    const auto side = length > 1024*1024 ? 1024u : 8u;
    for (auto value : {0x300u,0x5000u,length,side,side,16u,0u}) append(out,value);
    return out;
}
Bytes streamed(uint32_t index, uint32_t length) {
    Bytes out;
    for (auto value : {1u,index,12u}) append(out,value);
    add(out,metadata(length));
    for (uint32_t i=0;i<length;++i) out.push_back(uint8_t(0x80+index+i));
    return out;
}

void pathRules() {
    using Cache = SceneTextureCache;
    check(Cache::classify(L"Content\\XDF\\NY1_Butcher_Precache.XDF")==Path::Enter,"map case");
    for (const auto name : {L"Content\\Xdf\\NY1_Test_Common.XDF",L"Content\\Xdf\\NY1_Test_Precache.XDF",
                            L"Content\\Xdf\\Some_Other_Load.XDF"})
        check(Cache::classify(name)==Path::Leave,"map switch");
    for (const auto name : {L"Content_Eng\\Textures\\AllTextures.000.xtc", L"Content\\Textures\\AllTextures.002.xtc",
                            L"Content\\Textures\\AllTextures.000.xtc.xt1",L"other\\content\\textures\\alltextures.000.xtc",
                            L"Content\\Textures\\..\\Textures\\alltextures.000.xtc",L"",L"Content\\Video\\Clip.bik"})
        check(Cache::classify(name)==Path::Other,"unrelated path");
    check(Cache::classify(L"Content\\Textures\\AllTextures.000.XTC")==Path::Texture0,"first stream");
    check(Cache::classify(L"content\\textures\\ALLTEXTURES.001.xtc")==Path::Texture1,"second stream");
    for (auto role : {Path::Other,Path::Enter,Path::Leave,Path::Texture0,Path::Texture1})
        for (auto status : {0u,0xc0000034u,0xc000003au,0xc0000022u,0xc0000043u})
        for (auto access : {0x80100080u,0xc0100080u,0x00100080u})
        for (auto disposition : {1u,2u,5u})
        for (auto options : {0x48u,0x1048u,0x60u}) {
            const bool expected = (role==Path::Texture0 || role==Path::Texture1) &&
                status==0xc0000034 && access==0x80100080 && disposition==1 && options==0x48;
            check(Cache::eligible(role,status,access,disposition,options)==expected,"open filter");
        }
    std::puts("path and access filter passed");
}
void ranges() {
    File f{"fixture",32,{{12,{7}},{4,{3,4,5}},{3,{2,3}},{3,{2}},{0,{0,0,1}},{5,{4,5}}}};
    SceneTextureDetail::compact(f);
    check(f.segments.size()==2 && f.segments[0].bytes==Bytes({0,0,1,2,3,4,5}) &&
          f.segments[1].offset==12,"shuffled and overlapping reads");
    for (const auto& entry : std::array<Segment,4>{{{5,{0xff}},{32,{0}},{31,{0,1}},{0,{}}}}) {
        auto bad=f; bad.segments.push_back(entry);
        rejected([&]{SceneTextureDetail::compact(bad);},"bad range accepted");
    }
    std::puts("interval validation passed");
}

struct Scratch {
    fs::path root = fs::temp_directory_path() /
        (L"DarkRecomp-Xdf-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    fs::path game = root/L"game", content=game/L"Content", xdf=content/L"Xdf", textures=content/L"Textures";
    fs::path cache=root/L"cache", original=textures/L"alltextures.000.xtc";
    std::vector<fs::path> files;
    Scratch() {
        check(fs::create_directory(root),"exclusive temporary root");
        fs::create_directories(xdf); fs::create_directories(textures);
    }
    ~Scratch() {
        std::error_code error;
        for (const auto& path:files) fs::remove(path,error);
        for (const auto& path:{xdf,textures,cache,root/L"build_native/run",root/L"build_native",
                               content,game,root}) fs::remove(path,error);
    }
    void save(const fs::path& file, const Bytes& bytes) {
        std::ofstream out(file,std::ios::binary);
        check(bool(out.write(reinterpret_cast<const char*>(bytes.data()),bytes.size())),"write fixture");
        files.push_back(file);
    }
};

void verifyNativeLength(const fs::path& path, uint32_t nominal) {
    using Create = NTSTATUS (NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
        PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
    using Query = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
    auto module=GetModuleHandleW(L"ntdll.dll");
    auto create=reinterpret_cast<Create>(GetProcAddress(module,"NtCreateFile"));
    auto query=reinterpret_cast<Query>(GetProcAddress(module,"NtQueryInformationFile"));
    check(create && query,"NT file functions");
    auto native=L"\\??\\"+path.wstring();
    const auto length=USHORT(native.size()*sizeof(wchar_t));
    UNICODE_STRING name{length,length,native.data()};
    OBJECT_ATTRIBUTES attrs{};
    InitializeObjectAttributes(&attrs,&name,OBJ_CASE_INSENSITIVE,nullptr,nullptr);
    HANDLE file=nullptr;
    IO_STATUS_BLOCK io{};
    // The host strips the guest's no-buffering bit for this asynchronous disc open.
    auto status=create(&file,0x80100080,&attrs,&io,nullptr,0,FILE_SHARE_READ,1,0x40,nullptr,0);
    check(status>=0 && file,"native texture open");
    std::array<uint64_t,7> info{};
    status=query(file,&io,info.data(),56,FILE_INFORMATION_CLASS(34));
    CloseHandle(file);
    check(status==0 && io.Information==56 && info[5]==nominal,"native file length query");
}

void largeMip() {
    constexpr auto nominal = primarySize;
    Scratch s;
    const auto x=s.textures/L"AllTextures.000.xtc.xt0", y=s.textures/L"AllTextures.000.xtc.xt1";
    constexpr uint32_t limit=1024*1024+16;
    for (const uint32_t size : {limit,limit+1}) {
        auto dir=directory(nominal);
        put(dir,74+52,108+size);
        put(dir,2*74+52,228+size);
        Bytes prefix(56);
        put(prefix,24,nominal-96);
        put(prefix,48,56);
        add(prefix,metadata(size));
        File file{"fixture",nominal,{{0,prefix},{84+size,Bytes(24,0x55)},{nominal-uint32_t(dir.size()),dir}}};
        s.save(x,streamed(0,size)); s.save(y,streamed(1,48));
        auto apply=[&](){return SceneTextureDetail::completeImages(file,s.original);};
        if (size>limit) {
            rejected(apply,"oversize streamed mip accepted");
        } else {
            check(apply()==1 && file.segments[0].bytes.size()==108+size &&
                  file.segments[0].bytes[84]==0x80 && file.segments[0].bytes[83+size]==0x8f,
                  "large resident mip or its prefix lost");
        }
    }
    std::puts("large prefixed resident mip boundary passed");
}

void fixture(bool secondary) {
    Scratch s;
    SceneTextureCache cache;
    const auto target = secondary ? Path::Texture1 : Path::Texture0;
    const auto nominal = secondary ? secondarySize : primarySize;
    if (secondary) {
        s.original = s.textures / L"alltextures.001.xtc";
    } else {
        // Installed profiles have this mixed-separator path. Win32 accepts
        // both styles. A native NT path must use backslashes throughout.
        s.cache = s.root / L"build_native/run" / L"scene-textures";
    }
    auto archive = [secondary](std::initializer_list<Segment> records, uint32_t identity=42) {
        return makeArchive(records, identity, secondary);
    };
    auto open=[&](){return cache.fallback(target,s.original,s.game,s.cache);};
    const auto a=s.xdf/L"GameContext_Create.XDF", b=s.xdf/L"NY1_Butcher_00001010_Load.XDF",
        c=s.xdf/L"NY1_Butcher_Precache.XDF", d=s.xdf/L"NY1_Chinatown_00001010_Load.XDF",
        e=s.xdf/L"NY1_Chinatown_Precache.XDF";
    const auto x=fs::path(s.original).concat(L".xt0"), y=fs::path(s.original).concat(L".xt1");
    Bytes header(48);
    put(header,24,nominal-96);
    const auto dir=directory(nominal);
    s.save(a,archive({{0,header},{nominal-uint32_t(dir.size()),dir}}));
    Bytes first(8),second(16);
    put(first,0,56); add(first,metadata(36));
    put(second,0,160); add(second,metadata(48));
    if (secondary) {
        // No *_Load archive contains reads for 001.
        s.save(c,archive({{48,first},{120,Bytes(24,0x55)},{144,second},{236,Bytes(28,0x56)}}));
    } else {
        s.save(b,archive({{48,first}}));
        s.save(c,archive({{120,Bytes(24,0x55)},{144,second}}));
        s.save(d,archive({{236,Bytes(28,0x56)}}));
    }
    const auto overlap=archive({{120,Bytes(8,0x55)}});
    s.save(e,overlap);
    const auto high=streamed(0,36);
    s.save(x,high); s.save(y,streamed(1,48));
    check(!open() && !fs::exists(s.cache),"cache available without scene");
    cache.opened(Path::Enter);
    check(!cache.fallback(secondary ? Path::Texture0 : Path::Texture1,s.original,s.game,s.cache),
          "wrong stream accepted");
    check(!cache.fallback(target,s.original,s.root,s.cache),"wrong game root accepted");
    s.save(s.original,Bytes{1,2,3});
    check(!open() && fs::file_size(s.original)==3,"loose file lost priority");
    check(fs::remove(s.original),"clear synthetic loose file");
    auto corrupt=overlap;
    corrupt.back()^=1;
    for (const auto& invalid : {corrupt,archive({{120,Bytes(8,0x54)}}),archive({{120,Bytes(8,0x55)}},43)}) {
        s.save(e,invalid);
        check(!open() && !fs::exists(s.cache),"corrupt archive published");
    }
    s.save(e,overlap);
    auto altered=high;
    altered[32]^=1;
    s.save(x,altered);
    check(!open() && !fs::exists(s.cache),"mismatched mip published");
    s.save(x,high);
    HANDLE locked = CreateFileW(c.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    check(locked != INVALID_HANDLE_VALUE,"exclusive archive fixture");
    const auto denied = open();
    CloseHandle(locked);
    check(!denied && !fs::exists(s.cache),"exclusively held archive bypassed");
    auto file=open();
    check(file && file->path.parent_path()==s.cache,"missing verified file");
    s.files.push_back(file->path);
    check(!fs::exists(s.original) && fs::file_size(file->path)==nominal,"cache polluted disc");
    check(file->ranges.size()==2 && file->covers(0,264) && file->covers(144,120) &&
          !file->covers(264,1) && !file->covers(263,2) && !file->covers(0,265) &&
          !file->covers(UINT64_MAX,1) && file->covers(nominal-dir.size(),uint32_t(dir.size())),
          "hole or endpoint accepted");
    verifyNativeLength(file->path,nominal);
    Bytes result(264);
    { std::ifstream input(file->path,std::ios::binary);
      check(bool(input.read(reinterpret_cast<char*>(result.data()),result.size())),"read verified bytes"); }
    check(result[84]==0x80 && result[119]==0xa3 && result[120]==0x55 && result[188]==0x81 &&
          result[235]==0xb0 && result[263]==0x56,"wrong streamed data");
    check(open()==file,"prepared file not retained");
    s.save(s.original,{9});
    check(!open(),"recently created loose file lost priority");
    check(fs::remove(s.original),"remove new synthetic loose file");
    cache.opened(Path::Leave);
    check(!open(),"map switch retained stale cache");
    cache.opened(Path::Enter);
    auto later=open();
    check(later && later!=file && later->path==file->path,"verified cache cannot be reused");
    cache.opened(Path::Leave);
    const auto location=file->path;
    { std::fstream blocked(location,std::ios::in|std::ios::out|std::ios::binary);
      check(!blocked,"active cache changed while in use"); }
    file.reset(); later.reset();
    { std::fstream mutate(location,std::ios::in|std::ios::out|std::ios::binary);
      mutate.seekp(84);
      check(bool(mutate.put('!')),"fixture modification"); }
    cache.opened(Path::Enter);
    check(!open(),"changed cache accepted");
    std::printf("stream %s recovery, class 34, holes, loose priority, exit and re-entry passed\n",
                secondary ? "001" : "000");
}
}

int main() {
    try {
        pathRules();
        ranges();
        largeMip();
        fixture(false);
        fixture(true);
        std::puts("Scene texture tests passed");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr,"Scene texture test failed: %s\n",e.what());
        return 1;
    }
}
