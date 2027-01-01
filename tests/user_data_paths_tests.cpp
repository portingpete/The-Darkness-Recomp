#include "runtime/native/user_data_paths.h"
#include "renderer/d3d11/shader_bytecode_cache.h"
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

using namespace DarkRecomp::Native;
namespace fs = std::filesystem;
namespace ShaderCache = DarkRecomp::ShaderBytecodeCache;
static void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
template<class Action> static void rejected(Action action, const char* message) {
    bool failed = false;
    try { action(); } catch (const std::exception&) { failed = true; }
    check(failed, message);
}
struct Fixture {
    fs::path root, game, profile;
    std::vector<fs::path> files, directories;
    Fixture() {
        root = fs::temp_directory_path() / (L"DarkRecomp-user-data-test-" +
            std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        check(fs::create_directory(root), "fixture directory already exists");
        game = root / L"game"; profile = root / L"private profile";
        check(fs::create_directory(game), "cannot create fake game directory");
    }
    void write(const fs::path& path, const char* text) {
        std::ofstream output(path, std::ios::binary);
        check(bool(output << text), "cannot write owned fixture");
        files.push_back(path);
    }
    fs::path directory(const fs::path& path) {
        check(fs::create_directory(path), "cannot create owned fixture directory");
        directories.push_back(path);
        return path;
    }
    ~Fixture() {
        std::error_code ignored;
        for (auto it = files.rbegin(); it != files.rend(); ++it) fs::remove(*it, ignored);
        for (auto it = directories.rbegin(); it != directories.rend(); ++it) fs::remove(*it, ignored);
        // Only remove known files and empty directories created by this fixture.
        for (const auto& path : {profile / L"DarkRecomp.settings.ini", profile / L"cache",
             profile / L"saves", profile, game, root / L"saves", root})
            fs::remove(path, ignored);
    }
};
static void pathsAndValidation(Fixture& fixture) {
    const auto legacy = resolveUserDataPaths(fixture.game);
    check(!legacy.isolated && legacy.settings == fixture.root / L"DarkRecomp.settings.ini" &&
          legacy.saves == fixture.root / L"saves" && legacy.shaderCache.empty(), "omitted flag changed legacy paths");
    check(legacy.guestCache == fixture.root / L"build_native/run/cache" &&
          legacy.menuCache == fixture.root / L"build_native/run/native-menu" &&
          legacy.developerCache == fixture.root / L"build_native/run/developer-weapons", "legacy cache locations changed");
    prepareUserDataDirectory(legacy);
    check(!fs::exists(legacy.saves) && !fs::exists(legacy.guestCache), "omitted flag created new directories");
    const auto selected = resolveUserDataPaths(fixture.game, fixture.profile);
    check(selected.guestCache == fixture.profile / L"cache/guest" &&
          selected.menuCache == fixture.profile / L"cache/native-menu" &&
          selected.developerCache == fixture.profile / L"cache/developer-weapons" &&
          selected.shaderCache == fixture.profile / L"cache/shaders", "cache data leaked into launcher backups");
    constexpr wchar_t variable[] = L"RECOMPLAUNCHER_DATA";
    check(SetEnvironmentVariableW(variable, fixture.profile.c_str()) && launcherUserDataDirectory({}) == fixture.profile,
          "launcher data directory was ignored");
    check(SetEnvironmentVariableW(variable, L"relative") && launcherUserDataDirectory(fixture.profile) == fixture.profile,
          "launcher environment overrode the CLI");
    rejected([] { launcherUserDataDirectory({}); }, "relative launcher directory accepted");
    check(SetEnvironmentVariableW(variable, nullptr) && launcherUserDataDirectory({}).empty(),
          "standalone play inherited a launcher profile");
    check(selected.isolated && selected.root == fixture.profile && !fs::exists(fixture.profile),
          "path selection wrote files or lost the private root");
    prepareUserDataDirectory(selected);
    check(fs::is_directory(selected.saves), "private save directory was not prepared");
    fixture.write(selected.settings, "PRIVATE SETTINGS");
    fixture.write(selected.saves / L"probe.tmp", "PRIVATE SAVE");
    fixture.write(fixture.game / L"sentinel.bin", "READ ONLY GAME");
    check(!fs::exists(legacy.settings) && !fs::exists(legacy.saves), "private selection wrote to legacy settings/saves");
    check(userDataCacheDirectory(fixture.game, selected.menuCache, L"build_native/run/native-menu") == selected.menuCache &&
          userDataCacheDirectory(fixture.game, selected.developerCache, L"build_native/run/developer-weapons") == selected.developerCache &&
          userDataCacheDirectory(fixture.game, {}, L"build_native/run/developer-weapons") == legacy.developerCache,
          "explicit/default asset cache output selection changed");
    rejected([] { userDataDirectoryArgument(L""); }, "empty CLI directory accepted");
    rejected([] { userDataDirectoryArgument(L"--fps"); }, "missing CLI directory consumed the next flag");
    rejected([&] { userDataDirectoryArgument((fixture.profile / L"../escape").wstring()); }, "parent segment accepted");
    const auto blocker = fixture.root / L"blocker";
    fixture.write(blocker, "BLOCKER");
    rejected([&] { resolveUserDataPaths(fixture.game, blocker); }, "ordinary file accepted as private root");
    rejected([&] { resolveUserDataPaths(fixture.game, blocker / L"child"); }, "file ancestor accepted as private root");
    fs::remove(selected.settings);
    check(fs::create_directory(selected.settings), "cannot create bad settings fixture");
    rejected([&] { resolveUserDataPaths(fixture.game, fixture.profile); }, "directory accepted as settings destination");
    fs::remove(selected.settings);
    check(!ordinaryUserDataAttributes(FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY) &&
          !ordinaryUserDataAttributes(FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_NORMAL) &&
          !ordinaryUserDataAttributes(INVALID_FILE_ATTRIBUTES), "reparse/unreadable attribute accepted");
    constexpr DWORD mount = IO_REPARSE_TAG_MOUNT_POINT;
    constexpr DWORD linuxLink = 0xa000001d; // IO_REPARSE_TAG_LX_SYMLINK
    constexpr DWORD synthetic = ERROR_NOT_A_REPARSE_POINT;
    using UserDataDetail::syntheticMount;
    using UserDataDetail::linuxRuntimeDirectory;
    check(linuxRuntimeDirectory(true, 0, L"root/linux-install") &&
          !linuxRuntimeDirectory(false, 0, L"root/linux-install") &&
          !linuxRuntimeDirectory(true, 1, L"saves/linux-install") &&
          !linuxRuntimeDirectory(true, 0, L"root/saves") &&
          !linuxRuntimeDirectory(true, 0, L"root/cache") &&
          !linuxRuntimeDirectory(true, 0, L"root/linux-install-old"),
          "Linux runtime boundary changed profile validation");
    check(syntheticMount(true, mount, mount, synthetic), "Wine mount ancestor rejected");
    check(!syntheticMount(false, mount, mount, synthetic) &&
          !syntheticMount(true, linuxLink, mount, synthetic) &&
          !syntheticMount(true, IO_REPARSE_TAG_SYMLINK, mount, synthetic) &&
          !syntheticMount(true, mount, 0, synthetic) &&
          !syntheticMount(true, mount, mount, ERROR_SUCCESS) &&
          !syntheticMount(true, mount, mount, ERROR_ACCESS_DENIED),
          "real junction, link or unverified mount accepted");
    check(!ordinaryUserDataPath(blocker / L"child") &&
          !ordinaryUserDataPath(blocker / L"." / L"child"),
          "non-directory ancestor accepted");
    wchar_t home[32768]{};
    const DWORD length = GetEnvironmentVariableW(L"USERPROFILE", home, DWORD(std::size(home)));
    bool checkedExistingReparse = false;
    if (length && length < std::size(home)) {
        for (const auto* suffix : {L"Local Settings", L"Application Data", L"AppData/Local/Application Data"}) {
            const auto path = fs::path(home) / suffix;
            const DWORD attributes = GetFileAttributesW(path.c_str());
            if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                rejected([&] { userDataDirectoryArgument(path.wstring()); }, "existing profile reparse root accepted");
                check(!ordinaryUserDataPath(path / L"child"), "existing reparse ancestor accepted");
                checkedExistingReparse = true; break;
            }
        }
    }
    std::printf("Existing OS reparse fixture checked=%u; no links created.\n", unsigned(checkedExistingReparse));
    std::ifstream sentinel(fixture.game / L"sentinel.bin", std::ios::binary);
    check(std::string(std::istreambuf_iterator<char>(sentinel), std::istreambuf_iterator<char>()) == "READ ONLY GAME",
          "game sentinel changed");
}
static void launcherPreparation(Fixture& fixture) {
    unsigned verifications = 0, exports = 0;
    fs::path exportedProfile;
    const auto verify = [&] { ++verifications; return "verified fixture"; };
    const auto initialize = [&](const fs::path& path) {
        check(verifications == exports + 1, "launcher export preceded game verification");
        ++exports;
        exportedProfile = path;
    };
    const auto rejectsBeforeExport = [&](const fs::path& profile, const char* message) {
        const auto beforeVerification = verifications, beforeExport = exports;
        rejected([&] { (void)prepareLauncherProfile(profile, verify, initialize); }, message);
        check(verifications == beforeVerification && exports == beforeExport,
              "invalid profile reached game verification or launcher export");
        if (!profile.empty())
            check(!fs::exists(profile / L"achievements"), "invalid profile created an achievement export directory");
    };
    const auto bytes = [](const fs::path& path) {
        std::ifstream input(path, std::ios::binary);
        check(bool(input), "cannot read owned fixture");
        return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    };

    rejectsBeforeExport({}, "prepare accepted an empty profile");
    const auto badSave = fixture.directory(fixture.root / L"prepare invalid saves");
    fixture.write(badSave / L"saves", "SAVE PATH BLOCKER");
    rejectsBeforeExport(badSave, "prepare accepted a file at the save directory");
    check(bytes(badSave / L"saves") == "SAVE PATH BLOCKER", "prepare changed the save path blocker");

    const auto badCache = fixture.directory(fixture.root / L"prepare invalid cache ancestor");
    fixture.write(badCache / L"cache", "CACHE PATH BLOCKER");
    rejectsBeforeExport(badCache, "prepare accepted a file above the cache directories");
    check(bytes(badCache / L"cache") == "CACHE PATH BLOCKER", "prepare changed the cache path blocker");

    const auto badLeaf = fixture.directory(fixture.root / L"prepare invalid cache leaf");
    const auto cache = fixture.directory(badLeaf / L"cache");
    fixture.write(cache / L"shaders", "SHADER CACHE BLOCKER");
    rejectsBeforeExport(badLeaf, "prepare accepted a file at a shader cache directory");
    check(bytes(cache / L"shaders") == "SHADER CACHE BLOCKER", "prepare changed the shader cache blocker");

    const auto badSettings = fixture.directory(fixture.root / L"prepare invalid settings");
    const auto badSettingsPath = fixture.directory(badSettings / L"DarkRecomp.settings.ini");
    rejectsBeforeExport(badSettings, "prepare accepted a directory at the settings file");
    check(fs::is_directory(badSettingsPath), "prepare changed the settings path blocker");

    const auto fresh = fixture.root / L"prepare fresh";
    check(std::string_view(prepareLauncherProfile(fresh, verify, initialize)) == "verified fixture" &&
          exports == 1 && exportedProfile == fresh && !fs::exists(fresh),
          "headless preflight wrote to a fresh profile or skipped its initializer");

    const auto existing = fixture.directory(fixture.root / L"prepare valid existing");
    const auto saves = fixture.directory(existing / L"saves");
    fixture.write(saves / L"achievements.dat", "EXISTING PROGRESSION FIXTURE");
    fixture.write(existing / L"DarkRecomp.settings.ini", "[Display]\r\n");
    const auto progress = fixture.directory(existing / L"achievements") / L"545407EE.toml";
    fixture.write(progress, "EXISTING EXPORT FIXTURE");
    rejected([&] {
        (void)prepareLauncherProfile(existing, []() -> const char* { throw std::runtime_error("fixture revision rejected"); },
                                     initialize);
    }, "prepare swallowed a game-verification error");
    check(exports == 1, "rejected game reached the launcher exporter");
    (void)prepareLauncherProfile(existing, verify, initialize);
    check(exports == 2 && exportedProfile == existing && !fs::exists(existing / L"cache") &&
          bytes(saves / L"achievements.dat") == "EXISTING PROGRESSION FIXTURE" &&
          bytes(existing / L"DarkRecomp.settings.ini") == "[Display]\r\n" &&
          bytes(progress) == "EXISTING EXPORT FIXTURE", "headless preflight changed an existing profile");
}
static void installedProfile(Fixture& fixture) {
    // The external dump and original installed release have different roots.
    const auto external = fixture.game / L"foreign dump";
    const auto installed = resolveUserDataPaths(external, fixture.root, ProfileLayout::Installed);
    const auto original = resolveUserDataPaths(fixture.game);
    check(installed.isolated && installed.layout == ProfileLayout::Installed &&
          installed.settings == original.settings && installed.saves == original.saves &&
          installed.guestCache == original.guestCache && installed.menuCache == original.menuCache &&
          installed.developerCache == original.developerCache &&
          installed.shaderCache == fixture.root / L"build_native/Release/DarkRecompShaderCache",
          "Loading another dump moved the installed profile");
    rejected([&] { resolveUserDataPaths(external, {}, ProfileLayout::Installed); },
             "Empty installed profile was treated as an external profile");
    rejected([&] { resolveUserDataPaths(external, fixture.game / L"..", ProfileLayout::Installed); },
             "Installed profile accepted a parent segment");
    prepareUserDataDirectory(installed);
    check(fs::is_directory(installed.saves) && !fs::exists(fixture.game / L"saves") &&
          !fs::exists(installed.guestCache), "Installed profile wrote to an external dump or created new caches");
    fixture.write(installed.saves / L"keep", "EXISTING");
    fixture.write(fixture.root / L"build_native", "BLOCKED");
    rejected([&] { resolveUserDataPaths(external, fixture.root, ProfileLayout::Installed); },
             "Installed cache with a file ancestor was accepted");
    rejected([&] { prepareUserDataDirectory(installed); }, "Newly obstructed cache passed launch validation");
    check(fs::file_size(installed.saves / L"keep") == 8, "Profile error changed existing progress");
}
static void longShaderPath(Fixture& fixture) {
    // The complete .cso fits in MAX_PATH, but an appended staging suffix would not.
    const auto leaf = ShaderCache::Cache(fixture.root).path(1).filename();
    const auto minimum = (fixture.root / L"x" / leaf).native().size();
    const auto padding = minimum < MAX_PATH ? MAX_PATH - minimum : 1;
    const auto directory = fixture.directory(fixture.root / std::wstring(padding, L'q'));
    // A crashed process may have left a partial file with a reused PID.
    wchar_t name[14]{};
    swprintf_s(name, L"~%08X0000", unsigned(GetCurrentProcessId()));
    const auto stale = directory / name;
    fixture.write(stale, "prior run");
    ShaderCache::Cache cache(directory, true);
    Microsoft::WRL::ComPtr<ID3DBlob> source, loaded;
    check(SUCCEEDED(D3DCreateBlob(4, &source)), "cannot allocate shader cache fixture");
    fixture.files.push_back(cache.path(1));
    for (const auto* bytes : {"cold", "warm"}) {
        std::memcpy(source->GetBufferPointer(), bytes, 4);
        check(cache.save(1, source.Get()), "valid long shader destination failed to persist");
        check(cache.load(1, loaded) && loaded->GetBufferSize() == 4 &&
              std::memcmp(loaded->GetBufferPointer(), bytes, 4) == 0, "wrong shader cache data after replacement");
    }
    for (const auto& entry : fs::directory_iterator(directory))
        check(entry.path() == cache.path(1) || entry.path() == stale, "shader cache leaked a temporary file");
    std::ifstream file(stale, std::ios::binary);
    check(std::string(std::istreambuf_iterator<char>(file), {}) == "prior run", "cache replaced a stale temporary");
}
static void privateShaderFailure(Fixture& fixture) {
    const auto privateCache = resolveUserDataPaths(fixture.game, fixture.profile).shaderCache;
    fs::create_directories(privateCache.parent_path());
    ShaderCache::setDefaultDirectoryOverride(privateCache);
    // Simulate a destination becoming unusable after startup validation.
    fixture.write(privateCache, "BLOCKED CACHE");
    const auto& cache = ShaderCache::defaultCache();
    check(cache.path(123).parent_path() == privateCache, "private shader cache used a shared fallback");
    Microsoft::WRL::ComPtr<ID3DBlob> blob;
    check(SUCCEEDED(D3DCreateBlob(4, &blob)), "CPU-only byte blob allocation failed");
    check(!cache.save(123, blob.Get()), "private shader cache wrote through a blocked directory");
    check(cache.path(456).parent_path() == privateCache, "failed private cache switched to a shared directory");
    rejected([&] { ShaderCache::setDefaultDirectoryOverride(fixture.root / L"other"); }, "late shader directory change accepted");
}
int main() {
    try {
        Fixture fixture;
        pathsAndValidation(fixture);
        launcherPreparation(fixture);
        installedProfile(fixture);
        longShaderPath(fixture);
        privateShaderFailure(fixture);
        std::puts("User data paths passed for default, installed and private roots, asset caches, invalid destinations and shader storage.");
        return 0;
    } catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); return 1; }
}
