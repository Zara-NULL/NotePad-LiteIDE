// SPDX-License-Identifier: MIT
// Shared helpers for the security test binaries (unit + adversarial SV cases).
#pragma once

#include <windows.h>
#include <aclapi.h>

#include <vector>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

inline bool WriteTextFile(const std::filesystem::path& path, std::string_view bytes) {
    if (path.has_parent_path()) {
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

// Environment access is UTF-16 based (SR-07: never use the narrow _dupenv_s).
inline void SetEnvironmentVariableWide(const wchar_t* name, const wchar_t* value) {
    _wputenv_s(name, value == nullptr ? L"" : value);
}

inline std::string GetEnvironmentVariableUtf8(const wchar_t* name) {
    wchar_t* value = nullptr;
    std::size_t length = 0;
    if (_wdupenv_s(&value, &length, name) != 0 || value == nullptr) return {};
    std::string result = PathToUtf8(std::filesystem::path(value));
    std::free(value);
    return result;
}

inline std::string GetEnvironmentVariableUtf8(const char* name) {
    if (name == nullptr) return {};
    const int needed = ::MultiByteToWideChar(CP_UTF8, 0, name, -1, nullptr, 0);
    if (needed <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, name, -1, wide.data(), needed);
    return GetEnvironmentVariableUtf8(wide.c_str());
}

inline void SetEnvironmentVariableUtf8(const char* name, const char* value) {
    _putenv_s(name, value == nullptr ? "" : value);
}

// Creates a directory symbolic link/junction; false when the host has no
// developer mode / privilege (callers then skip the junction assertion).
inline bool TryCreateDirectoryLink(const std::filesystem::path& link,
                                   const std::filesystem::path& target) {
    std::error_code ec;
    std::filesystem::create_directory_symlink(target, link, ec);
    if (!ec && std::filesystem::is_directory(link, ec) && !ec) return true;
    std::filesystem::remove(link, ec);
    const DWORD flags = SYMBOLIC_LINK_FLAG_DIRECTORY | 0x2 /* ALLOW_UNPRIVILEGED_CREATE */;
    if (::CreateSymbolicLinkW(link.c_str(), target.c_str(), flags) != 0) {
        return std::filesystem::is_directory(link, ec) && !ec;
    }
    return false;
}

// ---- synthetic binary DACLs for the VULN-03/SR-03 object-ACE boundary tests --
// Builds an ACL containing exactly one ACCESS_ALLOWED_OBJECT_ACE holding the
// Everyone SID and `mask`, with `guidCount` (0/1/2) optional GUIDs. The SID is
// therefore placed at the dynamic offset the fixed field layout would predict.
inline bool SetObjectAceDacl(const std::filesystem::path& directory, int guidCount, DWORD mask) {
    if (guidCount < 0 || guidCount > 2) return false;
    SID_IDENTIFIER_AUTHORITY worldAuthority = SECURITY_WORLD_SID_AUTHORITY;
    PSID everyone = nullptr;
    if (::AllocateAndInitializeSid(&worldAuthority, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0,
                                   &everyone) == 0) {
        return false;
    }
    const DWORD sidLength = ::GetLengthSid(everyone);
    const std::size_t guidBytes = static_cast<std::size_t>(guidCount) * 16u;
    const std::size_t aceSize = 4u /* header */ + 4u /* mask */ + 4u /* flags */ + guidBytes +
                                static_cast<std::size_t>(sidLength);
    std::vector<unsigned char> ace(aceSize, 0);

    ACE_HEADER header{};
    header.AceType = ACCESS_ALLOWED_OBJECT_ACE_TYPE;
    header.AceFlags = 0;
    header.AceSize = static_cast<WORD>(aceSize);
    std::memcpy(ace.data(), &header, sizeof(header));
    std::memcpy(ace.data() + 4, &mask, sizeof(mask));
    DWORD flags = 0;
    if (guidCount >= 1) flags |= ACE_OBJECT_TYPE_PRESENT;
    if (guidCount >= 2) flags |= ACE_INHERITED_OBJECT_TYPE_PRESENT;
    std::memcpy(ace.data() + 8, &flags, sizeof(flags));

    GUID first{0x11111111, 0x2222, 0x3333, {0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB}};
    GUID second{0xCCCCCCCC, 0xDDDD, 0xEEEE, {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF}};
    std::size_t offset = 12;
    if (guidCount >= 1) {
        std::memcpy(ace.data() + offset, &first, sizeof(first));
        offset += sizeof(first);
    }
    if (guidCount >= 2) {
        std::memcpy(ace.data() + offset, &second, sizeof(second));
        offset += sizeof(second);
    }
    std::memcpy(ace.data() + offset, everyone, sidLength);

    const std::size_t aclSize = sizeof(ACL) + aceSize;
    std::vector<unsigned char> aclBuffer(aclSize, 0);
    auto* acl = reinterpret_cast<PACL>(aclBuffer.data());
    bool ok = ::InitializeAcl(acl, static_cast<DWORD>(aclSize), ACL_REVISION_DS) != 0;
    if (ok) {
        ok = ::AddAce(acl, ACL_REVISION_DS, MAXDWORD, ace.data(),
                      static_cast<DWORD>(aceSize)) != 0;
    }
    if (ok) {
        ok = ::SetNamedSecurityInfoW(
                 const_cast<LPWSTR>(directory.c_str()), SE_FILE_OBJECT,
                 DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
                 nullptr, acl, nullptr) == ERROR_SUCCESS;
    }
    ::FreeSid(everyone);
    return ok;
}

// Malformed variant: the ACE header claims a size that cuts the SID short, so
// the hardened parser must Fail-Closed instead of reading past the ACE.
inline bool SetTruncatedObjectAceDacl(const std::filesystem::path& directory) {
    SID_IDENTIFIER_AUTHORITY worldAuthority = SECURITY_WORLD_SID_AUTHORITY;
    PSID everyone = nullptr;
    if (::AllocateAndInitializeSid(&worldAuthority, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0,
                                   &everyone) == 0) {
        return false;
    }
    const DWORD sidLength = ::GetLengthSid(everyone);
    // Header + mask + flags + full SID, but AceSize only covers header+mask+flags+4.
    const std::size_t realContent = 12u + static_cast<std::size_t>(sidLength);
    const std::size_t claimedSize = 16u;
    std::vector<unsigned char> ace(realContent, 0);
    ACE_HEADER header{};
    header.AceType = ACCESS_ALLOWED_OBJECT_ACE_TYPE;
    header.AceFlags = 0;
    header.AceSize = static_cast<WORD>(claimedSize);
    std::memcpy(ace.data(), &header, sizeof(header));
    const DWORD writeMask = GENERIC_WRITE;
    std::memcpy(ace.data() + 4, &writeMask, sizeof(writeMask));
    const DWORD flags = 0;
    std::memcpy(ace.data() + 8, &flags, sizeof(flags));
    std::memcpy(ace.data() + 12, everyone, sidLength);

    const std::size_t aclSize = sizeof(ACL) + realContent;
    std::vector<unsigned char> aclBuffer(aclSize, 0);
    auto* acl = reinterpret_cast<PACL>(aclBuffer.data());
    bool ok = ::InitializeAcl(acl, static_cast<DWORD>(aclSize), ACL_REVISION_DS) != 0;
    if (ok) {
        ok = ::AddAce(acl, ACL_REVISION_DS, MAXDWORD, ace.data(),
                      static_cast<DWORD>(realContent)) != 0;
    }
    if (ok) {
        ok = ::SetNamedSecurityInfoW(
                 const_cast<LPWSTR>(directory.c_str()), SE_FILE_OBJECT,
                 DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
                 nullptr, acl, nullptr) == ERROR_SUCCESS;
    }
    ::FreeSid(everyone);
    return ok;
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
