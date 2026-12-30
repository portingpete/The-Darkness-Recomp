#pragma once
#include "achievements.h"
#include <filesystem>
#include <span>

namespace DarkRecomp::Native::RecompLauncher {
#if defined(_WIN32)
// Establish our own watcher target before RecompLauncher searches for other
// ports of this title. Publish the setup receipt last. Preserve existing files.
void prepareProfileFiles(const std::filesystem::path& profile);
#endif
// Starts only when the launcher has supplied a local RL_SESSION.
void start(bool diagnostic) noexcept;
void stop() noexcept;
void framePresented() noexcept;
void checkpointRead() noexcept;
void developerAction() noexcept;
// Called under the achievement lock, only after atomic progress persistence.
// False only if the Proton mirror needs a retry. The local save succeeded.
bool committed(std::span<const Achievements::Entry> before,
               std::span<const Achievements::Entry> after) noexcept;
}
