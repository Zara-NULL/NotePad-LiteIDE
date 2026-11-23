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
#include <softpub.h>
#include <wintrust.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/Encoding.hpp"
#include "core/Log.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"
#include "security/PathSanitizer.hpp"
#include "security/SanitizedLogger.hpp"

// WinVerifyTrust / WTHelper* live in wintrust.dll. Using the import pragma keeps
// the v1.0.1 fix source-local (CMakeLists.txt ownership stays with the lead).
#pragma comment(lib, "wintrust.lib")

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

std::string PathToUtf8(const std::filesystem::path& path) { return path::PathToUtf8(path); }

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

// ---- object ACE parsing (VULN-03 / SR-03) ------------------------------
// ACCESS_ALLOWED_OBJECT_ACE omits its two GUIDs when the matching
// ACE_OBJECT_TYPE_PRESENT / ACE_INHERITED_OBJECT_TYPE_PRESENT flag is clear, so
// the SID offset must be computed dynamically. Every read is bounded by
// header->AceSize and the SID is length-validated before EqualSid is called;
// any inconsistency is Fail-Closed (treated as globally writable / unsafe).
constexpr std::size_t kMinimalSidBytes = 8;  // revision + count + authority

bool ValidateSidWithinAce(const std::uint8_t* aceBase, std::size_t aceSize,
                          std::size_t sidOffset, PSID* sidOut) {
    if (sidOut != nullptr) *sidOut = nullptr;
    if (aceBase == nullptr || sidOffset > aceSize) return false;
    if (aceSize - sidOffset < kMinimalSidBytes) return false;
    const std::uint8_t* sidBytes = aceBase + sidOffset;
    const std::uint8_t revision = sidBytes[0];
    const std::uint8_t subAuthorityCount = sidBytes[1];
    if (revision != SID_REVISION) return false;
    const std::size_t sidLength =
        kMinimalSidBytes + static_cast<std::size_t>(subAuthorityCount) * 4u;
    if (sidLength > aceSize - sidOffset) return false;  // would read past the ACE
    auto* sid = const_cast<PSID>(static_cast<const void*>(sidBytes));
    if (::IsValidSid(sid) == 0) return false;
    if (static_cast<std::size_t>(::GetLengthSid(sid)) != sidLength) return false;
    if (sidOut != nullptr) *sidOut = sid;
    return true;
}

bool AclGrantsGlobalWrite(PACL dacl, PSID everyone, PSID users, PSID authenticatedUsers) {
    if (dacl == nullptr) return true;  // null DACL: everyone has full control
    ACL_SIZE_INFORMATION info{};
    if (::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation) == 0) {
        return true;  // fail closed
    }
    const auto* aclBase = reinterpret_cast<const std::uint8_t*>(dacl);
    const std::size_t aclBytes = info.AclBytesInUse;
    if (aclBytes < sizeof(ACL)) return true;
    std::size_t offset = sizeof(ACL);
    for (DWORD index = 0; index < info.AceCount; ++index) {
        if (offset > aclBytes || aclBytes - offset < sizeof(ACE_HEADER)) return true;
        const auto* header = reinterpret_cast<const ACE_HEADER*>(aclBase + offset);
        const std::size_t aceSize = header->AceSize;
        if (aceSize < sizeof(ACE_HEADER) || aceSize > aclBytes - offset) return true;
        const auto* aceBase = aclBase + offset;

        DWORD mask = 0;
        std::size_t sidOffset = 0;
        bool accessAllowedAce = true;
        if (header->AceType == ACCESS_ALLOWED_ACE_TYPE) {
            if (aceSize < offsetof(ACCESS_ALLOWED_ACE, SidStart)) return true;
            const auto* ace = reinterpret_cast<const ACCESS_ALLOWED_ACE*>(aceBase);
            mask = ace->Mask;
            sidOffset = offsetof(ACCESS_ALLOWED_ACE, SidStart);
        } else if (header->AceType == ACCESS_ALLOWED_OBJECT_ACE_TYPE) {
            if (aceSize < offsetof(ACCESS_ALLOWED_OBJECT_ACE, Flags) + sizeof(DWORD)) {
                return true;
            }
            const auto* ace = reinterpret_cast<const ACCESS_ALLOWED_OBJECT_ACE*>(aceBase);
            mask = ace->Mask;
            // The SID starts right after whichever optional GUIDs are present.
            sidOffset = offsetof(ACCESS_ALLOWED_OBJECT_ACE, Flags) + sizeof(DWORD);
            if ((ace->Flags & ACE_OBJECT_TYPE_PRESENT) != 0) sidOffset += sizeof(GUID);
            if ((ace->Flags & ACE_INHERITED_OBJECT_TYPE_PRESENT) != 0) {
                sidOffset += sizeof(GUID);
            }
        } else if (header->AceType == ACCESS_DENIED_ACE_TYPE ||
                   header->AceType == ACCESS_DENIED_OBJECT_ACE_TYPE) {
            accessAllowedAce = false;  // deny ACEs never grant access
        } else {
            offset += aceSize;
            continue;  // audit / mandatory-label ACEs are irrelevant here
        }

        if (accessAllowedAce && (mask & kWriteAccessMask) != 0) {
            PSID sid = nullptr;
            if (!ValidateSidWithinAce(aceBase, aceSize, sidOffset, &sid)) {
                return true;  // malformed ACE: fail closed
            }
            if ((everyone != nullptr && ::EqualSid(sid, everyone) != 0) ||
                (users != nullptr && ::EqualSid(sid, users) != 0) ||
                (authenticatedUsers != nullptr && ::EqualSid(sid, authenticatedUsers) != 0)) {
                return true;
            }
        }
        offset += aceSize;
    }
    return false;
}

// Canonical UTF-8 form of a path (junctions / symlinks resolved); falls back
// to the absolute lexical form for not-yet-existing paths.
std::string CanonicalPathUtf8(std::string_view utf8Path) {
    std::string canonical = path::CanonicalExisting(utf8Path);
    if (canonical.empty()) canonical = path::Absolute(utf8Path);
    return path::FromLongPath(canonical);
}

// ---- ACL heuristic core -------------------------------------------------
// Shared implementation used by the public L2 heuristic (Everyone + Users +
// Authenticated Users) and by the official-root check (Everyone + Users only):
// an official VS/BuildTools root on a secondary drive typically grants
// Authenticated Users modify rights through the drive's inherited DACL, which
// must not disqualify it, while Everyone/Users write access always does.
bool AclLooksSafeImpl(const std::filesystem::path& directory, bool includeAuthenticatedUsers,
                      std::string* reason) {
    if (reason != nullptr) reason->clear();
    if (directory.empty()) {
        if (reason != nullptr) *reason = "empty directory";
        return false;
    }
    // VULN-02 / SR-02: always inspect the resolved physical directory, never a
    // caller-provided lexical path (a junction could point at a writable
    // location while the lexical parent looks protected).
    const std::string canonicalUtf8 = CanonicalPathUtf8(PathToUtf8(directory));
    if (canonicalUtf8.empty()) {
        if (reason != nullptr) *reason = "cannot canonicalize directory";
        return false;
    }
    const std::filesystem::path resolvedDirectory(Utf8ToWide(canonicalUtf8));

    const std::wstring widest = resolvedDirectory.native();
    PACL dacl = nullptr;
    SecurityDescriptorHandle descriptor;
    const DWORD result = ::GetNamedSecurityInfoW(
        widest.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr,
        descriptor.address());
    if (result != ERROR_SUCCESS) {
        std::error_code ec;
        if (!std::filesystem::is_directory(resolvedDirectory, ec) || ec) {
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
    if (includeAuthenticatedUsers) {
        ::AllocateAndInitializeSid(&ntAuthority, 1, SECURITY_AUTHENTICATED_USER_RID, 0, 0, 0, 0, 0,
                                   0, 0, authenticatedUsers.address());
    }

    const bool globalWrite =
        AclGrantsGlobalWrite(dacl, everyone.get(), users.get(), authenticatedUsers.get());
    if (globalWrite) {
        if (reason != nullptr) {
            *reason = includeAuthenticatedUsers
                          ? "DACL grants write access to Everyone/Users/Authenticated Users"
                          : "DACL grants write access to Everyone/Users";
        }
        return false;
    }
    if (reason != nullptr) *reason = "ok";
    return true;
}

// ---- L2 ACL chain (VULN-02 / SR-02) -----------------------------------
// The ACL probe walks from the *resolved physical* parent directory up to and
// including the root. Checking only the candidate's raw parent_path() lets a
// writable directory hide behind a protected one; every level between the file
// and the trusted root must be safe.
bool AclSafeChainToRoot(const std::string& canonicalUtf8, const std::string& rootUtf8,
                        bool includeAuthenticatedUsers, std::string* reason) {
    if (canonicalUtf8.empty() || rootUtf8.empty()) {
        if (reason != nullptr) *reason = "empty canonical path";
        return false;
    }
    if (!path::EqualI(canonicalUtf8, rootUtf8) && !path::IsUnder(canonicalUtf8, rootUtf8)) {
        if (reason != nullptr) *reason = "candidate is not under the trust root";
        return false;
    }
    std::filesystem::path directory =
        std::filesystem::path(Utf8ToWide(canonicalUtf8)).parent_path();
    for (int depth = 0; depth < 64 && !directory.empty(); ++depth) {
        const std::string dirUtf8 = PathToUtf8(directory);
        std::string aclReason;
        if (!AclLooksSafeImpl(directory, includeAuthenticatedUsers, &aclReason)) {
            if (reason != nullptr) {
                *reason = "untrusted ACL at " + dirUtf8 + ": " + aclReason;
            }
            return false;
        }
        if (path::EqualI(dirUtf8, rootUtf8)) return true;
        if (!path::IsUnder(dirUtf8, rootUtf8)) {
            if (reason != nullptr) *reason = "directory chain escaped the trust root";
            return false;
        }
        const std::filesystem::path parent = directory.parent_path();
        if (parent == directory) break;
        directory = parent;
    }
    if (reason != nullptr) *reason = "directory chain did not reach the trust root";
    return false;
}

bool AclSafeUpToRoot(const std::string& canonicalUtf8,
                     const std::vector<std::filesystem::path>& rootsA,
                     const std::vector<std::filesystem::path>& rootsB, std::string* reason) {
    std::string matchedUtf8;
    const auto matchRoot = [&canonicalUtf8, &matchedUtf8](
                               const std::vector<std::filesystem::path>& roots) -> bool {
        for (const std::filesystem::path& root : roots) {
            const std::string rootUtf8 = PathToUtf8(root);
            if (rootUtf8.empty()) continue;
            if (path::EqualI(canonicalUtf8, rootUtf8) || path::IsUnder(canonicalUtf8, rootUtf8)) {
                matchedUtf8 = rootUtf8;
                return true;
            }
        }
        return false;
    };
    if (!matchRoot(rootsA) && !matchRoot(rootsB)) {
        if (reason != nullptr) *reason = "no matching trust root";
        return false;
    }
    return AclSafeChainToRoot(canonicalUtf8, matchedUtf8, /*includeAuthenticatedUsers=*/true,
                              reason);
}

// ---- L1 Authenticode verification (VULN-02 / SR-02) -------------------
bool ContainsAsciiIgnoreCase(const std::uint8_t* data, std::size_t size,
                             std::string_view needle) {
    if (data == nullptr || needle.empty() || size < needle.size()) return false;
    for (std::size_t start = 0; start + needle.size() <= size; ++start) {
        bool equal = true;
        for (std::size_t index = 0; index < needle.size(); ++index) {
            const unsigned char left = static_cast<unsigned char>(data[start + index]);
            const unsigned char right = static_cast<unsigned char>(needle[index]);
            const unsigned char foldedLeft =
                (left >= 'A' && left <= 'Z') ? static_cast<unsigned char>(left + 32) : left;
            const unsigned char foldedRight =
                (right >= 'A' && right <= 'Z') ? static_cast<unsigned char>(right + 32) : right;
            if (foldedLeft != foldedRight) {
                equal = false;
                break;
            }
        }
        if (equal) return true;
    }
    return false;
}

std::string FormatTrustStatus(LONG status) {
    char buffer[24] = {};
    std::snprintf(buffer, sizeof(buffer), "0x%08lX",
                  static_cast<unsigned long>(static_cast<DWORD>(status)));
    return buffer;
}

// Performs WinVerifyTrust (offline: cache-only URL retrieval, no revocation
// network traffic) and requires a Microsoft signer subject.
bool VerifyMicrosoftSignatureUncached(const std::filesystem::path& path, std::string* reason) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        if (reason != nullptr) *reason = "file does not exist";
        return false;
    }
    const std::wstring widest = path.native();

    WINTRUST_FILE_INFO fileInfo{};
    fileInfo.cbStruct = sizeof(fileInfo);
    fileInfo.pcwszFilePath = widest.c_str();
    WINTRUST_DATA data{};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;  // offline: never block on CRL/OCSP
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &fileInfo;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;  // SB-P01: zero network calls
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;

    const LONG status = ::WinVerifyTrust(nullptr, &action, &data);
    bool microsoftSigned = false;
    std::string detail;
    if (status == ERROR_SUCCESS) {
        CRYPT_PROVIDER_DATA* provider = ::WTHelperProvDataFromStateData(data.hWVTStateData);
        CRYPT_PROVIDER_SGNR* signer =
            provider != nullptr ? ::WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
        CRYPT_PROVIDER_CERT* certificate =
            signer != nullptr ? ::WTHelperGetProvCertFromChain(signer, 0) : nullptr;
        if (certificate == nullptr || certificate->pCert == nullptr ||
            certificate->pCert->pCertInfo == nullptr) {
            detail = "no signer certificate";
        } else {
            const CERT_NAME_BLOB& subject = certificate->pCert->pCertInfo->Subject;
            if (ContainsAsciiIgnoreCase(subject.pbData, subject.cbData, "Microsoft")) {
                microsoftSigned = true;
                detail = "Microsoft signer verified";
            } else {
                detail = "signer subject is not Microsoft";
            }
        }
    } else if (status == static_cast<LONG>(TRUST_E_NOSIGNATURE)) {
        detail = "file is not Authenticode signed";
    } else if (status == static_cast<LONG>(TRUST_E_SUBJECT_NOT_TRUSTED)) {
        detail = "signature is not trusted";
    } else {
        detail = "signature verification failed (" + FormatTrustStatus(status) + ")";
    }

    data.dwStateAction = WTD_STATEACTION_CLOSE;
    (void)::WinVerifyTrust(nullptr, &action, &data);
    if (reason != nullptr) *reason = detail;
    return microsoftSigned;
}

struct SignatureCacheEntry {
    bool signedByMicrosoft = false;
    std::string reason;
};

std::mutex& SignatureCacheMutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::string, SignatureCacheEntry>& SignatureCache() {
    static std::unordered_map<std::string, SignatureCacheEntry> cache;
    return cache;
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

bool ToolchainTrustPolicy::isMicrosoftSigned(const std::filesystem::path& path,
                                             std::string* reason) {
    if (reason != nullptr) reason->clear();
    if (path.empty()) {
        if (reason != nullptr) *reason = "empty path";
        return false;
    }
    const std::string cacheKey =
        str::ToLowerAscii(CanonicalPathUtf8(PathToUtf8(path)));
    {
        std::lock_guard<std::mutex> lock(SignatureCacheMutex());
        const auto cached = SignatureCache().find(cacheKey);
        if (cached != SignatureCache().end()) {
            if (reason != nullptr) *reason = cached->second.reason;
            return cached->second.signedByMicrosoft;
        }
    }

    std::string detail;
    const bool signedByMicrosoft = VerifyMicrosoftSignatureUncached(path, &detail);
    {
        std::lock_guard<std::mutex> lock(SignatureCacheMutex());
        if (SignatureCache().size() >= 1024) SignatureCache().clear();
        SignatureCache()[cacheKey] = SignatureCacheEntry{signedByMicrosoft, detail};
    }
    if (reason != nullptr) *reason = detail;
    return signedByMicrosoft;
}

std::string ToolchainTrustPolicy::canonicalRootKey(const std::filesystem::path& root) {
    // PathSanitizer::normalizeForTrust is exactly the storage contract:
    // canonical existing path (GetFinalPathNameByHandleW semantics, so junctions
    // and symlinks are resolved), long-path prefix removed, trailing separators
    // trimmed and ASCII lower-cased for case-insensitive comparison.
    return PathSanitizer::normalizeForTrust(root);
}

void ToolchainTrustPolicy::addOfficialRoot(const std::filesystem::path& root,
                                           std::string* reason) {
    if (reason != nullptr) reason->clear();
    const std::string key = canonicalRootKey(root);
    if (key.empty()) {
        if (reason != nullptr) *reason = "invalid or empty official root";
        return;
    }
    std::lock_guard<std::mutex> lock(officialRootsMutex_);
    for (const std::string& existing : officialRoots_) {
        if (existing == key) {
            if (reason != nullptr) *reason = "official root already registered";
            return;
        }
    }
    if (officialRoots_.size() >= 64) {
        if (reason != nullptr) *reason = "official root list is full";
        return;
    }
    officialRoots_.push_back(key);
    if (reason != nullptr) *reason = "official root registered";
}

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

    // VULN-02 / SR-02: L1 must never be widened by data a non-elevated user or
    // a parent process can control. VSINSTALLDIR, WindowsSdkDir, ProgramFiles
    // overrides and AppPaths::exeDir are deliberately NOT trusted here; only
    // OS-provided Known Folders plus static sub-directories qualify (SB-C01).
    (void)paths;  // A portable install directory must go through manual approval.

    // ---- L1: Program Files / Windows Kits / VS installer ----------------
    {
        RootAccumulator accumulator;
        accumulator.add(programFiles);
        accumulator.add(programFilesX86);
        // Windows Kits ships inside Program Files (x86) on every SDK install.
        accumulator.add(JoinUtf8(programFilesX86, "\\Windows Kits"));
        accumulator.add(JoinUtf8(programFiles, "\\Windows Kits"));
        accumulator.add(JoinUtf8(programFilesX86, "\\Microsoft Visual Studio\\Installer"));
        accumulator.add(JoinUtf8(programFiles, "\\Microsoft Visual Studio"));
        accumulator.add(JoinUtf8(programFiles, "\\Microsoft Visual Studio\\Installer"));
        accumulator.add(JoinUtf8(programFiles, "\\LLVM"));
        accumulator.add(JoinUtf8(programFiles, "\\dotnet"));
        accumulator.add(JoinUtf8(programFiles, "\\Git"));
        accumulator.add(JoinUtf8(programFiles, "\\CMake"));
        context.programFilesRoots = accumulator.take();
    }

    // ---- L1: system roots ----------------------------------------------
    {
        RootAccumulator accumulator;
        const std::string windowsFolder = KnownFolderUtf8(FOLDERID_Windows);
        accumulator.add(windowsFolder);
        // %SystemRoot%/%windir% are accepted only when they resolve to the real
        // Known Folder, so a spoofed environment variable cannot widen L1.
        const auto sameKnownFolder = [&windowsFolder](const std::string& value) {
            if (value.empty() || windowsFolder.empty()) return false;
            return path::EqualI(path::Absolute(value), path::Absolute(windowsFolder));
        };
        const std::string systemRootEnv = EnvironmentVariable(L"SystemRoot");
        const std::string windirEnv = EnvironmentVariable(L"windir");
        if (sameKnownFolder(systemRootEnv)) accumulator.add(systemRootEnv);
        if (sameKnownFolder(windirEnv)) accumulator.add(windirEnv);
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

    // ---- L1: registered official roots (vswhere / HKLM verified) --------
    // ToolchainProber registers roots found through a Microsoft-signed
    // vswhere.exe or an HKLM administrator-protected install location. Such a
    // VS/BuildTools root may live on a custom drive, so it is evaluated before
    // the static Program Files roots. The resolved ACL chain still has to be
    // safe: a root/directory writable by Everyone or Users is NOT promoted and
    // is logged (sanitized) before falling back to the normal L2/L3 path.
    {
        std::vector<std::string> officialRoots;
        {
            std::lock_guard<std::mutex> lock(officialRootsMutex_);
            officialRoots = officialRoots_;
        }
        for (const std::string& officialRoot : officialRoots) {
            if (!path::EqualI(canonical, officialRoot) &&
                !path::IsUnder(canonical, officialRoot)) {
                continue;
            }
            std::string chainReason;
            if (AclSafeChainToRoot(canonical, officialRoot,
                                   /*includeAuthenticatedUsers=*/false, &chainReason)) {
                TrustVerdict verdict;
                verdict.level = TrustLevel::L1System;
                verdict.autoProbeAllowed = true;
                verdict.executionAllowed = true;
                verdict.reason =
                    "official vswhere/registry-verified install root (L1): " + officialRoot;
                return verdict;
            }
            const std::string message = SanitizedLogger::sanitize(
                "official root downgraded by ACL: " + officialRoot + " candidate " + canonical +
                " [" + chainReason + "]");
            Log::warn("security", message);
            break;  // continue with the normal L2/L3 classification
        }
    }

    // ---- L1: official system / vendor installation ----------------------
    if (UnderAnyRoot(canonical, context_.programFilesRoots) ||
        UnderAnyRoot(canonical, context_.systemRoots)) {
        // vswhere.exe is the discovery entry point for Visual Studio builds: it
        // must carry a valid Microsoft Authenticode signature before it may act
        // as an L1 trust anchor (SB-C01 L1 / SR-02 / VULN-02). The result is
        // cached by isMicrosoftSigned(), so repeated probes are cheap.
        const std::string fileName = str::ToLowerAscii(path::FileName(canonical));
        if (fileName == "vswhere.exe") {
            std::string signatureReason;
            if (!isMicrosoftSigned(std::filesystem::path(Utf8ToWide(canonical)),
                                   &signatureReason)) {
                const std::string message = SanitizedLogger::sanitize(
                    "L1 critical entry rejected (Authenticode): " + canonical + " [" +
                    signatureReason + "]");
                Log::warn("security", message);
                return Untrusted("L1 entry point failed Microsoft signature verification: " +
                                 signatureReason);
            }
        }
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
        // Walk the *resolved* physical parent directory chain up to the trust
        // root; a writable intermediate directory can no longer be hidden
        // behind a protected-looking candidate path (VULN-02 / SR-02).
        std::string aclReason;
        if (AclSafeUpToRoot(canonical, context_.userToolRoots, context_.userPathRoots,
                            &aclReason)) {
            TrustVerdict verdict;
            verdict.level = TrustLevel::L2User;
            verdict.autoProbeAllowed = true;
            verdict.executionAllowed = true;
            verdict.reason = "user package-manager / PATH location with safe ACL (L2)";
            return verdict;
        }
        return Untrusted("user toolchain location is not ACL safe: " + aclReason);
    }

    return Untrusted("not in an L1/L2 trusted toolchain location: L3");
}

bool ToolchainTrustPolicy::aclLooksSafe(const std::filesystem::path& directory,
                                        std::string* reason) {
    return AclLooksSafeImpl(directory, /*includeAuthenticatedUsers=*/true, reason);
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
