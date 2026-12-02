#include "windows.h"
#include <cerrno>
#include <filesystem>
#include <string>
#include <vector>
#include <unistd.h>

namespace {
DWORD settingsError(int error) {
    switch (error) {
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
    default:
        return ERROR_INVALID_PARAMETER;
    }
}
} // namespace

UINT GetTempFileNameW(const wchar_t *directory, const wchar_t *prefix, UINT unique, wchar_t *output) {
    if (!directory || !output) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    try {
        const auto root = std::filesystem::path(DarkMacUtf8(directory));
        const auto shortPrefix = DarkMacUtf8(std::wstring(prefix ? prefix : L"tmp").substr(0, 3).c_str());
        std::string path;
        if (unique) {
            path = (root / (shortPrefix + std::to_string(unique) + ".tmp")).string();
        } else {
            path = (root / (shortPrefix + "XXXXXX")).string();
            std::vector<char> writable(path.begin(), path.end());
            writable.push_back(0);
            const int descriptor = mkstemp(writable.data());
            if (descriptor < 0) {
                SetLastError(settingsError(errno));
                return 0;
            }
            close(descriptor);
            path.assign(writable.data());
        }
        const auto wide = DarkMacWide(path.c_str());
        if (wide.size() >= MAX_PATH) {
            if (!unique)
                unlink(path.c_str());
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return 0;
        }
        std::wmemcpy(output, wide.c_str(), wide.size() + 1);
        SetLastError(ERROR_SUCCESS);
        return unique ? unique : 1;
    } catch (...) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
}

BOOL CopyFileW(const wchar_t *source, const wchar_t *destination, BOOL failIfExists) {
    if (!source || !destination) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    try {
        std::error_code error;
        const auto options = failIfExists ? std::filesystem::copy_options::none
                                          : std::filesystem::copy_options::overwrite_existing;
        const bool result =
            std::filesystem::copy_file(DarkMacUtf8(source), DarkMacUtf8(destination), options, error);
        SetLastError(result ? ERROR_SUCCESS : settingsError(error.value()));
        return result;
    } catch (...) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
}

UINT GetPrivateProfileIntW(const wchar_t *section, const wchar_t *key, int fallback, const wchar_t *path) {
    wchar_t text[64]{};
    const auto defaultText = std::to_wstring(fallback);
    GetPrivateProfileStringW(section, key, defaultText.c_str(), text, 64, path);
    return UINT(std::wcstol(text, nullptr, 10));
}
