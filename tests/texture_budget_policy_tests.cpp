#include "renderer/d3d11/texture_budget_policy.h"
#include "renderer/engine/texture_demand_history.h"
#include "renderer/engine/texture_victims.h"
#include <array>
#include <cstdio>
#include <limits>
#include <memory>
#include <stdexcept>
#include <unordered_map>
using namespace DarkRecomp::TextureBudgetPolicy;
static void require(bool value,const char* message) {if(!value)throw std::runtime_error(message);}

namespace {
struct TestImage {
    bool promptOrigin = false;
};
struct Cached {
    std::shared_ptr<TestImage> image;
    uint64_t used = 0;
    DarkRecomp::TextureReuse<uint64_t> reuse;
};
using Cache = std::unordered_map<uint32_t, Cached>;
static auto scan(Cache& images, uint64_t frame, bool demand) {
    auto rank = [&](const Cached& entry) {
        return std::pair{demand ? entry.reuse.priority(frame) : 0u, entry.used};
    };
    auto best = images.end();
    for (auto it = images.begin(); it != images.end(); ++it) {
        if (it->second.image->promptOrigin) continue;
        if (best == images.end() || rank(it->second) < rank(best->second)) best = it;
    }
    return best;
}
static void verifyTextureVictims() {
    using namespace DarkRecomp::Native;
    TextureVictims index;
    Cache images;
    uint64_t frame = 1, serial = 0;
    auto put = [&](uint32_t id, bool prompt, bool repeated) {
        auto& e = images[id];
        e = {std::make_shared<TestImage>(TestImage{prompt}), ++serial};
        if (repeated) e.reuse.hit(frame);
        index.admitted(id, e, frame);
    };
    auto evict = [&](bool demand) {
        const auto it = index.oldest(images, frame, demand);
        if (it != scan(images, frame, demand))
            throw std::runtime_error("Eviction order diverged from the full scan");
        if (it != images.end()) images.erase(it);
    };
    for (unsigned i = 0; i < 133; ++i) put(i, true, false);
    evict(true);
    evict(true);
    if (images.size() != 133) throw std::runtime_error("Pinned prompt evicted");
    for (unsigned i = 0; i < 800; ++i) {
        put(i % 128, false, i & 1);
        if (i % 7 == 0) evict(true);
    }
    uint32_t state = 0x75316033;
    auto next = [&] {
        state ^= state << 13;
        state ^= state >> 17;
        return state ^= state << 5;
    };
    for (unsigned round = 0; round < 160; ++round) {
        frame += (round % 7 == 0 ? 3 : 1);
        for (unsigned i = 0; i < 512; ++i) {
            const uint32_t id = next() % 511;
            switch (next() % 8) {
            case 0:
            case 1:
            case 2: put(id, next() % 17 == 0, i % 5 == 0); break;
            case 3: images.erase(id); break;
            case 4:
            case 5: if (auto it = images.find(id); it != images.end()) {
                it->second.used = ++serial;
                it->second.reuse.hit(frame);
            } break;
            default: evict(i < 465); break;
            }
        }
    }
    while (scan(images, frame, true) != images.end()) evict(true);
    evict(false);
}

static void verifyDisplayVictims() {
    struct DisplayImage {
        uint64_t used;
        DarkRecomp::TextureReuse<unsigned> reuse;
    };
    std::array<TestImage, 257> pool{};
    std::unordered_map<const TestImage*, DisplayImage> images;
    DarkRecomp::Native::DisplayTextureVictims<TestImage> index;
    uint64_t serial = 0;
    unsigned frame = ~0u - 2;
    auto admit = [&](const TestImage* key, bool preload) {
        auto& entry = images[key];
        entry = DisplayImage{preload ? 0u : ++serial, {}};
        index.admitted(key, entry, frame);
    };
    auto evict = [&](bool demand = true) {
        auto rank = [&](const auto& pair) {
            return std::pair{demand ? pair.second.reuse.priority(frame) : 0u, pair.second.used};
        };
        auto expected = std::min_element(images.begin(), images.end(),
            [&](const auto& a, const auto& b) { return rank(a) < rank(b); });
        auto found = index.oldest(images, frame, demand);
        if (found != expected) throw std::runtime_error("Display eviction changed the chosen resource");
        if (found != images.end()) images.erase(found);
    };
    // Preloads tie at serial zero. Preserve the map's traversal order even
    // after a rehash, promotion, pointer reuse or a new preload mid-frame.
    for (auto& key : pool) admit(&key, true);
    for (unsigned i = 0; i < 24; ++i) evict();
    for (auto& [key, entry] : images) {
        entry.used = ++serial;
        entry.reuse.hit(frame);
    }
    for (unsigned i = 0; i < 40; ++i) evict();
    for (unsigned i = 0; i < 32; ++i) evict(false);
    admit(&pool[0], true);
    admit(&pool[1], true);
    images.rehash(images.bucket_count() * 2);
    evict();
    evict();
    uint32_t state = 0x7dae0105u;
    auto next = [&] {
        state ^= state << 13;
        state ^= state >> 17;
        return state ^= state << 5;
    };
    for (unsigned round = 0; round < 60; ++round, ++frame) {
        for (unsigned i = 0; i < 384; ++i) {
            const auto* key = &pool[next() % pool.size()];
            switch (next() % 12) {
            case 0: images.erase(key); break;
            case 1:
            case 2: evict(i < 260); break;
            case 3:
            case 4: if (auto it = images.find(key); it != images.end()) {
                it->second.used = ++serial;
                it->second.reuse.hit(frame);
            } break;
            default: admit(key, next() % 53 == 0); break;
            }
        }
    }
    while (!images.empty()) evict();
    evict();
}
}

int main() {
    try {
        verifyTextureVictims();
        verifyDisplayVictims();
        DarkRecomp::TextureReuse<uint64_t> hit;
        require(hit.priority(1)==0,"Fresh image reported a cache hit");
        hit.hit(1);hit.hit(1);
        require(hit.priority(1)==1,"Two passes in a single frame earned cross-frame priority");
        hit.hit(2);hit.hit(2);
        require(hit.priority(2)==2 && hit.priority(3)==2 && !hit.priority(4),
                "Consecutive reuse did not expire after a missed frame");
        hit.hit(4);
        require(hit.priority(4)==1,"A stale hit restored consecutive reuse");
        const auto hardware=hardwareCap(16ull*1024*MiB);
        require(hardware==maximum,"Dedicated cap must preserve the existing2GiB maximum");
        require(hardwareCap(0)==defaultHardware,"Unknown dedicated memory must preserve512MiB fallback");
        require(hardwareCap(256ull*MiB)==minimum,"Small dedicated memory must preserve256MiB floor");
        require(hardwareCap(4ull*1024*MiB)==1024*MiB,"Dedicated memory quarter differs below ceiling");
        require(hardwareCap(std::numeric_limits<uint64_t>::max())==maximum,"Dedicated cap overflow");
        require(hardwareCap(128ull*MiB,16ull*1024*MiB,false)==minimum,"Discrete GPU must ignore shared system memory");
        require(hardwareCap(4ull*1024*MiB,16ull*1024*MiB,false)==1024*MiB,"Discrete GPU cap must preserve dedicated quarter");
        const auto umaHardware=hardwareCap(128ull*MiB,16ull*1024*MiB,true);
        require(umaHardware==maximum,"Integrated UMA GPU must use combined dedicated and shared memory");
        require(hardwareCap(128ull*MiB,3968ull*MiB,true)==1024*MiB,"UMA combined memory quarter differs below ceiling");
        require(hardwareCap(0,0,true)==defaultHardware,"Unknown UMA memory must preserve512MiB fallback");
        require(hardwareCap(std::numeric_limits<uint64_t>::max(),std::numeric_limits<uint64_t>::max(),true)==maximum,"UMA combined cap overflow");
        require(initialBudget(umaHardware,true,2ull*1024*MiB)==512*MiB,"Host free memory must still cap integrated UMA budget");
        const auto startup=initialBudget(hardware,true,512ull*MiB);
        require(startup==minimum,"Low startup memory must select256MiB");
        require(refreshBudget(startup,hardware,true,10ull*1024*MiB)==maximum,"Recovered host memory must release startup cap");
        require(initialBudget(hardware,false,0)==hardware,"Failed initial sample must preserve hardware-only fallback");
        require(refreshBudget(startup,hardware,false,10ull*1024*MiB)==startup,"Failed refresh must not authorize growth");
        require(refreshBudget(startup,hardware,true,512ull*MiB)==startup,"Continued pressure must not grow cache");
        require(refreshBudget(startup,hardware,true,4ull*(minimum+32*MiB))==startup,"Small growth must wait for headroom");
        require(refreshBudget(startup,hardware,true,4ull*(minimum+64*MiB))==minimum+64*MiB,"Absolute growth boundary differs");
        require(refreshBudget(1024*MiB,hardware,true,4ull*(1024*MiB+64*MiB))==1024*MiB,"Large cache must require proportional headroom");
        require(refreshBudget(1024*MiB,hardware,true,4ull*(1024*MiB+128*MiB))==1152*MiB,"Proportional growth boundary differs");
        require(refreshBudget(maximum,hardware,true,4ull*1024*MiB)==1024*MiB,"New pressure must shrink at next sample");
        require(refreshBudget(1024*MiB,hardwareCap(2ull*1024*MiB),true,16ull*1024*MiB)==512*MiB,"Hardware cap must win over host headroom");
        require(refreshBudget(maximum,hardware,true,0)==minimum,"Measured zero memory must retain existing floor");
        require(hostCap(std::numeric_limits<uint64_t>::max())==maximum,"Host cap overflow");
        for(const auto available:{0ull,512ull*MiB,1024ull*MiB,4ull*1024*MiB,8ull*1024*MiB,32ull*1024*MiB})
            for(const auto current:{minimum,size_t(512*MiB),size_t(1024*MiB),maximum}) {
                const auto chosen=refreshBudget(current,hardware,true,available);
                require(chosen>=minimum && chosen<=hardware && chosen<=hostCap(available),"Refresh selected outside existing bounds");
            }
        uint64_t deadline=6000;
        require(!sampleDue(5999,deadline) && deadline==6000,"Early logical frame must not consume memory-sample deadline");
        require(sampleDue(6000,deadline) && deadline==11000,"Exact5s sample boundary differs");
        require(!sampleDue(6000,deadline) && !sampleDue(10999,deadline),"Repeated frame/part must not trigger another sample");
        require(sampleDue(11000,deadline) && deadline==16000,"Next5s sample boundary differs");
        require(sampleDue(25000,deadline) && deadline==30000,"Delayed frame must sample once without catch-up loop");
        const auto recovered=refreshBudget(startup,hardware,true,10ull*1024*MiB);
        require(refreshBudget(recovered,hardware,true,10ull*1024*MiB)==recovered &&
                refreshBudget(recovered,hardware,false,0)==recovered,"Unchanged/failed sample must not create a capacity change");
        std::puts("TextureBudgetPolicy passed: caps, recovery, pressure, hysteresis, failed queries, scheduling and exact eviction order.");
        return 0;
    }catch(const std::exception& error) {std::fprintf(stderr,"TextureBudgetPolicy failed: %s\n",error.what());return 1;}
}
