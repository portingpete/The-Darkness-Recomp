#pragma once

#include <windows.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <initializer_list>

namespace DarkRecomp::Native {

struct ProfileFilePart {
    const void* data;
    std::size_t size;
};

// Callers validate the destination and create the directory. Use a sibling
// no longer than 545407EE.toml, the shortest of these profile filenames.
// Create each temporary exclusively so a reused process ID cannot overwrite
// or delete another writer's work.
inline DWORD writeProfileFile(const std::filesystem::path& target,
                              std::initializer_list<ProfileFilePart> parts,
                              DWORD flags = MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) {
    static std::atomic<uint32_t> sequence{0};
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        char name[14]{};
        std::snprintf(name, sizeof(name), "~%08X%04X", unsigned(GetCurrentProcessId()),
                      sequence.fetch_add(1, std::memory_order_relaxed) & 0xffffu);
        const auto temporary = target.parent_path() / name;
        HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            const auto error = GetLastError();
            if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS) continue;
            return error ? error : ERROR_WRITE_FAULT;
        }

        DWORD error = ERROR_SUCCESS;
        for (auto part : parts) {
            DWORD written = 0;
            if (part.size > UINT32_MAX || !WriteFile(file, part.data, DWORD(part.size), &written, nullptr) ||
                written != part.size) {
                error = ERROR_WRITE_FAULT;
                break;
            }
        }
        if (!error && (flags & MOVEFILE_WRITE_THROUGH) && !FlushFileBuffers(file)) error = ERROR_WRITE_FAULT;
        if (!CloseHandle(file) && !error) error = ERROR_WRITE_FAULT;
        if (!error && MoveFileExW(temporary.c_str(), target.c_str(), flags)) return ERROR_SUCCESS;
        if (!error) error = GetLastError();
        DeleteFileW(temporary.c_str());
        return error ? error : ERROR_WRITE_FAULT;
    }
    return ERROR_FILE_EXISTS;
}
}
