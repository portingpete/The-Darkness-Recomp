#include "windows.h"
#include "winternl.h"
#include "bcrypt.h"
#include "psapi.h"
#include "Xinput.h"
#import <Foundation/Foundation.h>
#import <GameController/GameController.h>
#include <CommonCrypto/CommonCrypto.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <mach-o/dyld.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/time.h>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
#include <errno.h>
#include <fnmatch.h>
#include <chrono>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <map>
#include <memory>
#include <vector>
#include <deque>
#include <thread>
#include <fstream>
#include <codecvt>
#include <locale>
#include <optional>
#include <shared_mutex>

namespace {
using Clock = std::chrono::steady_clock;
thread_local DWORD lastError = 0;
constexpr uint64_t windowsEpoch = 11644473600ull * 10000000;
uint64_t fileTicks(timespec t) {
    return windowsEpoch + uint64_t(t.tv_sec) * 10000000 + uint64_t(t.tv_nsec) / 100;
}
DWORD dosError(int e) {
    switch (e) {
    case 0:
        return 0;
    case ENOENT:
        return ERROR_FILE_NOT_FOUND;
    case ENOTDIR:
        return ERROR_PATH_NOT_FOUND;
    case EACCES:
    case EPERM:
        return ERROR_ACCESS_DENIED;
    case EEXIST:
        return ERROR_FILE_EXISTS;
    case ENOMEM:
        return ERROR_NOT_ENOUGH_MEMORY;
    case EINVAL:
        return ERROR_INVALID_PARAMETER;
    default:
        return ERROR_INVALID_DATA;
    }
}
NTSTATUS ntError(int e) {
    switch (e) {
    case 0:
        return 0;
    case ENOENT:
        return NTSTATUS(0xc0000034u);
    case ENOTDIR:
        return NTSTATUS(0xc000003au);
    case EACCES:
    case EPERM:
        return NTSTATUS(0xc0000022u);
    case EEXIST:
        return NTSTATUS(0xc0000035u);
    case EINVAL:
        return NTSTATUS(0xc000000du);
    case ENOSPC:
        return NTSTATUS(0xc000007fu);
    default:
        return NTSTATUS(0xc0000001u);
    }
}
std::string nativePath(const char *p) {
    std::string s = p ? p : "";
    if (s.starts_with("\\??\\"))
        s.erase(0, 4);
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}
std::string nativePath(const wchar_t *p) { return nativePath(DarkMacUtf8(p).c_str()); }
std::mutex resourceMutex;
std::condition_variable resourceChanged;
struct Resource {
    enum class Kind { Event, Semaphore, Mutex, Thread, File, Timer } kind = Kind::Event;
    bool manual = false, signaled = false, complete = false, started = false, machSuspended = false;
    int64_t count = 0, maximum = 0;
    DWORD exitCode = STILL_ACTIVE, threadId = 0, suspendCount = 0;
    pthread_t thread = nullptr;
    DWORD_PTR affinity = ~uintptr_t(0);
    uint32_t owner = 0;
    unsigned recursion = 0;
    int fd = -1;
    std::string path;
    DWORD access = 0, sharing = 0, openOptions = 0;
    bool deleteOnClose = false;
    std::vector<std::filesystem::path> directory;
    size_t directoryCursor = 0;
    bool directoryReady = false;
    std::string directoryFilter;
    Clock::time_point due = Clock::time_point::max();
    LONG period = 0;
    std::deque<std::pair<PAPCFUNC, ULONG_PTR>> apcs;
    ~Resource() {
        if (fd >= 0)
            close(fd);
        if (deleteOnClose && !path.empty())
            unlink(path.c_str());
    }
};
struct MacHostHandle {
    std::shared_ptr<Resource> resource;
};
thread_local std::shared_ptr<Resource> ownThread;
std::vector<std::weak_ptr<Resource>> openFiles;
std::map<std::wstring, std::weak_ptr<Resource>> namedMutexes;
std::shared_ptr<Resource> currentThreadResource() {
    if (!ownThread) {
        ownThread = std::make_shared<Resource>();
        ownThread->kind = Resource::Kind::Thread;
        ownThread->started = true;
        ownThread->thread = pthread_self();
        ownThread->threadId = GetCurrentThreadId();
    }
    return ownThread;
}
std::shared_ptr<Resource> get(HANDLE h) {
    if (h == reinterpret_cast<HANDLE>(intptr_t(-2)))
        return currentThreadResource();
    if (!h || h == INVALID_HANDLE_VALUE)
        return {};
    return static_cast<MacHostHandle *>(h)->resource;
}
HANDLE handle(std::shared_ptr<Resource> r) { return new MacHostHandle{std::move(r)}; }
bool ready(Resource &r, bool consume) {
    if (r.kind == Resource::Kind::Timer && Clock::now() >= r.due) {
        r.signaled = true;
        r.due = r.period > 0 ? Clock::now() + std::chrono::milliseconds(r.period) : Clock::time_point::max();
    }
    switch (r.kind) {
    case Resource::Kind::Event:
    case Resource::Kind::Timer:
        if (!r.signaled)
            return false;
        if (consume && !r.manual)
            r.signaled = false;
        return true;
    case Resource::Kind::Semaphore:
        if (!r.count)
            return false;
        if (consume)
            --r.count;
        return true;
    case Resource::Kind::Mutex:
        if (r.owner && r.owner != GetCurrentThreadId())
            return false;
        if (!r.owner && r.fd >= 0) {
            if (flock(r.fd, LOCK_EX | LOCK_NB))
                return false;
            if (!consume)
                flock(r.fd, LOCK_UN);
        }
        if (consume) {
            r.owner = GetCurrentThreadId();
            ++r.recursion;
        }
        return true;
    case Resource::Kind::Thread:
        return r.complete;
    case Resource::Kind::File:
        return true;
    }
    return false;
}
void setFileTime(FILETIME &out, uint64_t t) { out = {DWORD(t), DWORD(t >> 32)}; }
DWORD attributes(const struct stat &s) {
    if (S_ISDIR(s.st_mode)) return FILE_ATTRIBUTE_DIRECTORY;
    if (S_ISLNK(s.st_mode)) return FILE_ATTRIBUTE_REPARSE_POINT;
    return s.st_mode & (S_IWUSR | S_IWGRP | S_IWOTH) ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_READONLY;
}
void basicInfo(uint8_t *b, const struct stat &s) {
    uint64_t t[4]{fileTicks(s.st_birthtimespec), fileTicks(s.st_atimespec), fileTicks(s.st_mtimespec),
                  fileTicks(s.st_ctimespec)};
    memcpy(b, t, 32);
    uint32_t a = attributes(s);
    memcpy(b + 32, &a, 4);
}
void networkInfo(uint8_t *b, const struct stat &s) {
    basicInfo(b, s);
    uint64_t size[2]{uint64_t(s.st_blocks) * 512, uint64_t(s.st_size)};
    memcpy(b + 32, size, 16);
    uint32_t a = attributes(s);
    memcpy(b + 48, &a, 4);
}
BOOL fail(int e) {
    SetLastError(dosError(e));
    return FALSE;
}
std::shared_ptr<Resource> openFile(const std::string &path, DWORD access, DWORD sharing, int flags,
                                   mode_t mode, bool deleteClose, NTSTATUS &status) {
    std::lock_guard lock(resourceMutex);
    const bool reads = (access & (GENERIC_READ | GENERIC_ALL | FILE_READ_DATA)) != 0,
               writes = (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0,
               del = (access & DELETE) != 0;
    for (auto it = openFiles.begin(); it != openFiles.end();) {
        auto other = it->lock();
        if (!other) {
            it = openFiles.erase(it);
            continue;
        }
        ++it;
        if (other->path != path)
            continue;
        const bool orr = (other->access & (GENERIC_READ | GENERIC_ALL | FILE_READ_DATA)) != 0,
                   ow = (other->access &
                         (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0,
                   od = (other->access & DELETE) != 0;
        if ((reads && !(other->sharing & FILE_SHARE_READ)) ||
            (writes && !(other->sharing & FILE_SHARE_WRITE)) ||
            (del && !(other->sharing & FILE_SHARE_DELETE)) || (orr && !(sharing & FILE_SHARE_READ)) ||
            (ow && !(sharing & FILE_SHARE_WRITE)) || (od && !(sharing & FILE_SHARE_DELETE))) {
            status = NTSTATUS(0xc0000043u);
            return {};
        }
    }
    const int fd = open(path.c_str(), flags, mode);
    if (fd < 0) {
        status = ntError(errno);
        SetLastError(dosError(errno));
        return {};
    }
    auto r = std::make_shared<Resource>();
    r->kind = Resource::Kind::File;
    r->fd = fd;
    r->path = path;
    r->access = access;
    r->sharing = sharing;
    r->deleteOnClose = deleteClose;
    openFiles.push_back(r);
    status = 0;
    return r;
}
} // namespace
std::string DarkMacUtf8(const wchar_t *p) {
    if (!p)
        return {};
    std::wstring_convert<std::codecvt_utf8<wchar_t>> cv;
    return cv.to_bytes(p);
}
std::wstring DarkMacWide(const char *p) {
    if (!p)
        return {};
    std::wstring_convert<std::codecvt_utf8<wchar_t>> cv;
    return cv.from_bytes(p);
}
DWORD GetLastError() { return lastError; }
void SetLastError(DWORD e) { lastError = e; }
BOOL QueryPerformanceCounter(LARGE_INTEGER *v) {
    v->QuadPart =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
    return TRUE;
}
BOOL QueryPerformanceFrequency(LARGE_INTEGER *v) {
    v->QuadPart = 1000000000;
    return TRUE;
}
ULONGLONG GetTickCount64() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}
DWORD GetCurrentThreadId() {
    uint64_t n = 0;
    pthread_threadid_np(nullptr, &n);
    return DWORD(n);
}
DWORD GetThreadId(HANDLE h) {
    if (h == GetCurrentThread()) return GetCurrentThreadId();
    auto r = get(h);
    if (!r || r->kind != Resource::Kind::Thread) {
        SetLastError(ERROR_INVALID_HANDLE);
        return 0;
    }
    return r->threadId;
}
DWORD GetCurrentProcessId() { return DWORD(getpid()); }
HANDLE GetCurrentProcess() { return INVALID_HANDLE_VALUE; }
HANDLE GetCurrentThread() { return reinterpret_cast<HANDLE>(intptr_t(-2)); }
void Sleep(DWORD ms) { SleepEx(ms, FALSE); }
BOOL SwitchToThread() {
    std::this_thread::yield();
    return TRUE;
}
[[noreturn]] void ExitProcess(UINT code) { std::exit(int(code)); }
void InitializeCriticalSection(CRITICAL_SECTION *) {}
void DeleteCriticalSection(CRITICAL_SECTION *) {}
void EnterCriticalSection(CRITICAL_SECTION *p) {
    p->mutex.lock();
    ++p->RecursionCount;
}
void LeaveCriticalSection(CRITICAL_SECTION *p) {
    --p->RecursionCount;
    p->mutex.unlock();
}
BOOL TryEnterCriticalSection(CRITICAL_SECTION *p) {
    if (!p->mutex.try_lock())
        return FALSE;
    ++p->RecursionCount;
    return TRUE;
}
HANDLE CreateEventW(void *, BOOL m, BOOL initial, const wchar_t *) {
    auto r = std::make_shared<Resource>();
    r->manual = m;
    r->signaled = initial;
    return handle(r);
}
BOOL SetEvent(HANDLE h) {
    auto r = get(h);
    if (!r)
        return fail(EBADF);
    {
        std::lock_guard lock(resourceMutex);
        r->signaled = true;
    }
    resourceChanged.notify_all();
    return TRUE;
}
BOOL ResetEvent(HANDLE h) {
    auto r = get(h);
    if (!r)
        return fail(EBADF);
    std::lock_guard lock(resourceMutex);
    r->signaled = false;
    return TRUE;
}
HANDLE CreateSemaphoreW(void *, LONG initial, LONG maximum, const wchar_t *) {
    if (initial < 0 || maximum <= 0 || initial > maximum) {
        fail(EINVAL);
        return nullptr;
    }
    auto r = std::make_shared<Resource>();
    r->kind = Resource::Kind::Semaphore;
    r->count = initial;
    r->maximum = maximum;
    return handle(r);
}
BOOL ReleaseSemaphore(HANDLE h, LONG count, LONG *previous) {
    auto r = get(h);
    if (!r || count < 1)
        return fail(EINVAL);
    {
        std::lock_guard lock(resourceMutex);
        if (r->count + count > r->maximum)
            return fail(EINVAL);
        if (previous)
            *previous = LONG(r->count);
        r->count += count;
    }
    resourceChanged.notify_all();
    return TRUE;
}
HANDLE CreateMutexW(void *, BOOL owned, const wchar_t *name) {
    std::lock_guard lock(resourceMutex);
    if (name && *name) {
        auto found = namedMutexes.find(name);
        if (found != namedMutexes.end())
            if (auto existing = found->second.lock()) {
                SetLastError(ERROR_ALREADY_EXISTS);
                return handle(existing);
            }
    }
    auto r = std::make_shared<Resource>();
    r->kind = Resource::Kind::Mutex;
    if (name && *name) {
        const auto path = std::filesystem::temp_directory_path() /
                          ("darkrecomp-mutex-" + std::to_string(std::hash<std::wstring>{}(name)));
        r->fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (r->fd < 0) {
            fail(errno);
            return nullptr;
        }
        namedMutexes[name] = r;
    }
    if (owned) {
        if (r->fd >= 0 && flock(r->fd, LOCK_EX)) {
            fail(errno);
            return nullptr;
        }
        r->owner = GetCurrentThreadId();
        r->recursion = 1;
    }
    SetLastError(ERROR_SUCCESS);
    return handle(r);
}
BOOL ReleaseMutex(HANDLE h) {
    auto r = get(h);
    if (!r)
        return fail(EBADF);
    {
        std::lock_guard lock(resourceMutex);
        if (r->owner != GetCurrentThreadId() || !r->recursion)
            return fail(EPERM);
        if (!--r->recursion) {
            r->owner = 0;
            if (r->fd >= 0)
                flock(r->fd, LOCK_UN);
        }
    }
    resourceChanged.notify_all();
    return TRUE;
}
DWORD WaitForMultipleObjectsEx(DWORD count, const HANDLE *objects, BOOL all, DWORD ms, BOOL alertable) {
    if (!count || count > 64)
        return WAIT_FAILED;
    std::vector<std::shared_ptr<Resource>> rs;
    for (DWORD i = 0; i < count; ++i) {
        auto r = get(objects[i]);
        if (!r)
            return WAIT_FAILED;
        rs.push_back(r);
    }
    const auto deadline =
        ms == INFINITE ? Clock::time_point::max() : Clock::now() + std::chrono::milliseconds(ms);
    auto own = currentThreadResource();
    std::unique_lock lock(resourceMutex);
    for (;;) {
        if (alertable && !own->apcs.empty()) {
            auto apcs = std::move(own->apcs);
            own->apcs.clear();
            lock.unlock();
            for (auto [fn, arg] : apcs)
                fn(arg);
            return WAIT_IO_COMPLETION;
        }
        if (all) {
            bool ok = true;
            for (auto &r : rs)
                if (!ready(*r, false)) {
                    ok = false;
                    break;
                }
            if (ok) {
                for (auto &r : rs)
                    ready(*r, true);
                return WAIT_OBJECT_0;
            }
        } else
            for (DWORD i = 0; i < count; ++i)
                if (ready(*rs[i], true))
                    return WAIT_OBJECT_0 + i;
        if (Clock::now() >= deadline)
            return WAIT_TIMEOUT;
        auto until = deadline;
        for (auto &r : rs) {
            if (r->kind == Resource::Kind::Timer)
                until = std::min(until, r->due);
            if (r->kind == Resource::Kind::Mutex && r->fd >= 0)
                until = std::min(until, Clock::now() + std::chrono::milliseconds(2));
        }
        if (until == Clock::time_point::max())
            resourceChanged.wait(lock);
        else
            resourceChanged.wait_until(lock, until);
    }
}
DWORD WaitForMultipleObjects(DWORD n, const HANDLE *h, BOOL a, DWORD t) {
    return WaitForMultipleObjectsEx(n, h, a, t, FALSE);
}
DWORD WaitForSingleObjectEx(HANDLE h, DWORD t, BOOL a) {
    return WaitForMultipleObjectsEx(1, &h, FALSE, t, a);
}
DWORD WaitForSingleObject(HANDLE h, DWORD t) { return WaitForSingleObjectEx(h, t, FALSE); }
DWORD SleepEx(DWORD ms, BOOL alertable) {
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    DWORD r = WaitForSingleObjectEx(event, ms, alertable);
    CloseHandle(event);
    return r == WAIT_IO_COMPLETION ? r : 0;
}
BOOL CloseHandle(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE || h == GetCurrentThread())
        return fail(EBADF);
    delete static_cast<MacHostHandle *>(h);
    return TRUE;
}
BOOL DuplicateHandle(HANDLE, HANDLE source, HANDLE, HANDLE *out, DWORD, BOOL, DWORD) {
    auto r = get(source);
    if (!r)
        return fail(EBADF);
    *out = handle(r);
    return TRUE;
}
HANDLE CreateThread(void *, size_t stack, LPTHREAD_START_ROUTINE entry, void *arg, DWORD flags, DWORD *id) {
    auto r = std::make_shared<Resource>();
    r->kind = Resource::Kind::Thread;
    r->suspendCount = (flags & CREATE_SUSPENDED) ? 1 : 0;
    struct Start {
        std::shared_ptr<Resource> r;
        LPTHREAD_START_ROUTINE fn;
        void *arg;
    };
    auto *start = new Start{r, entry, arg};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr,
                              std::max(stack ? stack : size_t(64) * 1024 * 1024, size_t(PTHREAD_STACK_MIN)));
    int e = pthread_create(
        &r->thread, &attr,
        [](void *raw) -> void * {
            std::unique_ptr<Start> s(static_cast<Start *>(raw));
            ownThread = s->r;
            {
                std::unique_lock lock(resourceMutex);
                s->r->threadId = GetCurrentThreadId();
                s->r->started = true;
                resourceChanged.notify_all();
                resourceChanged.wait(lock, [&] { return s->r->suspendCount == 0; });
            }
            DWORD result = s->fn(s->arg);
            {
                std::lock_guard lock(resourceMutex);
                s->r->exitCode = result;
                s->r->complete = true;
            }
            resourceChanged.notify_all();
            ownThread.reset();
            return nullptr;
        },
        start);
    pthread_attr_destroy(&attr);
    if (e) {
        delete start;
        fail(e);
        return nullptr;
    }
    {
        std::unique_lock lock(resourceMutex);
        resourceChanged.wait(lock, [&] { return r->started; });
        if (id)
            *id = r->threadId;
    }
    return handle(r);
}
DWORD ResumeThread(HANDLE h) {
    auto r = get(h);
    if (!r || r->kind != Resource::Kind::Thread)
        return DWORD(-1);
    std::lock_guard lock(resourceMutex);
    const DWORD previous = r->suspendCount;
    if (previous && !--r->suspendCount) {
        if (r->machSuspended) {
            if (thread_resume(pthread_mach_thread_np(r->thread)) != KERN_SUCCESS) {
                ++r->suspendCount;
                return DWORD(-1);
            }
            r->machSuspended = false;
        }
        resourceChanged.notify_all();
    }
    return previous;
}
DWORD SuspendThread(HANDLE h) {
    auto r = get(h);
    if (!r || r->kind != Resource::Kind::Thread)
        return DWORD(-1);
    std::unique_lock lock(resourceMutex);
    const DWORD previous = r->suspendCount;
    if (pthread_equal(r->thread, pthread_self())) {
        // Mach cannot suspend this thread while it owns a runtime lock: its
        // matching ResumeThread needs that same lock. Park cooperatively at
        // this explicit guest boundary, releasing the lock while suspended.
        ++r->suspendCount;
        resourceChanged.wait(lock, [&] { return r->suspendCount == 0; });
        return previous;
    }
    if (!previous) {
        if (thread_suspend(pthread_mach_thread_np(r->thread)) != KERN_SUCCESS)
            return DWORD(-1);
        r->machSuspended = true;
    }
    ++r->suspendCount;
    return previous;
}
BOOL GetExitCodeThread(HANDLE h, DWORD *code) {
    auto r = get(h);
    if (!r)
        return fail(EBADF);
    std::lock_guard lock(resourceMutex);
    *code = r->exitCode;
    return TRUE;
}
BOOL SetThreadPriority(HANDLE h, int p) {
    auto r = get(h);
    if (!r)
        return fail(EBADF);
    qos_class_t qos = p > 0   ? QOS_CLASS_USER_INTERACTIVE
                      : p < 0 ? QOS_CLASS_UTILITY
                              : QOS_CLASS_USER_INITIATED;
    if (pthread_equal(r->thread, pthread_self()))
        return pthread_set_qos_class_self_np(qos, 0) == 0;
    thread_precedence_policy_data_t policy{p};
    const auto result =
        thread_policy_set(pthread_mach_thread_np(r->thread), THREAD_PRECEDENCE_POLICY,
                          reinterpret_cast<thread_policy_t>(&policy), THREAD_PRECEDENCE_POLICY_COUNT);
    if (result != KERN_SUCCESS) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    return TRUE;
}
DWORD_PTR SetThreadAffinityMask(HANDLE h, DWORD_PTR mask) {
    auto r = get(h);
    if (!r || !mask) {
        fail(EINVAL);
        return 0;
    }
    auto old = r->affinity;
    r->affinity = mask;
    thread_affinity_policy_data_t policy{int(std::countr_zero(mask) + 1)};
    thread_policy_set(pthread_mach_thread_np(r->thread), THREAD_AFFINITY_POLICY,
                      reinterpret_cast<thread_policy_t>(&policy), THREAD_AFFINITY_POLICY_COUNT);
    return old;
}
BOOL GetProcessAffinityMask(HANDLE, DWORD_PTR *a, DWORD_PTR *s) {
    unsigned n = unsigned(sysconf(_SC_NPROCESSORS_ONLN));
    *a = *s = n >= sizeof(uintptr_t) * 8 ? ~uintptr_t(0) : (uintptr_t(1) << n) - 1;
    return TRUE;
}
BOOL GetThreadGroupAffinity(HANDLE h, GROUP_AFFINITY *out) {
    auto r = get(h);
    if (!r)
        return FALSE;
    *out = {r->affinity, 0, {0, 0, 0}};
    return TRUE;
}
BOOL QueryThreadCycleTime(HANDLE h, ULONGLONG *cycles) {
    auto r = get(h);
    if (!r)
        return FALSE;
    thread_basic_info_data_t info{};
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(pthread_mach_thread_np(r->thread), THREAD_BASIC_INFO,
                    reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS)
        return FALSE;
    *cycles = (uint64_t(info.user_time.seconds) + info.system_time.seconds) * 1000000000 +
              (uint64_t(info.user_time.microseconds) + info.system_time.microseconds) * 1000;
    return TRUE;
}
DWORD QueueUserAPC(PAPCFUNC fn, HANDLE h, ULONG_PTR arg) {
    auto r = get(h);
    if (!r)
        return 0;
    {
        std::lock_guard lock(resourceMutex);
        r->apcs.emplace_back(fn, arg);
    }
    resourceChanged.notify_all();
    return 1;
}
BOOL GetSystemCpuSetInformation(PSYSTEM_CPU_SET_INFORMATION p, ULONG size, ULONG *returned, HANDLE, ULONG) {
    unsigned n = unsigned(sysconf(_SC_NPROCESSORS_ONLN));
    *returned = ULONG(n * sizeof(*p));
    if (!p || size < *returned)
        return fail(ENOBUFS);
    for (unsigned i = 0; i < n; ++i) {
        p[i] = {};
        p[i].Size = sizeof(*p);
        p[i].Type = CpuSetInformation;
        p[i].CpuSet.Id = i;
        p[i].CpuSet.LogicalProcessorIndex = BYTE(i);
        p[i].CpuSet.CoreIndex = BYTE(i);
        p[i].CpuSet.EfficiencyClass = 1;
    }
    return TRUE;
}
HANDLE CreateWaitableTimerExW(void *, const wchar_t *, DWORD flags, DWORD) {
    auto r = std::make_shared<Resource>();
    r->kind = Resource::Kind::Timer;
    r->manual = flags & CREATE_WAITABLE_TIMER_MANUAL_RESET;
    return handle(r);
}
BOOL SetWaitableTimer(HANDLE h, const LARGE_INTEGER *due, LONG period, void *, void *, BOOL) {
    auto r = get(h);
    if (!r)
        return FALSE;
    int64_t delay;
    if (due->QuadPart <= 0)
        delay = -(due->QuadPart + 1) + 1;
    else {
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        uint64_t n = (uint64_t(now.dwHighDateTime) << 32) | now.dwLowDateTime;
        delay = due->QuadPart > int64_t(n) ? due->QuadPart - int64_t(n) : 0;
    }
    {
        std::lock_guard lock(resourceMutex);
        r->signaled = false;
        r->due = Clock::now() + std::chrono::nanoseconds(delay * 100);
        r->period = period;
    }
    resourceChanged.notify_all();
    return TRUE;
}
BOOL CancelWaitableTimer(HANDLE h) {
    auto r = get(h);
    if (!r)
        return FALSE;
    std::lock_guard lock(resourceMutex);
    r->due = Clock::time_point::max();
    r->signaled = false;
    return TRUE;
}
namespace {
struct Region {
    uintptr_t end, allocation;
    DWORD state, protect;
};
std::shared_mutex memoryMutex;
struct GuestReadSpan {
    uintptr_t begin;
    const Region *region;
};
struct GuestReadLeaseState {
    unsigned depth = 0, spanCount = 0, nextSpan = 0;
    bool cacheTrackedSpans = false;
    std::array<GuestReadSpan, 4> spans{};
};
thread_local GuestReadLeaseState guestReadLease;
std::map<uintptr_t, Region> regions;
std::map<uintptr_t, size_t> reservations;
constexpr size_t guestPage = 4096;
uintptr_t alignDown(uintptr_t p, size_t a) { return p & ~(a - 1); }
uintptr_t alignUp(uintptr_t p, size_t a) { return (p + a - 1) & ~(a - 1); }
int posixProtection(DWORD p) {
    if (p & PAGE_NOACCESS)
        return PROT_NONE;
    int r = PROT_READ;
    if (p & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
        r |= PROT_WRITE;
    if (p & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
        r |= PROT_EXEC;
    return r;
}
void splitRegion(uintptr_t at) {
    auto it = regions.upper_bound(at);
    if (it == regions.begin())
        return;
    --it;
    if (at > it->first && at < it->second.end) {
        auto copy = it->second;
        it->second.end = at;
        regions.emplace(at, copy);
    }
}
bool updateMemory(uintptr_t begin, uintptr_t end, DWORD state, DWORD protect) {
    splitRegion(begin);
    splitRegion(end);
    auto it = regions.lower_bound(begin);
    if (it == regions.end() || it->first != begin)
        return false;
    uintptr_t cursor = begin;
    for (; it != regions.end() && it->first < end; ++it) {
        if (it->first != cursor)
            return false;
        it->second.state = state;
        it->second.protect = protect;
        cursor = it->second.end;
    }
    return cursor == end;
}
BOOL applyHostProtection(uintptr_t begin, uintptr_t end) {
    const size_t page = size_t(getpagesize());
    for (auto p = alignDown(begin, page), last = alignUp(end, page); p < last; p += page) {
        int protection = 0;
        auto it = regions.upper_bound(p);
        if (it != regions.begin())
            --it;
        for (; it != regions.end() && it->first < p + page; ++it)
            if (it->second.end > p && it->second.state == MEM_COMMIT)
                protection |= posixProtection(it->second.protect);
        if (mprotect(reinterpret_cast<void *>(p), page, protection))
            return fail(errno);
    }
    return TRUE;
}
} // namespace
DarkMacGuestMemoryReadLease::DarkMacGuestMemoryReadLease(bool enabled, bool cacheTrackedSpans) {
    if (!enabled)
        return;
    if (!guestReadLease.depth) {
        memoryMutex.lock_shared();
        guestReadLease.spanCount = guestReadLease.nextSpan = 0;
        guestReadLease.cacheTrackedSpans = cacheTrackedSpans;
    }
    ++guestReadLease.depth;
    owner_ = &guestReadLease;
}
DarkMacGuestMemoryReadLease::~DarkMacGuestMemoryReadLease() noexcept {
    if (!owner_)
        return;
    // A lease cannot transfer its lock to another thread, even indirectly
    // through heap ownership. Diagnose misuse instead of unlocking its mutex.
    if (owner_ != &guestReadLease || !guestReadLease.depth)
        std::terminate();
    if (!--guestReadLease.depth) {
        // Invalidate every node reference before an exclusive writer can
        // split, change or erase it. Nothing is cached between outer leases.
        if (guestReadLease.cacheTrackedSpans)
            guestReadLease.spans = {};
        guestReadLease.spanCount = guestReadLease.nextSpan = 0;
        guestReadLease.cacheTrackedSpans = false;
        memoryMutex.unlock_shared();
    }
}
bool DarkMacBatchGuestReadsEnabled() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_MAC_BATCH_GUEST_READS");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}
bool DarkMacGuestReadSpanCacheEnabled() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_MAC_GUEST_READ_SPAN_CACHE");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}
unsigned DarkMacGuestReadCachedSpanCount() noexcept {
    return guestReadLease.depth ? guestReadLease.spanCount : 0;
}
bool DarkMacExtraMetadataLeasesEnabled() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_MAC_EXTRA_METADATA_LEASES");
        return value && std::strcmp(value, "1") == 0 && DarkMacBatchGuestReadsEnabled();
    }();
    return enabled;
}
bool DarkMacStoredDrawIntoEnabled() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_MAC_STORED_DRAW_INTO");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}
bool DarkMacFixedSmallGuestCopiesEnabled() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_MAC_FIXED_SMALL_GUEST_COPIES");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}
bool DarkMacCachedFullReadWrapperEnabled() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_MAC_CACHED_FULL_READ_WRAPPER");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}
void *VirtualAlloc(void *pointer, size_t bytes, DWORD flags, DWORD protection) {
    if (!bytes)
        return nullptr;
    std::lock_guard lock(memoryMutex);
    uintptr_t begin = alignDown(uintptr_t(pointer), guestPage),
              end = alignUp(uintptr_t(pointer) + bytes, guestPage);
    if (flags & MEM_RESERVE) {
        size_t size = pointer ? end - begin : alignUp(bytes, size_t(getpagesize()));
        void *p = mmap(pointer, size, (flags & MEM_COMMIT) ? posixProtection(protection) : PROT_NONE,
                       MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) {
            fail(errno);
            return nullptr;
        }
        begin = uintptr_t(p);
        end = begin + size;
        regions[begin] = {end, begin, (flags & MEM_COMMIT) ? MEM_COMMIT : MEM_RESERVE,
                          (flags & MEM_COMMIT) ? protection : PAGE_NOACCESS};
        reservations[begin] = size;
        return p;
    }
    if (!(flags & MEM_COMMIT) || !pointer || !updateMemory(begin, end, MEM_COMMIT, protection))
        return nullptr;
    if (!applyHostProtection(begin, end))
        return nullptr;
    return pointer;
}
BOOL VirtualFree(void *p, size_t bytes, DWORD flags) {
    std::lock_guard lock(memoryMutex);
    uintptr_t begin = uintptr_t(p);
    if (flags & MEM_RELEASE) {
        auto found = reservations.find(begin);
        if (found == reservations.end())
            return fail(EINVAL);
        if (munmap(p, found->second))
            return fail(errno);
        const uintptr_t end = begin + found->second;
        for (auto it = regions.lower_bound(begin); it != regions.end() && it->first < end;)
            it = regions.erase(it);
        reservations.erase(found);
        return TRUE;
    }
    uintptr_t end = alignUp(begin + bytes, guestPage);
    begin = alignDown(begin, guestPage);
    if (!(flags & MEM_DECOMMIT) || !updateMemory(begin, end, MEM_RESERVE, PAGE_NOACCESS))
        return fail(EINVAL);
    return applyHostProtection(begin, end);
}
BOOL VirtualProtect(void *p, size_t bytes, DWORD protection, DWORD *previous) {
    if (!p || !bytes)
        return fail(EINVAL);
    std::lock_guard lock(memoryMutex);
    uintptr_t begin = alignDown(uintptr_t(p), guestPage), end = alignUp(uintptr_t(p) + bytes, guestPage);
    auto it = regions.upper_bound(begin);
    if (it == regions.begin())
        return fail(EINVAL);
    --it;
    if (it->second.end <= begin)
        return fail(EINVAL);
    if (previous)
        *previous = it->second.protect;
    if (!updateMemory(begin, end, MEM_COMMIT, protection))
        return fail(EINVAL);
    return applyHostProtection(begin, end);
}
size_t VirtualQuery(const void *p, MEMORY_BASIC_INFORMATION *out, size_t size) {
    if (!out || size < sizeof(*out))
        return 0;
    uintptr_t at = uintptr_t(p);
    {
        std::shared_lock lock(memoryMutex, std::defer_lock);
        if (!guestReadLease.depth)
            lock.lock();
        auto it = regions.upper_bound(at);
        if (it != regions.begin()) {
            --it;
            if (it->second.end > at) {
                uintptr_t first = it->first, last = it->second.end;
                const auto r = it->second;
                auto next = std::next(it);
                while (next != regions.end() && next->first == last &&
                       next->second.allocation == r.allocation && next->second.state == r.state &&
                       next->second.protect == r.protect) {
                    last = next->second.end;
                    ++next;
                }
                *out = {reinterpret_cast<void *>(first),
                        reinterpret_cast<void *>(r.allocation),
                        PAGE_NOACCESS,
                        last - first,
                        r.state,
                        r.protect,
                        MEM_PRIVATE};
                return sizeof(*out);
            }
        }
    }
    mach_vm_address_t address = at;
    mach_vm_size_t length = 0;
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    kern_return_t k = mach_vm_region(mach_task_self(), &address, &length, VM_REGION_BASIC_INFO_64,
                                     reinterpret_cast<vm_region_info_t>(&info), &count, &object);
    if (object)
        mach_port_deallocate(mach_task_self(), object);
    if (k != KERN_SUCCESS || address > at)
        return 0;
    DWORD protect = info.protection & VM_PROT_WRITE  ? PAGE_READWRITE
                    : info.protection & VM_PROT_READ ? PAGE_READONLY
                                                     : PAGE_NOACCESS;
    *out = {reinterpret_cast<void *>(address),
            reinterpret_cast<void *>(address),
            protect,
            size_t(length),
            MEM_COMMIT,
            protect,
            MEM_PRIVATE};
    return sizeof(*out);
}
namespace {
__attribute__((noinline)) bool readGuestMemoryGeneric(uint8_t *base, uint64_t address, void *output, size_t size) noexcept {
    constexpr uint64_t guestEnd = 0x100000000ull;
    if (!base || !output || address >= guestEnd || size > guestEnd - address)
        return false;
    auto *destination = static_cast<uint8_t *>(output);
    const bool fixedSmallCopies = DarkMacFixedSmallGuestCopiesEnabled();
    // Every change to our logical protections and their host VM mappings takes
    // the exclusive lock. Keep it shared from validation through the copy, so
    // a concurrent protect/decommit/release cannot invalidate a checked page.
    // Readers can copy independent snapshots concurrently.
    std::shared_lock lock(memoryMutex, std::defer_lock);
    if (!guestReadLease.depth)
        lock.lock();
    const bool cacheSpans = guestReadLease.depth && guestReadLease.cacheTrackedSpans;
    while (size) {
        // At FFFFF000 the biased E view ends and identity addressing resumes.
        // A read crossing either edge must translate each side independently.
        const uint64_t boundary = address < 0xe0000000ull   ? 0xe0000000ull
                                  : address < 0xfffff000ull ? 0xfffff000ull
                                                           : guestEnd;
        const auto *input = DarkMacGuestPointer(base, uint32_t(address));
        const auto pointer = reinterpret_cast<uintptr_t>(input);
        size_t count = std::min(size, size_t(boundary - address));
        const Region *tracked = nullptr;
        if (cacheSpans) {
            // Canonical host intervals preserve independently protected C
            // aliases. E has already received its original A-view bias above.
            for (unsigned i = 0; i < guestReadLease.spanCount; ++i) {
                const auto &span = guestReadLease.spans[i];
                if (pointer >= span.begin && pointer < span.region->end) {
                    tracked = span.region;
                    break;
                }
            }
        }
        auto next = regions.end();
        uintptr_t trackedBegin = 0;
        const bool cached = tracked != nullptr;
        if (!tracked) {
            next = regions.upper_bound(pointer);
            auto region = next;
            if (region != regions.begin()) {
                --region;
                if (pointer < region->second.end) {
                    tracked = &region->second;
                    trackedBegin = region->first;
                }
            }
        }
        if (tracked) {
            const auto &r = *tracked;
            const auto protection = r.protect & 0xff;
            if (r.state != MEM_COMMIT || (r.protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
                (protection != PAGE_READONLY && protection != PAGE_READWRITE &&
                 protection != PAGE_WRITECOPY && protection != PAGE_EXECUTE_READ &&
                 protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY))
                return false;
            if (cacheSpans && !cached) {
                // Cache one exact immutable map node only after its normal
                // readability predicate succeeds. Repeat that predicate on
                // hits too; never merge adjacent nodes or cache a fallback.
                unsigned slot;
                if (guestReadLease.spanCount < guestReadLease.spans.size())
                    slot = guestReadLease.spanCount++;
                else {
                    slot = guestReadLease.nextSpan;
                    guestReadLease.nextSpan = (slot + 1) % guestReadLease.spans.size();
                }
                guestReadLease.spans[slot] = {trackedBegin, tracked};
            }
            // Inspect only the intervals touched by this read. VirtualQuery's
            // forward scan of all equivalent intervals is unnecessary here.
            count = std::min(count, size_t(r.end - pointer));
            if (fixedSmallCopies) {
                // Both pointers may be unaligned. Constant-sized memcpy keeps
                // byte/alias semantics while allowing native load/store pairs.
                // This dispatch follows every original per-segment guard.
                switch (count) {
                case 1: std::memcpy(destination, input, 1); break;
                case 2: std::memcpy(destination, input, 2); break;
                case 4: std::memcpy(destination, input, 4); break;
                case 8: std::memcpy(destination, input, 8); break;
                default: std::memcpy(destination, input, count); break;
                }
            } else
                std::memcpy(destination, input, count);
        } else {
            // Tests and auxiliary callers can supply ordinary host storage.
            // Its lifetime is not governed by memoryMutex, so retain Mach's
            // fault-safe copy. Stop before any tracked interval to preserve
            // its finer 4 KiB logical protections on 16 KiB host pages.
            if (next != regions.end())
                count = std::min(count, size_t(next->first - pointer));
            mach_vm_size_t copied = 0;
            if (mach_vm_read_overwrite(mach_task_self(), mach_vm_address_t(pointer), count,
                                      reinterpret_cast<mach_vm_address_t>(destination), &copied) != KERN_SUCCESS ||
                copied != count)
                return false;
        }
        address += count;
        destination += count;
        size -= count;
    }
    return true;
}
} // namespace

bool DarkMacReadGuestMemory(uint8_t *base, uint64_t address, void *output, size_t size) noexcept {
    if (!DarkMacCachedFullReadWrapperEnabled())
        return readGuestMemoryGeneric(base, address, output, size);
    constexpr uint64_t guestEnd = 0x100000000ull;
    // Eligibility never changes output or cache state. Even invalid/empty
    // requests delegate, preserving the original generic error/lock behavior.
    if (!base || !output || address >= guestEnd || !size || size > guestEnd - address)
        return readGuestMemoryGeneric(base, address, output, size);
    const auto &lease = guestReadLease;
    if (!lease.depth || !lease.cacheTrackedSpans || !lease.spanCount)
        return readGuestMemoryGeneric(base, address, output, size);
    const uint64_t boundary = address < 0xe0000000ull   ? 0xe0000000ull
                              : address < 0xfffff000ull ? 0xfffff000ull
                                                       : guestEnd;
    if (size > boundary - address)
        return readGuestMemoryGeneric(base, address, output, size);
    const auto *input = DarkMacGuestPointer(base, uint32_t(address));
    const auto pointer = reinterpret_cast<uintptr_t>(input);
    for (unsigned i = 0; i < lease.spanCount; ++i) {
        const auto &span = lease.spans[i];
        if (pointer < span.begin || pointer >= span.region->end)
            continue;
        const auto &r = *span.region;
        if (size > r.end - pointer)
            break;
        // Repeat the generic readability predicate on every hit. The outer
        // lease keeps the exact map node alive; it does not cache guest bytes.
        const auto protection = r.protect & 0xff;
        if (r.state != MEM_COMMIT || (r.protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
            (protection != PAGE_READONLY && protection != PAGE_READWRITE &&
             protection != PAGE_WRITECOPY && protection != PAGE_EXECUTE_READ &&
             protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY))
            break;
        // Keep this an ordinary fresh copy. The independent small-copy
        // experiment's width dispatch remains in the preserved generic body.
        std::memcpy(output, input, size);
        return true;
    }
    // Partial/missing spans retain generic segment ordering, including bytes
    // copied before a later guard failure and the untracked Mach fallback.
    return readGuestMemoryGeneric(base, address, output, size);
}
BOOL K32QueryWorkingSetEx(HANDLE, void *p, DWORD bytes) {
    auto *entries = static_cast<PSAPI_WORKING_SET_EX_INFORMATION *>(p);
    for (size_t i = 0; i < bytes / sizeof(*entries); ++i) {
        MEMORY_BASIC_INFORMATION info{};
        entries[i].VirtualAttributes = {};
        if (VirtualQuery(entries[i].VirtualAddress, &info, sizeof(info))) {
            entries[i].VirtualAttributes.Valid = info.State == MEM_COMMIT;
            entries[i].VirtualAttributes.Win32Protection = info.Protect;
        }
    }
    return TRUE;
}
DWORD GetFileAttributesW(const char *path) {
    struct stat s{};
    if (lstat(nativePath(path).c_str(), &s)) {
        fail(errno);
        return INVALID_FILE_ATTRIBUTES;
    }
    return attributes(s);
}
DWORD GetFileAttributesW(const wchar_t *path) { return GetFileAttributesW(DarkMacUtf8(path).c_str()); }
HANDLE CreateFileW(const char *p, DWORD access, DWORD sharing, void *, DWORD disposition, DWORD flags,
                   HANDLE) {
    bool write = access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA);
    int f = write ? ((access & (GENERIC_READ | GENERIC_ALL | FILE_READ_DATA)) ? O_RDWR : O_WRONLY) : O_RDONLY;
    switch (disposition) {
    case CREATE_NEW:
        f |= O_CREAT | O_EXCL;
        break;
    case CREATE_ALWAYS:
        f |= O_CREAT | O_TRUNC;
        break;
    case OPEN_ALWAYS:
        f |= O_CREAT;
        break;
    case TRUNCATE_EXISTING:
        f |= O_TRUNC;
        break;
    case OPEN_EXISTING:
        break;
    default:
        fail(EINVAL);
        return INVALID_HANDLE_VALUE;
    }
    if (flags & FILE_FLAG_OPEN_REPARSE_POINT)
        f |= O_NOFOLLOW;
    NTSTATUS status;
    auto r = openFile(nativePath(p), access, sharing, f, 0600, flags & FILE_FLAG_DELETE_ON_CLOSE, status);
    if (!r)
        return INVALID_HANDLE_VALUE;
    return handle(r);
}
HANDLE CreateFileW(const wchar_t *p, DWORD a, DWORD s, void *x, DWORD d, DWORD f, HANDLE t) {
    return CreateFileW(DarkMacUtf8(p).c_str(), a, s, x, d, f, t);
}
BOOL ReadFile(HANDLE h, void *p, DWORD n, DWORD *done, void *) {
    auto r = get(h);
    if (!r || r->fd < 0)
        return fail(EBADF);
    ssize_t count;
    do {
        count = read(r->fd, p, n);
    } while (count < 0 && errno == EINTR);
    if (count < 0)
        return fail(errno);
    if (done)
        *done = DWORD(count);
    return TRUE;
}
BOOL WriteFile(HANDLE h, const void *p, DWORD n, DWORD *done, void *) {
    auto r = get(h);
    if (!r || r->fd < 0)
        return fail(EBADF);
    size_t total = 0;
    while (total < n) {
        ssize_t count = write(r->fd, static_cast<const uint8_t *>(p) + total, n - total);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return fail(errno);
        total += size_t(count);
    }
    if (done)
        *done = DWORD(total);
    return TRUE;
}
BOOL FlushFileBuffers(HANDLE h) {
    auto r = get(h);
    return r && r->fd >= 0 && fsync(r->fd) == 0 ? TRUE : fail(errno);
}
BOOL SetFilePointerEx(HANDLE h, LARGE_INTEGER offset, LARGE_INTEGER *result, DWORD origin) {
    auto r = get(h);
    if (!r || origin > 2)
        return fail(EINVAL);
    auto p = lseek(r->fd, offset.QuadPart,
                   origin == FILE_BEGIN     ? SEEK_SET
                   : origin == FILE_CURRENT ? SEEK_CUR
                                            : SEEK_END);
    if (p < 0)
        return fail(errno);
    if (result)
        result->QuadPart = p;
    return TRUE;
}
BOOL SetEndOfFile(HANDLE h) {
    auto r = get(h);
    if (!r)
        return fail(EBADF);
    off_t at = lseek(r->fd, 0, SEEK_CUR);
    return at >= 0 && ftruncate(r->fd, at) == 0 ? TRUE : fail(errno);
}
BOOL GetFileInformationByHandle(HANDLE h, BY_HANDLE_FILE_INFORMATION *out) {
    auto r = get(h);
    struct stat s;
    if (!r || fstat(r->fd, &s))
        return fail(errno);
    *out = {};
    out->dwFileAttributes = attributes(s);
    setFileTime(out->ftCreationTime, fileTicks(s.st_birthtimespec));
    setFileTime(out->ftLastAccessTime, fileTicks(s.st_atimespec));
    setFileTime(out->ftLastWriteTime, fileTicks(s.st_mtimespec));
    out->nFileSizeHigh = DWORD(uint64_t(s.st_size) >> 32);
    out->nFileSizeLow = DWORD(s.st_size);
    out->nNumberOfLinks = DWORD(s.st_nlink);
    out->nFileIndexHigh = DWORD(uint64_t(s.st_ino) >> 32);
    out->nFileIndexLow = DWORD(s.st_ino);
    out->dwVolumeSerialNumber = DWORD(s.st_dev);
    return TRUE;
}
BOOL DeleteFileW(const char *p) { return unlink(nativePath(p).c_str()) == 0 ? TRUE : fail(errno); }
BOOL DeleteFileW(const wchar_t *p) { return DeleteFileW(DarkMacUtf8(p).c_str()); }
BOOL MoveFileExW(const wchar_t *source, const char *dest, DWORD flags) {
    auto src = nativePath(source), dst = nativePath(dest);
    if (!(flags & MOVEFILE_REPLACE_EXISTING)) {
        if (link(src.c_str(), dst.c_str()))
            return fail(errno);
        if (unlink(src.c_str())) {
            int e = errno;
            unlink(dst.c_str());
            return fail(e);
        }
        return TRUE;
    }
    return rename(src.c_str(), dst.c_str()) == 0 ? TRUE : fail(errno);
}
BOOL MoveFileExW(const wchar_t *s, const wchar_t *d, DWORD f) {
    return MoveFileExW(s, DarkMacUtf8(d).c_str(), f);
}
BOOL DeviceIoControl(HANDLE h, DWORD command, void *, DWORD, void *, DWORD, DWORD *count, void *) {
    if (command != 0x900c4)
        return fail(ENOTSUP);
    auto r = get(h);
    if (!r || r->fd < 0)
        return fail(EBADF);
    if (count)
        *count = 0;
    return TRUE;
} // APFS sparse allocation is the default for ftruncate.
void GetSystemTimeAsFileTime(FILETIME *out) {
    timespec t{};
    clock_gettime(CLOCK_REALTIME, &t);
    setFileTime(*out, fileTicks(t));
}
BOOL FileTimeToSystemTime(const FILETIME *in, SYSTEMTIME *out) {
    uint64_t ticks = (uint64_t(in->dwHighDateTime) << 32) | in->dwLowDateTime;
    if (ticks < windowsEpoch)
        return FALSE;
    time_t seconds = time_t((ticks - windowsEpoch) / 10000000);
    tm t{};
    if (!gmtime_r(&seconds, &t))
        return FALSE;
    *out = {WORD(t.tm_year + 1900), WORD(t.tm_mon + 1), WORD(t.tm_wday), WORD(t.tm_mday),
            WORD(t.tm_hour),        WORD(t.tm_min),     WORD(t.tm_sec),  WORD((ticks % 10000000) / 10000)};
    return TRUE;
}
BOOL SystemTimeToFileTime(const SYSTEMTIME *in, FILETIME *out) {
    if (in->wYear < 1601 || in->wMonth < 1 || in->wMonth > 12 || in->wDay < 1 || in->wDay > 31 ||
        in->wHour > 23 || in->wMinute > 59 || in->wSecond > 59 || in->wMilliseconds > 999)
        return FALSE;
    tm t{};
    t.tm_year = in->wYear - 1900;
    t.tm_mon = in->wMonth - 1;
    t.tm_mday = in->wDay;
    t.tm_hour = in->wHour;
    t.tm_min = in->wMinute;
    t.tm_sec = in->wSecond;
    time_t seconds = timegm(&t);
    if (t.tm_year != in->wYear - 1900 || t.tm_mon != in->wMonth - 1 || t.tm_mday != in->wDay)
        return FALSE;
    uint64_t ticks = uint64_t(int64_t(seconds) + 11644473600ll) * 10000000 + in->wMilliseconds * 10000;
    setFileTime(*out, ticks);
    return TRUE;
}
DWORD GetTimeZoneInformation(TIME_ZONE_INFORMATION *out) {
    *out = {};
    time_t now = time(nullptr);
    tm local{};
    localtime_r(&now, &local);
    out->Bias = LONG(-local.tm_gmtoff / 60);
    const auto name = DarkMacWide(local.tm_zone ? local.tm_zone : "Local");
    wcsncpy(out->StandardName, name.c_str(), 31);
    wcsncpy(out->DaylightName, name.c_str(), 31);
    return local.tm_isdst ? 2 : 1;
}
DWORD GetDynamicTimeZoneInformation(DYNAMIC_TIME_ZONE_INFORMATION *out) {
    *out = {};
    return GetTimeZoneInformation(out);
}
WORD GetUserDefaultUILanguage() {
    @autoreleasepool {
        NSString *lang = NSLocale.preferredLanguages.firstObject;
        return [lang hasPrefix:@"fr"]   ? LANG_FRENCH
               : [lang hasPrefix:@"de"] ? LANG_GERMAN
               : [lang hasPrefix:@"it"] ? LANG_ITALIAN
               : [lang hasPrefix:@"es"] ? LANG_SPANISH
                                        : 9;
    }
}
DWORD GetModuleFileNameW(HMODULE, wchar_t *out, DWORD size) {
    uint32_t count = 0;
    _NSGetExecutablePath(nullptr, &count);
    std::string path(count, '\0');
    if (_NSGetExecutablePath(path.data(), &count))
        return 0;
    auto wide = DarkMacWide(path.c_str());
    if (!size)
        return 0;
    size_t n = std::min(wide.size(), size_t(size - 1));
    wmemcpy(out, wide.c_str(), n);
    out[n] = 0;
    return DWORD(n);
}
HMODULE GetModuleHandleW(const wchar_t *) { return reinterpret_cast<void *>(1); }
HMODULE LoadLibraryExW(const wchar_t *p, HANDLE, DWORD) {
    return dlopen(DarkMacUtf8(p).c_str(), RTLD_LAZY | RTLD_LOCAL);
}
BOOL FreeLibrary(HMODULE h) { return h && h != reinterpret_cast<void *>(1) ? dlclose(h) == 0 : TRUE; }
int MultiByteToWideChar(UINT, DWORD, const char *p, int n, wchar_t *out, int capacity) {
    if (!p)
        return 0;
    bool terminated = n < 0;
    std::string source(p, n < 0 ? strlen(p) : size_t(n));
    std::wstring wide;
    try {
        wide = DarkMacWide(source.c_str());
    } catch (...) {
        return 0;
    }
    if (terminated)
        wide.push_back(0);
    if (!out)
        return int(wide.size());
    if (capacity < int(wide.size()))
        return 0;
    wmemcpy(out, wide.data(), wide.size());
    return int(wide.size());
}
int WideCharToMultiByte(UINT, DWORD, const wchar_t *p, int n, char *out, int capacity, const char *, BOOL *) {
    if (!p)
        return 0;
    bool terminated = n < 0;
    std::wstring source(p, n < 0 ? wcslen(p) : size_t(n));
    std::string text;
    try {
        text = DarkMacUtf8(source.c_str());
    } catch (...) {
        return 0;
    }
    if (terminated)
        text.push_back(0);
    if (!out)
        return int(text.size());
    if (capacity < int(text.size()))
        return 0;
    memcpy(out, text.data(), text.size());
    return int(text.size());
}
DWORD GetEnvironmentVariableA(const char *name, char *out, DWORD size) {
    const char *p = getenv(name);
    if (!p)
        return 0;
    size_t n = strlen(p);
    if (n >= size)
        return DWORD(n + 1);
    if (out)
        memcpy(out, p, n + 1);
    return DWORD(n);
}
DWORD GetEnvironmentVariableW(const wchar_t *name, wchar_t *out, DWORD size) {
    const char *p = getenv(DarkMacUtf8(name).c_str());
    if (!p)
        return 0;
    auto wide = DarkMacWide(p);
    if (wide.size() >= size)
        return DWORD(wide.size() + 1);
    if (out)
        wmemcpy(out, wide.c_str(), wide.size() + 1);
    return DWORD(wide.size());
}
wchar_t *_wgetenv(const wchar_t *name) {
    thread_local std::wstring result;
    auto p = getenv(DarkMacUtf8(name).c_str());
    if (!p)
        return nullptr;
    result = DarkMacWide(p);
    return result.data();
}
namespace {
std::mutex profileMutex;
using Profile = std::map<std::wstring, std::map<std::wstring, std::wstring>>;
Profile readProfile(const std::string &file) {
    Profile p;
    std::ifstream in(file);
    std::string line;
    std::wstring section;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty() || line[0] == ';' || line[0] == '#')
            continue;
        if (line.front() == '[' && line.back() == ']') {
            section = DarkMacWide(line.substr(1, line.size() - 2).c_str());
            continue;
        }
        auto at = line.find('=');
        if (at != std::string::npos)
            p[section][DarkMacWide(line.substr(0, at).c_str())] = DarkMacWide(line.substr(at + 1).c_str());
    }
    return p;
}
} // namespace
DWORD GetPrivateProfileStringW(const wchar_t *section, const wchar_t *key, const wchar_t *fallback,
                               wchar_t *out, DWORD size, const char *file) {
    if (!size)
        return 0;
    std::lock_guard lock(profileMutex);
    auto p = readProfile(nativePath(file));
    auto s = p.find(section ? section : L"");
    std::wstring v = fallback ? fallback : L"";
    if (s != p.end()) {
        auto k = s->second.find(key ? key : L"");
        if (k != s->second.end())
            v = k->second;
    }
    size_t n = std::min(v.size(), size_t(size - 1));
    wmemcpy(out, v.data(), n);
    out[n] = 0;
    return DWORD(n);
}
DWORD GetPrivateProfileStringW(const wchar_t *s, const wchar_t *k, const wchar_t *f, wchar_t *o, DWORD n,
                               const wchar_t *file) {
    return GetPrivateProfileStringW(s, k, f, o, n, DarkMacUtf8(file).c_str());
}
BOOL WritePrivateProfileStringW(const wchar_t *section, const wchar_t *key, const wchar_t *value,
                                const char *file) {
    std::lock_guard lock(profileMutex);
    auto path = nativePath(file);
    auto p = readProfile(path);
    if (!section)
        return TRUE;
    if (!key)
        p.erase(section);
    else if (!value)
        p[section].erase(key);
    else
        p[section][key] = value;
    std::string tmp = path + ".tmp." + std::to_string(GetCurrentProcessId());
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out)
        return FALSE;
    for (auto &[s, values] : p) {
        out << '[' << DarkMacUtf8(s.c_str()) << "]\n";
        for (auto &[k, v] : values)
            out << DarkMacUtf8(k.c_str()) << '=' << DarkMacUtf8(v.c_str()) << '\n';
    }
    out.close();
    if (!out || rename(tmp.c_str(), path.c_str())) {
        unlink(tmp.c_str());
        return FALSE;
    }
    return TRUE;
}
BOOL WritePrivateProfileStringW(const wchar_t *s, const wchar_t *k, const wchar_t *v, const wchar_t *file) {
    return WritePrivateProfileStringW(s, k, v, DarkMacUtf8(file).c_str());
}
UINT MapVirtualKeyW(UINT key, UINT) { return key; }
int GetKeyNameTextW(LONG code, wchar_t *out, int size) {
    if (size < 2)
        return 0;
    UINT key = UINT(code >> 16) & 0xff;
    if (key >= 32 && key < 127) {
        out[0] = wchar_t(key);
        out[1] = 0;
        return 1;
    }
    return 0;
}
DWORD CharUpperBuffW(wchar_t *p, DWORD n) {
    for (DWORD i = 0; i < n; ++i)
        p[i] = towupper(p[i]);
    return n;
}
DWORD CharLowerBuffW(wchar_t *p, DWORD n) {
    for (DWORD i = 0; i < n; ++i)
        p[i] = towlower(p[i]);
    return n;
}
thread_local EXCEPTION_RECORD nativeException;
thread_local EXCEPTION_POINTERS nativePointers{&nativeException, nullptr};
EXCEPTION_POINTERS *GetExceptionInformation() { return &nativePointers; }
DWORD GetExceptionCode() { return nativeException.ExceptionCode; }
[[noreturn]] void RaiseException(DWORD code, DWORD flags, DWORD n, const ULONG_PTR *args) {
    nativeException = {};
    nativeException.ExceptionCode = code;
    nativeException.ExceptionFlags = flags;
    nativeException.NumberParameters = std::min(n, 15u);
    for (DWORD i = 0; i < nativeException.NumberParameters; ++i)
        nativeException.ExceptionInformation[i] = args[i];
    throw DarkMacNativeException{nativeException};
}
namespace {
NTSTATUS completeIo(IO_STATUS_BLOCK *io, NTSTATUS status, uintptr_t count = 0) {
    if (io) {
        io->Status = status;
        io->Information = count;
    }
    return status;
}
std::string objectPath(OBJECT_ATTRIBUTES *attrs) {
    if (!attrs || !attrs->ObjectName || !attrs->ObjectName->Buffer)
        return {};
    return nativePath(std::wstring(attrs->ObjectName->Buffer, attrs->ObjectName->Length / 2).c_str());
}
NTSTATUS macNtCreateFile(HANDLE *out, ACCESS_MASK access, OBJECT_ATTRIBUTES *attrs, IO_STATUS_BLOCK *io,
                         LARGE_INTEGER *, ULONG, ULONG sharing, ULONG disposition, ULONG options, void *,
                         ULONG) {
    const auto path = objectPath(attrs);
    if (path.empty())
        return completeIo(io, NTSTATUS(0xc0000033u));
    bool write = access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA);
    int f = write ? ((access & (GENERIC_READ | GENERIC_ALL | FILE_READ_DATA)) ? O_RDWR : O_WRONLY) : O_RDONLY;
    std::error_code existsError;
    const bool existed = std::filesystem::exists(path, existsError);
    switch (disposition) {
    case 0:
        f |= O_CREAT | O_TRUNC;
        break;
    case 1:
        break;
    case 2:
        f |= O_CREAT | O_EXCL;
        break;
    case 3:
        f |= O_CREAT;
        break;
    case 4:
        f |= O_TRUNC;
        break;
    case 5:
        f |= O_CREAT | O_TRUNC;
        break;
    default:
        return completeIo(io, NTSTATUS(0xc000000du));
    }
    if (options & 1) {
        if (disposition != 1 && disposition != 4) {
            if (mkdir(path.c_str(), 0700) && errno != EEXIST)
                return completeIo(io, ntError(errno));
        }
        f = O_RDONLY | O_DIRECTORY;
    }
    NTSTATUS status;
    auto r = openFile(path, access, sharing, f, 0600, options & 0x1000, status);
    if (!r)
        return completeIo(io, status);
    r->openOptions = options;
    *out = handle(r);
    return completeIo(io, 0, existed ? 1 : 2);
}
NTSTATUS macNtQueryFullAttributesFile(OBJECT_ATTRIBUTES *attrs, void *out) {
    struct stat s{};
    if (stat(objectPath(attrs).c_str(), &s))
        return ntError(errno);
    memset(out, 0, 56);
    networkInfo(static_cast<uint8_t *>(out), s);
    return 0;
}
NTSTATUS macNtReadFile(HANDLE h, HANDLE event, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *io, void *buffer,
                       ULONG bytes, LARGE_INTEGER *offset, ULONG *) {
    auto r = get(h);
    if (!r || r->fd < 0)
        return completeIo(io, NTSTATUS(0xc0000008u));
    ssize_t n;
    do {
        n = offset && offset->QuadPart >= 0 ? pread(r->fd, buffer, bytes, offset->QuadPart)
                                            : read(r->fd, buffer, bytes);
    } while (n < 0 && errno == EINTR);
    NTSTATUS status = n < 0 ? ntError(errno) : !n && bytes ? NTSTATUS(0xc0000011u) : 0;
    completeIo(io, status, n > 0 ? uintptr_t(n) : 0);
    if (event)
        SetEvent(event);
    return status;
}
NTSTATUS macNtWriteFile(HANDLE h, HANDLE event, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *io, void *buffer,
                        ULONG bytes, LARGE_INTEGER *offset, ULONG *) {
    auto r = get(h);
    if (!r || r->fd < 0)
        return completeIo(io, NTSTATUS(0xc0000008u));
    ssize_t n;
    do {
        n = offset && offset->QuadPart >= 0 ? pwrite(r->fd, buffer, bytes, offset->QuadPart)
                                            : write(r->fd, buffer, bytes);
    } while (n < 0 && errno == EINTR);
    NTSTATUS status = n < 0 ? ntError(errno) : 0;
    completeIo(io, status, n > 0 ? uintptr_t(n) : 0);
    if (event)
        SetEvent(event);
    return status;
}
NTSTATUS macNtQueryInformationFile(HANDLE h, IO_STATUS_BLOCK *io, void *output, ULONG bytes,
                                   FILE_INFORMATION_CLASS kind) {
    auto r = get(h);
    struct stat s{};
    if (!r || fstat(r->fd, &s))
        return completeIo(io, NTSTATUS(0xc0000008u));
    auto *b = static_cast<uint8_t *>(output);
    memset(b, 0, bytes);
    ULONG size = 0;
    switch (kind) {
    case 4:
        size = 40;
        if (bytes >= size)
            basicInfo(b, s);
        break;
    case 5:
        size = 24;
        if (bytes >= size) {
            uint64_t v[2]{uint64_t(s.st_blocks) * 512, uint64_t(s.st_size)};
            memcpy(b, v, 16);
            uint32_t links = uint32_t(s.st_nlink);
            memcpy(b + 16, &links, 4);
            b[20] = r->deleteOnClose;
            b[21] = S_ISDIR(s.st_mode);
        }
        break;
    case 6:
        size = 8;
        if (bytes >= size) {
            uint64_t inode = s.st_ino;
            memcpy(b, &inode, 8);
        }
        break;
    case 14:
        size = 8;
        if (bytes >= size) {
            int64_t pos = lseek(r->fd, 0, SEEK_CUR);
            if (pos < 0)
                return completeIo(io, ntError(errno));
            memcpy(b, &pos, 8);
        }
        break;
    case 16:
        size = 4;
        if (bytes >= size) {
            uint32_t value = r->openOptions & 0x103e;
            memcpy(b, &value, 4);
        }
        break;
    case 17:
        size = 4;
        if (bytes >= size) {
            uint32_t value = 4095;
            memcpy(b, &value, 4);
        }
        break;
    case 34:
        size = 56;
        if (bytes >= size)
            networkInfo(b, s);
        break;
    default:
        return completeIo(io, NTSTATUS(0xc0000002u));
    }
    if (bytes < size)
        return completeIo(io, NTSTATUS(0xc0000004u));
    return completeIo(io, 0, size);
}
NTSTATUS macNtSetInformationFile(HANDLE h, IO_STATUS_BLOCK *io, void *input, ULONG bytes,
                                 FILE_INFORMATION_CLASS kind) {
    auto r = get(h);
    if (!r)
        return completeIo(io, NTSTATUS(0xc0000008u));
    int64_t value = 0;
    if (bytes >= 8)
        memcpy(&value, input, 8);
    int result = 0;
    switch (kind) {
    case 13:
        if (!(r->access & DELETE))
            return completeIo(io, NTSTATUS(0xc0000022u));
        r->deleteOnClose = *static_cast<uint8_t *>(input) != 0;
        break;
    case 14:
        result = lseek(r->fd, value, SEEK_SET) < 0 ? -1 : 0;
        break;
    case 19:
    case 20:
        if (!(r->access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA)))
            return completeIo(io, NTSTATUS(0xc0000022u));
        if (kind == 20)
            result = ftruncate(r->fd, value);
        break;
    default:
        return completeIo(io, NTSTATUS(0xc0000002u));
    }
    return completeIo(io, result ? ntError(errno) : 0);
}
NTSTATUS macNtQueryDirectoryFile(HANDLE h, HANDLE event, PIO_APC_ROUTINE, void *, IO_STATUS_BLOCK *io,
                                 void *output, ULONG bytes, FILE_INFORMATION_CLASS kind, BOOLEAN,
                                 UNICODE_STRING *pattern, BOOLEAN restart) {
    auto r = get(h);
    if (!r)
        return completeIo(io, NTSTATUS(0xc0000008u));
    if (kind != 1)
        return completeIo(io, NTSTATUS(0xc0000002u));
    if (bytes < 64)
        return completeIo(io, NTSTATUS(0xc0000004u));
    const bool firstQuery = !r->directoryReady;
    if (firstQuery)
        r->directoryFilter =
            pattern ? DarkMacUtf8(std::wstring(pattern->Buffer, pattern->Length / 2).c_str()) : "*";
    if (restart || !r->directoryReady) {
        r->directory.clear();
        r->directoryCursor = 0;
        r->directoryReady = true;
        std::error_code ec;
        for (auto &e : std::filesystem::directory_iterator(r->path, ec))
            r->directory.push_back(e.path());
        if (ec)
            return completeIo(io, ntError(ec.value()));
        std::sort(r->directory.begin(), r->directory.end());
    }
    const std::string &filter = r->directoryFilter;
    for (; r->directoryCursor < r->directory.size();) {
        const auto path = r->directory[r->directoryCursor++];
        auto name = path.filename().string();
        if (fnmatch(filter.c_str(), name.c_str(), FNM_CASEFOLD))
            continue;
        auto wide = DarkMacWide(name.c_str());
        const uint32_t nameBytes = uint32_t(wide.size() * 2);
        if (bytes < 64 + nameBytes)
            return completeIo(io, NTSTATUS(0x80000005u));
        struct stat s{};
        if (stat(path.c_str(), &s))
            continue;
        auto *b = static_cast<uint8_t *>(output);
        memset(b, 0, 64 + nameBytes);
        uint32_t index = uint32_t(r->directoryCursor);
        memcpy(b + 4, &index, 4);
        basicInfo(b + 8, s);
        uint64_t sizes[2]{uint64_t(s.st_size), uint64_t(s.st_blocks) * 512};
        memcpy(b + 40, sizes, 16);
        uint32_t a = attributes(s);
        memcpy(b + 56, &a, 4);
        memcpy(b + 60, &nameBytes, 4);
        auto *utf16 = reinterpret_cast<uint16_t *>(b + 64);
        for (size_t i = 0; i < wide.size(); ++i)
            utf16[i] = uint16_t(wide[i]);
        completeIo(io, 0, 64 + nameBytes);
        if (event)
            SetEvent(event);
        return 0;
    }
    const NTSTATUS exhausted = NTSTATUS(firstQuery ? 0xc000000fu : 0x80000006u);
    completeIo(io, exhausted);
    if (event)
        SetEvent(event);
    return exhausted;
}
NTSTATUS macNtFlushBuffersFile(HANDLE h, IO_STATUS_BLOCK *io) {
    return completeIo(io, FlushFileBuffers(h) ? 0 : NTSTATUS(0xc0000001u));
}
NTSTATUS macNtSetEvent(HANDLE h, LONG *previous) {
    auto r = get(h);
    if (!r)
        return NTSTATUS(0xc0000008u);
    {
        std::lock_guard lock(resourceMutex);
        if (previous)
            *previous = r->signaled;
        r->signaled = true;
    }
    resourceChanged.notify_all();
    return 0;
}
ULONG macRtlNtStatusToDosError(NTSTATUS status) {
    switch (uint32_t(status)) {
    case 0:
        return 0;
    case 0xc0000008:
        return ERROR_INVALID_HANDLE;
    case 0xc000000d:
        return ERROR_INVALID_PARAMETER;
    case 0xc0000022:
        return ERROR_ACCESS_DENIED;
    case 0xc0000034:
        return ERROR_FILE_NOT_FOUND;
    case 0xc0000035:
        return ERROR_FILE_EXISTS;
    case 0xc000003a:
        return ERROR_PATH_NOT_FOUND;
    case 0xc000000f:
        return ERROR_FILE_NOT_FOUND;
    case 0x80000006:
        return ERROR_NO_MORE_FILES;
    case 0x80000005:
        return 234; // ERROR_MORE_DATA
    case 0xc0000011:
        return 38; // ERROR_HANDLE_EOF
    case 0xc0000043:
        return 32; // ERROR_SHARING_VIOLATION
    case 0xc000003e:
        return 23; // ERROR_CRC
    case 0xc0000004:
        return 24; // ERROR_BAD_LENGTH
    case 0xc000007f:
        return 112; // ERROR_DISK_FULL
    case 0xc0000023:
        return ERROR_INSUFFICIENT_BUFFER;
    case 0xc0000002:
        return 120; // ERROR_CALL_NOT_IMPLEMENTED
    case 0xc00000ba:
        return ERROR_ACCESS_DENIED;
    case 0xc0000103:
        return 267; // ERROR_DIRECTORY
    case 0xc0000101:
        return 145; // ERROR_DIR_NOT_EMPTY
    case 0x103:
        return 997; // ERROR_IO_PENDING
    default:
        return ERROR_INVALID_DATA;
    }
}
} // namespace
FARPROC GetProcAddress(HMODULE module, const char *name) {
#define DARK_NATIVE_PROC(n)                                                                                  \
    if (strcmp(name, #n) == 0)                                                                               \
    return reinterpret_cast<FARPROC>(&mac##n)
    DARK_NATIVE_PROC(NtCreateFile);
    DARK_NATIVE_PROC(NtQueryFullAttributesFile);
    DARK_NATIVE_PROC(NtReadFile);
    DARK_NATIVE_PROC(NtWriteFile);
    DARK_NATIVE_PROC(NtQueryInformationFile);
    DARK_NATIVE_PROC(NtSetInformationFile);
    DARK_NATIVE_PROC(NtQueryDirectoryFile);
    DARK_NATIVE_PROC(NtFlushBuffersFile);
    DARK_NATIVE_PROC(NtSetEvent);
    DARK_NATIVE_PROC(RtlNtStatusToDosError);
#undef DARK_NATIVE_PROC
    return module && module != reinterpret_cast<void *>(1) ? reinterpret_cast<FARPROC>(dlsym(module, name))
                                                           : nullptr;
}
namespace {
struct Hash {
    CC_SHA256_CTX ctx;
};
struct CipherKey {
    std::vector<uint8_t> bytes;
};
} // namespace
NTSTATUS BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE *p, const wchar_t *name, const wchar_t *, ULONG) {
    if (!wcscmp(name, BCRYPT_SHA256_ALGORITHM)) {
        *p = reinterpret_cast<void *>(1);
        return 0;
    }
    if (!wcscmp(name, BCRYPT_AES_ALGORITHM)) {
        *p = reinterpret_cast<void *>(2);
        return 0;
    }
    return NTSTATUS(0xc00000bbu);
}
NTSTATUS BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE, ULONG) { return 0; }
NTSTATUS BCryptSetProperty(void *a, const wchar_t *key, PUCHAR value, ULONG, ULONG) {
    return a == reinterpret_cast<void *>(2) && !wcscmp(key, BCRYPT_CHAINING_MODE) &&
                   !wcscmp(reinterpret_cast<wchar_t *>(value), BCRYPT_CHAIN_MODE_CBC)
               ? 0
               : NTSTATUS(0xc000000du);
}
NTSTATUS BCryptHash(BCRYPT_ALG_HANDLE a, PUCHAR, ULONG, PUCHAR input, ULONG n, PUCHAR out, ULONG size) {
    if (a != reinterpret_cast<void *>(1) || size != CC_SHA256_DIGEST_LENGTH)
        return NTSTATUS(0xc000000du);
    return CC_SHA256(input, n, out) ? 0 : NTSTATUS(0xc0000001u);
}
NTSTATUS BCryptCreateHash(BCRYPT_ALG_HANDLE a, BCRYPT_HASH_HANDLE *out, PUCHAR, ULONG, PUCHAR, ULONG, ULONG) {
    if (a != reinterpret_cast<void *>(1))
        return NTSTATUS(0xc000000du);
    auto *h = new Hash;
    CC_SHA256_Init(&h->ctx);
    *out = h;
    return 0;
}
NTSTATUS BCryptHashData(BCRYPT_HASH_HANDLE h, PUCHAR p, ULONG n, ULONG) {
    return CC_SHA256_Update(&static_cast<Hash *>(h)->ctx, p, n) ? 0 : NTSTATUS(0xc0000001u);
}
NTSTATUS BCryptFinishHash(BCRYPT_HASH_HANDLE h, PUCHAR p, ULONG n, ULONG) {
    if (n != 32)
        return NTSTATUS(0xc000000du);
    return CC_SHA256_Final(p, &static_cast<Hash *>(h)->ctx) ? 0 : NTSTATUS(0xc0000001u);
}
NTSTATUS BCryptDestroyHash(BCRYPT_HASH_HANDLE h) {
    delete static_cast<Hash *>(h);
    return 0;
}
NTSTATUS BCryptGenerateSymmetricKey(BCRYPT_ALG_HANDLE a, BCRYPT_KEY_HANDLE *out, PUCHAR, ULONG, PUCHAR key,
                                    ULONG n, ULONG) {
    if (a != reinterpret_cast<void *>(2) || n != 16)
        return NTSTATUS(0xc000000du);
    auto *k = new CipherKey;
    k->bytes.assign(key, key + n);
    *out = k;
    return 0;
}
NTSTATUS BCryptDestroyKey(BCRYPT_KEY_HANDLE p) {
    auto *k = static_cast<CipherKey *>(p);
    SecureZeroMemory(k->bytes.data(), k->bytes.size());
    delete k;
    return 0;
}
NTSTATUS BCryptDecrypt(BCRYPT_KEY_HANDLE p, PUCHAR input, ULONG n, void *, PUCHAR iv, ULONG ivBytes,
                       PUCHAR out, ULONG capacity, ULONG *written, ULONG) {
    if (!p || ivBytes != 16 || n % 16 || capacity < n)
        return NTSTATUS(0xc000000du);
    auto *k = static_cast<CipherKey *>(p);
    size_t done = 0;
    auto s = CCCrypt(kCCDecrypt, kCCAlgorithmAES, 0, k->bytes.data(), k->bytes.size(), iv, input, n, out,
                     capacity, &done);
    *written = ULONG(done);
    return s == kCCSuccess ? 0 : NTSTATUS(0xc0000001u);
}
NTSTATUS BCryptGenRandom(BCRYPT_ALG_HANDLE, PUCHAR p, ULONG n, ULONG) {
    arc4random_buf(p, n);
    return 0;
}

struct DarkMacThreadpoolTimer {
    std::mutex mutex;
    std::condition_variable changed;
    PTP_TIMER_CALLBACK callback;
    void *context;
    std::thread worker;
    bool stop = false, active = false, running = false;
    Clock::time_point due = Clock::time_point::max();
    DWORD period = 0;
};
PTP_TIMER CreateThreadpoolTimer(PTP_TIMER_CALLBACK callback, void *context, void *) {
    auto *t = new DarkMacThreadpoolTimer;
    t->callback = callback;
    t->context = context;
    t->worker = std::thread([t] {
        std::unique_lock lock(t->mutex);
        while (!t->stop) {
            if (!t->active) {
                t->changed.wait(lock);
                continue;
            }
            auto due = t->due;
            if (t->changed.wait_until(lock, due) != std::cv_status::timeout)
                continue;
            if (t->stop || !t->active || t->due != due)
                continue;
            t->running = true;
            if (t->period)
                t->due = Clock::now() + std::chrono::milliseconds(t->period);
            else
                t->active = false;
            lock.unlock();
            t->callback(nullptr, t->context, t);
            lock.lock();
            t->running = false;
            t->changed.notify_all();
        }
    });
    return t;
}
void SetThreadpoolTimer(PTP_TIMER t, const FILETIME *due, DWORD period, DWORD) {
    std::lock_guard lock(t->mutex);
    t->active = due;
    t->period = period;
    if (due) {
        int64_t ticks = int64_t((uint64_t(due->dwHighDateTime) << 32) | due->dwLowDateTime);
        if (ticks < 0)
            t->due = Clock::now() + std::chrono::nanoseconds((-ticks) * 100);
        else {
            FILETIME now;
            GetSystemTimeAsFileTime(&now);
            uint64_t n = (uint64_t(now.dwHighDateTime) << 32) | now.dwLowDateTime;
            t->due =
                Clock::now() + std::chrono::nanoseconds(ticks > int64_t(n) ? (ticks - int64_t(n)) * 100 : 0);
        }
    }
    t->changed.notify_all();
}
void WaitForThreadpoolTimerCallbacks(PTP_TIMER t, BOOL cancel) {
    std::unique_lock lock(t->mutex);
    if (cancel)
        t->active = false;
    t->changed.wait(lock, [&] { return !t->running; });
}
void CloseThreadpoolTimer(PTP_TIMER t) {
    {
        std::lock_guard lock(t->mutex);
        t->active = false;
        t->stop = true;
        t->changed.notify_all();
    }
    t->worker.join();
    delete t;
}

namespace {
std::array<std::atomic<bool>, XUSER_MAX_COUNT> playStationControllers{};
}

bool darkMacControllerIsPlayStation(uint32_t user) noexcept {
    return user < playStationControllers.size() &&
        playStationControllers[user].load(std::memory_order_relaxed);
}

DWORD XInputGetState(DWORD user, XINPUT_STATE *state) {
    @autoreleasepool {
        if (user >= playStationControllers.size())
            return ERROR_DEVICE_NOT_CONNECTED;
        NSArray<GCController *> *controllers = GCController.controllers;
        GCExtendedGamepad *g = user < controllers.count ? controllers[user].extendedGamepad : nil;
        playStationControllers[user].store([g isKindOfClass:GCDualSenseGamepad.class] ||
            [g isKindOfClass:GCDualShockGamepad.class], std::memory_order_relaxed);
        if (!g)
            return ERROR_DEVICE_NOT_CONNECTED;
        *state = {};
        state->dwPacketNumber = DWORD(GetTickCount64());
        auto &p = state->Gamepad;
        auto button = [&](GCControllerButtonInput *b, WORD flag) {
            if (b.isPressed)
                p.wButtons |= flag;
        };
        button(g.buttonA, XINPUT_GAMEPAD_A);
        button(g.buttonB, XINPUT_GAMEPAD_B);
        button(g.buttonX, XINPUT_GAMEPAD_X);
        button(g.buttonY, XINPUT_GAMEPAD_Y);
        button(g.leftShoulder, XINPUT_GAMEPAD_LEFT_SHOULDER);
        button(g.rightShoulder, XINPUT_GAMEPAD_RIGHT_SHOULDER);
        button(g.leftThumbstickButton, XINPUT_GAMEPAD_LEFT_THUMB);
        button(g.rightThumbstickButton, XINPUT_GAMEPAD_RIGHT_THUMB);
        button(g.buttonMenu, XINPUT_GAMEPAD_START);
        button(g.buttonOptions, XINPUT_GAMEPAD_BACK);
        button(g.dpad.up, XINPUT_GAMEPAD_DPAD_UP);
        button(g.dpad.down, XINPUT_GAMEPAD_DPAD_DOWN);
        button(g.dpad.left, XINPUT_GAMEPAD_DPAD_LEFT);
        button(g.dpad.right, XINPUT_GAMEPAD_DPAD_RIGHT);
        p.sThumbLX = SHORT(g.leftThumbstick.xAxis.value * 32767);
        p.sThumbLY = SHORT(g.leftThumbstick.yAxis.value * 32767);
        p.sThumbRX = SHORT(g.rightThumbstick.xAxis.value * 32767);
        p.sThumbRY = SHORT(g.rightThumbstick.yAxis.value * 32767);
        p.bLeftTrigger = BYTE(g.leftTrigger.value * 255);
        p.bRightTrigger = BYTE(g.rightTrigger.value * 255);
        return ERROR_SUCCESS;
    }
}
DWORD XInputGetCapabilities(DWORD user, DWORD, XINPUT_CAPABILITIES *caps) {
    XINPUT_STATE state{};
    auto status = XInputGetState(user, &state);
    if (status)
        return status;
    *caps = {};
    caps->Type = XINPUT_DEVTYPE_GAMEPAD;
    caps->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
    caps->Gamepad.wButtons = 0xf3ff;
    caps->Gamepad.bLeftTrigger = caps->Gamepad.bRightTrigger = 255;
    caps->Gamepad.sThumbLX = caps->Gamepad.sThumbLY = caps->Gamepad.sThumbRX = caps->Gamepad.sThumbRY = 32767;
    return 0;
}
DWORD XInputSetState(DWORD user, XINPUT_VIBRATION *vibration) {
    @autoreleasepool {
        NSArray<GCController *> *controllers = GCController.controllers;
        if (user >= controllers.count)
            return ERROR_DEVICE_NOT_CONNECTED;
        if (!vibration->wLeftMotorSpeed && !vibration->wRightMotorSpeed)
            return 0;
        return ERROR_NOT_SUPPORTED;
    }
}
