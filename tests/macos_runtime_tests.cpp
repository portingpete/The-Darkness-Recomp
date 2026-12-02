#include "runtime/native/runtime.h"
#include "runtime/native/audio_driver.h"
#include "ppc_recomp_shared.h"
#include "runtime/native/dispatcher_image_span.h"
#include "renderer/engine/guest_read_macos.h"
#include <windows.h>
#include <winternl.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
using namespace DarkRecomp::Native;
static void check(bool value,const char* message){if(!value)throw std::runtime_error(message);}
#define DARK_AUDIO_SHUTDOWN_CONTRACT_ONLY
#include "audio_buffer_tests.h"
#undef DARK_AUDIO_SHUTDOWN_CONTRACT_ONLY
namespace {
void require(bool test, const char *what) {
    if (!test)
        throw std::runtime_error(what);
}
void smallCopyPolicyContract() {
    const char *value = std::getenv("DARK_MAC_FIXED_SMALL_GUEST_COPIES");
    const bool present = value != nullptr;
    const std::string saved = value ? value : "";
    const bool expected = value && !std::strcmp(value, "1");
    require(DarkMacFixedSmallGuestCopiesEnabled() == expected, "small-copy exact opt-in policy");
    setenv("DARK_MAC_FIXED_SMALL_GUEST_COPIES", expected ? "0" : "1", 1);
    require(DarkMacFixedSmallGuestCopiesEnabled() == expected, "small-copy policy is process fixed");
    if (present) setenv("DARK_MAC_FIXED_SMALL_GUEST_COPIES", saved.c_str(), 1);
    else unsetenv("DARK_MAC_FIXED_SMALL_GUEST_COPIES");
}
void fullReadWrapperPolicyContract() {
    const char *value = std::getenv("DARK_MAC_CACHED_FULL_READ_WRAPPER");
    const bool present = value != nullptr;
    const std::string saved = value ? value : "";
    const bool expected = value && !std::strcmp(value, "1");
    require(DarkMacCachedFullReadWrapperEnabled() == expected, "full-read wrapper exact opt-in policy");
    setenv("DARK_MAC_CACHED_FULL_READ_WRAPPER", expected ? "0" : "1", 1);
    require(DarkMacCachedFullReadWrapperEnabled() == expected, "full-read wrapper policy is process fixed");
    if (present) setenv("DARK_MAC_CACHED_FULL_READ_WRAPPER", saved.c_str(), 1);
    else unsetenv("DARK_MAC_CACHED_FULL_READ_WRAPPER");
}
void memoryContract() {
    Memory memory;
    const auto a = memory.allocate(0x6000, 0x1000, 0xa0000000u, 0xa1000000u);
    require(a != 0, "physical allocation");
    const auto c = 0xc0000000u + (a - 0xa0000000u);
    memory.write32(a + 0x1000, 0x1234abcd);
    require(memory.read32(c + 0x1000) == 0x1234abcd, "A/C shared physical backing");
    const auto e = 0xe0000000u + (a - 0xa0000000u);
    require(memory.read32(e) == 0x1234abcd, "E alias +4 KiB bias");
    memory.write32(e + 4, 0x87654321);
    require(memory.read32(a + 0x1004) == 0x87654321, "E alias writes canonical A backing");
    std::array<uint8_t, 8> aBytes{}, cBytes{}, eBytes{};
    require(readGuestMac(memory.base(), a + 0x1000, aBytes.data(), aBytes.size()) &&
                readGuestMac(memory.base(), c + 0x1000, cBytes.data(), cBytes.size()) &&
                readGuestMac(memory.base(), e, eBytes.data(), eBytes.size()) &&
                aBytes == cBytes && aBytes == eBytes,
            "locked snapshots preserve A/C/E physical alias bytes");
    DWORD old = 0;
    require(VirtualProtect(memory.base() + a + 0x2000, 0x1000, PAGE_NOACCESS, &old),
            "4 KiB logical protection");
    MEMORY_BASIC_INFORMATION info{};
    require(VirtualQuery(memory.base() + a + 0x2000, &info, sizeof(info)) != 0 &&
                info.Protect == PAGE_NOACCESS,
            "guard query");
    require(VirtualQuery(memory.base() + a + 0x1000, &info, sizeof(info)) != 0 &&
                info.Protect == PAGE_READWRITE,
            "neighbor protection retained on 16 KiB host page");
    require(!readGuestMac(memory.base(), a + 0x2000, aBytes.data(), aBytes.size()) &&
                !readGuestMac(memory.base(), e + 0x1000, eBytes.data(), eBytes.size()),
            "snapshots reject logical 4 KiB guard through direct and E aliases");
    memory.write32(a + 0x1000, 0xabcd1234);
    require(memory.read32(e) == 0xabcd1234, "neighbor remains usable");
    require(VirtualProtect(memory.base() + a + 0x2001, 3, PAGE_READWRITE, &old), "unaligned subpage protect");
    require(VirtualQuery(memory.base() + a + 0x2000, &info, sizeof(info)) != 0 &&
                info.Protect == PAGE_READWRITE,
            "unaligned protect rounds to guest 4 KiB page");
    require(memory.release(a), "physical release");
    require(VirtualQuery(memory.base() + a, &info, sizeof(info)) != 0 && info.Protect == PAGE_NOACCESS,
            "physical guard after release");
    const auto again = memory.allocate(0x6000, 0x1000, 0xc0000000u, 0xc1000000u);
    require(again == 0xc0000000u, "released physical store reused through another alias");
    require(memory.read32(again + 0x1000) == 0, "physical allocation zero initialization");
    require(memory.release(again), "second physical release");
    const auto last = memory.allocate(0x1000, 0x1000, 0xbffff000u, 0xc0000000ull);
    require(last == 0xbffff000u, "last physical page allocation");
    memory.write32(last + 0xffc, 0x10203040);
    const auto first = memory.allocate(0x2000, 0x1000, 0xa0000000u, 0xa0002000ull);
    require(first == 0xa0000000u, "first physical pages allocation");
    memory.write32(first + 0x1000, 0xaabbccdd);
    require(readGuestMac(memory.base(), 0xdffffffcu, eBytes.data(), 8) &&
                eBytes == std::array<uint8_t, 8>{0x10, 0x20, 0x30, 0x40, 0xaa, 0xbb, 0xcc, 0xdd},
            "snapshot crossing C/E boundary translates both physical spans");
    require(readGuestMac(memory.base(), 0xffffeffcu, eBytes.data(), 4) &&
                eBytes[0] == 0x10 && eBytes[3] == 0x40,
            "last E alias page translates with 4 KiB bias");
    require(!readGuestMac(memory.base(), 0xffffeffcu, eBytes.data(), 8),
            "E alias snapshot stops at FFFFF000 instead of entering canonical C alias");
    {
        DarkMacGuestMemoryReadLease lease(true, true);
        const std::array<uint8_t, 4> tail{0x10, 0x20, 0x30, 0x40}, head{0xaa, 0xbb, 0xcc, 0xdd};
        for (size_t width : {2u, 4u, 8u}) {
            const auto prefix = width / 2;
            std::array<uint8_t, 16> output;
            output.fill(0xa7);
            require(readGuestMac(memory.base(), 0xe0000000ull - prefix, output.data() + 1, width),
                    "small segmented C/E boundary success");
            require(!std::memcmp(output.data() + 1, tail.data() + 4 - prefix, prefix) &&
                        !std::memcmp(output.data() + 1 + prefix, head.data(), prefix) &&
                        output[0] == 0xa7 && output[1 + width] == 0xa7,
                    "small C/E copies translate each segment without overstore");
            output.fill(0xa7);
            require(!readGuestMac(memory.base(), 0xfffff000ull - prefix, output.data() + 1, width),
                    "small E-end boundary must retain inaccessible identity tail");
            for (size_t i = 0; i < output.size(); ++i)
                require(output[i] == (i >= 1 && i < 1 + prefix ? tail[4 - prefix + i - 1] : 0xa7),
                        "E-end failure preserves only its original readable prefix");
        }
    }
    require(memory.release(last), "last physical page release");
    require(memory.release(first), "first physical pages release");
}
void smallCopyContract() {
    constexpr size_t bytes = 0x8000;
    auto *storage = static_cast<uint8_t *>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    require(storage, "small-copy tracked allocation");
    struct Release { void *storage; ~Release() { VirtualFree(storage, 0, MEM_RELEASE); } } release{storage};
    std::array<uint8_t, bytes> expected;
    for (size_t i = 0; i < bytes; ++i) expected[i] = uint8_t(i * 37 + (i >> 8));
    std::memcpy(storage, expected.data(), expected.size());
    DWORD old = 0;
    require(VirtualProtect(storage + 0x1000, 0x1000, PAGE_READONLY, &old), "small-copy readonly split");
    const std::array<size_t, 13> lengths{0, 1, 2, 3, 4, 5, 7, 8, 9, 16, 31, 63, 64};
    const std::array<size_t, 12> offsets{1, 2, 3, 5, 7, 15, 31, 0xff9, 0xffd, 0xfff, 0x1001, 0x1f80};
    // Exercise both native copy paths with unaligned source/destination,
    // mixed read permissions, cache hits, and sizes around every dispatch arm.
    for (unsigned mode = 0; mode < 3; ++mode) {
        DarkMacGuestMemoryReadLease lease(mode != 0, mode == 2);
        for (const auto address : offsets) for (const auto length : lengths) for (size_t outputOffset : {1u, 3u, 7u}) {
            std::array<uint8_t, 128> output;
            output.fill(0xa7);
            require(readGuestMac(storage, address, output.data() + outputOffset, length), "unaligned small-copy read");
            for (size_t i = 0; i < output.size(); ++i)
                require(output[i] == (i >= outputOffset && i < outputOffset + length
                            ? expected[address + i - outputOffset] : 0xa7),
                        "small-copy bytes or destination sentinels changed");
        }
        std::array<uint8_t, 8> observed;
        require(readGuestMac(storage, 0x40, observed.data(), observed.size()), "cached small-copy mutation control");
        storage[0x43] ^= 0x7f;
        require(readGuestMac(storage, 0x40, observed.data(), observed.size()) && observed[3] == uint8_t(expected[0x43] ^ 0x7f),
                "small-copy dispatch rereads current guest bytes");
        storage[0x43] ^= 0x7f;
    }
    for (DWORD protection : {DWORD(PAGE_NOACCESS), DWORD(PAGE_READWRITE | PAGE_GUARD)}) {
        require(VirtualProtect(storage + 0x2000, 0x1000, protection, &old), "small-copy segmented guard");
        for (unsigned mode = 0; mode < 3; ++mode) {
            DarkMacGuestMemoryReadLease lease(mode != 0, mode == 2);
            for (size_t length : {1u, 2u, 3u, 4u, 5u, 7u, 8u, 9u}) for (size_t prefix : {0u, 1u, 2u, 3u, 4u, 7u}) {
                if (prefix >= length) continue;
                std::array<uint8_t, 24> output;
                output.fill(0xa7);
                const auto address = 0x2000 - prefix;
                require(!readGuestMac(storage, address, output.data() + 1, length), "segmented small copy must fail at guard");
                for (size_t i = 0; i < output.size(); ++i)
                    require(output[i] == (i >= 1 && i < 1 + prefix ? expected[address + i - 1] : 0xa7),
                            "segmented failure must preserve exact copied prefix and untouched suffix");
            }
        }
    }
    require(VirtualProtect(storage + 0x2000, 0x1000, PAGE_READWRITE, &old), "small-copy guard restore");
    // Unlike one logical guard sharing a readable host page, this whole
    // following host page is inaccessible: excess loads/stores would fault.
    require(VirtualProtect(storage + 0x4000, 0x4000, PAGE_NOACCESS, &old), "small-copy hard boundary");
    for (unsigned mode = 0; mode < 3; ++mode) {
        DarkMacGuestMemoryReadLease lease(mode != 0, mode == 2);
        for (size_t width : {1u, 2u, 4u, 8u}) for (size_t gap : {0u, 1u, 3u}) {
            std::memcpy(storage + 0x4000 - 32, expected.data() + 0x4000 - 32, 32);
            const auto address = 0x4000 - width - gap;
            std::array<uint8_t, 24> output;
            output.fill(0xa7);
            require(readGuestMac(storage, address, output.data() + 3, width) &&
                        !std::memcmp(output.data() + 3, expected.data() + address, width) &&
                        output[2] == 0xa7 && output[3 + width] == 0xa7,
                    "valid small source next to inaccessible host page");
            std::memset(storage + 0x4000 - 32, 0xa7, 32);
            require(readGuestMac(storage, 1, storage + address, width), "valid small destination at hard boundary");
            for (size_t i = 0; i < 32; ++i)
                require(storage[0x4000 - 32 + i] == (i >= 32 - width - gap && i < 32 - gap
                            ? expected[1 + i - (32 - width - gap)] : 0xa7),
                        "small destination must not overwrite bytes beyond its exact width");
        }
    }
    require(VirtualProtect(storage + 0x4000, 0x4000, PAGE_READWRITE, &old), "small-copy hard boundary restore");
    std::array<uint8_t, 32> host;
    for (size_t i = 0; i < host.size(); ++i) host[i] = uint8_t(i * 11 + 3);
    for (unsigned mode = 0; mode < 3; ++mode) {
        DarkMacGuestMemoryReadLease lease(mode != 0, mode == 2);
        for (size_t length : {1u, 2u, 4u, 8u, 9u}) {
            std::array<uint8_t, 24> output;
            output.fill(0xa7);
            require(readGuestMac(host.data(), 1, output.data() + 3, length) &&
                        !std::memcmp(output.data() + 3, host.data() + 1, length) &&
                        output[2] == 0xa7 && output[3 + length] == 0xa7,
                    "untracked unaligned small reads retain Mach fallback");
            require(!readGuestMac(reinterpret_cast<uint8_t *>(1), 0, output.data() + 1, length),
                    "untracked invalid small reads remain fault safe");
        }
    }
}
void snapshotContract() {
    constexpr size_t bytes = 0x10000;
    auto *storage = static_cast<uint8_t *>(
        VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    require(storage, "snapshot region reserve");
    std::array<uint8_t, bytes> expected{}, actual{};
    for (size_t i = 0; i < bytes; ++i)
        expected[i] = uint8_t(i * 17 + (i >> 12));
    std::memcpy(storage, expected.data(), bytes);
    DWORD old = 0;
    for (size_t i = 0; i < bytes; i += 0x1000)
        require(VirtualProtect(storage + i, 0x1000, i & 0x1000 ? PAGE_READONLY : PAGE_READWRITE, &old),
                "snapshot split permission region");
    require(readGuestMac(storage, 4093, actual.data(), 8192) &&
                std::memcmp(actual.data(), expected.data() + 4093, 8192) == 0,
            "snapshot crosses adjacent logical regions");
    require(VirtualProtect(storage + 0x2000, 0x1000, PAGE_READWRITE | PAGE_GUARD, &old),
            "snapshot logical guard set");
    require(!readGuestMac(storage, 0x1ffc, actual.data(), 8),
            "snapshot crossing guard rejects readable host page");
    require(VirtualProtect(storage, bytes, PAGE_READWRITE, &old), "snapshot protections restored");
    require(equalGuestMac(storage, 0, expected.data(), bytes), "snapshot equality across split regions");
    require(!readGuestMac(storage, 0xffffffffull, actual.data(), 2), "snapshot guest range overflow");
    require(!readGuestMac(reinterpret_cast<uint8_t *>(1), 0, actual.data(), 4),
            "untracked inaccessible host storage uses fault-safe fallback");
    std::array<uint8_t, 8> hostBytes{8, 7, 6, 5, 4, 3, 2, 1};
    require(readGuestMac(hostBytes.data(), 0, actual.data(), hostBytes.size()) &&
                std::memcmp(actual.data(), hostBytes.data(), hostBytes.size()) == 0,
            "ordinary host storage retains Mach fallback");

    // Entire host pages become inaccessible here, so a validation/copy race
    // would fault. The reader must finish under the shared protection lock.
    std::atomic<bool> running{true}, corrupt{false};
    std::atomic<unsigned> reads{0};
    std::thread reader([&] {
        std::array<uint8_t, bytes> snapshot{};
        while (running.load(std::memory_order_acquire)) {
            if (readGuestMac(storage, 0, snapshot.data(), snapshot.size()) && snapshot != expected)
                corrupt.store(true, std::memory_order_relaxed);
            reads.fetch_add(1, std::memory_order_relaxed);
        }
    });
    while (reads.load(std::memory_order_relaxed) < 10)
        std::this_thread::yield();
    bool protectedSuccessfully = true;
    for (unsigned i = 0; i < 2000; ++i) {
        protectedSuccessfully &= bool(VirtualProtect(storage, bytes, PAGE_NOACCESS, &old));
        protectedSuccessfully &= bool(VirtualProtect(storage, bytes, PAGE_READWRITE, &old));
    }
    running.store(false, std::memory_order_release);
    reader.join();
    require(protectedSuccessfully && !corrupt && reads >= 10,
            "concurrent snapshots and host-page protection changes remain safe");
    require(VirtualFree(storage + 0x4000, 0x1000, MEM_DECOMMIT), "snapshot decommit");
    require(!readGuestMac(storage, 0x4000, actual.data(), 4), "snapshot rejects decommitted guest page");
    require(VirtualFree(storage, 0, MEM_RELEASE), "snapshot release");
    require(!readGuestMac(storage, 0, actual.data(), 4), "snapshot rejects released mapping");
}
void readLeaseContract(bool cacheSpans) {
    constexpr size_t bytes = 0x10000;
    auto *storage = static_cast<uint8_t *>(
        VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    require(storage, "lease storage reserve");
    std::array<uint8_t, bytes> expected{};
    for (size_t i = 0; i != bytes; ++i) expected[i] = uint8_t(i * 29 + (i >> 12));
    std::memcpy(storage, expected.data(), bytes);
    Memory memory;
    const auto a = memory.allocate(0x5000, 0x1000, 0xa0000000u, 0xa1000000u);
    require(a != 0, "lease physical allocation");
    const auto c = 0xc0000000u + (a - 0xa0000000u);
    const auto e = 0xe0000000u + (a - 0xa0000000u);
    memory.write32(a + 0x1000, 0x12345678);
    DWORD old = 0;
    require(VirtualProtect(storage + 0x1000, 0x1000, PAGE_READONLY, &old) &&
                VirtualProtect(storage + 0x2000, 0x1000, PAGE_READWRITE | PAGE_GUARD, &old) &&
                VirtualProtect(memory.base() + a + 0x2000, 0x1000, PAGE_NOACCESS, &old),
            "lease logical region protections");
    std::array<uint8_t, 32> actual{};
    std::atomic<bool> started{false}, finished{false}, writerOk{false};
    bool readsOk = true, nestedBlocked = false, outerBlocked = false, sawWriter = false;
    std::thread writer;
    {
        DarkMacGuestMemoryReadLease outer(true, cacheSpans);
        // These are real registered/unregistered reads under the same lease;
        // no permission/address/result cache may replace the individual checks.
        readsOk &= readGuestMac(storage, 4093, actual.data(), 8) &&
                   std::memcmp(actual.data(), expected.data() + 4093, 8) == 0;
        readsOk &= !readGuestMac(storage, 0x1ffc, actual.data(), 8);
        readsOk &= !readGuestMac(storage, UINT32_MAX, actual.data(), 2);
        readsOk &= !readGuestMac(reinterpret_cast<uint8_t *>(1), 0, actual.data(), 4);
        std::array<uint8_t, 8> untracked{1, 3, 5, 7, 9, 11, 13, 15};
        readsOk &= readGuestMac(untracked.data(), 0, actual.data(), untracked.size()) &&
                   std::memcmp(actual.data(), untracked.data(), untracked.size()) == 0;
        const std::array<uint8_t,4> aliasBytes{0x12,0x34,0x56,0x78};
        for (auto address : {a + 0x1000, c + 0x1000, e})
            readsOk &= readGuestMac(memory.base(), address, actual.data(), aliasBytes.size()) &&
                       std::memcmp(actual.data(), aliasBytes.data(), aliasBytes.size()) == 0;
        readsOk &= !readGuestMac(memory.base(), e + 0x1000, actual.data(), 4);
        MEMORY_BASIC_INFORMATION info{};
        readsOk &= VirtualQuery(storage + 0x2000, &info, sizeof(info)) != 0 &&
                   info.Protect == (PAGE_READWRITE | PAGE_GUARD);
        // A lease stabilizes mappings, not mutable guest contents. Equality
        // verification must still observe writes made between two snapshots.
        readsOk &= equalGuestMac(storage, 0, expected.data(), 32);
        storage[0] ^= 1;
        readsOk &= !equalGuestMac(storage, 0, expected.data(), 32) &&
                   readGuestMac(storage, 0, actual.data(), 1) && actual[0] == storage[0];
        storage[0] ^= 1;
        writer = std::thread([&] {
            started.store(true, std::memory_order_release);
            DWORD previous = 0;
            writerOk.store(bool(VirtualProtect(storage + 0x4000, 0x4000, PAGE_NOACCESS, &previous)),
                           std::memory_order_release);
            finished.store(true, std::memory_order_release);
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!started.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        sawWriter = started.load(std::memory_order_acquire);
        {
            DarkMacGuestMemoryReadLease nested(true, !cacheSpans);
            DarkMacGuestMemoryReadLease disabledInsideOuter(false);
            for (unsigned i = 0; i != 256; ++i)
                readsOk &= readGuestMac(storage, 0x4000, actual.data(), actual.size()) &&
                           std::memcmp(actual.data(), expected.data() + 0x4000, actual.size()) == 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            nestedBlocked = !finished.load(std::memory_order_acquire);
            readsOk &= VirtualQuery(storage + 0x4000, &info, sizeof(info)) != 0 &&
                       info.Protect == PAGE_READWRITE;
        }
        // Leaving a nested/disabled scope must not unlock the outer lease.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        outerBlocked = !finished.load(std::memory_order_acquire);
        readsOk &= readGuestMac(storage, 0x4000, actual.data(), actual.size());
    }
    writer.join(); // Always release/join before an assertion can throw.
    require(readsOk && sawWriter && nestedBlocked && outerBlocked && writerOk && finished,
            "nested read leases preserve reads and block protection writers until outer exit");
    require(!readGuestMac(storage, 0x4000, actual.data(), 4),
            "lease release makes changed protections visible without cached permission reuse");
    require(VirtualProtect(storage, bytes, PAGE_READWRITE, &old), "lease protection restore");
    // An explicitly disabled outer scope is inert, so a same-thread writer is
    // legal here. Enabled scopes prohibit same-thread mapping mutations.
    {
        DarkMacGuestMemoryReadLease disabled(false);
        require(VirtualProtect(storage, 0x1000, PAGE_NOACCESS, &old) &&
                    !readGuestMac(storage, 0, actual.data(), 4) &&
                    VirtualProtect(storage, 0x1000, PAGE_READWRITE, &old),
                "disabled read lease does not retain a mapping lock");
    }
    started = finished = writerOk = false;
    bool releaseBlocked = false, releaseRead = false;
    {
        DarkMacGuestMemoryReadLease lease(true, cacheSpans);
        writer = std::thread([&] {
            started.store(true, std::memory_order_release);
            writerOk.store(bool(VirtualFree(storage, 0, MEM_RELEASE)), std::memory_order_release);
            finished.store(true, std::memory_order_release);
        });
        while (!started.load(std::memory_order_acquire)) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        releaseBlocked = !finished.load(std::memory_order_acquire);
        releaseRead = readGuestMac(storage, 0, actual.data(), actual.size()) &&
                      std::memcmp(actual.data(), expected.data(), actual.size()) == 0;
    }
    writer.join();
    require(releaseBlocked && releaseRead && writerOk && finished,
            "mapping release waits for an active read lease");
    require(!readGuestMac(storage, 0, actual.data(), 4), "released lease storage is unreadable");
    require(memory.release(a), "lease physical allocation release");
}
void readSpanCacheContract() {
    constexpr size_t bytes = 0x10000;
    auto *storage = static_cast<uint8_t *>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    require(storage, "span cache storage");
    for (size_t i = 0; i < bytes; ++i) storage[i] = uint8_t(i * 19 + (i >> 12));
    DWORD old = 0;
    // Force exact map-node boundaries, including readable neighbors whose
    // protections VirtualQuery is allowed to coalesce.
    for (unsigned page = 0; page < 16; ++page)
        require(VirtualProtect(storage + page * 4096, 4096,
                               page == 9 ? PAGE_READWRITE | PAGE_GUARD : PAGE_READWRITE, &old),
                "span cache logical page setup");
    std::array<uint8_t, 32> actual{};
    for (bool cached : {false, true}) {
        {
            DarkMacGuestMemoryReadLease lease(true, cached);
            require(readGuestMac(storage, 0, actual.data(), actual.size()) &&
                        std::memcmp(storage, actual.data(), actual.size()) == 0 &&
                        DarkMacGuestReadCachedSpanCount() == unsigned(cached), "span cache first tracked insertion");
            for (unsigned turn = 0; turn < 40; ++turn) {
                const unsigned page = turn % 8;
                require(readGuestMac(storage, page * 4096 + 13, actual.data(), actual.size()) &&
                            std::memcmp(storage + page * 4096 + 13, actual.data(), actual.size()) == 0,
                        "span cache bounded replacement preserves every read");
                require(DarkMacGuestReadCachedSpanCount() <= 4, "span cache remains bounded");
            }
            require(DarkMacGuestReadCachedSpanCount() == (cached ? 4u : 0u), "span cache capacity proof");
            require(readGuestMac(storage, 0x8ff8, actual.data(), 8) &&
                        !readGuestMac(storage, 0x8ff8, actual.data(), 16),
                    "cached readable span cannot escape into adjacent logical guard");
            std::array<uint8_t, 4> host{4, 3, 2, 1};
            const auto before = DarkMacGuestReadCachedSpanCount();
            require(readGuestMac(host.data(), 0, actual.data(), host.size()) &&
                        !readGuestMac(reinterpret_cast<uint8_t *>(1), 0, actual.data(), 4) &&
                        DarkMacGuestReadCachedSpanCount() == before,
                    "untracked success/fault cannot populate a tracked span");
            std::array<uint8_t,32> original{};
            std::memcpy(original.data(), storage, original.size());
            require(equalGuestMac(storage, 0, original.data(), original.size()), "cached comparison original bytes");
            storage[0] ^= 1;
            require(!equalGuestMac(storage, 0, original.data(), original.size()), "span cache never caches guest data");
            storage[0] ^= 1;
            { DarkMacGuestMemoryReadLease nested(true, !cached);
                require(readGuestMac(storage, 0, actual.data(), 4) &&
                            (cached || DarkMacGuestReadCachedSpanCount() == 0), "nested span policy borrows outer lease"); }
        }
        require(DarkMacGuestReadCachedSpanCount() == 0, "outer unlock invalidates all cached spans");
        require(VirtualProtect(storage, 4096, PAGE_NOACCESS, &old), "span cache next-lease protection");
        { DarkMacGuestMemoryReadLease lease(true, cached);
            require(!readGuestMac(storage, 0, actual.data(), 4) && DarkMacGuestReadCachedSpanCount() == 0,
                    "new lease cannot reuse stale readable metadata"); }
        require(VirtualProtect(storage, 4096, PAGE_READWRITE, &old), "span cache protection restore");
    }
    require(VirtualFree(storage, 0, MEM_RELEASE), "span cache storage release");
    Memory memory;
    const auto a = memory.allocate(0x3000, 0x1000, 0xa0000000u, 0xa1000000u);
    const auto tail = memory.allocate(0x1000, 0x1000, 0xbffff000u, 0xc0000000ull);
    require(a && tail == 0xbffff000u, "span cache alias allocations");
    const auto c = 0xc0000000u + a - 0xa0000000u;
    const auto e = 0xe0000000u + a - 0xa0000000u;
    memory.write32(a + 4096, 0x12345678);
    memory.write32(tail + 4092, 0xaabbccdd);
    require(VirtualProtect(memory.base() + c + 4096, 4096, PAGE_NOACCESS, &old), "independent C alias protection");
    require(VirtualAlloc(memory.base() + 0xfffff000ull, 4096, MEM_COMMIT, PAGE_READWRITE), "identity page after biased E boundary");
    memory.write32(0xfffff000u, 0x10203040);
    for (bool cached : {false, true}) {
        DarkMacGuestMemoryReadLease lease(true, cached);
        require(readGuestMac(memory.base(), a + 4096, actual.data(), 4) &&
                    !readGuestMac(memory.base(), c + 4096, actual.data(), 4) &&
                    readGuestMac(memory.base(), e, actual.data(), 4) &&
                    actual[0] == 0x12 && actual[3] == 0x78,
                "cached A/E cannot bypass separately protected C alias");
        const std::array<uint8_t,8> lower{0xaa,0xbb,0xcc,0xdd,0x12,0x34,0x56,0x78};
        const std::array<uint8_t,8> upper{0xaa,0xbb,0xcc,0xdd,0x10,0x20,0x30,0x40};
        require(readGuestMac(memory.base(), 0xdffffffcull, actual.data(), 8) &&
                    std::memcmp(actual.data(), lower.data(), 8) == 0 &&
                    readGuestMac(memory.base(), 0xffffeffcull, actual.data(), 8) &&
                    std::memcmp(actual.data(), upper.data(), 8) == 0,
                "span cache preserves both E translation discontinuities");
        require(!readGuestMac(memory.base(), 0xfffffffeull, actual.data(), 4), "cached guest overflow rejected");
    }
    require(memory.release(a) && memory.release(tail), "span cache physical release");
}
void fullReadWrapperContract() {
    constexpr size_t bytes = 0x10000;
    auto *storage = static_cast<uint8_t *>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    require(storage, "full-read wrapper storage");
    for (size_t i = 0; i < bytes; ++i) storage[i] = uint8_t(i * 43 + (i >> 8));
    DWORD old = 0;
    require(VirtualProtect(storage + 0x1000, 0x1000, PAGE_READONLY, &old) &&
                VirtualProtect(storage + 0x2000, 0x1000, PAGE_READWRITE | PAGE_GUARD, &old),
            "full-read exact adjacent readable/guard nodes");
    std::array<uint8_t, 160> actual{};
    std::atomic<bool> started{false}, finished{false}, writerOk{false};
    bool readsOk = true, blocked = false, sawWriter = false;
    std::thread writer;
    {
        DarkMacGuestMemoryReadLease lease(true, true);
        require(DarkMacGuestReadCachedSpanCount() == 0, "full-read starts with fresh lease metadata");
        require(readGuestMac(storage, 0, actual.data(), 4) && DarkMacGuestReadCachedSpanCount() == 1,
                "first full read populates exact node through generic fallback");
        for (size_t count : {size_t(1), size_t(2), size_t(4), size_t(8), size_t(17), size_t(129)}) {
            actual.fill(0xa6);
            require(readGuestMac(storage, 17, actual.data() + 7, count) &&
                        std::memcmp(actual.data() + 7, storage + 17, count) == 0 &&
                        std::all_of(actual.begin(), actual.begin() + 7, [](auto c) { return c == 0xa6; }) &&
                        std::all_of(actual.begin() + 7 + count, actual.end(), [](auto c) { return c == 0xa6; }) &&
                        DarkMacGuestReadCachedSpanCount() == 1,
                    "warm unaligned full read copies only requested fresh bytes without cache insertion");
        }
        storage[17] ^= 0x5a;
        require(readGuestMac(storage, 17, actual.data(), 1) && actual[0] == storage[17],
                "warm full read never substitutes cached guest bytes");
        storage[17] ^= 0x5a;
        require(readGuestMac(storage, 0xffd, actual.data(), 8) &&
                    std::memcmp(actual.data(), storage + 0xffd, 8) == 0 &&
                    DarkMacGuestReadCachedSpanCount() == 2,
                "near-hit crossing readable node end delegates and populates second exact node");
        require(readGuestMac(storage, 0x1000, actual.data(), 8) &&
                    std::memcmp(actual.data(), storage + 0x1000, 8) == 0 &&
                    readGuestMac(storage, 0x1ff8, actual.data(), 8) &&
                    std::memcmp(actual.data(), storage + 0x1ff8, 8) == 0,
                "full-read exact interval begin/end controls");
        actual.fill(0xa6);
        require(!readGuestMac(storage, 0x1ff8, actual.data() + 7, 9) &&
                    std::memcmp(actual.data() + 7, storage + 0x1ff8, 8) == 0 &&
                    std::all_of(actual.begin(), actual.begin() + 7, [](auto c) { return c == 0xa6; }) &&
                    std::all_of(actual.begin() + 15, actual.end(), [](auto c) { return c == 0xa6; }),
                "partial cached node delegates whole request and preserves exact prefix on later guard failure");
        actual.fill(0xa6);
        require(!readGuestMac(storage, 0x2000, actual.data(), 4) &&
                    readGuestMac(storage, 0x2000, actual.data(), 0) &&
                    !readGuestMac(storage, UINT32_MAX, actual.data(), 2) &&
                    !readGuestMac(storage, 0x100000000ull, actual.data(), 0) &&
                    !readGuestMac(storage, 0, nullptr, 4) &&
                    !readGuestMac(nullptr, 0, actual.data(), 4) &&
                    std::all_of(actual.begin(), actual.end(), [](auto c) { return c == 0xa6; }),
                "invalid and empty requests preserve generic validation/output semantics");
        writer = std::thread([&] {
            started.store(true, std::memory_order_release);
            DWORD previous = 0;
            writerOk.store(bool(VirtualProtect(storage, 0x1000, PAGE_NOACCESS, &previous)), std::memory_order_release);
            finished.store(true, std::memory_order_release);
        });
        while (!started.load(std::memory_order_acquire)) std::this_thread::yield();
        sawWriter = started.load(std::memory_order_acquire);
        {
            DarkMacGuestMemoryReadLease nested(true, false);
            DarkMacGuestMemoryReadLease disabled(false);
            for (unsigned i = 0; i != 64; ++i)
                readsOk &= readGuestMac(storage, 17, actual.data(), 129) &&
                           std::memcmp(actual.data(), storage + 17, 129) == 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            blocked = !finished.load(std::memory_order_acquire);
        }
        readsOk &= readGuestMac(storage, 17, actual.data(), 8);
    }
    writer.join(); // Assertions must not unwind a joinable writer or held lease.
    require(readsOk && blocked && sawWriter && writerOk && finished && DarkMacGuestReadCachedSpanCount() == 0,
            "warm full reads borrow nested lease while writer waits and invalidate on final unlock");
    actual.fill(0xa6);
    {
        DarkMacGuestMemoryReadLease lease(true, true);
        require(!readGuestMac(storage, 17, actual.data(), 8) && DarkMacGuestReadCachedSpanCount() == 0 &&
                    std::all_of(actual.begin(), actual.end(), [](auto c) { return c == 0xa6; }),
                "fresh lease cannot use warm node after protection writer");
    }
    require(VirtualFree(storage, 0x1000, MEM_DECOMMIT) &&
                VirtualAlloc(storage, 0x1000, MEM_COMMIT, PAGE_READWRITE) == storage,
            "full-read same-address mapping recommit");
    storage[17] = 0x63;
    {
        DarkMacGuestMemoryReadLease lease(true, true);
        require(readGuestMac(storage, 17, actual.data(), 1) && actual[0] == 0x63 &&
                    DarkMacGuestReadCachedSpanCount() == 1,
                "recommitted same address requires fresh node and bytes");
    }
    require(VirtualFree(storage, 0, MEM_RELEASE), "full-read wrapper storage release");
}
void syncContract() {
    auto event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    require(event, "event create");
    std::thread signal([&] {
        Sleep(5);
        SetEvent(event);
    });
    require(WaitForSingleObject(event, 1000) == WAIT_OBJECT_0, "event delivery");
    require(WaitForSingleObject(event, 0) == WAIT_TIMEOUT, "auto reset consumption");
    signal.join();
    CloseHandle(event);
    auto semaphore = CreateSemaphoreW(nullptr, 1, 2, nullptr);
    require(WaitForSingleObject(semaphore, 0) == WAIT_OBJECT_0, "semaphore consume");
    require(WaitForSingleObject(semaphore, 0) == WAIT_TIMEOUT, "semaphore exhausted");
    LONG previous = -1;
    require(ReleaseSemaphore(semaphore, 2, &previous) && previous == 0, "semaphore release count");
    require(!ReleaseSemaphore(semaphore, 1, nullptr), "semaphore limit enforced");
    CloseHandle(semaphore);
    CRITICAL_SECTION critical;
    InitializeCriticalSection(&critical);
    EnterCriticalSection(&critical);
    EnterCriticalSection(&critical);
    require(critical.RecursionCount == 2, "recursive critical-section depth");
    LeaveCriticalSection(&critical);
    LeaveCriticalSection(&critical);
    require(critical.RecursionCount == 0, "recursive critical-section release");
    auto timer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due{};
    due.QuadPart = -50000;
    require(SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE), "timer set");
    const auto begin = GetTickCount64();
    require(WaitForSingleObject(timer, 1000) == WAIT_OBJECT_0, "timer delivery");
    require(GetTickCount64() - begin < 500, "timer deadline bounded");
    CloseHandle(timer);
    std::atomic<bool> ran = false;
    auto fn = [](void *p) -> DWORD {
        *static_cast<std::atomic<bool> *>(p) = true;
        return 42;
    };
    DWORD tid = 0;
    HANDLE thread = CreateThread(nullptr, 0, fn, &ran, CREATE_SUSPENDED, &tid);
    require(thread && tid && !ran, "thread starts suspended");
    require(SetThreadPriority(thread, 1), "native guest thread priority");
    require(ResumeThread(thread) == 1, "thread resume count");
    require(WaitForSingleObject(thread, 1000) == WAIT_OBJECT_0, "thread join");
    DWORD exit = 0;
    require(GetExitCodeThread(thread, &exit) && exit == 42 && ran, "thread result");
    CloseHandle(thread);
    struct SelfSuspend {
        HANDLE ready;
        std::atomic<bool> resumed{false};
    } self{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    auto selfEntry = [](void *raw) -> DWORD {
        auto &s = *static_cast<SelfSuspend *>(raw);
        SetEvent(s.ready);
        SuspendThread(GetCurrentThread());
        s.resumed = true;
        return 7;
    };
    thread = CreateThread(nullptr, 0, selfEntry, &self, 0, nullptr);
    require(WaitForSingleObject(self.ready, 1000) == WAIT_OBJECT_0, "self-suspend worker started");
    // Wait until it reaches its suspend gate without holding any shim lock.
    Sleep(10);
    auto independent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    require(SetEvent(independent) && WaitForSingleObject(independent, 0) == WAIT_OBJECT_0,
            "self-suspend releases event/wait locks");
    DWORD suspended = 0;
    for (unsigned attempt = 0; attempt < 1000 && suspended == 0; ++attempt) {
        suspended = ResumeThread(thread);
        if (suspended == 0)
            Sleep(1); // The ready signal can precede the worker's suspend call.
    }
    require(suspended == 1, "self-suspend resume count");
    require(WaitForSingleObject(thread, 1000) == WAIT_OBJECT_0 && self.resumed,
            "self-suspended thread resumed");
    CloseHandle(thread);
    CloseHandle(self.ready);
    CloseHandle(independent);
}
void filesContract() {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("darkrecomp-native-test-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    const auto path = dir / "hello.bin";
    auto writer = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(writer != INVALID_HANDLE_VALUE, "create native file");
    const std::array<uint8_t, 5> bytes{1, 2, 3, 4, 5};
    DWORD done = 0;
    require(WriteFile(writer, bytes.data(), bytes.size(), &done, nullptr) && done == bytes.size(),
            "write native file");
    auto denied = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    require(denied == INVALID_HANDLE_VALUE, "write sharing denied");
    auto reader = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    require(reader != INVALID_HANDLE_VALUE, "shared reader accepted");
    std::array<uint8_t, 5> actual{};
    require(ReadFile(reader, actual.data(), actual.size(), &done, nullptr) && done == actual.size() &&
                actual == bytes,
            "exact read bytes");
    CloseHandle(reader);
    CloseHandle(writer);
    const auto unicode = dir / std::filesystem::path("caf\xc3\xa9.txt");
    std::ofstream(unicode) << "utf8";
    using Query = NTSTATUS (*)(HANDLE, HANDLE, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *, void *, ULONG,
                               FILE_INFORMATION_CLASS, BOOLEAN, UNICODE_STRING *, BOOLEAN);
    auto query =
        reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryDirectoryFile"));
    require(query, "native directory API");
    auto directory =
        CreateFileW(dir.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, 0, nullptr);
    require(directory != INVALID_HANDLE_VALUE, "directory open");
    bool found = false;
    for (bool first = true;; first = false) {
        alignas(8) std::array<uint8_t, 1024> record{};
        IO_STATUS_BLOCK io{};
        auto status = query(directory, nullptr, nullptr, nullptr, &io, record.data(), record.size(), 1, TRUE,
                            nullptr, first);
        if (uint32_t(status) == 0x80000006u)
            break;
        require(status == 0, "directory query status");
        uint32_t count = 0;
        memcpy(&count, record.data() + 60, 4);
        auto *name = reinterpret_cast<const uint16_t *>(record.data() + 64);
        std::u16string value(name, name + count / 2);
        if (value == u"caf\u00e9.txt")
            found = true;
    }
    require(found, "UTF16 directory ABI on wchar32 macOS");
    CloseHandle(directory);
    // CRT findfirst distinguishes an empty initial search (ENOENT) from
    // a completed enumeration. Preserve native NT statuses and DOS mapping.
    directory = CreateFileW(dir.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, 0, nullptr);
    std::wstring missing = L"Sv.*";
    UNICODE_STRING filter{USHORT(missing.size() * 2), USHORT(missing.size() * 2), missing.data()};
    alignas(8) std::array<uint8_t, 1024> record{};
    IO_STATUS_BLOCK io{};
    auto initial = query(directory, nullptr, nullptr, nullptr, &io, record.data(), record.size(), 1, TRUE,
                         &filter, FALSE);
    require(uint32_t(initial) == 0xc000000fu && io.Information == 0,
            "initial empty search returns STATUS_NO_SUCH_FILE");
    using DosError = ULONG (*)(NTSTATUS);
    auto dos =
        reinterpret_cast<DosError>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
    require(dos(initial) == ERROR_FILE_NOT_FOUND, "initial empty search maps to ENOENT-compatible DOS error");
    auto exhausted = query(directory, nullptr, nullptr, nullptr, &io, record.data(), record.size(), 1, TRUE,
                           nullptr, FALSE);
    require(uint32_t(exhausted) == 0x80000006u && dos(exhausted) == ERROR_NO_MORE_FILES,
            "exhausted search and DOS error");
    CloseHandle(directory);
    std::filesystem::remove_all(dir);
}
} // namespace
int main(int argc,const char** argv) {
    try {
        if(argc==3&&std::strcmp(argv[1],"--audio-shutdown")==0) {
            Memory owner;auto* saved=memory;memory=&owner;
            try {owner.load(argv[2]);testAudioShutdownAdmission();}
            catch(...){AudioRenderDriver::instance().shutdownForMemory(&owner);memory=saved;throw;}
            AudioRenderDriver::instance().shutdownForMemory(&owner);memory=saved;
            std::puts("macOS audio shutdown admission contract passed");return 0;
        }
        require(argc==1,"Unknown macOS runtime test arguments");
        smallCopyPolicyContract();
        fullReadWrapperPolicyContract();
        memoryContract();
        snapshotContract();
        smallCopyContract();
        readLeaseContract(false);
        readLeaseContract(true);
        readSpanCacheContract();
        fullReadWrapperContract();
        syncContract();
        filesContract();
        std::puts("macOS runtime contracts passed");
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "macOS runtime contract: %s\n", e.what());
        return 1;
    }
}
