#pragma once
#include <cerrno>
#include <cfenv>
#include <cstdint>

namespace DarkRecomp::Native::RenderFrameWitness::Detail {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
extern bool systemFenvPolicy; // Configured once before guest workers.
#endif
struct SystemFenvProvider {
    static int get(std::fenv_t* environment) noexcept { return std::fegetenv(environment); }
    static int set(const std::fenv_t* environment) noexcept { return std::fesetenv(environment); }
};
// Internal observer boundary, shared with its direct state-preservation tests.
template<class Provider=SystemFenvProvider> struct BasicApiState {
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    uint64_t control=0,status=0;
    int* errorSlot=nullptr;
    std::fenv_t environment;
    bool system=false,captured=false;
    explicit BasicApiState(bool useSystem=systemFenvPolicy) noexcept : system(useSystem) {
        asm volatile("mrs %0, fpcr\n\tmrs %1, fpsr":"=r"(control),"=r"(status)::"memory");
        errorSlot=&errno;error=*errorSlot;
        if(system)captured=Provider::get(&environment)==0;
    }
    ~BasicApiState(){
        *errorSlot=error;
        const bool installed=system&&captured&&Provider::set(&environment)==0;
        uint64_t currentControl,currentStatus;
        asm volatile("mrs %0, fpcr\n\tmrs %1, fpsr":"=r"(currentControl),"=r"(currentStatus)::"memory");
        if(system){
            if(!installed||currentControl!=control||currentStatus!=status)
                asm volatile("msr fpcr, %0\n\tmsr fpsr, %1\n\tisb"::"r"(control),"r"(status):"memory");
        }else{
            if(currentControl!=control||currentStatus!=status)
                asm volatile("msr fpcr, %0\n\tmsr fpsr, %1"::"r"(control),"r"(status):"memory");
            // Raw mode retains its existing synchronization on both paths.
            asm volatile("isb":::"memory");
        }
        // No external errno accessor may follow the FP restoration.
        *errorSlot=error;
    }
#else
    std::fenv_t fp{};
    explicit BasicApiState(bool=false) noexcept {std::fegetenv(&fp);error=errno;}
    ~BasicApiState(){errno=error;std::fesetenv(&fp);}
#endif
    int error=0;
    BasicApiState(const BasicApiState&)=delete;
    BasicApiState& operator=(const BasicApiState&)=delete;
    BasicApiState(BasicApiState&&)=delete;
    BasicApiState& operator=(BasicApiState&&)=delete;
};
using ApiState=BasicApiState<>;
} // namespace DarkRecomp::Native::RenderFrameWitness::Detail
