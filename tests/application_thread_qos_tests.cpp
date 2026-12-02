#include "runtime/native/application_thread_qos.h"
#include "ppc_context.h"
#include <array>
#include <cerrno>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <vector>
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
#include <pthread.h>
#include <pthread/qos.h>
#endif

namespace A = DarkRecomp::Native::ApplicationThreadQos;
namespace D = A::Detail;
namespace {
void require(bool ok,const char* why) {if(!ok)throw std::runtime_error(why);}
bool same(A::FpState a,A::FpState b) {return a.control==b.control && a.status==b.status;}
bool same(A::Qos a,A::Qos b) {return a.result==b.result && a.requestedClass==b.requestedClass && a.relative==b.relative;}
using Bytes=std::array<unsigned char,sizeof(PPCContext)>;
static_assert(std::is_trivially_copyable_v<PPCContext>);
PPCContext context() {
    PPCContext c{};std::memset(&c,0xa5,sizeof c);
    c.lr=0x821FBB6C;c.r30.u64=0x8205555C;c.r31.u64=c.r3.u64=0xffff0000ccd35930ULL;return c;
}
Bytes bytes(const PPCContext& c) {Bytes b;std::memcpy(b.data(),&c,sizeof c);return b;}
void bodyChanges(PPCContext& c) {c.r5.u64=0x123456789abcdef0ULL;c.r12.u64=0xfedcba9876543210ULL;c.lr=0x82616164;}
struct Fake {
    A::FpState state{0x800000,0x9f};int error=41,idResult=0,setResult=0;
    uint64_t tid=(uint64_t{1}<<43)+61;
    A::Qos before{0,0,-2},after{0,33,0};
    unsigned ids=0,gets=0,sets=0,restores=0;
    static A::FpState fp(void* p) noexcept {return static_cast<Fake*>(p)->state;}
    static void restore(void* p,A::FpState s) noexcept {auto& f=*static_cast<Fake*>(p);++f.restores;f.state=s;}
    static int getError(void* p) noexcept {return static_cast<Fake*>(p)->error;}
    static void setError(void* p,int value) noexcept {static_cast<Fake*>(p)->error=value;}
    static uint64_t id(void* p,int& result) noexcept {
        auto& f=*static_cast<Fake*>(p);++f.ids;f.error=93;f.state.status^=1;result=f.idResult;return f.tid;
    }
    static A::Qos get(void* p) noexcept {
        auto& f=*static_cast<Fake*>(p);++f.gets;f.error=94;f.state.status^=2;return f.gets%2?f.before:f.after;
    }
    static int set(void* p) noexcept {auto& f=*static_cast<Fake*>(p);++f.sets;f.error=95;f.state.status^=4;return f.setResult;}
    D::Backend backend() {return {this,fp,restore,getError,setError,id,get,set};}
};
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
A::FpState nativeFp() {A::FpState s;asm volatile("mrs %0, fpcr\n\tmrs %1, fpsr":"=r"(s.control),"=r"(s.status)::"memory");return s;}
void nativeRestore(A::FpState s) {asm volatile("msr fpcr, %0\n\tmsr fpsr, %1\n\tisb"::"r"(s.control),"r"(s.status):"memory");}
struct NativeRestore {A::FpState state=nativeFp();int error=errno;~NativeRestore(){errno=error;nativeRestore(state);}};
#else
A::FpState nativeFp(){return {};}
void nativeRestore(A::FpState){}
#endif
struct BodyExit {unsigned value=61;};
struct Body {
    Fake* fake=nullptr;Bytes before{},after{};A::FpState entryFp{},exitFp{};
    int entryError=0,exitError=77;bool throws=false,entryOk=true;unsigned calls=0;uint8_t* base=nullptr;
};
thread_local Body* activeBody=nullptr;
void original(PPCContext& c,uint8_t* base) {
    auto& b=*activeBody;
    const auto fp=b.fake?b.fake->state:nativeFp();const int error=b.fake?b.fake->error:errno;
    ++b.calls;b.entryOk&=base==b.base && bytes(c)==b.before && same(fp,b.entryFp) && error==b.entryError;
    bodyChanges(c);
    if(b.fake){b.fake->state=b.exitFp;b.fake->error=b.exitError;}
    else {errno=b.exitError;nativeRestore(b.exitFp);}
    if(b.throws)throw BodyExit{};
}
template<class Invoke>
void bodyContract(PPCContext& c,Fake* f,bool throws,Invoke&& invoke) {
    Body b;b.fake=f;b.before=bytes(c);PPCContext expected;std::memcpy(&expected,&c,sizeof c);bodyChanges(expected);b.after=bytes(expected);
    b.base=reinterpret_cast<uint8_t*>(uintptr_t(1)); // Policy must never read guest memory.
    struct Active {Body* previous=activeBody;explicit Active(Body& b){activeBody=&b;}~Active(){activeBody=previous;}} activation(b);
    b.entryFp=f?f->state:nativeFp();b.entryError=f?f->error:errno;
    b.exitFp={b.entryFp.control^(uint64_t{1}<<22),b.entryFp.status^0x10};b.throws=throws;
    bool caught=false;
    try {invoke(c,b.base,original);}catch(const BodyExit& e){caught=e.value==61;}
    const auto after=f?f->state:nativeFp();const auto error=f?f->error:errno;
    require(caught==throws && b.calls==1 && b.entryOk,"Original was skipped/repeated/changed before entry or its exception was swallowed");
    require(bytes(c)==b.after && same(after,b.exitFp) && error==b.exitError,
        "Policy guard enclosed original and erased its legitimate context/FP/errno changes");
}
template<class Backend>
void fakeCall(bool request,PPCContext& c,Fake& f,D::Recorder& r,D::LocalState& local,Backend backend,bool throws=false) {
    bodyContract(c,&f,throws,[&](PPCContext& call,uint8_t* base,A::Original body){
        D::invoke(request,call,base,body,[&](const PPCContext& eligible){r.apply(eligible,local,backend);});
    });
}

void gateAndOnce() {
    for(unsigned kind=0;kind<9;++kind) {
        Fake f;D::Recorder r;D::LocalState local;auto c=context();
        if(kind==1)c.lr=0x821FBB58;
        if(kind==2)c.lr=0x821FBB80;
        if(kind==3)c.lr=0x1821FBB6CULL;
        if(kind==4)c.r30.u64=0x820656BC;
        if(kind==5)c.r30.u64=0x18205555CULL;
        if(kind==6)c.r31.u64=c.r3.u64=0;
        if(kind==7)c.r31.u64^=1;
        if(kind==8)c.r3.u64^=1;
        fakeCall(kind!=0,c,f,r,local,f.backend(),bool(kind&1));
        require(!local.attempted && !f.ids && !f.gets && !f.sets && !r.takePublication(),
            "OFF/nonmatching caller touched policy APIs, published or consumed its future attempt");
        c=context();fakeCall(true,c,f,r,local,f.backend());
        require(local.attempted && f.ids==1 && f.gets==2 && f.sets==1 && r.takePublication(),
            "A prior OFF/nonmatch prevented the first real eligible attempt");
        c=context();fakeCall(true,c,f,r,local,f.backend(),true);
        require(f.ids==1 && f.gets==2 && f.sets==1 && !r.takePublication(),"Eligible policy retried after its once-only attempt");
    }
}

void errorsRawPublicationAndPreservation() {
    for(unsigned kind=0;kind<6;++kind)for(unsigned round=0;round<4;++round)for(uint64_t sticky:{uint64_t(0),uint64_t(0x9f)}) {
        Fake f;f.state={uint64_t(round)<<22,sticky};
        if(kind==1)f.idResult=5;
        if(kind==2)f.tid=0;
        if(kind==3)f.before={7,0,-3};
        if(kind==4){f.setResult=1;f.after={0,0,-2};}
        if(kind==5)f.after={9,0,-4};
        const auto fp=f.state;auto c=context();const auto input=bytes(c);D::Recorder r;D::LocalState local;
        fakeCall(true,c,f,r,local,f.backend(),bool(kind&1));
        const auto* result=r.takePublication();
        const bool declined=kind==1 || kind==2 || kind==3;
        require(result && result->sequence==1 && result->lr==0x821FBB6C && result->tableR30==0x8205555C &&
            result->objectR31==0xffff0000ccd35930ULL && result->argumentR3==result->objectR31 &&
            result->tid==f.tid && result->threadIdResult==f.idResult && same(result->before,f.before) && same(result->after,f.after),
            "Immutable policy result lost full-width caller/identity/raw before or distinct after getter");
        require(f.gets==2 && f.ids==1 && f.sets==unsigned(!declined) && result->setAttempted==!declined &&
            result->declined==(kind==1 || kind==2?A::Decline::threadIdentity:kind==3?A::Decline::beforeGetter:A::Decline::none) &&
            result->setResult==(declined?-1:f.setResult),"Getter/setter decline/failure was hidden or skipped original");
        require(same(result->hostBefore,fp) && !same(result->hostAfterPolicy,fp) &&
            same(result->hostAfterRestore,fp) && result->hostRestored && f.restores==1,
            "Policy-only FP preservation did not retain raw changed/restored states");
        std::array<unsigned char,sizeof(A::Result)> saved;std::memcpy(saved.data(),result,saved.size());
        c=context();fakeCall(true,c,f,r,local,f.backend());
        require(!r.takePublication() && !std::memcmp(saved.data(),result,saved.size()) && f.gets==2 && f.sets==unsigned(!declined),
            "Later callback mutated publication or retried a declined/failed/successful policy");
        (void)input;
    }
    Fake f;D::Recorder r;D::LocalState local;auto broken=f.backend();broken.getQos=nullptr;
    auto c=context();fakeCall(true,c,f,r,local,broken,true);
    require(local.attempted && !f.ids && !f.gets && !f.sets && !r.takePublication(),"Unavailable backend did not decline safely");
    c=context();fakeCall(true,c,f,r,local,f.backend());
    require(!f.ids && !r.takePublication(),"Unavailable backend was retried on a later callback");
}

void capNeverSkipsBody() {
    Fake f;D::Recorder r;
    for(unsigned i=0;i<A::capacity+3;++i){D::LocalState local;auto c=context();fakeCall(true,c,f,r,local,f.backend(),bool(i&1));require(local.attempted,"Capped call lost once state");}
    std::array<bool,A::capacity+1> seen{};unsigned count=0;
    while(const auto* p=r.takePublication()){require(p->sequence>0 && p->sequence<=A::capacity && !seen[p->sequence],"Invalid bounded publication identity");seen[p->sequence]=true;++count;}
    require(count==A::capacity && f.ids==A::capacity && f.gets==2*A::capacity && f.sets==A::capacity,
        "Process cap oversubscribed APIs/publications or bypassed the original body");
}

void priorityContracts() {
    int current=0,target=0;
    require(D::canonicalNonSelf(nullptr,&target) && D::canonicalNonSelf(&current,&target) &&
        !D::canonicalNonSelf(&target,&target) && !D::canonicalNonSelf(&current,nullptr) &&
        !D::canonicalNonSelf(nullptr,nullptr),"Lazy caller/self/null-target canonical identity changed");
    const auto accepts=[](bool enabled,bool role,bool remote,uint32_t entry,uint32_t arg,uint32_t object,int old,int next){
        return D::bypassNormalPriority(enabled,role,remote,entry,arg,object,old,next);
    };
    require(accepts(true,true,true,0x821FBB00,32,64,0,0),"Redundant remote normal priority was not recognized");
    require(!accepts(false,true,true,0x821FBB00,32,64,0,0) &&
        !accepts(true,false,true,0x821FBB00,32,64,0,0) &&
        !accepts(true,true,false,0x821FBB00,32,64,0,0) &&
        !accepts(true,true,true,0x821FBB04,32,64,0,0) &&
        !accepts(true,true,true,0x821FBB00,0,64,0,0) &&
        !accepts(true,true,true,0x821FBB00,32,0,0,0),"OFF/role/self/identity priority gate broadened");
    for(int old:{-3,-1,1,3})require(!accepts(true,true,true,0x821FBB00,32,64,old,0),"A real reset to normal priority was bypassed");
    for(int next:{-3,-1,1,3})require(!accepts(true,true,true,0x821FBB00,32,64,0,next),"A real priority change was bypassed");
    require(!A::preserveNormalPriority(true,true,0x821FBB00,32,64,0x828A7E98,0,0) &&
        !A::takePriorityPublication(),"Unconfigured ordinary path observed/bypassed priority");
    D::PriorityRecorder recorder;std::vector<std::jthread> writers;
    for(unsigned i=0;i<A::capacity+8;++i)writers.emplace_back([&,i]{
        A::PriorityEvent event;event.argument=i+1;event.requesterTid=(uint64_t{1}<<43)+i;
        recorder.record(event);
    });
    writers.clear();std::array<bool,A::capacity+1> seen{};unsigned count=0;
    const A::PriorityEvent* first=nullptr;A::PriorityEvent saved;
    while(const auto* event=recorder.takePublication()){
        require(event->sequence>0 && event->sequence<=A::capacity && !seen[event->sequence] &&
            event->requesterTid==(uint64_t{1}<<43)+event->argument-1,"Priority publication identity/uniqueness changed");
        seen[event->sequence]=true;++count;if(!first){first=event;saved=*event;}
    }
    recorder.record({});require(count==A::capacity && recorder.dropped()==9 && !recorder.takePublication() &&
        first && first->argument==saved.argument && first->requesterTid==saved.requesterTid,
        "Priority recorder cap/drop or immutable lifetime changed");
}

void publicNativePath() {
    // This is the exact public function called by the production one-line
    // strong wrapper, with a fake original; no duplicate __imp symbol is linked.
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    NativeRestore preserve;
    auto c=context();bodyContract(c,nullptr,true,[](auto& call,auto* base,A::Original body){A::invoke(call,base,body);});
    require(!A::takePublication(),"Public ordinary OFF path published a policy");
    require(A::configure(true),"Native policy configuration failed");
    {
        NativeRestore restore;
        const auto entry=nativeFp();errno=109;
        A::FpState bodyState{entry.control^(uint64_t{1}<<22),entry.status^0x10};
        {
            A::PriorityLock lock;
            require(same(entry,nativeFp()) && errno==109,"Priority lock acquisition changed FP/errno");
            const bool nonSelf=lock.knownNonSelf(reinterpret_cast<void*>(uintptr_t(1)),[](const void* target) noexcept {
                errno=61;auto changed=nativeFp();changed.status^=0x1;nativeRestore(changed);
                return target==reinterpret_cast<void*>(uintptr_t(1));
            });
            require(nonSelf && same(entry,nativeFp()) && errno==109,"Guarded identity/TLS probe changed FP/errno");
            errno=110;nativeRestore(bodyState);
        }
        require(same(bodyState,nativeFp()) && errno==110,"Priority unlock erased original host-call changes");
        const A::PriorityEvent* first=nullptr;
        for(unsigned i=0;i<8;++i){
            const auto current=nativeFp();
            nativeRestore({(current.control&~(uint64_t(3)<<22))|(uint64_t(i/2)<<22),i%2?0x9fu:0u});
            const auto before=nativeFp();errno=181+int(i);
            const bool bypass=A::preserveNormalPriority(true,true,0x821FBB00,0xccd35930,0x71000600,0x828A7E98,0,0);
            require(bypass && same(before,nativeFp()) && errno==181+int(i),"Native priority observation changed FP/errno or missed normal priority");
            const auto* event=A::takePriorityPublication();if(!first)first=event;
            require(event && event->bypassed && event->knownNonSelf && event->requesterTid && !event->threadIdResult &&
                event->argument==0xccd35930 && !event->previous && !event->priority,"Native priority publication lost target/own identity");
        }
        require(!A::priorityPublicationsDropped() && !A::takePriorityPublication(),"Native priority publication was duplicated/dropped");
        FILE* file=std::tmpfile();require(file,"Cannot create priority writer fixture");const auto before=nativeFp();errno=83;
        require(first && A::writePriorityPublication(file,*first) && same(before,nativeFp()) && errno==83,"Priority writer changed FP/errno");
        std::fclose(file);
    }
    c=context();c.lr=0x821FBB58;
    bodyContract(c,nullptr,false,[](auto& call,auto* base,A::Original body){A::invoke(call,base,body);});
    require(!A::takePublication(),"Public nonmatch touched policy/TLS publication");
    qos_class_t parentBefore=QOS_CLASS_UNSPECIFIED,parentAfter=QOS_CLASS_UNSPECIFIED;int beforeRelative=0,afterRelative=0;
    const int parentBeforeResult=pthread_get_qos_class_np(pthread_self(),&parentBefore,&beforeRelative);
    std::array<std::exception_ptr,8> errors{};std::vector<std::jthread> workers;
    for(unsigned i=0;i<errors.size();++i)workers.emplace_back([&,i]{try{
        NativeRestore restore;
        auto call=context();const auto current=nativeFp();
        nativeRestore({(current.control&~(uint64_t(3)<<22))|(uint64_t(i/2)<<22),i%2?0x9fu:0u});errno=161+int(i);
        bodyContract(call,nullptr,false,[](auto& ctx,auto* base,A::Original body){A::invoke(ctx,base,body);});
        call=context();bodyContract(call,nullptr,true,[](auto& ctx,auto* base,A::Original body){A::invoke(ctx,base,body);});
    }catch(...){errors[i]=std::current_exception();}});
    workers.clear();for(const auto& e:errors)if(e)std::rethrow_exception(e);
    const int parentAfterResult=pthread_get_qos_class_np(pthread_self(),&parentAfter,&afterRelative);
    if(!parentBeforeResult && !parentAfterResult)require(parentBefore==parentAfter && beforeRelative==afterRelative,"Child self-policy changed parent requested QoS");
    unsigned publications=0;const A::Result* first=nullptr;
    while(const auto* result=A::takePublication()){
        if(!first)first=result;++publications;
        require(result->hostRestored && same(result->hostBefore,result->hostAfterRestore),"Native policy guard failed to restore host FP state");
        if(!result->threadIdResult && result->tid && !result->before.result)
            require(result->setAttempted && result->declined==A::Decline::none,"Native known-owning-thread path hid its attempt");
        // OS permission/opt-out failure is an optimization miss, never a test
        // demand for successful scheduling or a reason to skip original.
    }
    require(publications==8 && first && !A::takePublication(),"Native per-thread once/publication lifecycle changed");
    FILE* file=std::tmpfile();require(file,"Cannot create policy writer fixture");
    const auto fp=nativeFp();errno=89;
    require(A::writePublication(file,*first) && same(fp,nativeFp()) && errno==89,"Main writer changed FP/errno or failed");
    std::rewind(file);constexpr char prefix[]="[ApplicationThreadQoS] {";std::array<char,sizeof(prefix)> got{};
    require(std::fread(got.data(),1,sizeof(prefix)-1,file)==sizeof(prefix)-1 && !std::memcmp(got.data(),prefix,sizeof(prefix)-1),"Policy writer marker/schema prefix missing");
    std::fclose(file);require(!A::writePublication(nullptr,*first),"Null writer stream accepted");
#else
    Fake f;auto c=context();bodyContract(c,&f,false,[](auto& call,auto* base,A::Original body){A::invoke(call,base,body);});
    require(A::configure(false),"Portable OFF policy configuration failed");
#endif
}
} // namespace
int main(){try{
    gateAndOnce();errorsRawPublicationAndPreservation();capNeverSkipsBody();priorityContracts();publicNativePath();
    std::puts("Application thread QoS contracts passed");return 0;
}catch(const std::exception& e){std::fprintf(stderr,"Application thread QoS failure: %s\n",e.what());return 1;}
catch(...){std::fputs("Unexpected original-body exception escaped fixture\n",stderr);return 1;}}
