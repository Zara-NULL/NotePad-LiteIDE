// SPDX-License-Identifier: MIT
// v1.4.5 (十四次审查 T1.1 / LIVE-R14-01 / SR-36 / RAC-108): junction test helper.
//
// The RAC-108 regression must plant a REAL directory reparse point inside the
// trusted workspace that resolves to a directory outside it. On a hardened host
// an unprivileged process usually cannot create a symbolic link
// (SeCreateSymbolicLinkPrivilege is missing), but NTFS *junctions* are ordinary
// reparse points and can be created by any user. This helper therefore tries a
// junction first (FSCTL_SET_REPARSE_POINT with IO_REPARSE_TAG_MOUNT_POINT) and
// falls back to the symbolic-link helper from sec_test_support.hpp.
#pragma once

#include <windows.h>
#include <winioctl.h>

#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "../unit/sec_test_support.hpp"  // npide::test::TryCreateDirectoryLink

namespace npide::test {

namespace detail {

// Minimal mount-point reparse payload. The SDK ships REPARSE_DATA_BUFFER in
// winnt.h, but its visibility depends on the WIN32_LEAN_AND_MEAN / <winioctl.h>
// include order used by each test translation unit, so the 8-byte header +
// mount-point fields are declared here explicitly (layout is fixed by NTFS).
struct JunctionMountPointData {
    DWORD reparseTag;
    WORD reparseDataLength;
    WORD reserved;
    WORD substituteNameOffset;
    WORD substituteNameLength;
    WORD printNameOffset;
    WORD printNameLength;
    wchar_t pathBuffer[1];
};

constexpr DWORD kReparseDataHeaderSize = 8u;

}  // namespace detail

// Creates an NTFS junction (mount point) at `link` that points at the existing
// directory `target`. Returns false on non-NTFS volumes or API failure. The
// link is removed first, and a failed attempt leaves no directory behind.
inline bool TryCreateDirectoryJunction(const std::filesystem::path& link,
                                       const std::filesystem::path& target) {
    std::error_code ec;
    if (!std::filesystem::is_directory(target, ec) || ec) return false;
    std::filesystem::remove(link, ec);
    if (!::CreateDirectoryW(link.c_str(), nullptr)) return false;

    const auto removeLink = [&link]() {
        std::error_code removeError;
        std::filesystem::remove(link, removeError);
    };
    HANDLE handle = ::CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                  nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        removeLink();
        return false;
    }

    // NTFS mount points store the target in the "\??\C:\..." form.
    const std::wstring targetPath = target.wstring();
    const std::wstring substitute = L"\\??\\" + targetPath;
    const std::wstring printName = targetPath;
    const std::size_t substituteBytes = substitute.size() * sizeof(wchar_t);
    const std::size_t printBytes = printName.size() * sizeof(wchar_t);
    const std::size_t pathBufferBytes =
        substituteBytes + sizeof(wchar_t) + printBytes + sizeof(wchar_t);
    const std::size_t dataLength = 8u + pathBufferBytes;  // four WORD fields + names
    const std::size_t totalBytes = detail::kReparseDataHeaderSize + dataLength;
    if (totalBytes > MAXIMUM_REPARSE_DATA_BUFFER_SIZE) {
        ::CloseHandle(handle);
        removeLink();
        return false;
    }

    std::vector<unsigned char> storage(MAXIMUM_REPARSE_DATA_BUFFER_SIZE, 0);
    auto* raw = reinterpret_cast<detail::JunctionMountPointData*>(storage.data());
    raw->reparseTag = IO_REPARSE_TAG_MOUNT_POINT;
    raw->reparseDataLength = static_cast<WORD>(dataLength);
    raw->reserved = 0;
    raw->substituteNameOffset = 0;
    raw->substituteNameLength = static_cast<WORD>(substituteBytes);
    raw->printNameOffset = static_cast<WORD>(substituteBytes + 2);
    raw->printNameLength = static_cast<WORD>(printBytes);
    std::memcpy(raw->pathBuffer, substitute.c_str(), substituteBytes);
    std::memcpy(reinterpret_cast<unsigned char*>(raw->pathBuffer) + substituteBytes + 2,
                printName.c_str(), printBytes);

    DWORD returned = 0;
    const BOOL ok = ::DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, raw,
                                      static_cast<DWORD>(totalBytes), nullptr, 0, &returned,
                                      nullptr);
    ::CloseHandle(handle);
    if (!ok) {
        removeLink();
        return false;
    }
    return true;
}

// Anything the sandbox must treat as an escaping link: a junction when the host
// allows one, otherwise an unprivileged symbolic link when that is permitted.
inline bool TryCreateDirectoryEscapeLink(const std::filesystem::path& link,
                                         const std::filesystem::path& target) {
    if (TryCreateDirectoryJunction(link, target)) return true;
    return TryCreateDirectoryLink(link, target);
}

}  // namespace npide::test
