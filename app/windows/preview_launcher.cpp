#include <windows.h>
#include <shellapi.h>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
// Quote one Windows command-line argument, including trailing backslashes.
std::wstring quote(const std::filesystem::path& path) {
    std::wstring result = L"\"";
    size_t slashes = 0;
    for (wchar_t c : path.wstring()) {
        if (c == L'\\') { ++slashes; continue; }
        result.append(c == L'\"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        result += c;
    }
    result.append(slashes * 2, L'\\');
    return result + L'\"';
}
struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~Handle() { if (value != INVALID_HANDLE_VALUE && value) CloseHandle(value); }
};

// The launcher outlives the game so a crash in the child also restores the
// original desktop. Neither mode change writes Windows display preferences.
class PlayDisplayMode {
    Handle session_;
    std::wstring device_;
    DEVMODEW original_{};
    std::vector<DISPLAYCONFIG_PATH_INFO> paths_;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes_;
    bool changed_ = false;
    static constexpr DWORD fields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL |
                                    DM_DISPLAYFREQUENCY | DM_DISPLAYFLAGS;
    static bool isGameMode(const DEVMODEW& mode) {
        return mode.dmPelsWidth == 1920 && mode.dmPelsHeight == 1080 &&
               mode.dmDisplayFrequency == 60 && !(mode.dmDisplayFlags & DM_INTERLACED);
    }
    void captureDesktop() {
        UINT32 pathCount = 0, modeCount = 0;
        LONG status;
        do {
            if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
                throw std::runtime_error("Cannot read the active display configuration.");
            paths_.resize(pathCount);
            modes_.resize(modeCount);
            status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths_.data(),
                                        &modeCount, modes_.data(), nullptr);
        } while (status == ERROR_INSUFFICIENT_BUFFER);
        if (status != ERROR_SUCCESS) throw std::runtime_error("Cannot capture desktop signal timings.");
        paths_.resize(pathCount);
        modes_.resize(modeCount);
    }
public:
    // False means Windows offered no usable mode and the desktop is unchanged.
    bool enter() {
        session_.value = CreateMutexW(nullptr, FALSE, L"Local\\DarkRecompTemporaryDisplayMode");
        if (!session_.value) throw std::runtime_error("Cannot reserve the game display session.");
        if (GetLastError() == ERROR_ALREADY_EXISTS)
            throw std::runtime_error("A temporary game display session is already running.");
        MONITORINFOEXW monitor{};
        monitor.cbSize = sizeof(monitor);
        if (!GetMonitorInfoW(MonitorFromPoint({0,0}, MONITOR_DEFAULTTOPRIMARY), &monitor))
            throw std::runtime_error("Cannot identify the primary monitor.");
        device_ = monitor.szDevice;
        original_.dmSize = sizeof(original_);
        if (!EnumDisplaySettingsExW(device_.c_str(), ENUM_CURRENT_SETTINGS, &original_, 0))
            throw std::runtime_error("Cannot read the current desktop mode.");
        if (isGameMode(original_)) return true;
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        for (DWORD i = 0; EnumDisplaySettingsExW(device_.c_str(), i, &mode, 0); ++i) {
            if (!isGameMode(mode) || mode.dmBitsPerPel != original_.dmBitsPerPel) continue;
            if (paths_.empty()) captureDesktop();
            mode.dmFields = fields;
            if (ChangeDisplaySettingsExW(device_.c_str(), &mode, nullptr, CDS_FULLSCREEN, nullptr) != DISP_CHANGE_SUCCESSFUL)
                continue;
            changed_ = true;
            DEVMODEW actual{};
            actual.dmSize = sizeof(actual);
            if (EnumDisplaySettingsExW(device_.c_str(), ENUM_CURRENT_SETTINGS, &actual, 0) && isGameMode(actual)) return true;
            throw std::runtime_error("Windows did not activate the requested 1080p 60 Hz mode.");
        }
        return false;
    }
    bool restore() {
        if (!changed_) return true;
        // A GDI desktop mode can be scaled into a different physical signal.
        // Restore both, including the original scaling policy and refresh timing.
        if (SetDisplayConfig(UINT32(paths_.size()), paths_.data(), UINT32(modes_.size()), modes_.data(),
                             SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG) != ERROR_SUCCESS) {
            original_.dmFields = fields;
            ChangeDisplaySettingsExW(device_.c_str(), &original_, nullptr, 0, nullptr);
            return false;
        }
        changed_ = false;
        return true;
    }
    ~PlayDisplayMode() { restore(); }
};
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    try {
        bool muted = true;
        bool captureFrames = false;
        bool shadowCapture = false;
        enum class DisplayRequest { Desktop, Prefer1080p60, Require1080p60 };
        auto displayRequest = DisplayRequest::Desktop;
        int argumentCount=0;
        auto rawArguments=CommandLineToArgvW(GetCommandLineW(),&argumentCount);
        if(!rawArguments)throw std::runtime_error("Cannot parse launcher arguments.");
        struct FreeArguments {wchar_t** value;~FreeArguments(){LocalFree(value);}} freeArguments{rawArguments};
        std::vector<std::wstring> forwarded;
        std::filesystem::path requestedGameDirectory;
        for (int i=1;i<argumentCount;++i) {
            const std::wstring option=rawArguments[i];
            if (option == L"--sound") muted = false;
            else if (option == L"--mute") muted = true;
            else if (option == L"--capture-frames") captureFrames = true;
            else if (option == L"--shadow-capture") shadowCapture = true;
            else if (option == L"--display-1080p60") displayRequest = DisplayRequest::Require1080p60;
            else if (option == L"--prefer-display-1080p60") displayRequest = DisplayRequest::Prefer1080p60;
            else if(option==L"--game-dir") {
                if(++i==argumentCount)throw std::runtime_error("--game-dir requires a directory.");
                requestedGameDirectory=std::filesystem::absolute(rawArguments[i]);
            }
            else forwarded.push_back(option);
        }
        std::vector<wchar_t> module(32768);
        const DWORD length = GetModuleFileNameW(nullptr, module.data(), DWORD(module.size()));
        if (!length || length >= module.size()) throw std::runtime_error("Cannot locate the preview launcher.");
        const auto binaryDirectory = std::filesystem::path(module.data()).parent_path();
        const auto executable = binaryDirectory / L"DarkRecomp.exe";
        auto root = binaryDirectory;
        bool found = false;
        if(!requestedGameDirectory.empty()) {
            found=std::filesystem::is_regular_file(requestedGameDirectory/L"default.xex");
            root=requestedGameDirectory.parent_path();
        }
        else for (unsigned i = 0; i < 4; ++i) {
            if (std::filesystem::is_regular_file(root / L"Darkness/default.xex")) { found = true; break; }
            root = root.parent_path();
        }
        if (!found || !std::filesystem::is_regular_file(executable))
            throw std::runtime_error("Keep this launcher beside DarkRecomp.exe in the built project, with the original Darkness assets present.");

        SYSTEMTIME now{};
        GetSystemTime(&now);
        wchar_t name[96]{};
        swprintf_s(name, L"desktop-%04u%02u%02u-%02u%02u%02u-%03u-%lu", now.wYear, now.wMonth,
                   now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds, GetCurrentProcessId());
        const auto runDirectory = root / L"build_native/run";
        std::filesystem::create_directories(runDirectory);
        const auto evidence = runDirectory / name;
        if (!std::filesystem::create_directory(evidence))
            throw std::runtime_error("Refusing to reuse an existing preview evidence directory.");
        SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        Handle log{CreateFileW((evidence / L"runtime.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                              &inheritable, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
        Handle input{CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &inheritable, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
        if (log.value == INVALID_HANDLE_VALUE || input.value == INVALID_HANDLE_VALUE)
            throw std::runtime_error("Cannot open the preview diagnostic log.");

        std::wstring command = quote(executable) + L" --game-dir " + quote(root / L"Darkness") +
            L" --timeout-ms 0 --engine-preview --trace-frame-hitches" + (muted ? L" --mute" : L"");
        if(!requestedGameDirectory.empty())command=quote(executable)+L" --game-dir "+quote(requestedGameDirectory)+
            L" --timeout-ms 0 --engine-preview --trace-frame-hitches"+(muted?L" --mute":L"");
        for(const auto& option:forwarded)command+=L" "+quote(std::filesystem::path(option));
        // Captures synchronously read back the GPU and write a full BMP on the
        // display thread. Keep that diagnostic work out of normal gameplay.
        if (captureFrames) command += L" --preview-frame " + quote(evidence / L"preview.bmp");
        if (shadowCapture) command += L" --shadow-capture " + quote(evidence / L"render");
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdOutput = startup.hStdError = log.value;
        startup.hStdInput = input.value;
        PROCESS_INFORMATION process{};
        PlayDisplayMode displayMode;
        const bool temporaryDisplay = displayRequest != DisplayRequest::Desktop;
        if (temporaryDisplay && !displayMode.enter()) {
            if (displayRequest == DisplayRequest::Require1080p60)
                throw std::runtime_error("The monitor could not switch to 1920x1080 at 60 Hz.");
            constexpr char message[] = "[Display] 1080p60 unavailable. Using the current desktop mode.\r\n";
            DWORD written = 0;
            WriteFile(log.value, message, sizeof(message) - 1, &written, nullptr);
        }
        // Inherit the interactive launcher's desktop. CREATE_NO_WINDOW suppresses
        // only a console; the child's native game window remains visible.
        if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                            CREATE_NO_WINDOW, nullptr, root.c_str(), &startup, &process))
            throw std::runtime_error("Cannot start DarkRecomp.exe on the interactive desktop.");
        CloseHandle(process.hThread);
        Handle child{process.hProcess};
        if (temporaryDisplay) {
            if (WaitForSingleObject(child.value, INFINITE) != WAIT_OBJECT_0)
                throw std::runtime_error("Cannot wait for the game to exit.");
            if (!displayMode.restore()) throw std::runtime_error("Windows could not restore the original desktop mode.");
            DWORD exitCode = 0;
            if (GetExitCodeProcess(child.value, &exitCode)) return static_cast<int>(exitCode);
        }
        return 0;
    } catch (const std::exception& error) {
        MessageBoxA(nullptr, error.what(), "DarkRecomp preview launch failed", MB_OK | MB_ICONERROR);
        return 1;
    }
}
