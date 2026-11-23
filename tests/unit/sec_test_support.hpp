// SPDX-License-Identifier: MIT
// Shared helpers for the security test binaries (unit + adversarial SV cases).
#pragma once

#include <windows.h>
#include <aclapi.h>

#include <vector>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

namespace npide::test {

// The real, policy-protected system temp directory (read-only usage only).
// On hardened hosts freshly built binaries may be denied write access there,
// but the path itself is still the boundary the security layer must reject.
inline std::filesystem::path SystemTempDirectory() {
    wchar_t buffer[MAX_PATH * 2] = {};
    const DWORD length = ::GetTempPathW(static_cast<DWORD>(std::size(buffer)), buffer);
    if (length == 0 || length >= std::size(buffer)) return {};
    return std::filesystem::path(buffer);
}

inline std::string PathToUtf8(const std::filesystem::path& path) {
    const std::wstring& native = path.native();
    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, native.c_str(),
                                             static_cast<int>(native.size()), nullptr, 0, nullptr,
                                             nullptr);
    if (needed <= 0) return {};
    std::string result(static_cast<std::size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, native.c_str(), static_cast<int>(native.size()),
                          result.data(), needed, nullptr, nullptr);
    return result;
}

inline std::filesystem::path PathFromUtf8(std::string_view text) {
    if (text.empty()) return {};
    const int needed = ::MultiByteToWideChar(CP_UTF8, 0, text.data(),
                                             static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(),
                          needed);
    return std::filesystem::path(wide);
}

// Unique, self-cleaning test directory.
//
// Preferred location is %TEMP%; on hardened hosts an unattested freshly built
// test binary may be denied write access to %TEMP% (ERROR_ACCESS_DENIED) by an
// endpoint-protection policy, so the current working directory (normally the
// CMake binary dir) is used as a fallback.
class TempDirectory {
public:
    TempDirectory() {
        static std::atomic<unsigned long> counter{0};
        const std::wstring name =
            L"npide-test-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
            std::to_wstring(++counter) + L"-" + std::to_wstring(::GetTickCount64());

        std::wstring root;
        wchar_t tempBuffer[MAX_PATH * 2] = {};
        const DWORD tempLength = ::GetTempPathW(static_cast<DWORD>(std::size(tempBuffer)),
                                                tempBuffer);
        if (tempLength > 0 && tempLength < std::size(tempBuffer)) {
            root.assign(tempBuffer, tempLength);
        }
        if (!TryCreate(root, name)) {
            wchar_t cwdBuffer[MAX_PATH * 2] = {};
            const DWORD cwdLength =
                ::GetCurrentDirectoryW(static_cast<DWORD>(std::size(cwdBuffer)), cwdBuffer);
            if (cwdLength > 0 && cwdLength < std::size(cwdBuffer)) {
                root.assign(cwdBuffer, cwdLength);
                root += L'\\';
            }
            TryCreate(root, name);
        }
        if (path_.empty()) {
            // Last resort: a path under the current directory (creation will
            // surface the real error in the test that needs it).
            path_ = std::filesystem::current_path() / (name + L"-fallback");
            std::error_code ec;
            std::filesystem::create_directories(path_, ec);
        }
    }

    ~TempDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    const std::filesystem::path& path() const { return path_; }
    std::filesystem::path operator/(std::string_view child) const {
        return path_ / PathFromUtf8(child);
    }
    std::string utf8() const { return PathToUtf8(path_); }
    bool valid() const { return !path_.empty(); }

private:
    bool TryCreate(const std::wstring& root, const std::wstring& name) {
        if (root.empty()) return false;
        const std::filesystem::path candidate = std::filesystem::path(root) / name;
        std::error_code ec;
        std::filesystem::create_directories(candidate, ec);
        if (std::filesystem::is_directory(candidate, ec) && !ec) {
            path_ = candidate;
            return true;
        }
        return false;
    }

    std::filesystem::path path_;
};

// Replaces the directory DACL with an explicit, non-inherited set:
// current user full control (+ optional Everyone write) and, when requested,
// nothing else. Used to make the L2 ACL heuristic testable on hosts whose
// parent directory grants Authenticated Users modify access.
inline bool SetTestAcl(const std::filesystem::path& directory, bool grantEveryoneWrite) {
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == 0) return false;
    DWORD size = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) {
        ::CloseHandle(token);
        return false;
    }
    std::vector<unsigned char> buffer(size);
    if (::GetTokenInformation(token, TokenUser, buffer.data(), size, &size) == 0) {
        ::CloseHandle(token);
        return false;
    }
    const auto* tokenUser = reinterpret_cast<const TOKEN_USER*>(buffer.data());

    std::vector<EXPLICIT_ACCESSW> entries;
    EXPLICIT_ACCESSW owner{};
    owner.grfAccessPermissions = GENERIC_ALL;
    owner.grfAccessMode = GRANT_ACCESS;
    owner.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    owner.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    owner.Trustee.TrusteeType = TRUSTEE_IS_USER;
    owner.Trustee.ptstrName = reinterpret_cast<LPWSTR>(tokenUser->User.Sid);
    entries.push_back(owner);

    PSID everyone = nullptr;
    if (grantEveryoneWrite) {
        SID_IDENTIFIER_AUTHORITY worldAuthority = SECURITY_WORLD_SID_AUTHORITY;
        if (::AllocateAndInitializeSid(&worldAuthority, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0,
                                       0, &everyone) != 0) {
            EXPLICIT_ACCESSW publicWrite{};
            publicWrite.grfAccessPermissions = GENERIC_READ | GENERIC_WRITE;
            publicWrite.grfAccessMode = GRANT_ACCESS;
            publicWrite.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
            publicWrite.Trustee.TrusteeForm = TRUSTEE_IS_SID;
            publicWrite.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
            publicWrite.Trustee.ptstrName = reinterpret_cast<LPWSTR>(everyone);
            entries.push_back(publicWrite);
        }
    }

    PACL acl = nullptr;
    const DWORD aclResult = ::SetEntriesInAclW(static_cast<ULONG>(entries.size()),
                                               entries.data(), nullptr, &acl);
    bool ok = false;
    if (aclResult == ERROR_SUCCESS && acl != nullptr) {
        ok = ::SetNamedSecurityInfoW(
                 const_cast<LPWSTR>(directory.c_str()), SE_FILE_OBJECT,
                 DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
                 nullptr, acl, nullptr) == ERROR_SUCCESS;
        ::LocalFree(acl);
    }
    if (everyone != nullptr) ::FreeSid(everyone);
    ::CloseHandle(token);
    return ok;
}

inline bool WriteTextFile(const std::filesystem::path& path, std::string_view bytes) {    if (path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream out(path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return false;
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return out.good();
}

inline std::string ReadTextFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::in | std::ios::binary);
    if (!in.is_open()) return {};
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

inline bool CreateFileTouch(const std::filesystem::path& path) { return WriteTextFile(path, {}); }

// Replaces an environment variable for the current process (test injection).
inline void SetEnvironmentVariableUtf8(const char* name, const char* value) {
    _putenv_s(name, value == nullptr ? "" : value);
}

inline std::string GetEnvironmentVariableUtf8(const char* name) {
    char* value = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&value, &length, name) != 0 || value == nullptr) return {};
    std::string result(value);
    std::free(value);
    return result;
}

inline std::size_t CountOccurrences(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return 0;
    std::size_t count = 0;
    std::size_t position = haystack.find(needle);
    while (position != std::string_view::npos) {
        ++count;
        position = haystack.find(needle, position + needle.size());
    }
    return count;
}

}  // namespace npide::test
