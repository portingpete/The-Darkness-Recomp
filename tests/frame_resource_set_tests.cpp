#include "renderer/engine/frame_resource_set.h"
#include <cstdio>
#include <stdexcept>
#include <unordered_set>

using DarkRecomp::Native::FrameResourceSet;
using DarkRecomp::Native::FrameResourceCharge;
static void require(bool ok,const char* message) {if(!ok)throw std::runtime_error(message);}
static void checkImageCharges() {
    struct Image {
        size_t size;
        mutable size_t reads=0;
        size_t bytes() const {++reads;return size;}
    };
    std::array<Image,80> images{};
    FrameResourceSet<Image> batch;
    std::array<const Image*,16> draw{};
    size_t charged=0;
    FrameResourceCharge empty(batch,draw,0);
    require(empty.measure()==0,"An empty draw has a charge");
    empty.commit(charged);
    require(charged==0 && !batch.size(),"Empty commit changed the batch");
    for(size_t i=0;i<images.size();++i)images[i].size=i+1;
    for(size_t i=0;i<draw.size();++i)draw[i]=&images[i];
    FrameResourceCharge charge(batch,draw,draw.size());
    for(size_t i=0;i<15;++i) {
        batch.insert(draw[i]);
        charged+=draw[i]->size;
    }
    require(charge.measure()==16 && batch.size()==15 && charged==120,"A rejected draw changed the budget");
    require(!batch.contains(draw.back()),"Measuring added a new image");
    // Publishing can make every originally resident resource new, and a
    // concurrent producer can have admitted the last one into the next part.
    batch.clear();
    batch.insert(draw.back());charged=16;
    require(charge.measure()==120,"Remeasurement retained a stale mask across publication");
    charge.commit(charged);
    require(charged==136 && batch.size()==16,"Wrong exact-fit image charge");
    require(charge.measure()==0,"Resident images charged twice");
    charge.commit(charged);
    for(const auto* image:draw)
        require(image->reads==1 && batch.contains(image),"Commit reread a mip cost or skipped an image");

    // A commit at the growth boundary must keep the earlier insertions.
    for(size_t i=16;i<63;++i) {
        batch.insert(&images[i]);
        charged+=images[i].size;
    }
    for(size_t i=0;i<16;++i)draw[i]=&images[63+i];
    const size_t before=batch.capacity();
    require(charge.measure()==1144 && batch.size()==63,"Wrong full-slot measurement");
    charge.commit(charged);
    require(batch.capacity()>before && batch.size()==79 && charged==3160,"Growth lost an image charge");
    for(size_t i=0;i<79;++i)require(batch.contains(&images[i]),"Growth lost a measured image");
}
int main() {
    try {
        checkImageCharges();
        // Real, densely spaced object addresses exercise collisions and growth.
        std::vector<unsigned> resources(65536);
        FrameResourceSet<unsigned> actual;
        std::unordered_set<const unsigned*> expected;
        require(!actual.contains(nullptr) && actual.size()==0,"Empty set contains an identity");
        for(const auto& resource:resources) {
            require(actual.insert(&resource),"Growth lost a new identity");
            require(!actual.insert(&resource),"Duplicate identity was charged twice");
        }
        require(actual.insert(nullptr) && !actual.insert(nullptr),"Null identity occupancy is inconsistent");
        require(actual.size()==resources.size()+1,"Unique resource count differs");
        for(const auto& resource:resources)require(actual.contains(&resource),"Rehash lost an identity");
        const auto capacity=actual.capacity();
        uint32_t random=0x3571ABCD;
        auto next=[&] {random^=random<<13;random^=random>>17;random^=random<<5;return random;};
        for(unsigned frame=0;frame<128;++frame) {
            actual.clear();expected.clear();
            require(actual.size()==0 && !actual.contains(nullptr),"Clear retained an identity");
            for(const auto& resource:resources)require(!actual.contains(&resource),"Previous frame leaked into membership");
            for(unsigned i=0;i<4096;++i) {
                const auto* value=i%17?&resources[next()%resources.size()]:nullptr;
                require(actual.contains(value)==expected.contains(value),"Membership differs from unordered_set");
                require(actual.insert(value)==expected.insert(value).second,"Insertion differs from unordered_set");
            }
            require(actual.size()==expected.size(),"Frame accounting differs from unordered_set");
            for(const auto* value:expected)require(actual.contains(value),"Frame identity disappeared");
            require(actual.capacity()==capacity,"Clear failed to reuse allocated bucket storage");
        }
        std::puts("FrameResourceSetContract passed: 65,537 identities, duplicate charging, growth, null, and 128 reused batches checked against unordered_set.");
        return 0;
    } catch(const std::exception& error) {
        std::fprintf(stderr,"FrameResourceSetContract failed: %s\n",error.what());return 1;
    }
}
