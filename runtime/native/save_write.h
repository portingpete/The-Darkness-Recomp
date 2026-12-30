#pragma once

#include "user_data_paths.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace DarkRecomp::Native::Storage {

// Six hex digits keep _xcontent.meta.tmp.XXXXXX no longer than the
// shortest valid container plus its metadata (00000001_X/_xcontent.meta).
// Names can wrap or collide. Callers reserve every file/directory exclusively.
inline std::string saveScratchTag() {
    static std::atomic<uint32_t> next{uint32_t(GetTickCount64()) ^ (uint32_t(GetCurrentProcessId()) << 12)};
    char tag[7]{};
    std::snprintf(tag, sizeof(tag), "%06X", next.fetch_add(1, std::memory_order_relaxed) & 0xffffffu);
    return tag;
}

// The retail savedrive writes a padded stream on one handle, reopens it
// synchronously to set EOF, then unmounts. The first NtClose is too early to
// publish. Keep both opens on one private file outside the guest mount.
class SaveWrite {
    HANDLE original_ = INVALID_HANDLE_VALUE;
    HANDLE pin_ = INVALID_HANDLE_VALUE;
    std::filesystem::path staging_;
    std::mutex mutex_;
    bool failed_ = false;
    uint64_t length_ = 0;
    std::vector<std::pair<uint64_t, uint64_t>> ranges_;

    static bool close(HANDLE& h) {
        if (h == INVALID_HANDLE_VALUE) return true;
        bool ok = CloseHandle(h) != FALSE;
        h = INVALID_HANDLE_VALUE;
        return ok;
    }

public:
    const std::filesystem::path target;

    explicit SaveWrite(std::filesystem::path path) : target(std::move(path)) {}
    ~SaveWrite() {
        close(pin_);
        close(original_);
        if (!staging_.empty()) DeleteFileW(staging_.wstring().c_str());
    }

    bool prepare() {
        if (!ordinaryUserDataPath(target, UserDataPathKind::File)) return false;
        // Match the guest writer's sharing rights on the old file. This
        // also refuses read-only destinations and conflicting writers.
        original_ = CreateFileW(target.wstring().c_str(), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (!replacing() && GetLastError() != ERROR_FILE_NOT_FOUND) return false;
        for (int attempt = 0; attempt < 64; ++attempt) {
            auto candidate = target.parent_path().parent_path() / ("_xcontent.meta.tmp." + saveScratchTag());
            pin_ = CreateFileW(candidate.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (pin_ != INVALID_HANDLE_VALUE) {
                staging_ = std::move(candidate);
                return true;
            }
            const auto error = GetLastError();
            if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) return false;
        }
        return false;
    }

    bool replacing() const { return original_ != INVALID_HANDLE_VALUE; }
    const std::filesystem::path& staging() const { return staging_; }

    void recordWrite(uint64_t offset, uint32_t size, uint64_t actual, uint32_t status) {
        std::lock_guard lock(mutex_);
        if (status || actual != size || offset > INT64_MAX - uint64_t(size) || length_)
            failed_ = true;
        else if (size)
            ranges_.emplace_back(offset, offset + size);
    }
    void recordStatus(uint32_t status, uint32_t kind = 0, uint64_t value = 0) {
        std::lock_guard lock(mutex_);
        if (status || kind == 13) failed_ = true;
        if (kind == 20) length_ = value;
    }

    bool publish() {
        std::lock_guard lock(mutex_);
        if (failed_ || !length_) return false;
        // Completions may arrive out of order. An EOF extending beyond the
        // written prefix would otherwise silently publish a sparse save.
        std::sort(ranges_.begin(), ranges_.end());
        uint64_t prefix = 0;
        for (auto [first, last] : ranges_) {
            if (first > prefix) break;
            prefix = (std::max)(prefix, last);
        }
        if (prefix < length_) return false;
        HANDLE out = CreateFileW(staging_.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE) return false;
        BY_HANDLE_FILE_INFORMATION info{};
        bool ok = GetFileInformationByHandle(out, &info) && info.nNumberOfLinks == 1 &&
                  (uint64_t(info.nFileSizeHigh) << 32 | info.nFileSizeLow) == length_ && FlushFileBuffers(out);
        const DWORD flags = MOVEFILE_WRITE_THROUGH | (replacing() ? MOVEFILE_REPLACE_EXISTING : 0);
        if (!close(out) || !ok || !close(pin_) || !close(original_)) return false;
        if (!MoveFileExW(staging_.wstring().c_str(), target.wstring().c_str(), flags)) return false;
        staging_.clear();
        return true;
    }
};
}  // namespace DarkRecomp::Native::Storage
