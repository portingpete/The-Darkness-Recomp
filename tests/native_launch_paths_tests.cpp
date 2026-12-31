#include "app/windows/native_launch_paths.h"
#include "app/windows/game_setup.h"
#include "app/windows/dxvk_backend.h"
#include <windows.h>
#include <shellapi.h>
#include <cstdio>
#include <fstream>
#include <string_view>

namespace {
namespace fs = std::filesystem;
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
void incompleteDxvkPairs(const fs::path& bin, const fs::path& cache) {
    // A pair in the working directory must never supply a missing DLL in
    // the executable's dxvk folder. Only use inert files in this test.
    const auto unrelated = fs::current_path() / L"dxvk";
    const auto local = bin / L"dxvk";
    fs::create_directory(unrelated);
    fs::create_directory(local);
    constexpr const wchar_t* names[] = {L"dxgi.dll", L"d3d11.dll"};
    for (const auto* name : names) std::ofstream(unrelated / name) << "fixture";
    SetEnvironmentVariableW(L"DXVK_LOG_PATH", nullptr);
    SetEnvironmentVariableW(L"DXVK_SHADER_CACHE_PATH", nullptr);
    for (const auto* name : names) {
        fs::copy_file(unrelated / name, local / name);
        bool rejected = false;
        try { DarkRecomp::selectDxvk(bin, cache); }
        catch (const std::runtime_error& e) {
            rejected = std::string_view(e.what()).find("requires the x64 DXVK pair") != std::string_view::npos;
        }
        require(rejected, "Incomplete local DXVK pair did not fail before loading");
        require(!fs::exists(cache), "Rejected DXVK pair created the shader cache");
        fs::remove(local / name);
    }
}
void dxvkStorage(const fs::path& root) {
    // This test process owns its environment and loads no graphics DLLs.
    auto path = [](const wchar_t* key) {
        wchar_t value[32768]{};
        const auto length = GetEnvironmentVariableW(key, value, DWORD(std::size(value)));
        require(length && length < std::size(value), "Missing DXVK environment path");
        return fs::path(value);
    };
    constexpr auto logs = L"DXVK_LOG_PATH";
    constexpr auto shaders = L"DXVK_SHADER_CACHE_PATH";
    const auto cache = root / L"test \u00e9 & profile/cache/dxvk";
    SetEnvironmentVariableW(logs, nullptr);
    SetEnvironmentVariableW(shaders, nullptr);
    DarkRecomp::configureDxvkStorage(cache);
    require(fs::is_directory(cache) && path(logs) == cache && path(shaders) == cache,
            "DXVK did not use the private cache directory");
    SetEnvironmentVariableW(logs, L"none");
    const auto other = root / L"other profile/cache/dxvk";
    DarkRecomp::configureDxvkStorage(other);
    require(path(logs) == L"none" && path(shaders) == cache && !fs::exists(other),
            "Explicit DXVK overrides were ignored");
    SetEnvironmentVariableW(shaders, nullptr);
    DarkRecomp::configureDxvkStorage(other);
    require(path(logs) == L"none" && path(shaders) == other && fs::is_directory(other),
            "Independent DXVK log and shader paths did not survive");
}
void gameFile(const fs::path& root, bool complete = true) {
    fs::create_directories(root / L"Darkness");
    std::ofstream(root / L"Darkness/default.xex") << "fixture";
    if (complete) {
        fs::create_directory(root / L"Darkness/Content");
        fs::create_directory(root / L"Darkness/System");
    }
}
void requireMissing(const fs::path& executable) {
    bool missing = false;
    try { DarkRecomp::findInstalledGameDirectory(executable); }
    catch (const std::runtime_error&) { missing = true; }
    require(missing, "Missing assets selected an unrelated game directory");
}
}

int main() {
    const auto originalDirectory = fs::current_path();
    const auto root = fs::temp_directory_path() /
        (L"DarkRecomp launch paths & \u00e9 " + std::to_wstring(GetCurrentProcessId()) + L"-" +
         std::to_wstring(GetTickCount64()));
    // Create a fresh, owned fixture. Restore cwd before removing this directory.
    if (!fs::create_directory(root)) return 1;
    int result = 0;
    try {
        const auto installation = root / L"installed game";
        const auto binary = installation / L"build_native/Release/DarkRecomp.exe";
        fs::create_directories(binary.parent_path());
        gameFile(installation);
        const auto unrelated = root / L"unrelated working directory";
        gameFile(unrelated);
        fs::current_path(unrelated);
        incompleteDxvkPairs(binary.parent_path(), root / L"unused cache");
        require(DarkRecomp::releaseDirectory(binary.parent_path()) == installation &&
                DarkRecomp::releaseDirectory(unrelated) == unrelated,
                "Portable root moved out of the installation");
        const auto selected = unrelated / L"Darkness";
        require(DarkRecomp::gameDirectoryArgument(L"--game", L"Darkness") == selected &&
                DarkRecomp::gameDirectoryArgument(L"--game", L"Darkness/") == selected &&
                DarkRecomp::gameDirectoryArgument(L"--game-dir", L"Darkness\\.") == selected &&
                DarkRecomp::gameDirectoryArgument(L"--game-dir", selected.root_path()) == selected.root_path() &&
                DarkRecomp::gameDirectoryArgument(L"--game", L"Darkness/DEFAULT.XEX") == selected &&
                DarkRecomp::gameDirectoryArgument(L"--rom", L"Darkness/default.xex") == selected,
                "Game-path aliases disagree about the selected dump");
        for (const auto* invalid : {L"", L"--fullscreen", L"disc.iso"}) {
            bool rejected = false;
            try { (void)DarkRecomp::gameDirectoryArgument(L"--rom", invalid); }
            catch (const std::runtime_error&) { rejected = true; }
            require(rejected, "Invalid --rom was accepted");
        }
        require(DarkRecomp::findInstalledGameDirectory(binary) == installation / L"Darkness",
                "Release layout was resolved from cwd instead of the EXE");

        gameFile(binary.parent_path(), false);
        require(DarkRecomp::findInstalledGameDirectory(binary) == installation / L"Darkness",
                "Incomplete game beside the EXE hid a valid release dump");
        gameFile(binary.parent_path());
        require(DarkRecomp::findInstalledGameDirectory(binary) == binary.parent_path() / L"Darkness",
                "Assets beside the EXE did not take priority");
        requireMissing(root / L"missing/Release/DarkRecomp.exe");

        const auto directoryOnly = root / L"directory-only";
        fs::create_directories(directoryOnly / L"Darkness/default.xex");
        requireMissing(directoryOnly / L"DarkRecomp.exe");
        const auto distant = root / L"distant";
        gameFile(distant);
        requireMissing(distant / L"one/two/three/four/DarkRecomp.exe");

        const auto external = root / L"portable/\u00e9 & disc";
        const auto location = root / L"portable/DarkRecomp.dump-path";
        gameFile(external, false);
        const auto dump = external / L"Darkness";
        require(!DarkRecomp::completeDump(dump), "Accepted a dump without Content or System");
        fs::create_directories(dump / L"Content");
        fs::create_directories(dump / L"System");
        { std::ofstream bad(location, std::ios::binary); bad << "\xff\xfe"; }
        require(DarkRecomp::rememberedDump(location).empty(), "Invalid UTF-8 broke setup");
        {
            std::ofstream bad(location, std::ios::binary);
            const auto bytes = dump.generic_u8string();
            bad.write(reinterpret_cast<const char*>(bytes.data()), bytes.size()) << '\0' << "ignored";
        }
        require(DarkRecomp::rememberedDump(location).empty(), "Accepted a truncated remembered path");
        DarkRecomp::rememberDump(location, dump / L"");
        require(DarkRecomp::rememberedDump(location) == dump, "Trailing slash moved the profile");
        DarkRecomp::rememberDump(location, dump);
        require(DarkRecomp::rememberedDump(location) == dump, "Remembered dump did not round-trip");
        const auto minimum = (root / L"x" / location.filename()).native().size();
        if (minimum < MAX_PATH) {
            const auto deep = root / std::wstring(MAX_PATH - minimum, L'x');
            require(fs::create_directory(deep), "Could not create a long launcher profile");
            const auto pointer = deep / location.filename();
            DarkRecomp::rememberDump(pointer, dump);
            DarkRecomp::rememberDump(pointer, selected);
            require(pointer.native().size() == MAX_PATH - 1 && DarkRecomp::rememberedDump(pointer) == selected,
                    "Long launcher profile lost the selected game directory");
        }
        const DarkRecomp::GameSetup settings{binary.parent_path(), {}};
        const auto portableProfile = installation / L"user-data";
        const auto managedProfile = root / L"launcher profile";
        const DarkRecomp::GameSetup managed{binary.parent_path(), managedProfile};
        const auto noInstalledProfile = [](const DarkRecomp::GameSetup& place) {
            try { (void)place.installedProfile(); }
            catch (const std::runtime_error&) { return true; }
            return false;
        };
        require(noInstalledProfile(settings), "A new profile was inferred from a bundled dump alone");
        fs::create_directories(installation / L"saves/00000001_DEFAULT");
        require(settings.installedProfile() == installation && noInstalledProfile(managed),
                "Installed profile missed existing saves or displaced a managed profile");
        require(settings.profileFor(installation / L"Darkness").empty() &&
                settings.profileFor(dump) == portableProfile,
                "Wrong profile for a bundled or external game");
        fs::create_directories(external / L"saves/00000001_DEFAULT");
        require(settings.profileFor(dump).empty(), "External legacy saves became inaccessible");
        fs::create_directories(portableProfile);
        { std::ofstream settingsFile(portableProfile / L"DarkRecomp.settings.ini"); settingsFile << "[Display]"; }
        require(settings.profileFor(dump) == portableProfile &&
                managed.profileFor(dump) == managedProfile &&
                managed.profileFor(installation / L"Darkness") == managedProfile,
                "Managed, portable and legacy profile priority changed");
        fs::create_directory(managedProfile);
        DarkRecomp::rememberDump(settings.locationFile(), dump);
        DarkRecomp::rememberDump(managed.locationFile(), selected);
        require(settings.installedGame() == dump && managed.installedGame() == selected,
                "Settings launcher and game disagree about the selected dump");
        const auto directoryArgument = dump / L"";
        const auto command = DarkRecomp::quotePathArgument(binary) + L" --game-dir " +
            DarkRecomp::quotePathArgument(directoryArgument) + L" --user-data-dir " +
            DarkRecomp::quotePathArgument(managedProfile);
        int argc = 0;
        auto argv = CommandLineToArgvW(command.c_str(), &argc);
        const bool roundTrip = argv && argc == 5 && argv[0] == binary &&
            argv[2] == directoryArgument && argv[4] == managedProfile;
        LocalFree(argv);
        require(roundTrip, "Quoted game and profile paths failed to round-trip");
        fs::rename(location.parent_path(), root / L"moved");
        require(settings.installedGame() == binary.parent_path() / L"Darkness",
                "Missing remembered dump did not fall back to the installed game");
        const auto movedDump = root / L"moved/\u00e9 & disc/Darkness";
        const auto movedLocation = root / L"moved/DarkRecomp.dump-path";
        require(DarkRecomp::rememberedDump(movedLocation) == movedDump, "Moving broke the portable dump path");
        fs::remove(movedDump / L"default.xex");
        require(DarkRecomp::rememberedDump(movedLocation).empty(), "Selected an incomplete remembered dump");
        dxvkStorage(root);
        puts("Native executable-relative launch paths passed.");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        result = 1;
    }
    fs::current_path(originalDirectory);
    fs::remove_all(root);
    return result;
}
