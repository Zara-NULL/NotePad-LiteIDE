// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - atomic file replacement with attribute / ACL preservation
// (SB-D02 / SV-10).
#include "platform/AtomicFileWriter.hpp"

#include <windows.h>

#include <aclapi.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "core/Log.hpp"
#include "core/PathUtil.hpp"
#include "core/Encoding.hpp"
#include "core/StringUtil.hpp"
#include "platform/KnownFolders.hpp"
#include "security/SanitizedLogger.hpp"

namespace npide {

namespace {

std::atomic<std::uint64_t> g_tempCounter{0};

std::filesystem::path MakeTempPath(const std::filesystem::path& target) {
    const std::uint64_t sequence = g_tempCounter.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t tick = static_cast<std::uint64_t>(::GetTickCount64());
    return target.parent_path() /
           (target.filename().wstring() + L".npide-" + std::to_wstring(tick) + L"-" +
            std::to_wstring(sequence) + L".tmp");
}

class TempFileGuard {
public:
    TempFileGuard() = default;
    explicit TempFileGuard(std::filesystem::path path) : path_(std::move(path)) {}
    ~TempFileGuard() {
        if (!committed_ && !path_.empty()) {
            ::DeleteFileW(path_.c_str());
        }
    }
    TempFileGuard(const TempFileGuard&) = delete;
    TempFileGuard& operator=(const TempFileGuard&) = delete;
    void commit() noexcept { committed_ = true; }
    const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
    bool committed_ = false;
};

bool WriteAll(HANDLE file, std::string_view bytes) {
    std::size_t written = 0;
    while (written < bytes.size()) {
        const std::size_t remaining = bytes.size() - written;
        const DWORD chunk = static_cast<DWORD>(remaining > 0x00100000u ? 0x00100000u : remaining);
        DWORD actual = 0;
        if (!::WriteFile(file, bytes.data() + written, chunk, &actual, nullptr)) {
            return false;
        }
        if (actual == 0) {
            return false;
        }
        written += actual;
    }
    return true;
}

// Structured, redacted diagnostics for ACL preservation failures (SR-08):
// never log raw secrets; the path is passed through SanitizedLogger::sanitize.
void WarnSecurityIssue(const char* what, const std::filesystem::path& path,
                       DWORD errorCode) {
    const std::string sanitizedPath =
        SanitizedLogger::sanitize(npide::path::PathToUtf8(path));
    Log::warn("atomic-writer",
              std::string(what) + " path=" + sanitizedPath + " error=" +
                  std::to_string(errorCode) + " (" + sys::formatWin32Error(errorCode) + ")");
}

void PreserveSecurityDescriptor(const std::filesystem::path& from,
                                const std::filesystem::path& to) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PACL dacl = nullptr;
    PSID owner = nullptr;
    PSID group = nullptr;
    const DWORD result = ::GetNamedSecurityInfoW(
        const_cast<LPWSTR>(from.c_str()), SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION,
        &owner, &group, &dacl, nullptr, &descriptor);
    if (result != ERROR_SUCCESS || descriptor == nullptr) {
        if (descriptor != nullptr) {
            ::LocalFree(descriptor);
        }
        WarnSecurityIssue("cannot read security descriptor; DACL not preserved:", from, result);
        return;
    }
    // Only the DACL and its inheritance-protection flag are reapplied; taking
    // ownership would require SeRestorePrivilege on files we do not own.
    // Best effort per SB-D02 ("preserve or warn").
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    SECURITY_INFORMATION securityInfo = DACL_SECURITY_INFORMATION;
    if (::GetSecurityDescriptorControl(descriptor, &control, &revision) != FALSE) {
        securityInfo |= ((control & SE_DACL_PROTECTED) != 0)
                            ? PROTECTED_DACL_SECURITY_INFORMATION
                            : UNPROTECTED_DACL_SECURITY_INFORMATION;
    } else {
        WarnSecurityIssue("cannot query SE_DACL_PROTECTED; inheritance flag may change:", from,
                          ::GetLastError());
    }
    const DWORD setResult = ::SetNamedSecurityInfoW(
        const_cast<LPWSTR>(to.c_str()), SE_FILE_OBJECT, securityInfo, nullptr, nullptr, dacl,
        nullptr);
    if (setResult != ERROR_SUCCESS) {
        WarnSecurityIssue("cannot apply preserved DACL:", to, setResult);
    }
    ::LocalFree(descriptor);
}
std::optional<FILETIME> QueryLastWriteTime(const std::filesystem::path& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        return std::nullopt;
    }
    return data.ftLastWriteTime;
}

}  // namespace

bool atomicWriteFile(const std::filesystem::path& target, std::string_view bytes,
                     const AtomicWriteOptions& options, std::string* error) {
    if (target.empty()) {
        if (error != nullptr) {
            *error = "empty target path";
        }
        return false;
    }
    const DWORD attributes = ::GetFileAttributesW(target.c_str());
    const bool existed = attributes != INVALID_FILE_ATTRIBUTES;
    if (existed && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        if (error != nullptr) {
            *error = "target is a directory";
        }
        return false;
    }
    if (existed && (attributes & FILE_ATTRIBUTE_READONLY) != 0) {
        // Never silently clear the read-only flag of a user file: fail and
        // leave the original bytes untouched (SB-D02).
        if (error != nullptr) {
            *error = "target file is read-only";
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

    std::filesystem::path tempPath = MakeTempPath(target);
    HANDLE file = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 16; ++attempt) {
        file = ::CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                             FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            break;
        }
        if (::GetLastError() != ERROR_FILE_EXISTS) {
            break;
        }
        tempPath = MakeTempPath(target);
    }
    if (file == INVALID_HANDLE_VALUE) {
        if (error != nullptr) {
            *error = "cannot create temp file: " + sys::formatWin32Error(::GetLastError());
        }
        return false;
    }
    TempFileGuard guard(tempPath);

    bool ok = WriteAll(file, bytes);
    if (ok && options.flushToDisk) {
        ok = ::FlushFileBuffers(file) != FALSE;
    }
    if (ok) {
        // Preserve the original file's explicit attributes (archive / hidden /
        // system) rather than letting the temp file's flags win.
        if (existed && options.preserveAttributes) {
            const DWORD preserved = attributes & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY) &
                                    ~static_cast<DWORD>(FILE_ATTRIBUTE_DIRECTORY);
            (void)::SetFileAttributesW(guard.path().c_str(), preserved);
        }
        if (options.preserveTimestamps) {
            const std::optional<FILETIME> lastWrite = QueryLastWriteTime(target);
            if (lastWrite.has_value()) {
                (void)::SetFileTime(file, nullptr, nullptr, &lastWrite.value());
            }
        }
        if (existed && options.preserveAttributes) {
            PreserveSecurityDescriptor(target, guard.path());
        }
    }
    ::CloseHandle(file);
    if (!ok) {
        if (error != nullptr) {
            *error = "write failed: " + sys::formatWin32Error(::GetLastError());
        }
        return false;
    }
    if (!::MoveFileExW(guard.path().c_str(), target.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        if (error != nullptr) {
            *error = "atomic replace failed: " + sys::formatWin32Error(::GetLastError());
        }
        return false;  // guard removes the temp file; original untouched
    }
    guard.commit();
    // MoveFileExW keeps the temp file's attributes; restore the attributes the
    // user expects on the final file (and never expose HIDDEN/TEMPORARY).
    DWORD finalAttributes = FILE_ATTRIBUTE_NORMAL;
    if (existed) {
        if (options.preserveAttributes) {
            finalAttributes = attributes & ~static_cast<DWORD>(FILE_ATTRIBUTE_DIRECTORY) &
                              ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY) &
                              ~static_cast<DWORD>(FILE_ATTRIBUTE_TEMPORARY);
        }
        if (finalAttributes == 0) {
            finalAttributes = FILE_ATTRIBUTE_NORMAL;
        }
    }
    (void)::SetFileAttributesW(target.c_str(), finalAttributes);
    return true;
}

std::optional<FileInfo> queryFileInfo(const std::filesystem::path& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        return std::nullopt;
    }
    FileInfo info;
    info.exists = true;
    info.size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) |
                static_cast<std::uint64_t>(data.nFileSizeLow);
    info.lastWriteTime = (static_cast<std::uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
                         static_cast<std::uint64_t>(data.ftLastWriteTime.dwLowDateTime);
    return info;
}

bool readAllBytes(const std::filesystem::path& path, std::string* out, std::string* error,
                  std::uint64_t maxBytes) {
    if (out == nullptr) {
        if (error != nullptr) {
            *error = "null output buffer";
        }
        return false;
    }
    out->clear();
    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error != nullptr) {
            *error = "cannot open file: " + sys::formatWin32Error(::GetLastError());
        }
        return false;
    }
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(file, &size) || size.QuadPart < 0) {
        if (error != nullptr) {
            *error = "cannot query file size: " + sys::formatWin32Error(::GetLastError());
        }
        ::CloseHandle(file);
        return false;
    }
    const std::uint64_t total = static_cast<std::uint64_t>(size.QuadPart);
    if (maxBytes != 0 && total > maxBytes) {
        if (error != nullptr) {
            *error = str::Format("file too large: %llu bytes (limit %llu)",
                                 static_cast<unsigned long long>(total),
                                 static_cast<unsigned long long>(maxBytes));
        }
        ::CloseHandle(file);
        return false;
    }
    out->resize(static_cast<std::size_t>(total));
    std::size_t offset = 0;
    while (offset < out->size()) {
        const std::size_t remaining = out->size() - offset;
        const DWORD chunk = static_cast<DWORD>(remaining > 0x10000000u ? 0x10000000u : remaining);
        DWORD read = 0;
        if (!::ReadFile(file, out->data() + offset, chunk, &read, nullptr)) {
            if (error != nullptr) {
                *error = "read failed: " + sys::formatWin32Error(::GetLastError());
            }
            out->clear();
            ::CloseHandle(file);
            return false;
        }
        if (read == 0) {
            out->resize(offset);
            break;
        }
        offset += read;
    }
    ::CloseHandle(file);
    return true;
}

bool ensureDirectory(const std::filesystem::path& directory, std::string* error) {
    if (directory.empty()) {
        if (error != nullptr) {
            *error = "empty directory path";
        }
        return false;
    }
    std::error_code code;
    std::filesystem::create_directories(directory, code);
    if (code) {
        if (error != nullptr) {
            *error = "cannot create directory " + npide::path::PathToUtf8(directory) + ": " + code.message();
        }
        return false;
    }
    if (!std::filesystem::is_directory(directory, code) || code) {
        if (error != nullptr) {
            *error = "path exists but is not a directory: " + npide::path::PathToUtf8(directory);
        }
        return false;
    }
    return true;
}

bool createEmptyFile(const std::filesystem::path& path, std::string* error) {
    if (path.empty()) {
        if (error != nullptr) {
            *error = "empty file path";
        }
        return false;
    }
    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error != nullptr) {
            *error = "cannot create file: " + sys::formatWin32Error(::GetLastError());
        }
        return false;
    }
    ::CloseHandle(file);
    return true;
}

}  // namespace npide
