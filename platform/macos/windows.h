#pragma once
// Native Darwin compatibility layer used by the shared guest runtime.
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <mutex>
#include <string>
#include <pthread.h>
#define WINAPI
#define NTAPI
#define CALLBACK
#define STDMETHODCALLTYPE
#define MAX_PATH 1024
#define TRUE 1
#define FALSE 0
using BOOL = bool;
using BOOLEAN = uint8_t;
using BYTE = uint8_t;
using WORD = uint16_t;
using SHORT = int16_t;
using USHORT = uint16_t;
using LONG = int32_t;
using ULONG = uint32_t;
using DWORD = uint32_t;
using UINT = unsigned;
using CHAR = char;
using WCHAR = wchar_t;
using LONGLONG = int64_t;
using ULONGLONG = uint64_t;
using DWORD64 = uint64_t;
using ULONG_PTR = uintptr_t;
using DWORD_PTR = uintptr_t;
using SIZE_T = size_t;
using WPARAM = uintptr_t;
using LPARAM = intptr_t;
using HRESULT = int32_t;
using NTSTATUS = int32_t;
using PVOID = void *;
using LPVOID = void *;
using LPCVOID = const void *;
using HANDLE = void *;
using HMODULE = void *;
using HWND = void *;
using FARPROC = void (*)();
using PUCHAR = uint8_t *;
using PULONG = ULONG *;
using LPDWORD = DWORD *;
using LPTHREAD_START_ROUTINE = DWORD (*)(void *);
using PAPCFUNC = void (*)(ULONG_PTR);
union LARGE_INTEGER {
    struct {
        DWORD LowPart;
        LONG HighPart;
    };
    int64_t QuadPart;
};
using PLARGE_INTEGER = LARGE_INTEGER *;
struct FILETIME {
    DWORD dwLowDateTime = 0, dwHighDateTime = 0;
};
struct SYSTEMTIME {
    WORD wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds;
};
struct TIME_ZONE_INFORMATION {
    LONG Bias;
    WCHAR StandardName[32];
    SYSTEMTIME StandardDate;
    LONG StandardBias;
    WCHAR DaylightName[32];
    SYSTEMTIME DaylightDate;
    LONG DaylightBias;
};
struct DYNAMIC_TIME_ZONE_INFORMATION : TIME_ZONE_INFORMATION {
    WCHAR TimeZoneKeyName[128];
    BOOLEAN DynamicDaylightTimeDisabled;
};
struct MEMORY_BASIC_INFORMATION {
    void *BaseAddress;
    void *AllocationBase;
    DWORD AllocationProtect;
    size_t RegionSize;
    DWORD State, Protect, Type;
};
struct BY_HANDLE_FILE_INFORMATION {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime;
    DWORD dwVolumeSerialNumber, nFileSizeHigh, nFileSizeLow, nNumberOfLinks, nFileIndexHigh, nFileIndexLow;
};
struct GROUP_AFFINITY {
    uintptr_t Mask;
    WORD Group, Reserved[3];
};
struct SYSTEM_CPU_SET_INFORMATION {
    DWORD Size, Type;
    struct {
        DWORD Id;
        WORD Group;
        BYTE LogicalProcessorIndex, CoreIndex, LastLevelCacheIndex, NumaNodeIndex, EfficiencyClass;
        bool Parked, Allocated, AllocatedToTargetProcess, RealTime;
    } CpuSet;
};
using PSYSTEM_CPU_SET_INFORMATION = SYSTEM_CPU_SET_INFORMATION *;
constexpr DWORD CpuSetInformation = 0;
struct CRITICAL_SECTION {
    std::recursive_mutex mutex;
    LONG RecursionCount = 0;
};
using SRWLOCK = std::mutex;
#define SRWLOCK_INIT                                                                                         \
    {                                                                                                        \
    }
struct EXCEPTION_RECORD {
    DWORD ExceptionCode = 0, ExceptionFlags = 0;
    EXCEPTION_RECORD *ExceptionRecord = nullptr;
    void *ExceptionAddress = nullptr;
    DWORD NumberParameters = 0;
    uintptr_t ExceptionInformation[15]{};
};
struct CONTEXT {
    uint64_t Rip = 0, Rbp = 0, Rsp = 0, Rcx = 0, Rdx = 0, R8 = 0, R9 = 0;
};
struct EXCEPTION_POINTERS {
    EXCEPTION_RECORD *ExceptionRecord;
    CONTEXT *ContextRecord;
};
struct DarkMacNativeException {
    EXCEPTION_RECORD record;
};
#define __try try
#define __except(condition) catch (const DarkMacNativeException &)
constexpr LONG EXCEPTION_EXECUTE_HANDLER = 1, EXCEPTION_CONTINUE_SEARCH = 0;
constexpr DWORD EXCEPTION_ACCESS_VIOLATION = 0xc0000005u;
EXCEPTION_POINTERS *GetExceptionInformation();
DWORD GetExceptionCode();
[[noreturn]] void RaiseException(DWORD, DWORD, DWORD, const ULONG_PTR *);
constexpr HRESULT S_OK = 0, E_FAIL = int32_t(0x80004005u), E_NOTIMPL = int32_t(0x80004001u);
constexpr bool SUCCEEDED(HRESULT h) { return h >= 0; }
constexpr bool FAILED(HRESULT h) { return h < 0; }
constexpr HRESULT HRESULT_FROM_WIN32(DWORD v) { return v ? HRESULT(0x80070000u | (v & 0xffff)) : 0; }
constexpr DWORD INFINITE = 0xffffffffu, WAIT_OBJECT_0 = 0, WAIT_ABANDONED_0 = 0x80, WAIT_TIMEOUT = 258,
                WAIT_FAILED = 0xffffffffu, WAIT_IO_COMPLETION = 0xc0, STILL_ACTIVE = 259,
                CREATE_SUSPENDED = 4, STACK_SIZE_PARAM_IS_A_RESERVATION = 0x10000, SYNCHRONIZE = 0x100000,
                THREAD_QUERY_INFORMATION = 0x40, THREAD_QUERY_LIMITED_INFORMATION = 0x800,
                THREAD_SUSPEND_RESUME = 2, DUPLICATE_SAME_ACCESS = 2, THREAD_SET_INFORMATION = 0x20;
constexpr int THREAD_PRIORITY_ABOVE_NORMAL = 1, THREAD_PRIORITY_HIGHEST = 2,
              THREAD_PRIORITY_TIME_CRITICAL = 15;
constexpr DWORD MEM_COMMIT = 0x1000, MEM_RESERVE = 0x2000, MEM_DECOMMIT = 0x4000, MEM_RELEASE = 0x8000,
                MEM_RESERVE_PLACEHOLDER = 0x40000, MEM_REPLACE_PLACEHOLDER = 0x4000,
                MEM_PRESERVE_PLACEHOLDER = 2, MEM_PRIVATE = 0x20000, MEM_MAPPED = 0x40000;
constexpr DWORD PAGE_NOACCESS = 1, PAGE_READONLY = 2, PAGE_READWRITE = 4, PAGE_WRITECOPY = 8,
                PAGE_EXECUTE_READ = 0x20, PAGE_EXECUTE_READWRITE = 0x40, PAGE_EXECUTE_WRITECOPY = 0x80,
                PAGE_GUARD = 0x100;
constexpr DWORD ERROR_SUCCESS = 0, ERROR_FILE_NOT_FOUND = 2, ERROR_PATH_NOT_FOUND = 3,
                ERROR_ACCESS_DENIED = 5, ERROR_INVALID_HANDLE = 6, ERROR_NOT_ENOUGH_MEMORY = 8,
                ERROR_INVALID_DATA = 13, ERROR_NO_MORE_FILES = 18, ERROR_WRITE_FAULT = 29,
                ERROR_READ_FAULT = 30, ERROR_NOT_READY = 21, ERROR_NOT_SUPPORTED = 50, ERROR_FILE_EXISTS = 80,
                ERROR_INVALID_PARAMETER = 87, ERROR_INSUFFICIENT_BUFFER = 122, ERROR_BUSY = 170,
                ERROR_ALREADY_EXISTS = 183, ERROR_NO_SUCH_USER = 1317, ERROR_NOT_FOUND = 1168,
                ERROR_TIMEOUT = 1460, ERROR_DEVICE_NOT_CONNECTED = 1167;
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
constexpr DWORD INVALID_FILE_ATTRIBUTES = 0xffffffffu, FILE_ATTRIBUTE_READONLY = 1,
                FILE_ATTRIBUTE_DIRECTORY = 0x10, FILE_ATTRIBUTE_DEVICE = 0x40, FILE_ATTRIBUTE_NORMAL = 0x80,
                FILE_ATTRIBUTE_TEMPORARY = 0x100, FILE_ATTRIBUTE_REPARSE_POINT = 0x400;
constexpr DWORD GENERIC_READ = 0x80000000u, GENERIC_WRITE = 0x40000000u, GENERIC_ALL = 0x10000000u,
                DELETE = 0x10000, FILE_READ_DATA = 1, FILE_WRITE_DATA = 2, FILE_APPEND_DATA = 4,
                FILE_WRITE_EA = 0x10, FILE_WRITE_ATTRIBUTES = 0x100, FILE_EXECUTE = 0x20, FILE_SHARE_READ = 1,
                FILE_SHARE_WRITE = 2, FILE_SHARE_DELETE = 4;
constexpr DWORD CREATE_NEW = 1, CREATE_ALWAYS = 2, OPEN_EXISTING = 3, OPEN_ALWAYS = 4, TRUNCATE_EXISTING = 5,
                FILE_FLAG_DELETE_ON_CLOSE = 0x04000000, FILE_FLAG_OPEN_REPARSE_POINT = 0x00200000,
                FILE_FLAG_SEQUENTIAL_SCAN = 0x08000000, FILE_BEGIN = 0, FILE_CURRENT = 1, FILE_END = 2,
                MOVEFILE_REPLACE_EXISTING = 1, MOVEFILE_WRITE_THROUGH = 8;
constexpr DWORD TIMER_ALL_ACCESS = 0x1f0003, TIMER_MODIFY_STATE = 2,
                CREATE_WAITABLE_TIMER_HIGH_RESOLUTION = 2, CREATE_WAITABLE_TIMER_MANUAL_RESET = 1;
constexpr UINT CP_UTF8 = 65001, CP_ACP = 0;
constexpr DWORD MB_ERR_INVALID_CHARS = 8;
constexpr WORD LANG_FRENCH = 12, LANG_GERMAN = 7, LANG_ITALIAN = 16, LANG_SPANISH = 10;
#define PRIMARYLANGID(l) ((WORD)(l) & 0x3ff)
constexpr UINT WM_SETFOCUS = 7, WM_KILLFOCUS = 8, WM_ACTIVATEAPP = 0x1c, WM_NCDESTROY = 0x82,
               WM_KEYDOWN = 0x100, WM_KEYUP = 0x101, WM_SYSKEYDOWN = 0x104, WM_SYSKEYUP = 0x105,
               WM_MOUSEMOVE = 0x200, WM_LBUTTONDOWN = 0x201, WM_LBUTTONUP = 0x202, WM_RBUTTONDOWN = 0x204,
               WM_RBUTTONUP = 0x205, WM_MBUTTONDOWN = 0x207, WM_MBUTTONUP = 0x208, WM_MOUSEWHEEL = 0x20a,
               WM_XBUTTONDOWN = 0x20b, WM_XBUTTONUP = 0x20c, WM_CAPTURECHANGED = 0x215;
constexpr UINT VK_LBUTTON = 1, VK_RBUTTON = 2, VK_MBUTTON = 4, VK_XBUTTON1 = 5, VK_XBUTTON2 = 6, VK_BACK = 8,
               VK_TAB = 9, VK_RETURN = 13, VK_SHIFT = 16, VK_CONTROL = 17, VK_MENU = 18, VK_CAPITAL = 20,
               VK_ESCAPE = 27, VK_SPACE = 32, VK_PRIOR = 33, VK_NEXT = 34, VK_END = 35, VK_HOME = 36,
               VK_LEFT = 37, VK_UP = 38, VK_RIGHT = 39, VK_DOWN = 40, VK_SNAPSHOT = 44, VK_INSERT = 45,
               VK_DELETE = 46, VK_NUMPAD0 = 96, VK_NUMPAD9 = 105, VK_MULTIPLY = 106, VK_ADD = 107,
               VK_SUBTRACT = 109, VK_DECIMAL = 110, VK_DIVIDE = 111, VK_F1 = 112, VK_F2 = 113, VK_F4 = 115,
               VK_F5 = 116, VK_F6 = 117, VK_F8 = 119, VK_F24 = 135, VK_NUMLOCK = 144, VK_SCROLL = 145,
               VK_LSHIFT = 160, VK_RSHIFT = 161, VK_LCONTROL = 162, VK_RCONTROL = 163, VK_OEM_1 = 186,
               VK_OEM_PLUS = 187, VK_OEM_COMMA = 188, VK_OEM_MINUS = 189, VK_OEM_PERIOD = 190, VK_OEM_2 = 191,
               VK_OEM_3 = 192, VK_OEM_4 = 219, VK_OEM_5 = 220, VK_OEM_6 = 221, VK_OEM_7 = 222,
               VK_OEM_102 = 226;
constexpr UINT XBUTTON1 = 1, XBUTTON2 = 2, MAPVK_VK_TO_VSC = 0;
constexpr int WHEEL_DELTA = 120;
#define LOWORD(v) ((WORD)((uintptr_t)(v) & 0xffff))
#define HIWORD(v) ((WORD)(((uintptr_t)(v) >> 16) & 0xffff))
#define GET_WHEEL_DELTA_WPARAM(v) ((SHORT)HIWORD(v))
#define GET_XBUTTON_WPARAM(v) HIWORD(v)
inline uint16_t _byteswap_ushort(uint16_t v) { return __builtin_bswap16(v); }
inline uint32_t _byteswap_ulong(uint32_t v) { return __builtin_bswap32(v); }
inline uint64_t _byteswap_uint64(uint64_t v) { return __builtin_bswap64(v); }
inline void _lock_file(FILE *f) { flockfile(f); }
inline void _unlock_file(FILE *f) { funlockfile(f); }
inline void *_aligned_malloc(size_t n, size_t a) {
    void *p = nullptr;
    return posix_memalign(&p, a, n) ? nullptr : p;
}
inline void _aligned_free(void *p) { free(p); }
inline int _wcsicmp(const wchar_t *a, const wchar_t *b) { return wcscasecmp(a, b); }
inline int _wcsnicmp(const wchar_t *a, const wchar_t *b, size_t n) { return wcsncasecmp(a, b, n); }
inline LONG InterlockedExchange(volatile LONG *p, LONG v) {
    return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST);
}
inline char InterlockedExchange8(volatile char *p, char v) {
    return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST);
}
inline LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c) {
    __atomic_compare_exchange_n(p, &c, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return c;
}
inline void *SecureZeroMemory(void *p, size_t n) {
    volatile unsigned char *q = static_cast<volatile unsigned char *>(p);
    while (n--)
        *q++ = 0;
    return p;
}
void InitializeCriticalSection(CRITICAL_SECTION *);
void DeleteCriticalSection(CRITICAL_SECTION *);
void EnterCriticalSection(CRITICAL_SECTION *);
void LeaveCriticalSection(CRITICAL_SECTION *);
BOOL TryEnterCriticalSection(CRITICAL_SECTION *);
inline void AcquireSRWLockExclusive(SRWLOCK *p) { p->lock(); }
inline void ReleaseSRWLockExclusive(SRWLOCK *p) { p->unlock(); }
DWORD GetLastError();
void SetLastError(DWORD);
BOOL QueryPerformanceCounter(LARGE_INTEGER *);
BOOL QueryPerformanceFrequency(LARGE_INTEGER *);
ULONGLONG GetTickCount64();
DWORD GetCurrentThreadId();
DWORD GetThreadId(HANDLE);
DWORD GetCurrentProcessId();
HANDLE GetCurrentProcess();
HANDLE GetCurrentThread();
void Sleep(DWORD);
DWORD SleepEx(DWORD, BOOL);
BOOL SwitchToThread();
[[noreturn]] void ExitProcess(UINT);
HANDLE CreateEventW(void *, BOOL, BOOL, const wchar_t *);
inline HANDLE CreateEvent(void *a, BOOL m, BOOL i, const wchar_t *n) { return CreateEventW(a, m, i, n); }
BOOL SetEvent(HANDLE);
BOOL ResetEvent(HANDLE);
HANDLE CreateSemaphoreW(void *, LONG, LONG, const wchar_t *);
BOOL ReleaseSemaphore(HANDLE, LONG, LONG *);
HANDLE CreateMutexW(void *, BOOL, const wchar_t *);
BOOL ReleaseMutex(HANDLE);
DWORD WaitForSingleObject(HANDLE, DWORD);
DWORD WaitForSingleObjectEx(HANDLE, DWORD, BOOL);
DWORD WaitForMultipleObjects(DWORD, const HANDLE *, BOOL, DWORD);
DWORD WaitForMultipleObjectsEx(DWORD, const HANDLE *, BOOL, DWORD, BOOL);
BOOL CloseHandle(HANDLE);
BOOL DuplicateHandle(HANDLE, HANDLE, HANDLE, HANDLE *, DWORD, BOOL, DWORD);
HANDLE CreateThread(void *, size_t, LPTHREAD_START_ROUTINE, void *, DWORD, DWORD *);
DWORD ResumeThread(HANDLE);
DWORD SuspendThread(HANDLE);
BOOL GetExitCodeThread(HANDLE, DWORD *);
BOOL SetThreadPriority(HANDLE, int);
DWORD_PTR SetThreadAffinityMask(HANDLE, DWORD_PTR);
BOOL GetProcessAffinityMask(HANDLE, DWORD_PTR *, DWORD_PTR *);
BOOL GetThreadGroupAffinity(HANDLE, GROUP_AFFINITY *);
BOOL QueryThreadCycleTime(HANDLE, ULONGLONG *);
DWORD QueueUserAPC(PAPCFUNC, HANDLE, ULONG_PTR);
BOOL GetSystemCpuSetInformation(PSYSTEM_CPU_SET_INFORMATION, ULONG, ULONG *, HANDLE, ULONG);
HANDLE CreateWaitableTimerExW(void *, const wchar_t *, DWORD, DWORD);
BOOL SetWaitableTimer(HANDLE, const LARGE_INTEGER *, LONG, void *, void *, BOOL);
BOOL CancelWaitableTimer(HANDLE);
void *VirtualAlloc(void *, size_t, DWORD, DWORD);
BOOL VirtualFree(void *, size_t, DWORD);
BOOL VirtualProtect(void *, size_t, DWORD, DWORD *);
size_t VirtualQuery(const void *, MEMORY_BASIC_INFORMATION *, size_t);
bool DarkMacReadGuestMemory(uint8_t *, uint64_t address, void *, size_t) noexcept;
// A thread-confined mapping/protection lease for one bounded snapshot. Nested
// leases, DarkMacReadGuestMemory and VirtualQuery borrow the same-thread lock.
// Guest contents can still change: callers must retain their stability rereads.
// Do not invoke guest code, publish/wait on queues, or call VirtualAlloc,
// VirtualFree or VirtualProtect on this thread until the lease has ended.
class DarkMacGuestMemoryReadLease final {
public:
    // Nested scopes retain the outer scope's cache policy.
    explicit DarkMacGuestMemoryReadLease(bool enabled = true, bool cacheTrackedSpans = false);
    ~DarkMacGuestMemoryReadLease() noexcept;
    DarkMacGuestMemoryReadLease(const DarkMacGuestMemoryReadLease &) = delete;
    DarkMacGuestMemoryReadLease &operator=(const DarkMacGuestMemoryReadLease &) = delete;
    DarkMacGuestMemoryReadLease(DarkMacGuestMemoryReadLease &&) = delete;
    DarkMacGuestMemoryReadLease &operator=(DarkMacGuestMemoryReadLease &&) = delete;
private:
    void *owner_ = nullptr;
};
// Process-fixed A/B policy for the two render snapshot capture scopes only.
bool DarkMacBatchGuestReadsEnabled() noexcept;
bool DarkMacGuestReadSpanCacheEnabled() noexcept;
// Additional bounded resource/binding observers; enabled only together with
// the existing batch-read policy. Captured once for a process-level A/B.
bool DarkMacExtraMetadataLeasesEnabled() noexcept;
// Optional member-aware stored-draw handoff; the legacy return/assignment
// path remains available for a same-binary comparison.
bool DarkMacStoredDrawIntoEnabled() noexcept;
// Process-fixed opt-in for constant-sized copies after normal tracked-region
// validation; untracked host storage retains its fault-safe Mach copy.
bool DarkMacFixedSmallGuestCopiesEnabled() noexcept;
// Default-OFF full-read wrapper; only an existing same-thread lease and an
// exact readable cached span can bypass the unchanged generic reader.
bool DarkMacCachedFullReadWrapperEnabled() noexcept;
// Current thread's active cache size; zero after the final lease ends. This
// diagnostic does not add counters or retain any mapping outside a lease.
unsigned DarkMacGuestReadCachedSpanCount() noexcept;
inline uint8_t *DarkMacGuestPointer(uint8_t *base, uint32_t a) {
    return base +
           (a >= 0xe0000000u && a < 0xfffff000u ? uint64_t(0xa0000000u) + (a & 0x1fffffffu) + 0x1000u : a);
}
DWORD GetFileAttributesW(const wchar_t *);
DWORD GetFileAttributesW(const char *);
HANDLE CreateFileW(const wchar_t *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
HANDLE CreateFileW(const char *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
BOOL ReadFile(HANDLE, void *, DWORD, DWORD *, void *);
BOOL WriteFile(HANDLE, const void *, DWORD, DWORD *, void *);
BOOL FlushFileBuffers(HANDLE);
BOOL SetFilePointerEx(HANDLE, LARGE_INTEGER, LARGE_INTEGER *, DWORD);
BOOL SetEndOfFile(HANDLE);
BOOL GetFileInformationByHandle(HANDLE, BY_HANDLE_FILE_INFORMATION *);
BOOL DeleteFileW(const wchar_t *);
BOOL DeleteFileW(const char *);
BOOL MoveFileExW(const wchar_t *, const wchar_t *, DWORD);
BOOL MoveFileExW(const wchar_t *, const char *, DWORD);
BOOL DeviceIoControl(HANDLE, DWORD, void *, DWORD, void *, DWORD, DWORD *, void *);
void GetSystemTimeAsFileTime(FILETIME *);
BOOL FileTimeToSystemTime(const FILETIME *, SYSTEMTIME *);
BOOL SystemTimeToFileTime(const SYSTEMTIME *, FILETIME *);
DWORD GetTimeZoneInformation(TIME_ZONE_INFORMATION *);
DWORD GetDynamicTimeZoneInformation(DYNAMIC_TIME_ZONE_INFORMATION *);
WORD GetUserDefaultUILanguage();
DWORD GetModuleFileNameW(HMODULE, wchar_t *, DWORD);
HMODULE GetModuleHandleW(const wchar_t *);
FARPROC GetProcAddress(HMODULE, const char *);
HMODULE LoadLibraryExW(const wchar_t *, HANDLE, DWORD);
BOOL FreeLibrary(HMODULE);
int MultiByteToWideChar(UINT, DWORD, const char *, int, wchar_t *, int);
int WideCharToMultiByte(UINT, DWORD, const wchar_t *, int, char *, int, const char *, BOOL *);
DWORD GetEnvironmentVariableA(const char *, char *, DWORD);
DWORD GetEnvironmentVariableW(const wchar_t *, wchar_t *, DWORD);
wchar_t *_wgetenv(const wchar_t *);
DWORD GetPrivateProfileStringW(const wchar_t *, const wchar_t *, const wchar_t *, wchar_t *, DWORD,
                               const wchar_t *);
DWORD GetPrivateProfileStringW(const wchar_t *, const wchar_t *, const wchar_t *, wchar_t *, DWORD,
                               const char *);
BOOL WritePrivateProfileStringW(const wchar_t *, const wchar_t *, const wchar_t *, const wchar_t *);
BOOL WritePrivateProfileStringW(const wchar_t *, const wchar_t *, const wchar_t *, const char *);
UINT MapVirtualKeyW(UINT, UINT);
int GetKeyNameTextW(LONG, wchar_t *, int);
DWORD CharUpperBuffW(wchar_t *, DWORD);
DWORD CharLowerBuffW(wchar_t *, DWORD);
std::string DarkMacUtf8(const wchar_t *);
std::wstring DarkMacWide(const char *);
using PHANDLE = HANDLE *;
using ACCESS_MASK = DWORD;
using LPCWSTR = const wchar_t *;
constexpr DWORD TIME_ZONE_ID_INVALID = 0xffffffffu, LOAD_LIBRARY_SEARCH_SYSTEM32 = 0x800;
constexpr HRESULT E_OUTOFMEMORY = int32_t(0x8007000eu), E_INVALIDARG = int32_t(0x80070057u);
using UINT32 = uint32_t;
using UINT64 = uint64_t;
union ULARGE_INTEGER {
    struct {
        DWORD LowPart, HighPart;
    };
    uint64_t QuadPart;
};
using PTP_CALLBACK_INSTANCE = void *;
struct DarkMacThreadpoolTimer;
using PTP_TIMER = DarkMacThreadpoolTimer *;
using PTP_TIMER_CALLBACK = void (*)(PTP_CALLBACK_INSTANCE, void *, PTP_TIMER);
PTP_TIMER CreateThreadpoolTimer(PTP_TIMER_CALLBACK, void *, void *);
void SetThreadpoolTimer(PTP_TIMER, const FILETIME *, DWORD, DWORD);
void WaitForThreadpoolTimerCallbacks(PTP_TIMER, BOOL);
void CloseThreadpoolTimer(PTP_TIMER);
constexpr DWORD COINIT_MULTITHREADED = 0;
using CO_MTA_USAGE_COOKIE = void *;
inline HRESULT CoInitializeEx(void *, DWORD) { return S_OK; }
inline void CoUninitialize() {}
inline HRESULT CoIncrementMTAUsage(CO_MTA_USAGE_COOKIE *p) {
    *p = reinterpret_cast<void *>(1);
    return S_OK;
}
inline HRESULT CoDecrementMTAUsage(CO_MTA_USAGE_COOKIE) { return S_OK; }

// Shared settings persistence and regional-language contracts.
constexpr WORD LANG_ENGLISH = 9, LANG_JAPANESE = 17, SUBLANG_DEFAULT = 1, SUBLANG_ENGLISH_US = 1,
               SUBLANG_GERMAN_SWISS = 2, SUBLANG_FRENCH_CANADIAN = 3, SUBLANG_SPANISH_MEXICAN = 2,
               SUBLANG_ITALIAN_SWISS = 2;
constexpr WORD MAKELANGID(WORD primary, WORD sub) { return WORD(primary | (sub << 10)); }
constexpr UINT VK_LWIN = 0x5b, VK_RWIN = 0x5c;
template <size_t N, typename... Args>
inline int swprintf_s(wchar_t (&text)[N], const wchar_t *format, Args... args) {
    return std::swprintf(text, N, format, args...);
}
UINT GetTempFileNameW(const wchar_t *, const wchar_t *, UINT, wchar_t *);
BOOL CopyFileW(const wchar_t *, const wchar_t *, BOOL);
UINT GetPrivateProfileIntW(const wchar_t *, const wchar_t *, int, const wchar_t *);

using PMEMORY_BASIC_INFORMATION = MEMORY_BASIC_INFORMATION *;
inline DWORD GetCurrentProcessorNumber() {
    size_t cpu = 0;
    return pthread_cpu_number_np(&cpu) == 0 ? DWORD(cpu) : 0;
}

using ULONG64 = uint64_t;
constexpr DWORD GENERIC_EXECUTE = 0x20000000u, WAIT_ABANDONED = WAIT_ABANDONED_0;
inline size_t strnlen_s(const char *p, size_t n) { return p ? strnlen(p, n) : 0; }
inline BOOL MoveFileExW(const char *a, const char *b, DWORD f) {
    return MoveFileExW(DarkMacWide(a).c_str(), b, f);
}
inline HRESULT SetThreadDescription(HANDLE, const wchar_t *name) {
    return pthread_setname_np(DarkMacUtf8(name).substr(0, 63).c_str()) ? E_FAIL : S_OK;
}

template <size_t N, typename... Args> inline int sprintf_s(char (&out)[N], const char *format, Args... args) {
    return std::snprintf(out, N, format, args...);
}

constexpr DWORD THREAD_GET_CONTEXT = 8;
