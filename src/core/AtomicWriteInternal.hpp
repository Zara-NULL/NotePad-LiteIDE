// SPDX-License-Identifier: MIT
// Internal core-layer atomic file write helper.
//
// The public AtomicFileWriter lives in the platform layer, but the core layer
// (ConfigStore / SessionManager / MappedFileLoader) must stay below platform, so
// this small same-directory temp + MoveFileExW helper is shared here instead.
// Full attribute / ACL preservation is the platform writer's job (SB-D02).
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "core/Encoding.hpp"
#include "core/StringUtil.hpp"

namespace npide::detail {

inline std::string Win32ErrorMessage(unsigned long code) {
    wchar_t* buffer = nullptr;
    const DWORD length = ::FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::string text;
    if (length != 0 && buffer != nullptr) {
        text = str::Trim(WideToUtf8(std::wstring_view(buffer, length)));
    }
    if (buffer != nullptr) {
        ::LocalFree(buffer);
    }
    if (text.empty()) {
        return str::Format("Win32 error 0x%08lX", code);
    }
    return str::Format("%s (0x%08lX)", text.c_str(), code);
}

inline std::filesystem::path MakeTempSibling(const std::filesystem::path& target) {
    static std::atomic<std::uint64_t> counter{0};
    const std::uint64_t sequence = counter.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t tick = static_cast<std::uint64_t>(::GetTickCount64());
    const std::wstring name = target.filename().wstring() + L".npide-" +
                              std::to_wstring(tick) + L"-" + std::to_wstring(sequence) + L".tmp";
    return target.parent_path() / name;
}

// Writes bytes to `target` through a same-directory hidden temp file and an
// atomic MoveFileExW(REPLACE_EXISTING | WRITE_THROUGH). On failure the original
// file is untouched and the temp file is deleted.
inline bool AtomicWriteFileLocal(const std::filesystem::path& target, std::string_view bytes,
                                 std::string* error) {
    if (target.empty()) {
        if (error != nullptr) {
            *error = "empty target path";
        }
        return false;
    }
    std::error_code directoryError;
    const std::filesystem::path parent = target.parent_path();
    if (!parent.empty() && !std::filesystem::exists(parent, directoryError)) {
        std::filesystem::create_directories(parent, directoryError);
        if (directoryError) {
            if (error != nullptr) {
                *error = "cannot create directory: " + directoryError.message();
            }
            return false;
        }
    }
    // Preserve the original attributes of an existing target and never leave
    // the temporary file's HIDDEN/TEMPORARY flags on the replacement.
    const DWORD originalAttributes = ::GetFileAttributesW(target.c_str());
    const bool existed = originalAttributes != INVALID_FILE_ATTRIBUTES;

    std::filesystem::path tempPath;
    HANDLE file = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 16; ++attempt) {
        tempPath = MakeTempSibling(target);
        file = ::CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                             FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            break;
        }
        if (::GetLastError() != ERROR_FILE_EXISTS) {
            break;
        }
    }
    if (file == INVALID_HANDLE_VALUE) {
        if (error != nullptr) {
            *error = "cannot create temp file: " + Win32ErrorMessage(::GetLastError());
        }
        return false;
    }

    bool ok = true;
    std::size_t written = 0;
    while (written < bytes.size()) {
        const std::size_t remaining = bytes.size() - written;
        const DWORD chunk = static_cast<DWORD>(remaining > 0x00100000u ? 0x00100000u : remaining);
        DWORD actual = 0;
        if (!::WriteFile(file, bytes.data() + written, chunk, &actual, nullptr) ||
            actual != chunk) {
            ok = false;
            break;
        }
        written += actual;
    }
    if (ok) {
        ok = ::FlushFileBuffers(file) != FALSE;
    }
    ::CloseHandle(file);
    if (!ok) {
        if (error != nullptr) {
            *error = "write failed: " + Win32ErrorMessage(::GetLastError());
        }
        ::DeleteFileW(tempPath.c_str());
        return false;
    }

    if (!::MoveFileExW(tempPath.c_str(), target.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD moveError = ::GetLastError();
        if (error != nullptr) {
            *error = "atomic replace failed: " + Win32ErrorMessage(moveError);
        }
        ::DeleteFileW(tempPath.c_str());
        return false;
    }
    // MoveFileExW keeps the temp file attributes; restore a normal target.
    DWORD finalAttributes = FILE_ATTRIBUTE_NORMAL;
    if (existed) {
        finalAttributes = originalAttributes & ~static_cast<DWORD>(FILE_ATTRIBUTE_DIRECTORY) &
                          ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY) &
                          ~static_cast<DWORD>(FILE_ATTRIBUTE_TEMPORARY);
        if (finalAttributes == 0) {
            finalAttributes = FILE_ATTRIBUTE_NORMAL;
        }
    }
    (void)::SetFileAttributesW(target.c_str(), finalAttributes);
    return true;
}

}  // namespace npide::detail
