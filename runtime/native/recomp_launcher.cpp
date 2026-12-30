#include "recomp_launcher.h"
#include "storage.h"
#if defined(_WIN32)
#include "profile_file.h"
#include "user_data_paths.h"
#include <array>
#include <fstream>
#include <string_view>
#endif
#include <atomic>
#include <cstdio>
#include <vector>

namespace DarkRecomp::Native::RecompLauncher {
namespace {
struct NativeEntry {
    uint32_t id, gamerscore;
    const char *title, *description;
    uint64_t unlockedAt;
};
extern "C" {
uint32_t dark_rl_transport();
bool dark_rl_start(const NativeEntry*, size_t count, bool casual);
void dark_rl_stop();
void dark_rl_unlock(uint32_t id);
void dark_rl_save_loaded(uint64_t frame);
void dark_rl_casual();
}
enum class Transport : uint32_t { Off, Local, Proton };
std::atomic<Transport> active{Transport::Off};
std::atomic<uint64_t> frame{0};
std::atomic<bool> casual{false};

#if defined(_WIN32)
// Setup can race with another setup or a running game. Publish each file
// atomically without replacing an existing writer's result.
bool createIfMissing(const std::filesystem::path& file, std::string_view bytes) {
    requireOrdinaryUserDataPath(file, UserDataPathKind::File);
    if (std::filesystem::exists(file)) return true;
    const auto error = writeProfileFile(file, {{bytes.data(), bytes.size()}}, MOVEFILE_WRITE_THROUGH);
    return !error || ((error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS) &&
        ordinaryUserDataPath(file, UserDataPathKind::File) && std::filesystem::is_regular_file(file));
}

// A Windows process under Proton cannot use the Linux launcher's Unix socket.
// Its x360 watcher also understands a FILETIME table in {data}/achievements.
// This one-way export is expendable. Only saves/achievements.dat is ever loaded.
bool writeProgress(const std::filesystem::path& root, std::span<const Achievements::Entry> entries,
                   bool createOnly) {
    if (root.empty() || !root.is_absolute()) return false;
    const auto directory = root / L"achievements";
    requireOrdinaryUserDataPath(directory, UserDataPathKind::Directory);
    std::filesystem::create_directories(directory);
    const auto file = directory / L"545407EE.toml";
    constexpr std::string_view marker = "# DarkRecomp achievement export\n";
    if (createOnly) return createIfMissing(file, marker);
    requireOrdinaryUserDataPath(file, UserDataPathKind::File);
    if (std::filesystem::exists(file)) {
        std::ifstream in(file, std::ios::binary);
        std::array<char, marker.size()> header{};
        if (!in.read(header.data(), header.size()) ||
            std::string_view(header.data(), header.size()) != marker) return false;
    }
    std::string bytes(marker);
    for (const auto& entry : entries)
        if (entry.unlockedAt)
            bytes += "[unlocked." + std::to_string(entry.id) + "]\nfiletime = " +
                     std::to_string(entry.unlockedAt) + "\n";
    return writeProfileFile(file, {{bytes.data(), bytes.size()}}) == ERROR_SUCCESS;
}
bool exportProgress(std::span<const Achievements::Entry> entries) noexcept {
    if (casual.load()) return true;
    try { return writeProgress(Storage::SaveRoot().parent_path(), entries, false); }
    catch (...) { return false; }
}
#endif
}

#if defined(_WIN32)
void prepareProfileFiles(const std::filesystem::path& profile) {
    // Proton may reuse a differently cased export that Linux cannot find by
    // exact name. Use the decimal title ID and receipt version for prepare.done.
    const auto receipt = profile / L".1414793198.1";
    requireOrdinaryUserDataPath(receipt, UserDataPathKind::File);
    if (!writeProgress(profile, {}, true))
        throw std::runtime_error("Could not initialize the launcher's achievement file.");
    if (!createIfMissing(receipt, "DarkRecomp 545407EE setup 1\n"))
        throw std::runtime_error("Could not write the launcher's setup receipt.");
}
#endif

void start(bool diagnostic) noexcept {
    try {
        const auto mode = static_cast<Transport>(dark_rl_transport());
        if (mode == Transport::Off) return;
        const auto snapshot = Achievements::snapshot();
        if (!snapshot.error.empty() || snapshot.entries.empty()) return;
        casual = diagnostic;
        if (mode == Transport::Local) {
            std::vector<NativeEntry> entries;
            for (const auto& entry : snapshot.entries)
                entries.push_back({entry.id, entry.gamerscore, entry.name.c_str(), entry.description.c_str(), entry.unlockedAt});
            if (!dark_rl_start(entries.data(), entries.size(), diagnostic)) return;
        } else {
#if defined(_WIN32)
            if (diagnostic) return;
            // A reader may have the file open during startup. A later
            // successful local unlock exports the entire persisted table.
            if (!exportProgress(snapshot.entries)) {
                active = mode;
                std::fputs("[RecompLauncher] Cannot export achievement progress yet. Will retry on the next unlock.\n", stderr);
                return;
            }
#else
            return;
#endif
        }
        active = mode;
        std::fprintf(stderr, "[RecompLauncher] Achievement reporting active (%s).\n",
                     mode == Transport::Local ? "native session" : "Xbox 360 progress file");
    } catch (...) {
        std::fputs("[RecompLauncher] Achievement reporting unavailable. Local saves are unaffected.\n", stderr);
    }
}

void stop() noexcept {
#if defined(_WIN32)
    if (active == Transport::Proton) Achievements::retryPendingExport();
#endif
    if (active.exchange(Transport::Off) == Transport::Local) dark_rl_stop();
}
void framePresented() noexcept {
    if (active.load(std::memory_order_relaxed) == Transport::Local) frame.fetch_add(1, std::memory_order_relaxed);
}
void checkpointRead() noexcept {
    if (active == Transport::Local) dark_rl_save_loaded(frame.load(std::memory_order_relaxed));
}
void developerAction() noexcept {
    if (active != Transport::Off && !casual.exchange(true) && active == Transport::Local) dark_rl_casual();
}
bool committed(std::span<const Achievements::Entry> before,
               std::span<const Achievements::Entry> after) noexcept {
    if (active == Transport::Local && before.size() == after.size()) {
        for (size_t i = 0; i < after.size(); ++i)
            if (!before[i].unlockedAt && after[i].unlockedAt && before[i].id == after[i].id)
                dark_rl_unlock(after[i].id);
    }
#if defined(_WIN32)
    else if (active == Transport::Proton && !exportProgress(after)) {
        std::fputs("[RecompLauncher] Cannot update the achievement export. Local progress was saved.\n", stderr);
        return false;
    }
#endif
    return true;
}
}
