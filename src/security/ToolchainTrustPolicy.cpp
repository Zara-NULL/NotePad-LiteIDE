// SPDX-License-Identifier: MIT
// Three-level toolchain path trust model (SB-C01 / RED-04 / SV-02).
//
//   L1 = official/system install locations (vswhere, Program Files, Windows Kits)
//   L2 = curated user package-manager / PATH locations (ACL checked)
//   L3 = never auto-probed: workspace, TEMP, Downloads/Desktop, UNC, removable
//
// The security layer sits below the platform layer, so known folders, the
// environment and DACL inspection are resolved with plain Win32 here.

#include "security/ToolchainTrustPolicy.hpp"

#include <windows.h>
#include <aclapi.h>
#include <knownfolders.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"

namespace npide {
namespace {

// ---------------------------------------------------------------------------
// Win32 helpers (RAII owned)
// ---------------------------------------------------------------------------

class SidHandle {
public:
    SidHandle() = default;
    ~SidHandle() {
        if (sid_ != nullptr) ::FreeSid(sid_);
    }
    SidHandle(const SidHandle&) = delete;
    SidHandle& operator=(const SidHandle&) = delete;
    PSID* address() noexcept { return &sid_; }
    PSID get() const noexcept { return sid_; }

private:
    PSID sid_ = nullptr;
};

class SecurityDescriptorHandle {
public:
    SecurityDescriptorHandle() = default;
    ~SecurityDescriptorHandle() {
        if (descriptor_ != nullptr) ::LocalFree(descriptor_);
    }
    SecurityDescriptorHandle(const SecurityDescriptorHandle&) = delete;
    SecurityDescriptorHandle& operator=(const SecurityDescriptorHandle&) = delete;
    PSECURITY_DESCRIPTOR* address() noexcept { return &descriptor_; }
    PSECURITY_DESCRIPTOR get() const noexcept { return descriptor_; }

private:
    PSECURITY_DESCRIPTOR descriptor_ = nullptr;
};

class CoTaskMemWide {
public:
    CoTaskMemWide() = default;
    ~CoTaskMemWide() {
        if (value_ != nullptr) ::CoTaskMemFree(value_);
    }
    CoTaskMemWide(const CoTaskMemWide&) = delete;
    CoTaskMemWide& operator=(const CoTaskMemWide&) = delete;
    PWSTR* address() noexcept { return &value_; }
    const wchar_t* get() const noexcept { return value_; }

private:
    PWSTR value_ = nullptr;
};

std::string PathToUtf8(const std::filesystem::path& path) {
    const std::wstring& native = path.native();
    return WideToUtf8(native);
}

std::string KnownFolderUtf8(REFKNOWNFOLDERID id) {
    CoTaskMemWide buffer;
    const HRESULT hr = ::SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, buffer.address());
    if (FAILED(hr) || buffer.get() == nullptr) return {};
    return WideToUtf8(std::wstring_view(buffer.get()));
}

std::string EnvironmentVariable(const wchar_t* name) {
    std::array<wchar_t, 32768> buffer{};
    const DWORD length =
        ::GetEnvironmentVariableW(name, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) return {};
    return WideToUtf8(std::wstring_view(buffer.data(), length));
}

// Absolute normalized UTF-8 form used for every stored root.
std::string NormalizeRootUtf8(std::string_view value) {
    const std::string trimmed = str::TrimCopy(value);
    if (trimmed.empty()) return {};
    std::string absolute = path::Absolute(trimmed);
    if (absolute.empty()) return {};
    absolute = path::FromLongPath(absolute);
    return absolute;
}

// Appends a child segment; returns "" when the base is unknown so that an
// unresolved environment variable can never degrade into "\child" (which
// GetFullPathNameW would silently turn into "<current drive>:\child").
std::string JoinUtf8(std::string_view base, std::string_view child) {
    if (base.empty()) return {};
    return std::string(base) + std::string(child);
}

// Accumulates unique roots (case-insensitive) while converting to fs::path
// through UTF-16 so non-ASCII paths survive.
class RootAccumulator {
public:
    void add(std::string_view value) {
        std::string absolute = NormalizeRootUtf8(value);
        if (absolute.empty()) return;
        const std::string key = str::ToLowerAscii(absolute);
        if (!keys_.insert(key).second) return;
        items_.push_back(std::filesystem::path(Utf8ToWide(absolute)));
    }

    void addPath(const std::filesystem::path& path) { add(PathToUtf8(path)); }

    std::vector<std::filesystem::path> take() { return std::move(items_); }

private:
    std::vector<std::filesystem::path> items_;
    std::unordered_set<std::string> keys_;
};

bool UnderAnyRoot(const std::string& absoluteUtf8,
                  const std::vector<std::filesystem::path>& roots) {
    for (const std::filesystem::path& root : roots) {
        const std::string rootUtf8 = PathToUtf8(root);
        if (rootUtf8.empty()) continue;
        if (path::EqualI(absoluteUtf8, rootUtf8) || path::IsUnder(absoluteUtf8, rootUtf8)) {
            return true;
        }
    }
    return false;
}

bool IsUncOrDevicePath(std::string_view utf8) {
    if (utf8.size() >= 2) {
        const bool slashSlash = (utf8[0] == '\\' || utf8[0] == '/') &&
                                (utf8[1] == '\\' || utf8[1] == '/');
        if (slashSlash) {
            // \\?\ is a long-path prefix; \\?\UNC\... is a network share.
            if (utf8.size() >= 4 && utf8[2] == '?' && (utf8[3] == '\\' || utf8[3] == '/')) {
                return false;  // handled by FromLongPath before this call
            }
            return true;
        }
    }
    return false;
}

bool IsRelativePath(std::string_view utf8) {
    if (utf8.empty()) return true;
    if (utf8 == "." || utf8 == "..") return true;
    if (str::StartsWith(utf8, ".\\") || str::StartsWith(utf8, "./")) return true;
    if (str::StartsWith(utf8, "..\\") || str::StartsWith(utf8, "../")) return true;
    const bool driveAbsolute =
        utf8.size() >= 3 && std::isalpha(static_cast<unsigned char>(utf8[0])) != 0 &&
        utf8[1] == ':' && (utf8[2] == '\\' || utf8[2] == '/');
    const bool rooted = utf8[0] == '\\' || utf8[0] == '/';
    return !driveAbsolute && !rooted;
}

// Paths that must always be rejected regardless of the injected context:
// %TEMP%/%TMP%, Desktop and Downloads (SB-C01 L3, defense in depth).
// Recomputed per call so tests that inject environment variables see them.
std::vector<std::filesystem::path> AlwaysBlockedRoots() {
    RootAccumulator accumulator;
    accumulator.add(EnvironmentVariable(L"TEMP"));
    accumulator.add(EnvironmentVariable(L"TMP"));
    accumulator.add(KnownFolderUtf8(FOLDERID_Desktop));
    accumulator.add(KnownFolderUtf8(FOLDERID_Downloads));
    return accumulator.take();
}

constexpr DWORD kWriteAccessMask =
    FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE |
    FILE_DELETE_CHILD | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;

bool AclGrantsGlobalWrite(PACL dacl, PSID everyone, PSID users, PSID authenticatedUsers) {
    if (dacl == nullptr) return true;  // null DACL: everyone has full control
    ACL_SIZE_INFORMATION info{};
    if (::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation) == 0) {
        return true;  // fail closed
    }
    for (DWORD index = 0; index < info.AceCount; ++index) {
        void* aceRaw = nullptr;
        if (::GetAce(dacl, index, &aceRaw) == 0 || aceRaw == nullptr) return true;
        const auto* header = static_cast<const ACE_HEADER*>(aceRaw);
        DWORD mask = 0;
        PSID sid = nullptr;
        if (header->AceType == ACCESS_ALLOWED_ACE_TYPE) {
            const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(aceRaw);
            mask = ace->Mask;
            sid = const_cast<PSID>(static_cast<const void*>(&ace->SidStart));
        } else if (header->AceType == ACCESS_ALLOWED_OBJECT_ACE_TYPE) {
            const auto* ace = static_cast<const ACCESS_ALLOWED_OBJECT_ACE*>(aceRaw);
            mask = ace->Mask;
            sid = const_cast<PSID>(static_cast<const void*>(&ace->SidStart));
        } else {
            continue;  // deny / audit / mandatory-label ACEs do not grant access
        }
        if (sid == nullptr || (mask & kWriteAccessMask) == 0) continue;
        if ((everyone != nullptr && ::EqualSid(sid, everyone) != 0) ||
            (users != nullptr && ::EqualSid(sid, users) != 0) ||
            (authenticatedUsers != nullptr && ::EqualSid(sid, authenticatedUsers) != 0)) {
            return true;
        }
    }
    return false;
}

TrustVerdict Untrusted(std::string reason) {
    TrustVerdict verdict;
    verdict.level = TrustLevel::L3Untrusted;
    verdict.autoProbeAllowed = false;
    verdict.executionAllowed = false;
    verdict.reason = std::move(reason);
    return verdict;
}

}  // namespace

const char* ToString(TrustLevel level) {
    switch (level) {
        case TrustLevel::L1System:
            return "L1";
        case TrustLevel::L2User:
            return "L2";
        case TrustLevel::L3Untrusted:
            return "L3";
    }
    return "L3";
}

// ===========================================================================
// ToolchainTrustPolicy
// ===========================================================================

ToolchainTrustPolicy::ToolchainTrustPolicy(ToolchainTrustContext context)
    : context_(std::move(context)) {}

ToolchainTrustContext ToolchainTrustPolicy::buildContext(
    const AppPaths& paths, const std::vector<std::string>& workspaceRoots) {
    ToolchainTrustContext context;

    // ---- workspace roots (immediate L3) --------------------------------
    {
        RootAccumulator accumulator;
        for (const std::string& root : workspaceRoots) accumulator.add(root);
        context.workspaceRoots = accumulator.take();
    }

    const std::string userProfile = KnownFolderUtf8(FOLDERID_Profile);
    const std::string roamingAppData = KnownFolderUtf8(FOLDERID_RoamingAppData);
    const std::string localAppData = KnownFolderUtf8(FOLDERID_LocalAppData);
    const std::string programFiles = KnownFolderUtf8(FOLDERID_ProgramFiles);
    const std::string programFilesX86 = KnownFolderUtf8(FOLDERID_ProgramFilesX86);

    // ---- L1: Program Files / Windows Kits / VS installer ----------------
    {
        RootAccumulator accumulator;
        accumulator.add(programFiles);
        accumulator.add(programFilesX86);
        accumulator.add(EnvironmentVariable(L"ProgramFiles"));
        accumulator.add(EnvironmentVariable(L"ProgramFiles(x86)"));
        accumulator.add(EnvironmentVariable(L"ProgramW6432"));
        accumulator.add(EnvironmentVariable(L"WindowsSdkDir"));
        // Windows Kits ships inside Program Files (x86) on every SDK install.
        accumulator.add(JoinUtf8(programFilesX86, "\\Windows Kits"));
        accumulator.add(JoinUtf8(programFiles, "\\Windows Kits"));
        accumulator.add(EnvironmentVariable(L"VSINSTALLDIR"));
        accumulator.add(JoinUtf8(programFilesX86, "\\Microsoft Visual Studio\\Installer"));
        accumulator.add(JoinUtf8(programFiles, "\\Microsoft Visual Studio"));
        accumulator.add(JoinUtf8(programFiles, "\\LLVM"));
        // The running executable's own directory is our own install: trusted.
        if (!paths.exeDir.empty()) accumulator.add(PathToUtf8(paths.exeDir));
        context.programFilesRoots = accumulator.take();
    }

    // ---- L1: system roots ----------------------------------------------
    {
        RootAccumulator accumulator;
        accumulator.add(EnvironmentVariable(L"SystemRoot"));
        accumulator.add(EnvironmentVariable(L"windir"));
        accumulator.add(KnownFolderUtf8(FOLDERID_Windows));
        context.systemRoots = accumulator.take();
    }

    // ---- L2: curated user toolchain roots -------------------------------
    {
        RootAccumulator accumulator;
        if (!userProfile.empty()) {
            accumulator.add(JoinUtf8(userProfile, "\\scoop\\apps"));
            accumulator.add(JoinUtf8(userProfile, "\\scoop\\shims"));
            accumulator.add(JoinUtf8(userProfile, "\\.cargo\\bin"));
            accumulator.add(JoinUtf8(userProfile, "\\go\\bin"));
            accumulator.add(JoinUtf8(userProfile, "\\luarocks\\bin"));
            accumulator.add(JoinUtf8(userProfile, "\\.luarocks\\bin"));
            accumulator.add(JoinUtf8(userProfile, "\\msys64\\mingw64\\bin"));
            accumulator.add(JoinUtf8(userProfile, "\\msys64\\usr\\bin"));
            accumulator.add(JoinUtf8(userProfile, "\\scoop\\apps\\msys2\\current\\mingw64\\bin"));
        }
        accumulator.add(JoinUtf8(EnvironmentVariable(L"CARGO_HOME"), "\\bin"));
        accumulator.add(JoinUtf8(EnvironmentVariable(L"GOROOT"), "\\bin"));
        accumulator.add(JoinUtf8(EnvironmentVariable(L"GOPATH"), "\\bin"));
        accumulator.add("C:\\Go\\bin");
        accumulator.add("C:\\msys64\\mingw64\\bin");
        accumulator.add("C:\\msys64\\usr\\bin");
        accumulator.add(JoinUtf8(EnvironmentVariable(L"MSYS2_ROOT"), "\\mingw64\\bin"));
        accumulator.add(JoinUtf8(roamingAppData, "\\luarocks\\bin"));
        accumulator.add(JoinUtf8(localAppData, "\\luarocks\\bin"));
        accumulator.add(JoinUtf8(programFiles, "\\LLVM"));
        context.userToolRoots = accumulator.take();
    }

    // ---- L2: sanitized PATH entries ------------------------------------
    {
        RootAccumulator accumulator;
        const std::string rawPath = EnvironmentVariable(L"PATH");
        for (const std::string& entry : str::SplitCopy(rawPath, ';')) {
            std::string cleaned = str::TrimCopy(entry);
            if (cleaned.size() >= 2 && cleaned.front() == '"' && cleaned.back() == '"') {
                cleaned = cleaned.substr(1, cleaned.size() - 2);
            }
            if (cleaned.empty()) continue;
            if (IsRelativePath(cleaned) || IsUncOrDevicePath(cleaned)) continue;
            const std::string absolute = NormalizeRootUtf8(cleaned);
            if (absolute.empty()) continue;
            std::error_code ec;
            if (!std::filesystem::is_directory(std::filesystem::path(Utf8ToWide(absolute)), ec) ||
                ec) {
                continue;
            }
            // Workspace, TEMP, Desktop and Downloads never become L2 roots.
            if (UnderAnyRoot(absolute, context.workspaceRoots)) continue;
            if (UnderAnyRoot(absolute, AlwaysBlockedRoots())) continue;
            accumulator.add(absolute);        }
        context.userPathRoots = accumulator.take();
    }

    // ---- L3 extras: removable / network drive roots ---------------------
    {
        RootAccumulator accumulator;
        accumulator.add(EnvironmentVariable(L"TEMP"));
        accumulator.add(EnvironmentVariable(L"TMP"));
        accumulator.add(KnownFolderUtf8(FOLDERID_Desktop));
        accumulator.add(KnownFolderUtf8(FOLDERID_Downloads));
        const DWORD driveMask = ::GetLogicalDrives();
        for (int index = 0; index < 26; ++index) {
            if ((driveMask & (1u << index)) == 0) continue;
            wchar_t root[4] = {static_cast<wchar_t>(L'A' + index), L':', L'\\', L'\0'};
            const UINT type = ::GetDriveTypeW(root);
            if (type == DRIVE_REMOVABLE || type == DRIVE_REMOTE) {
                accumulator.add(WideToUtf8(std::wstring_view(root, 3)));
            }
        }
        context.extraBlockedRoots = accumulator.take();
    }

    return context;
}

TrustVerdict ToolchainTrustPolicy::classify(const std::filesystem::path& candidate) const {
    if (candidate.empty()) return Untrusted("empty executable path");

    const std::string rawUtf8 = PathToUtf8(candidate);
    if (rawUtf8.empty()) return Untrusted("empty executable path");

    // ---- L3: relative paths (".", "..", "bin\\cl.exe") ------------------
    if (IsRelativePath(rawUtf8)) {
        return Untrusted("relative executable path is never auto-probed");
    }

    // ---- L3: UNC / network / device paths ------------------------------
    const std::string displayUtf8 = path::FromLongPath(rawUtf8);
    if (IsUncOrDevicePath(displayUtf8)) {
        return Untrusted("UNC network / device path is never auto-probed");
    }

    // ---- canonicalize through junctions/symlinks ------------------------
    std::string canonical = path::CanonicalExisting(path::Absolute(displayUtf8));
    if (canonical.empty()) canonical = path::Absolute(displayUtf8);
    canonical = path::FromLongPath(canonical);
    const std::string rawAbsolute = path::FromLongPath(path::Absolute(displayUtf8));

    // Workspace membership is checked on both the lexical and the resolved
    // path so that a junction planted inside the workspace cannot escape the
    // L3 rejection.
    if (UnderAnyRoot(rawAbsolute, context_.workspaceRoots) ||
        UnderAnyRoot(canonical, context_.workspaceRoots)) {
        return Untrusted("inside the current workspace: L3, never auto-probed");
    }

    // ---- L3: TEMP / Desktop / Downloads / removable / UNC roots --------
    const std::vector<std::filesystem::path> alwaysBlocked = AlwaysBlockedRoots();
    if (UnderAnyRoot(canonical, alwaysBlocked) || UnderAnyRoot(rawAbsolute, alwaysBlocked)) {
        return Untrusted("temporary / desktop / downloads location: L3, never auto-probed");
    }
    if (UnderAnyRoot(canonical, context_.extraBlockedRoots) ||
        UnderAnyRoot(rawAbsolute, context_.extraBlockedRoots)) {
        return Untrusted("removable or blocked drive location: L3, never auto-probed");
    }

    // ---- L1: official system / vendor installation ----------------------
    if (UnderAnyRoot(canonical, context_.programFilesRoots) ||
        UnderAnyRoot(canonical, context_.systemRoots)) {
        TrustVerdict verdict;
        verdict.level = TrustLevel::L1System;
        verdict.autoProbeAllowed = true;
        verdict.executionAllowed = true;
        verdict.reason = "official / system install location (L1)";
        return verdict;
    }

    // ---- L2: curated user toolchain roots, ACL must be safe -------------
    const bool userRoot = UnderAnyRoot(canonical, context_.userToolRoots) ||
                          UnderAnyRoot(canonical, context_.userPathRoots);
    if (userRoot) {
        std::filesystem::path directory = candidate.parent_path();
        if (directory.empty()) directory = std::filesystem::path(Utf8ToWide(canonical)).parent_path();
        std::string aclReason;
        if (aclLooksSafe(directory, &aclReason)) {
            TrustVerdict verdict;
            verdict.level = TrustLevel::L2User;
            verdict.autoProbeAllowed = true;
            verdict.executionAllowed = true;
            verdict.reason = "user package-manager / PATH location with safe ACL (L2)";
            return verdict;
        }
        return Untrusted("user toolchain location is writable by Everyone/Users: " + aclReason);
    }

    return Untrusted("not in an L1/L2 trusted toolchain location: L3");
}

bool ToolchainTrustPolicy::aclLooksSafe(const std::filesystem::path& directory,
                                        std::string* reason) {
    if (reason != nullptr) reason->clear();
    if (directory.empty()) {
        if (reason != nullptr) *reason = "empty directory";
        return false;
    }
    if (reason != nullptr) reason->clear();

    const std::wstring widest = directory.native();
    PACL dacl = nullptr;
    SecurityDescriptorHandle descriptor;
    const DWORD result = ::GetNamedSecurityInfoW(
        widest.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr,
        descriptor.address());
    if (result != ERROR_SUCCESS) {
        std::error_code ec;
        if (!std::filesystem::is_directory(directory, ec) || ec) {
            if (reason != nullptr) *reason = "directory does not exist";
        } else if (reason != nullptr) {
            *reason = "cannot read directory ACL (win32 error " + std::to_string(result) + ")";
        }
        return false;
    }

    SidHandle everyone;
    SidHandle users;
    SidHandle authenticatedUsers;
    SID_IDENTIFIER_AUTHORITY worldAuthority = SECURITY_WORLD_SID_AUTHORITY;
    SID_IDENTIFIER_AUTHORITY ntAuthority = SECURITY_NT_AUTHORITY;
    ::AllocateAndInitializeSid(&worldAuthority, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0,
                               everyone.address());
    ::AllocateAndInitializeSid(&ntAuthority, 2, SECURITY_BUILTIN_DOMAIN_RID,
                               DOMAIN_ALIAS_RID_USERS, 0, 0, 0, 0, 0, 0, users.address());
    ::AllocateAndInitializeSid(&ntAuthority, 1, SECURITY_AUTHENTICATED_USER_RID, 0, 0, 0, 0, 0, 0,
                               0, authenticatedUsers.address());

    const bool globalWrite =
        AclGrantsGlobalWrite(dacl, everyone.get(), users.get(), authenticatedUsers.get());
    if (globalWrite) {
        if (reason != nullptr) {
            *reason = "DACL grants write access to Everyone/Users/Authenticated Users";
        }
        return false;
    }
    if (reason != nullptr) *reason = "ok";
    return true;
}

TrustVerdict ToolchainTrustPolicy::classifyManuallyApproved(
    const std::filesystem::path& candidate) const {
    const TrustVerdict automatic = classify(candidate);
    if (automatic.level != TrustLevel::L3Untrusted) return automatic;

    // Explicit user escape hatch (SB-C01 L3 row): the user browses to a path in
    // the toolchain dialog and confirms the high-risk warning. The binary may
    // then be executed, but it is still never auto-probed and never auto-run.
    TrustVerdict verdict;
    verdict.level = TrustLevel::L2User;
    verdict.autoProbeAllowed = false;
    verdict.executionAllowed = true;
    verdict.reason = "manually approved by the user (single workspace binding): " + automatic.reason;
    return verdict;
}

}  // namespace npide
