// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - known Windows folder resolution and OS version helpers.
#include "platform/KnownFolders.hpp"

#include <windows.h>

#include <shlobj.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "core/Encoding.hpp"
#include "core/StringUtil.hpp"

namespace npide::sys {

namespace {

std::string KnownFolderPath(REFKNOWNFOLDERID folderId) {
    PWSTR path = nullptr;
    const HRESULT result = ::SHGetKnownFolderPath(folderId, 0, nullptr, &path);
    if (FAILED(result) || path == nullptr) {
        if (path != nullptr) {
            ::CoTaskMemFree(path);
        }
        return {};
    }
    std::string text = WideToUtf8(path);
    ::CoTaskMemFree(path);
    return text;
}

std::string EnvironmentFolder(const wchar_t* name) {
    const DWORD required = ::GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) {
        return {};
    }
    std::wstring buffer(static_cast<std::size_t>(required), L'\0');
    const DWORD written = ::GetEnvironmentVariableW(name, buffer.data(), required);
    if (written == 0 || written >= required) {
        return {};
    }
    buffer.resize(static_cast<std::size_t>(written));
    return WideToUtf8(buffer);
}

std::string TrimTrailingSeparators(std::string text) {
    while (text.size() > 3 && (text.back() == '\\' || text.back() == '/')) {
        text.pop_back();
    }
    return text;
}

std::string JoinPath(std::string_view base, std::string_view child) {
    if (base.empty()) {
        return std::string(child);
    }
    std::string result(base);
    if (result.back() != '\\' && result.back() != '/') {
        result.push_back('\\');
    }
    result.append(child);
    return result;
}

struct OsVersionInfo {
    ULONG osVersionInfoSize = 0;
    ULONG majorVersion = 0;
    ULONG minorVersion = 0;
    ULONG buildNumber = 0;
    ULONG platformId = 0;
    wchar_t servicePack[128] = {};
};

bool QueryRtlVersion(OsVersionInfo& info) {
    using RtlGetVersionFn = LONG(WINAPI*)(OsVersionInfo*);
    const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) {
        return false;
    }
    const auto function = reinterpret_cast<RtlGetVersionFn>(
        reinterpret_cast<void*>(::GetProcAddress(ntdll, "RtlGetVersion")));
    if (function == nullptr) {
        return false;
    }
    info.osVersionInfoSize = static_cast<ULONG>(sizeof(OsVersionInfo));
    return function(&info) == 0;
}

}  // namespace

std::string localAppDataDirectory() {
    std::string path = KnownFolderPath(FOLDERID_LocalAppData);
    if (path.empty()) {
        path = EnvironmentFolder(L"LOCALAPPDATA");
    }
    return TrimTrailingSeparators(path);
}

std::string roamingAppDataDirectory() {
    std::string path = KnownFolderPath(FOLDERID_RoamingAppData);
    if (path.empty()) {
        path = EnvironmentFolder(L"APPDATA");
    }
    return TrimTrailingSeparators(path);
}

std::string programFilesDirectory() {
    std::string path = KnownFolderPath(FOLDERID_ProgramFiles);
    if (path.empty()) {
        path = EnvironmentFolder(L"ProgramFiles");
    }
    return TrimTrailingSeparators(path);
}

std::string programFilesX86Directory() {
    std::string path = KnownFolderPath(FOLDERID_ProgramFilesX86);
    if (path.empty()) {
        path = EnvironmentFolder(L"ProgramFiles(x86)");
    }
    return TrimTrailingSeparators(path);
}

std::string systemRootDirectory() {
    std::wstring buffer(32768, L'\0');
    const UINT written = ::GetSystemWindowsDirectoryW(buffer.data(),
                                                      static_cast<UINT>(buffer.size()));
    if (written == 0 || written >= buffer.size()) {
        return TrimTrailingSeparators(EnvironmentFolder(L"SystemRoot"));
    }
    buffer.resize(static_cast<std::size_t>(written));
    return TrimTrailingSeparators(WideToUtf8(buffer));
}

std::string tempDirectory() {
    std::wstring buffer(32768, L'\0');
    const DWORD written =
        ::GetTempPathW(static_cast<DWORD>(buffer.size()), buffer.data());
    if (written == 0 || written >= buffer.size()) {
        return TrimTrailingSeparators(EnvironmentFolder(L"TEMP"));
    }
    buffer.resize(static_cast<std::size_t>(written));
    return TrimTrailingSeparators(WideToUtf8(buffer));
}

std::string userProfileDirectory() {
    std::string path = KnownFolderPath(FOLDERID_Profile);
    if (path.empty()) {
        path = EnvironmentFolder(L"USERPROFILE");
    }
    return TrimTrailingSeparators(path);
}

std::string desktopDirectory() {
    std::string path = KnownFolderPath(FOLDERID_Desktop);
    return TrimTrailingSeparators(path);
}

std::string downloadsDirectory() {
    std::string path = KnownFolderPath(FOLDERID_Downloads);
    return TrimTrailingSeparators(path);
}

std::string windowsKitsRoot() {
    const std::string base = programFilesX86Directory();
    if (base.empty()) {
        return {};
    }
    return JoinPath(base, "Windows Kits");
}

std::string vsInstallerRoot() {
    const std::string base = programFilesX86Directory();
    if (base.empty()) {
        return {};
    }
    return JoinPath(base, "Microsoft Visual Studio\\Installer");
}

std::string osVersionString() {
    OsVersionInfo info;
    if (!QueryRtlVersion(info)) {
        return "unknown";
    }
    return str::Format("%lu.%lu.%lu", info.majorVersion, info.minorVersion, info.buildNumber);
}

bool isWindows11() {
    OsVersionInfo info;
    if (!QueryRtlVersion(info)) {
        return false;
    }
    return info.majorVersion == 10 && info.buildNumber >= 22000;
}

bool isProcessElevated() {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elevation{};
    DWORD returned = 0;
    const BOOL ok = ::GetTokenInformation(token, TokenElevation, &elevation,
                                          static_cast<DWORD>(sizeof(elevation)), &returned);
    ::CloseHandle(token);
    return ok != FALSE && elevation.TokenIsElevated != 0;
}

std::string computerName() {
    std::wstring buffer(MAX_COMPUTERNAME_LENGTH + 1, L'\0');
    DWORD size = static_cast<DWORD>(buffer.size());
    if (!::GetComputerNameW(buffer.data(), &size)) {
        return {};
    }
    buffer.resize(static_cast<std::size_t>(size));
    return WideToUtf8(buffer);
}

std::string currentUserName() {
    std::wstring buffer(256, L'\0');
    DWORD size = static_cast<DWORD>(buffer.size());
    if (!::GetUserNameW(buffer.data(), &size)) {
        return {};
    }
    if (size > 0) {
        buffer.resize(static_cast<std::size_t>(size - 1));  // size includes NUL
    }
    return WideToUtf8(buffer);
}

std::string formatWin32Error(unsigned long errorCode) {
    wchar_t* buffer = nullptr;
    const DWORD length = ::FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, errorCode, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::string text;
    if (length != 0 && buffer != nullptr) {
        text = str::TrimCopy(WideToUtf8(std::wstring_view(buffer, length)));
    }
    if (buffer != nullptr) {
        ::LocalFree(buffer);
    }
    if (text.empty()) {
        return str::Format("Win32 error 0x%08lX", errorCode);
    }
    return str::Format("%s (0x%08lX)", text.c_str(), errorCode);
}

}  // namespace npide::sys
