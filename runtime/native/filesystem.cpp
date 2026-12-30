#include "stall_profiler_lock.h"
#include "stall_profiler.h"
#include "objects.h"
#include "recomp_launcher.h"
#include "storage.h"
#include "save_write.h"
#include "file_query_compat.h"
#include "frame_io_counters.h"
#include "renderer/engine/engine_performance.h"
#include <winternl.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <malloc.h>

using namespace DarkRecomp::Native;
namespace {
bool FileTraceEnabled() {
    // Verbose per-syscall file logs cost an unbuffered stderr write each.
    // Keep failures always visible; gate success spam behind opt-in.
    static const bool enabled = std::getenv("DARK_FILE_TRACE") != nullptr &&
        std::getenv("DARK_FILE_TRACE")[0] == '1';
    return enabled;
}
constexpr uint32_t invalidParameter = 0xc000000d, invalidHandle = 0xc0000008, pathSyntax = 0xc000003b;
constexpr uint32_t nameInvalid = 0xc0000033, noDevice = 0xc000000e, writeProtected = 0xc00000a2;
constexpr uint32_t pending = 0x103;
constexpr uint32_t accessViolation = 0xc0000005;
constexpr uint32_t noIntermediateBuffering = 0x08;
constexpr uint32_t synchronousIo = 0x30, nonDirectoryFile = 0x40;
// The guest can finish sizing and unmount after an earlier request failed
// validation. Record errors on every return, including before host I/O.
// The file object in the caller retains the transaction until this guard exits.
struct SaveRequest {
    Storage::SaveWrite* save;
    const PPCContext& ctx;
    ~SaveRequest() {
        if (save && ctx.r3.u32) save->recordStatus(ctx.r3.u32);
    }
};

// The IOSB and any bounce buffer live on this call's stack. Never return
// STATUS_PENDING to the guest or release them before host completion.
uint32_t waitForFileIo(PPCContext& ctx, HANDLE completion, const IO_STATUS_BLOCK& result,
                       const char* operation) {
    StallProfiler::Scope wait(StallProfiler::Section::Wait, operation,
        ctx.lastFunction, uint32_t(ctx.lr), ctx.r3.u32, "guest-file-handle");
    if (WaitForSingleObject(completion, INFINITE) != WAIT_OBJECT_0 || uint32_t(result.Status) == pending)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "native file completion never signaled");
    return uint32_t(result.Status);
}
bool fileGuestSpan(uint32_t address, uint32_t bytes, bool writable) {
    if (!address || uint64_t(address) + bytes > PPC_MEMORY_SIZE) return false;
    uint64_t cursor = address, end = cursor + bytes;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (!engineProfileVirtualQuery(EnginePhase::queryFile, PPCGuestPointer(memory->base(), uint32_t(cursor)), &info, sizeof(info)) || info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
        const DWORD protection = info.Protect & 0xff;
        const bool canWrite = protection == PAGE_READWRITE || protection == PAGE_WRITECOPY ||
                              protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
        if (writable ? !canWrite : !(canWrite || protection == PAGE_READONLY || protection == PAGE_EXECUTE_READ))
            return false;
        const uint64_t next = cursor + (static_cast<const uint8_t*>(info.BaseAddress) + info.RegionSize - PPCGuestPointer(memory->base(), uint32_t(cursor)));
        if (next <= cursor) return false;
        cursor = (std::min)(next, end);
    }
    return true;
}
template<class T> T nt(PPCContext& ctx, const char* name) {
    auto fn = reinterpret_cast<T>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name));
    if (!fn) PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), name);
    return fn;
}
uint64_t read64(uint32_t address) { return _byteswap_uint64(*reinterpret_cast<uint64_t*>(PPCGuestPointer(memory->base(), uint32_t(address)))); }
void write64(uint32_t address, uint64_t value) { *reinterpret_cast<uint64_t*>(PPCGuestPointer(memory->base(), uint32_t(address))) = _byteswap_uint64(value); }
void ioStatus(uint32_t pointer, uint32_t status, uint32_t bytes) {
    if (pointer) { memory->write32(pointer, status); memory->write32(pointer + 4, bytes); }
}
bool invalidUnbufferedRequest(bool unbuffered, uint32_t length, const LARGE_INTEGER* offset) {
    // Unbuffered native I/O requires sector-multiple lengths and offsets. All
    // guest requests use a 512-byte minimum even on buffered host handles.
    // Zero-length requests, implicit positions and negative native sentinels
    // retain their native handling. Guest buffer alignment uses bounce buffers.
    return unbuffered && length && ((length & 511) ||
        (offset && offset->QuadPart >= 0 && (uint64_t(offset->QuadPart) & 511)));
}
struct PathResult {
    std::filesystem::path path;
    bool writable = false;
    bool savePayload = false;
    uint32_t status = 0;
    std::shared_ptr<const CachedWeaponFile> cachedWeaponFile;
    std::shared_ptr<const VideoModFile> videoModFile;
#if defined(DARK_XDF_TEXTURES)
    SceneTextureCache::Path scene = SceneTextureCache::Path::Other;
#endif
};
PathResult resolve(uint32_t attributes) {
    PathResult result;
    if (!attributes) { result.status = invalidParameter; return result; }
    if (!fileGuestSpan(attributes, 12, false)) { result.status = accessViolation; return result; }
    uint32_t root = memory->read32(attributes), string = memory->read32(attributes + 4);
    if (!string) { result.status = nameInvalid; return result; }
    if (!fileGuestSpan(string, 8, false)) { result.status = accessViolation; return result; }
    uint32_t lengths = memory->read32(string), pointer = memory->read32(string + 4);
    uint32_t length = lengths >> 16;
    if (!pointer || length > (lengths & 0xffff) || length > 4096) { result.status = nameInvalid; return result; }
    // The guest supplies a counted string; MaximumLength and a terminator are
    // not part of the bytes consumed by path resolution.
    if (!fileGuestSpan(pointer, length, false)) { result.status = accessViolation; return result; }
    std::string name(reinterpret_cast<char*>(PPCGuestPointer(memory->base(), uint32_t(pointer))), length);
    if (name.find('\0') != std::string::npos || std::any_of(name.begin(), name.end(), [](unsigned char c) { return c >= 128; })) {
        result.status = nameInvalid; return result;
    }
    std::replace(name.begin(), name.end(), '/', '\\');
    std::string lower = name;
    for (char& c : lower) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (lower.starts_with("\\??\\")) { name.erase(0, 4); lower.erase(0, 4); }
    std::filesystem::path mount;
    size_t prefix = 0;
    if (lower.starts_with("game:") || lower.starts_with("dvd:") || lower.starts_with("d:")) {
        mount = memory->gameDirectory(); prefix = lower.find(':') + 1;
    } else if (lower == "\\device\\cdrom0" || lower.starts_with("\\device\\cdrom0\\")) {
        mount = memory->gameDirectory(); prefix = 14;
    } else if (lower.starts_with("cache:") || lower.starts_with("cache0:")) {
        mount = memory->userDataPaths().isolated ? memory->userDataPaths().guestCache
                                                : memory->gameDirectory().parent_path() / "build_native/run/cache";
        prefix = lower.find(':') + 1; result.writable = true;
        if (memory->userDataPaths().isolated && !ordinaryUserDataPath(mount, UserDataPathKind::Directory)) {
            result.status = nameInvalid; return result;
        }
        std::filesystem::create_directories(mount);
    } else if (auto colon = lower.find(':'); colon != std::string::npos) {
        auto mounted = Storage::LookupMount(lower.substr(0, colon));
        if (mounted) {
            mount = *mounted; prefix = colon + 1; result.writable = true;
            result.savePayload = lower.substr(0, colon) == "savedrive" &&
                                 mount.filename() == "00000001_DEFAULT";
        } else if (root && root != 0xfffffffd) {
            auto parent = object(root);
            if (!parent || !parent->isFile) { result.status = invalidHandle; return result; }
            mount = parent->path; result.writable = parent->writable;
        } else {
            fprintf(stderr, "[File] No native mount for '%s'\n", name.c_str());
            result.status = noDevice; return result;
        }
    } else if (root && root != 0xfffffffd) {
        auto parent = object(root);
        if (!parent || !parent->isFile) { result.status = invalidHandle; return result; }
        mount = parent->path; result.writable = parent->writable;
    } else if (!name.empty() && name.front() != '\\' && name.find(':') == std::string::npos) {
        // A bare relative name with no valid root directory has no volume;
        // it must not silently acquire the game directory. That made
        // directory-existence probes succeed and broke archive root setup
        // (relative content\ root vs absolute D:/Content asset paths).
        result.status = pathSyntax; return result;
    } else {
        fprintf(stderr, "[File] No native mount for '%s'\n", name.c_str());
        result.status = noDevice; return result;
    }
    while (prefix < name.size() && name[prefix] == '\\') ++prefix;
    if (result.savePayload) {
        const auto leaf = std::string_view(lower).substr(prefix);
        result.savePayload = leaf == "_profile" || leaf == "checkpoint" ||
            (leaf.starts_with("chapter") && leaf.size() > 7 &&
             leaf.find_first_not_of("0123456789", 7) == std::string_view::npos);
    }
    std::string relative = name.substr(prefix);
#if defined(__APPLE__)
    std::replace(relative.begin(), relative.end(), '\\', '/');
#endif
    if (relative.find(':') != std::string::npos) { result.status = nameInvalid; return result; }
    for (const auto& component : std::filesystem::path(relative)) {
        if (component == "..") { result.status = nameInvalid; return result; }
        // Reserve the whole host metadata namespace, case-insensitively, on
        // both alias-mounted and root-handle-relative paths: the fixed file
        // plus the entire unique `_xcontent.meta.tmp.*` temp namespace.
        std::string piece = component.string();
        for (char& c : piece) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (piece == "_xcontent.meta" || piece.starts_with("_xcontent.meta.tmp")) {
            result.status = nameInvalid;
            return result;
        }
    }
    if ((result.savePayload || (memory->userDataPaths().isolated && result.writable)) &&
        !ordinaryUserDataPath(mount / relative)) {
        result.status = nameInvalid; return result;
    }
    result.path = std::filesystem::weakly_canonical(mount / relative);
    auto rootString = std::filesystem::weakly_canonical(mount).wstring();
    auto pathString = result.path.wstring();
    if (pathString.size() < rootString.size() || _wcsnicmp(pathString.c_str(), rootString.c_str(), rootString.size()) ||
        (pathString.size() > rootString.size() && pathString[rootString.size()] != std::filesystem::path::preferred_separator)) result.status = nameInvalid;
    // The prepared archive preserves the user's localized strings and fonts.
    // Its menu cache either matches the generated menu or defers to the loose
    // override. Shipped (often hardlinked) assets remain untouched.
    const std::filesystem::path* replacement = nullptr;
    if (!result.status && !result.writable) {
        const auto relativePath = result.path.lexically_relative(memory->gameDirectory()).make_preferred();
#if defined(DARK_XDF_TEXTURES)
        result.scene = SceneTextureCache::classify(relativePath.native());
#endif
        if (_wcsicmp(relativePath.wstring().c_str(),
#if defined(__APPLE__)
            L"Content/Gui/CubeWnd.xcr"
#else
            L"Content\\Gui\\CubeWnd.xcr"
#endif
            ) == 0)
            replacement = &memory->nativeMenuAssets().menu;
        else if (_wcsicmp(relativePath.wstring().c_str(),
#if defined(__APPLE__)
            L"Content/Xdf/GameContext_Create.XDF"
#else
            L"Content\\Xdf\\GameContext_Create.XDF"
#endif
            ) == 0)
            replacement = &memory->nativeMenuAssets().archive;
    }
    if (replacement && !replacement->empty()) {
        result.path = *replacement;
        // NtCreateFile consumes NT paths and does not accept Win32's '/' alias.
        result.path.make_preferred();
    }
    if (!result.status && !result.writable) {
        auto cached = memory->developerWeaponFile(result.path);
        std::error_code error;
        if (cached && !std::filesystem::exists(result.path, error) && !error) {
            result.cachedWeaponFile = std::move(cached);
            result.path = result.cachedWeaponFile->path;
            result.path.make_preferred();
        }
        result.videoModFile = memory->videoModFile(result.path);
    }
    return result;
}
std::wstring nativeFilePath(const PathResult& resolved) {
    if (!resolved.videoModFile) return L"\\??\\" + resolved.path.wstring();
    auto path = resolved.videoModFile->path;
    path.make_preferred();
    auto name = path.wstring();
    if (name.starts_with(L"\\\\?\\")) name.erase(0, 4);
    else if (name.starts_with(L"\\\\")) name = L"UNC\\" + name.substr(2);
    return L"\\??\\" + name;
}
uint32_t create(PPCContext& ctx, uint32_t out, uint32_t access, uint32_t attributes, uint32_t ios,
                uint32_t allocationPointer, uint32_t fileAttributes, uint32_t sharing, uint32_t disposition, uint32_t options) {
    if (!out || !ios) return invalidParameter;
    // Validate before resolving writable mounts or opening a host file. A bad
    // output must not create/truncate a file or leave a registered handle behind.
    if (!fileGuestSpan(ios, 8, true)) return accessViolation;
    if (!fileGuestSpan(out, 4, true) ||
        (allocationPointer && !fileGuestSpan(allocationPointer, 8, false))) {
        ioStatus(ios, accessViolation, 0); return accessViolation;
    }
    PathResult resolved = resolve(attributes);
    uint32_t status = resolved.status;
    constexpr uint32_t writeAccess = GENERIC_WRITE | GENERIC_ALL | DELETE | FILE_WRITE_DATA | FILE_APPEND_DATA |
        FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES;
    if (!status && !resolved.writable && ((access & writeAccess) || disposition != 1 || (options & 0x1000))) status = writeProtected;
    std::shared_ptr<Storage::SaveWrite> save;
    if (!status && resolved.savePayload && (access & GENERIC_WRITE) &&
        ((disposition == 5 && options == 0x48) || (disposition == 1 && options == 0x60))) {
        save = Storage::OpenSaveWrite(resolved.path, disposition == 5);
        if (!save) status = 0xc0000022; // Never fall back to truncating the live file.
    }
    std::shared_ptr<const VideoModReadLease> videoLease;
    if (!status && resolved.videoModFile) {
        videoLease = VideoModReadLease::acquire(resolved.videoModFile, access, sharing);
        if (!videoLease) status = 0xc0000043; // STATUS_SHARING_VIOLATION
    }
    HANDLE handle = nullptr;
    IO_STATUS_BLOCK nativeIo{};
    if (!status) {
        LARGE_INTEGER allocation{};
        if (allocationPointer) allocation.QuadPart = read64(allocationPointer);
        using Create = NTSTATUS (NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
            PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
        // The disc streamer reads two 2 KiB sectors separately at startup.
        // A host volume with 4 KiB logical sectors rejects those direct reads.
        // Use buffered host I/O for asynchronous disc files while retaining
        // the guest's alignment checks and file mode.
        const bool asyncDiscFile = !resolved.writable && (options & (synchronousIo | nonDirectoryFile)) == nonDirectoryFile;
        const uint32_t hostOptions = asyncDiscFile ? options & ~noIntermediateBuffering : options;
        auto openNative = [&](std::wstring path, bool cachedRead = false) {
            if (path.size() > UINT16_MAX / 2) return nameInvalid;
            const auto length = USHORT(path.size() * 2);
            UNICODE_STRING name{length, length, path.data()};
            OBJECT_ATTRIBUTES attrs{};
            InitializeObjectAttributes(&attrs, &name, memory->read32(attributes + 8) & 0x40, nullptr, nullptr);
            return uint32_t(nt<Create>(ctx, "NtCreateFile")(&handle, access, &attrs, &nativeIo,
                allocationPointer ? &allocation : nullptr, fileAttributes,
                (cachedRead || resolved.videoModFile) ? sharing | FILE_SHARE_READ : sharing, save ? 1 : disposition, hostOptions, nullptr, 0));
        };
        status = openNative(save ? L"\\??\\" + save->staging().wstring() : nativeFilePath(resolved));
#if defined(DARK_XDF_TEXTURES)
        if (!resolved.writable && !resolved.cachedWeaponFile && !resolved.videoModFile &&
            SceneTextureCache::eligible(resolved.scene, status, access, disposition, options)) {
            auto cache = memory->userDataPaths().developerCache.parent_path() / L"scene-textures";
            if (auto file = memory->sceneTextures().fallback(resolved.scene, resolved.path, memory->gameDirectory(), cache)) {
                nativeIo = {};
                handle = nullptr;
                const auto retry = openNative(L"\\??\\" + file->path.wstring(), true);
                if (int32_t(retry) >= 0) {
                    resolved.cachedWeaponFile = std::move(file);
                    status = retry;
                } else {
                    std::fprintf(stderr, "[XDF] Cannot open verified cache, status=0x%08X.\n", retry);
                }
            }
        }
        if (int32_t(status) >= 0) memory->sceneTextures().opened(resolved.scene);
#endif
        if (save) {
            save->recordStatus(status);
            if (!status && disposition == 5) nativeIo.Information = save->replacing() ? 3 : 2;
        }
        if (int32_t(status) >= 0) {
            uint32_t id = storeObject(handle);
            auto stored = object(id);
            stored->isFile = true; stored->path = resolved.path; stored->writable = resolved.writable;
            stored->hostUnbuffered = (hostOptions & noIntermediateBuffering) != 0;
            stored->fileOpenOptions = options;
            stored->saveWrite = std::move(save);
            stored->cachedWeaponFile = std::move(resolved.cachedWeaponFile);
            stored->videoModFile = std::move(resolved.videoModFile);
            stored->videoModReadLease = std::move(videoLease);
            if (stored->videoModFile && stored->videoModFile->firstOpen())
                std::printf("[VideoMods] Opened replacement for '%ls' (%llu bytes).\n",
                    stored->path.wstring().c_str(), static_cast<unsigned long long>(stored->videoModFile->bytes));
            memory->write32(out, id);
        }
    }
    ioStatus(ios, status, int32_t(status) >= 0 ? uint32_t(nativeIo.Information) : 0);
    if (FileTraceEnabled() || int32_t(status) < 0)
        fprintf(stderr, "[File] open '%ls' access=0x%08X options=0x%08X status=0x%08X\n",
                resolved.path.wstring().c_str(), access, options, status);
    return status;
}
}
PPC_FUNC(__imp__NtCreateFile) {
    StallProfiler::Scope stallProfile(StallProfiler::Section::FileIO, __func__, ctx.lastFunction, uint32_t(ctx.lr));
    const uint64_t optionsAddress = uint64_t(ctx.r1.u32) + 84;
    if (optionsAddress > UINT32_MAX || !fileGuestSpan(uint32_t(optionsAddress), 4, false)) {
        if (fileGuestSpan(ctx.r6.u32, 8, true)) ioStatus(ctx.r6.u32, accessViolation, 0);
        ctx.r3.u64 = accessViolation; return;
    }
    ctx.r3.u64 = create(ctx, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32,
                        ctx.r8.u32, ctx.r9.u32, ctx.r10.u32, memory->read32(uint32_t(optionsAddress)));
}
PPC_FUNC(__imp__NtOpenFile) {
    StallProfiler::Scope stallProfile(StallProfiler::Section::FileIO, __func__, ctx.lastFunction, uint32_t(ctx.lr));
    // The title's original callers pass ShareAccess and OpenOptions separately.
    ctx.r3.u64 = create(ctx, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, 0, 0, ctx.r7.u32, 1, ctx.r8.u32);
}
PPC_FUNC(__imp__NtQueryFullAttributesFile) {
    StallProfiler::Scope stallProfile(StallProfiler::Section::FileIO, __func__, ctx.lastFunction, uint32_t(ctx.lr));
    uint32_t attributes = ctx.r3.u32, out = ctx.r4.u32;
    if (!out) { ctx.r3.u64 = invalidParameter; return; }
    if (!fileGuestSpan(out, 56, true)) { ctx.r3.u64 = accessViolation; return; }
    PathResult resolved = resolve(attributes);
    uint32_t status = resolved.status;
    if (!status) {
        std::wstring nativePath = nativeFilePath(resolved);
        UNICODE_STRING name{USHORT(nativePath.size() * 2), USHORT(nativePath.size() * 2), nativePath.data()};
        OBJECT_ATTRIBUTES attrs{};
        InitializeObjectAttributes(&attrs, &name, memory->read32(attributes + 8) & 0x40, nullptr, nullptr);
        alignas(8) uint8_t result[56]{};
        using Query = NTSTATUS (NTAPI*)(POBJECT_ATTRIBUTES, PVOID);
        status = uint32_t(nt<Query>(ctx, "NtQueryFullAttributesFile")(&attrs, result));
        if (int32_t(status) >= 0) {
            memset(PPCGuestPointer(base, uint32_t(out)), 0, 56);
            for (uint32_t i = 0; i < 6; ++i) write64(out + i * 8, reinterpret_cast<uint64_t*>(result)[i]);
            memory->write32(out + 48, *reinterpret_cast<uint32_t*>(result + 48));
        }
    }
    if (FileTraceEnabled() || int32_t(status) < 0)
        fprintf(stderr, "[File] attributes '%ls' status=0x%08X\n", resolved.path.wstring().c_str(), status);
    ctx.r3.u64 = status;
}
PPC_FUNC(__imp__NtReadFile) {
    StallProfiler::Scope stallProfile(StallProfiler::Section::FileIO, __func__, ctx.lastFunction, uint32_t(ctx.lr));
    uint32_t ios = ctx.r7.u32;
    if (!ios) { ctx.r3.u64 = invalidParameter; return; }
    if (!fileGuestSpan(ios, 8, true)) { ctx.r3.u64 = accessViolation; return; }
    auto file = object(ctx.r3.u32), event = ctx.r4.u32 ? object(ctx.r4.u32) : nullptr;
    if (!file || !file->isFile || (ctx.r4.u32 && (!event || !event->isEvent))) {
        ioStatus(ios, invalidHandle, 0); ctx.r3.u64 = invalidHandle; return;
    }
    if (!ctx.r8.u32 && ctx.r9.u32) {
        ioStatus(ios, invalidParameter, 0); ctx.r3.u64 = invalidParameter; return;
    }
    // Validate before submitting I/O: unbuffered reads use a host bounce buffer,
    // so ntdll cannot validate the guest destination on our behalf.
    if ((ctx.r9.u32 && !fileGuestSpan(ctx.r8.u32, ctx.r9.u32, true)) ||
        (ctx.r10.u32 && !fileGuestSpan(ctx.r10.u32, 8, false))) {
        ioStatus(ios, accessViolation, 0); ctx.r3.u64 = accessViolation; return;
    }
    LARGE_INTEGER offset{};
    if (ctx.r10.u32) offset.QuadPart = read64(ctx.r10.u32);
    if (invalidUnbufferedRequest(file->fileOpenOptions & noIntermediateBuffering, ctx.r9.u32, ctx.r10.u32 ? &offset : nullptr)) {
        ioStatus(ios, invalidParameter, 0); ctx.r3.u64 = invalidParameter; return;
    }
    uint32_t apc = ctx.r5.u32, argument = ctx.r6.u32;
    auto lock = StallProfiler::lock(file->ioMutex, "file-io-mutex");
    if (file->cachedWeaponFile && ctx.r9.u32) {
        // XDF caches contain exact read ranges, sometimes an optimized prefix
        // of a larger nominal file. Never expose sparse holes as asset bytes.
        auto position = offset;
        uint32_t status = 0;
        if (!ctx.r10.u32 || position.QuadPart == -2) {
            IO_STATUS_BLOCK positionIo{};
            using Query = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
            status = uint32_t(nt<Query>(ctx, "NtQueryInformationFile")(
                file->handle, &positionIo, &position, sizeof(position), FILE_INFORMATION_CLASS(14)));
        }
        const auto size = file->cachedWeaponFile->size;
        if (int32_t(status) >= 0 && position.QuadPart < 0) status = invalidParameter;
        if (int32_t(status) >= 0 && uint64_t(position.QuadPart) < size) {
            const auto count = uint32_t((std::min)(uint64_t(ctx.r9.u32), size - uint64_t(position.QuadPart)));
            if (!file->cachedWeaponFile->covers(uint64_t(position.QuadPart), count)) {
                status = 0xc000003e; // STATUS_DATA_ERROR: requested bytes were not cached.
                std::fprintf(stderr, "[XDF] Uncached read '%ls' offset=%llu bytes=%u.\n",
                    file->path.filename().wstring().c_str(), uint64_t(position.QuadPart), count);
            }
        }
        if (int32_t(status) < 0) {
            ioStatus(ios, status, 0); ctx.r3.u64 = status; return;
        }
    }
    HANDLE completion = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!completion) { ioStatus(ios, 0xc0000017, 0); ctx.r3.u64 = 0xc0000017; return; }
    IO_STATUS_BLOCK result{};
    std::unique_ptr<void, decltype(&_aligned_free)> aligned(nullptr, _aligned_free);
    void* destination = PPCGuestPointer(base, uint32_t(ctx.r8.u32));
    if (file->hostUnbuffered && ctx.r9.u32) {
        aligned.reset(_aligned_malloc(ctx.r9.u32, 4096));
        if (!aligned) { CloseHandle(completion); ioStatus(ios, 0xc0000017, 0); ctx.r3.u64 = 0xc0000017; return; }
        destination = aligned.get();
    }
    using Read = NTSTATUS (NTAPI*)(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, PLARGE_INTEGER, PULONG);
    const int64_t ioStart = FrameIoCounters::enabled ? FrameIoCounters::nowNs() : 0;
    uint32_t status = uint32_t(nt<Read>(ctx, "NtReadFile")(file->handle, completion, nullptr, nullptr, &result,
        destination, ctx.r9.u32, ctx.r10.u32 ? &offset : nullptr, nullptr));
    if (status == pending) status = waitForFileIo(ctx, completion, result, "NtReadFile.completion");
    if (FrameIoCounters::enabled)
        FrameIoCounters::record(GetCurrentThreadId(), uint64_t(result.Information),
            uint64_t((std::max)(int64_t(0), FrameIoCounters::nowNs() - ioStart)));
    // A validation failure can return before Windows submits the request.
    // Notify only actual completions, including completed errors such as EOF.
    const bool completed = WaitForSingleObject(completion, 0) == WAIT_OBJECT_0;
    CloseHandle(completion);
    if (aligned && result.Information) memcpy(PPCGuestPointer(base, uint32_t(ctx.r8.u32)), aligned.get(), size_t(result.Information));
    if (status == 0 && result.Information && file->writable && offset.QuadPart == 0 &&
        file->path.filename() == "Checkpoint" && file->path.parent_path().parent_path() == Storage::SaveRoot())
        RecompLauncher::checkpointRead();
    ioStatus(ios, status, uint32_t(result.Information));
    if (completed) {
        if (apc & ~1u) queueGuestApc(ctx, apc, argument, ios);
        if (event) SetEvent(event->handle);
    }
    if (FileTraceEnabled() || int32_t(status) < 0)
        fprintf(stderr, "[File] read '%ls' offset=0x%llX bytes=%llu status=0x%08X requested=%u options=0x%08X\n",
                file->path.filename().wstring().c_str(), uint64_t(offset.QuadPart), uint64_t(result.Information),
                status, ctx.r9.u32, file->fileOpenOptions);
    ctx.r3.u64 = status;
}
PPC_FUNC(__imp__NtQueryInformationFile) {
    StallProfiler::Scope stallProfile(StallProfiler::Section::FileIO, __func__, ctx.lastFunction, uint32_t(ctx.lr));
    auto file = object(ctx.r3.u32);
    uint32_t ios = ctx.r4.u32, out = ctx.r5.u32, length = ctx.r6.u32, kind = ctx.r7.u32;
    if (ios && !fileGuestSpan(ios, 8, true)) { ctx.r3.u64 = accessViolation; return; }
    if (!file || !file->isFile) { ioStatus(ios, invalidHandle, 0); ctx.r3.u64 = invalidHandle; return; }
    uint32_t size;
    switch (kind) {
        case 4: size = 40; break; case 5: size = 24; break;
        case 6: case 14: size = 8; break; case 16: case 17: size = 4; break;
        case 34: size = 56; break;
        default: PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "unsupported file information class");
    }
    if (!out || length < size) { ioStatus(ios, 0xc0000004, 0); ctx.r3.u64 = 0xc0000004; return; }
    // The host query sees a temporary buffer, so validate the guest destination
    // before translating any fields or writing the completion status.
    if (!fileGuestSpan(out, length, true)) {
        ioStatus(ios, accessViolation, 0); ctx.r3.u64 = accessViolation; return;
    }
    alignas(8) uint8_t bytes[56]{};
    IO_STATUS_BLOCK result{};
    using Query = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
    uint32_t status = uint32_t(nt<Query>(ctx, "NtQueryInformationFile")(file->handle, &result, bytes, size, FILE_INFORMATION_CLASS(kind)));
    if (status == 0xc0000002 && (kind == 16 || kind == 17)) {
        // Wine lacks these two classes. Mode is the documented subset of the
        // successful open options, shared by duplicated guest handles. For
        // alignment, our unbuffered I/O already uses 4096-aligned bounce
        // buffers; report that conservative requirement instead of inventing
        // success for another unsupported class or host error.
        const uint32_t value = kind == 16 ? file->fileOpenOptions & 0x103e : 4095;
        std::memcpy(bytes, &value, sizeof(value));
        result.Status = 0; result.Information = sizeof(value); status = 0;
    }
    if (FileTraceEnabled() || int32_t(status) < 0)
        fprintf(stderr, "[File] information '%ls' class=%u bytes=%llu status=0x%08X\n",
                file->path.filename().wstring().c_str(), kind, uint64_t(result.Information), status);
    if (int32_t(status) >= 0) {
        memset(PPCGuestPointer(base, uint32_t(out)), 0, size);
        uint32_t qwords = kind == 4 ? 4 : kind == 5 ? 2 : kind == 34 ? 6 : (kind == 6 || kind == 14) ? 1 : 0;
        for (uint32_t i = 0; i < qwords; ++i) write64(out + i * 8, reinterpret_cast<uint64_t*>(bytes)[i]);
        if (kind == 4 || kind == 5 || kind == 34) memory->write32(out + qwords * 8, *reinterpret_cast<uint32_t*>(bytes + qwords * 8));
        if (kind == 5) memcpy(PPCGuestPointer(base, uint32_t(out)) + 20, bytes + 20, 2);
        if (kind == 16) memory->write32(out, *reinterpret_cast<uint32_t*>(bytes) |
                                             (file->fileOpenOptions & noIntermediateBuffering));
        if (kind == 17) memory->write32(out, *reinterpret_cast<uint32_t*>(bytes));
    }
    ioStatus(ios, status, int32_t(status) >= 0 ? size : 0);
    ctx.r3.u64 = status;
}
PPC_FUNC(__imp__NtSetInformationFile) {
    StallProfiler::Scope stallProfile(StallProfiler::Section::FileIO, __func__, ctx.lastFunction, uint32_t(ctx.lr));
    auto file = object(ctx.r3.u32);
    SaveRequest request{file ? file->saveWrite.get() : nullptr, ctx};
    uint32_t ios = ctx.r4.u32, in = ctx.r5.u32, length = ctx.r6.u32, kind = ctx.r7.u32;
    if (ios && !fileGuestSpan(ios, 8, true)) { ctx.r3.u64 = accessViolation; return; }
    if (!file || !file->isFile) { ioStatus(ios, invalidHandle, 0); ctx.r3.u64 = invalidHandle; return; }
    // Proven save-finalization wrappers need 14 (position, preexisting), 20
    // (end-of-file) and 19 (allocation) plus 13 (disposition, used by
    // sub_828A9B00 to delete a chapter file before a new game). Kinds 19/20
    // take an 8-byte BE LARGE_INTEGER; kind 13 takes a 1-byte BOOLEAN (nonzero
    // marks delete-on-close honoring DELETE access, zero cancels). Other
    // classes stay guarded: no rename scope.
    if (kind != 13 && kind != 14 && kind != 19 && kind != 20)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "unsupported set-file information class");
    uint32_t wantLength = kind == 13 ? 1 : 8;
    if (!in || length != wantLength) { ioStatus(ios, invalidParameter, 0); ctx.r3.u64 = invalidParameter; return; }
    // Reject inaccessible input/status before acquiring the lock or moving
    // the shared file position. A host SEH fault cannot unwind this lock_guard.
    if (!fileGuestSpan(in, length, false)) {
        ioStatus(ios, accessViolation, 0); ctx.r3.u64 = accessViolation; return;
    }
    // Disposition delete and size changes require a writable mount; plain
    // seeks stay allowed on read-only assets, which must never be routed to a
    // delete or size change. Handles opened without DELETE access are still
    // denied by the host call below.
    if (kind != 14 && !file->writable) {
        ioStatus(ios, writeProtected, 0); ctx.r3.u64 = writeProtected; return;
    }
    alignas(8) uint8_t input[8]{};
    if (kind == 13) {
        input[0] = (*PPCGuestPointer(base, uint32_t(in))) ? 1 : 0;
    } else {
        int64_t value = int64_t(read64(in));
        if (kind == 14 && !file->hostUnbuffered && (file->fileOpenOptions & noIntermediateBuffering) && (value & 511)) {
            ioStatus(ios, invalidParameter, 0); ctx.r3.u64 = invalidParameter; return;
        }
        if (value < 0 && kind != 14) {
            ioStatus(ios, invalidParameter, 0); ctx.r3.u64 = invalidParameter; return;
        }
        memcpy(input, &value, 8);
    }
    auto lock = StallProfiler::lock(file->ioMutex, "file-io-mutex");
    IO_STATUS_BLOCK result{};
    using Set = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
    uint32_t status = uint32_t(nt<Set>(ctx, "NtSetInformationFile")(file->handle, &result, input, wantLength, FILE_INFORMATION_CLASS(kind)));
    if (status == pending) status = waitForFileIo(ctx, file->handle, result, "NtSetInformationFile.completion");
    if (!status && file->saveWrite) {
        uint64_t value = 0;
        memcpy(&value, input, sizeof(value));
        file->saveWrite->recordStatus(status, kind, value);
    }
    ioStatus(ios, status, uint32_t(result.Information)); ctx.r3.u64 = status;
}
PPC_FUNC(__imp__NtQueryDirectoryFile) {
    StallProfiler::Scope stallProfile(StallProfiler::Section::FileIO, __func__, ctx.lastFunction, uint32_t(ctx.lr));
    uint32_t ios = ctx.r7.u32, out = ctx.r8.u32, length = ctx.r9.u32;
    if (ios && !fileGuestSpan(ios, 8, true)) { ctx.r3.u64 = accessViolation; return; }
    auto file = object(ctx.r3.u32), event = ctx.r4.u32 ? object(ctx.r4.u32) : nullptr;
    if (!file || !file->isFile || (ctx.r4.u32 && (!event || !event->isEvent))) {
        ioStatus(ios, invalidHandle, 0); ctx.r3.u64 = invalidHandle; return;
    }
    if (!ios || !out || length < 64) { ioStatus(ios, 0xc0000004, 0); ctx.r3.u64 = 0xc0000004; return; }
    // The native query writes into a host buffer and advances its cursor.
    // Validate all guest spans before submitting it or consuming a cached entry.
    const uint64_t restartAddress = uint64_t(ctx.r1.u32) + 84;
    if (!fileGuestSpan(out, length, true) || restartAddress > UINT32_MAX ||
        !fileGuestSpan(uint32_t(restartAddress), 4, false) ||
        (ctx.r10.u32 && !fileGuestSpan(ctx.r10.u32, 8, false))) {
        ioStatus(ios, accessViolation, 0); ctx.r3.u64 = accessViolation; return;
    }
    std::wstring pattern;
    if (ctx.r10.u32) {
        uint32_t descriptor = ctx.r10.u32, count = memory->read32(descriptor) >> 16;
        uint32_t pointer = memory->read32(descriptor + 4);
        if (count && !fileGuestSpan(pointer, count, false)) {
            ioStatus(ios, accessViolation, 0); ctx.r3.u64 = accessViolation; return;
        }
        for (uint32_t i = 0; i < count; ++i) pattern.push_back((*PPCGuestPointer(base, uint32_t(pointer + i))));
    }
    UNICODE_STRING filter{USHORT(pattern.size() * 2), USHORT(pattern.size() * 2), pattern.data()};
    auto lock = StallProfiler::lock(file->ioMutex, "file-io-mutex");
    alignas(8) uint8_t native[64 + 65536]{};
    const uint8_t* record = native;
    const bool restart = memory->read32(ctx.r1.u32 + 84) != 0;
    uint32_t status = 0;
    bool completed = true; // A retained entry completes without another host query.
    if (restart || file->pendingDirectoryEntry.empty()) {
        HANDLE completion = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!completion) { ioStatus(ios, 0xc0000017, 0); ctx.r3.u64 = 0xc0000017; return; }
        IO_STATUS_BLOCK result{};
        using Query = NTSTATUS (NTAPI*)(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID,
            ULONG, FILE_INFORMATION_CLASS, BOOLEAN, PUNICODE_STRING, BOOLEAN);
        auto query = nt<Query>(ctx, "NtQueryDirectoryFile");
        const auto nativeCompletion = queryDirectoryWithCompletion([&](HANDLE event) {
            return uint32_t(query(file->handle, event, nullptr, nullptr,
                &result, native, sizeof(native), FILE_INFORMATION_CLASS(1), TRUE, pattern.empty() ? nullptr : &filter, restart));
        }, file->handle, completion, result);
        status = nativeCompletion.status; completed = nativeCompletion.completed;
        CloseHandle(completion);
        // A restart supersedes the retained entry, including an empty search.
        // Leave it intact when the restart request itself could not execute.
        if (restart && (int32_t(status) >= 0 || status == 0x80000006 || status == 0xc000000f))
            file->pendingDirectoryEntry.clear();
    } else record = file->pendingDirectoryEntry.data();
    uint32_t written = 0;
    if (int32_t(status) >= 0) {
        uint32_t nameBytes = *reinterpret_cast<const uint32_t*>(record + 60);
        if (nameBytes > sizeof(native) - 64 || (nameBytes & 1)) PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "invalid native directory record");
        #if defined(__APPLE__)
        const auto* name16 = reinterpret_cast<const uint16_t*>(record + 64);
        std::wstring nativeName;
        for (uint32_t i = 0; i < nameBytes / 2; ++i) nativeName.push_back(wchar_t(name16[i]));
        const auto* name = nativeName.c_str();
#else
        auto* name = reinterpret_cast<const wchar_t*>(record + 64);
#endif
        int count = WideCharToMultiByte(CP_UTF8, 0, name, nameBytes / 2, nullptr, 0, nullptr, nullptr);
        std::string utf8(count, '\0');
        WideCharToMultiByte(CP_UTF8, 0, name, nameBytes / 2, utf8.data(), count, nullptr, nullptr);
        written = 64 + (std::min)(length - 64, uint32_t(utf8.size()));
        memset(PPCGuestPointer(base, uint32_t(out)), 0, written);
        memory->write32(out + 4, *reinterpret_cast<const uint32_t*>(record + 4));
        for (uint32_t i = 1; i <= 6; ++i) write64(out + i * 8, reinterpret_cast<const uint64_t*>(record)[i]);
        memory->write32(out + 56, *reinterpret_cast<const uint32_t*>(record + 56));
        memory->write32(out + 60, uint32_t(utf8.size()));
        memcpy(PPCGuestPointer(base, uint32_t(out)) + 64, utf8.data(), written - 64);
        if (written - 64 < utf8.size()) {
            status = 0x80000005;
            if (record == native) file->pendingDirectoryEntry.assign(native, native + 64 + nameBytes);
        } else file->pendingDirectoryEntry.clear();
        if (FileTraceEnabled() || int32_t(status) < 0)
            fprintf(stderr, "[File] directory '%ls': %s\n", file->path.wstring().c_str(), utf8.c_str());
    }
    ioStatus(ios, status, written);
    if (FileTraceEnabled() || int32_t(status) < 0)
        fprintf(stderr, "[File] directory query '%ls' filter='%ls' class=1 restart=%u length=%u status=0x%08X completed=%u\n",
                file->path.wstring().c_str(), pattern.c_str(), unsigned(restart), length, status, unsigned(completed));
    if (completed) {
        if (ctx.r5.u32 & ~1u) queueGuestApc(ctx, ctx.r5.u32, ctx.r6.u32, ios);
        if (event) SetEvent(event->handle);
    }
    ctx.r3.u64 = status;
}
PPC_FUNC(__imp__NtWriteFile) {
    StallProfiler::Scope stallProfile(StallProfiler::Section::FileIO, __func__, ctx.lastFunction, uint32_t(ctx.lr));
    auto file = object(ctx.r3.u32);
    SaveRequest request{file ? file->saveWrite.get() : nullptr, ctx};
    uint32_t ios = ctx.r7.u32;
    if (!ios) { ctx.r3.u64 = invalidParameter; return; }
    if (!fileGuestSpan(ios, 8, true)) { ctx.r3.u64 = accessViolation; return; }
    auto event = ctx.r4.u32 ? object(ctx.r4.u32) : nullptr;
    if (!file || !file->isFile || (ctx.r4.u32 && (!event || !event->isEvent))) {
        ioStatus(ios, invalidHandle, 0); ctx.r3.u64 = invalidHandle; return;
    }
    if (!file->writable) {
        ioStatus(ios, writeProtected, 0); ctx.r3.u64 = writeProtected; return;
    }
    if (!ctx.r8.u32 && ctx.r9.u32) {
        ioStatus(ios, invalidParameter, 0); ctx.r3.u64 = invalidParameter; return;
    }
    if ((ctx.r9.u32 && !fileGuestSpan(ctx.r8.u32, ctx.r9.u32, false)) ||
        (ctx.r10.u32 && !fileGuestSpan(ctx.r10.u32, 8, false))) {
        ioStatus(ios, accessViolation, 0); ctx.r3.u64 = accessViolation; return;
    }
    LARGE_INTEGER offset{};
    if (ctx.r10.u32) offset.QuadPart = read64(ctx.r10.u32);
    if (invalidUnbufferedRequest(file->fileOpenOptions & noIntermediateBuffering, ctx.r9.u32, ctx.r10.u32 ? &offset : nullptr)) {
        ioStatus(ios, invalidParameter, 0); ctx.r3.u64 = invalidParameter; return;
    }
    uint32_t apc = ctx.r5.u32, argument = ctx.r6.u32;
    auto lock = StallProfiler::lock(file->ioMutex, "file-io-mutex");
    HANDLE completion = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!completion) { ioStatus(ios, 0xc0000017, 0); ctx.r3.u64 = 0xc0000017; return; }
    IO_STATUS_BLOCK result{};
    std::unique_ptr<void, decltype(&_aligned_free)> aligned(nullptr, _aligned_free);
    const void* source = PPCGuestPointer(base, uint32_t(ctx.r8.u32));
    if (file->hostUnbuffered && ctx.r9.u32) {
        aligned.reset(_aligned_malloc(ctx.r9.u32 ? ctx.r9.u32 : 1, 4096));
        if (!aligned) { CloseHandle(completion); ioStatus(ios, 0xc0000017, 0); ctx.r3.u64 = 0xc0000017; return; }
        if (ctx.r9.u32) memcpy(aligned.get(), PPCGuestPointer(base, uint32_t(ctx.r8.u32)), ctx.r9.u32);
        source = aligned.get();
    }
    using Write = NTSTATUS (NTAPI*)(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, PLARGE_INTEGER, PULONG);
    uint32_t status = uint32_t(nt<Write>(ctx, "NtWriteFile")(file->handle, completion, nullptr, nullptr, &result,
        const_cast<void*>(source), ctx.r9.u32, ctx.r10.u32 ? &offset : nullptr, nullptr));
    if (status == pending) status = waitForFileIo(ctx, completion, result, "NtWriteFile.completion");
    if (!status && file->saveWrite)
        file->saveWrite->recordWrite(uint64_t(offset.QuadPart), ctx.r9.u32, result.Information, status);
    const bool completed = WaitForSingleObject(completion, 0) == WAIT_OBJECT_0;
    CloseHandle(completion);
    ioStatus(ios, status, uint32_t(result.Information));
    if (completed) {
        if (apc & ~1u) queueGuestApc(ctx, apc, argument, ios);
        if (event) SetEvent(event->handle);
    }
    if (FileTraceEnabled() || int32_t(status) < 0)
        fprintf(stderr, "[File] write '%ls' offset=0x%llX bytes=%llu status=0x%08X\n",
                file->path.filename().wstring().c_str(), uint64_t(offset.QuadPart), uint64_t(result.Information), status);
    ctx.r3.u64 = status;
}
PPC_FUNC(__imp__NtFlushBuffersFile) {
    StallProfiler::Scope stallProfile(StallProfiler::Section::FileIO, __func__, ctx.lastFunction, uint32_t(ctx.lr));
    auto file = object(ctx.r3.u32);
    SaveRequest request{file ? file->saveWrite.get() : nullptr, ctx};
    uint32_t ios = ctx.r4.u32;
    if (!ios) { ctx.r3.u64 = invalidParameter; return; }
    if (!fileGuestSpan(ios, 8, true)) { ctx.r3.u64 = accessViolation; return; }
    if (!file || !file->isFile) { ioStatus(ios, invalidHandle, 0); ctx.r3.u64 = invalidHandle; return; }
    auto lock = StallProfiler::lock(file->ioMutex, "file-io-mutex");
    IO_STATUS_BLOCK result{};
    using Flush = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK);
    uint32_t status = uint32_t(nt<Flush>(ctx, "NtFlushBuffersFile")(file->handle, &result));
    if (status == pending) status = waitForFileIo(ctx, file->handle, result, "NtFlushBuffersFile.completion");
    ioStatus(ios, status, 0);
    if (FileTraceEnabled() || int32_t(status) < 0)
        fprintf(stderr, "[File] flush '%ls' status=0x%08X\n", file->path.filename().wstring().c_str(), status);
    ctx.r3.u64 = status;
}
