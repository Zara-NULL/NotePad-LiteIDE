// SPDX-License-Identifier: MIT
// Three-level toolchain path trust model (SB-C01 / RED-04 / SV-02).
//   L1 = official/system install locations (vswhere, Program Files, HKLM ACLs)
//   L2 = curated user package-manager / PATH locations
//   L3 = never auto-probed: workspace, TEMP, Downloads/Desktop, UNC, removable
#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace npide {

struct AppPaths;

enum class TrustLevel : std::uint8_t {
    L1System = 0,
    L2User = 1,
    L3Untrusted = 2,
};

const char* ToString(TrustLevel level);

struct TrustVerdict {
    TrustLevel level = TrustLevel::L3Untrusted;
    bool autoProbeAllowed = false;   // may be discovered without user action
    bool executionAllowed = false;   // may be launched after classification
    std::string reason;              // human readable (shown in the UI)
};

struct ToolchainTrustContext {
    std::vector<std::filesystem::path> workspaceRoots;   // immediate L3 rejection
    std::vector<std::filesystem::path> extraBlockedRoots;  // drive root of removable, UNC etc.
    std::vector<std::filesystem::path> programFilesRoots;
    std::vector<std::filesystem::path> userToolRoots;    // scoop, cargo, go, msys2, luarocks
    std::vector<std::filesystem::path> userPathRoots;    // sanitized PATH entries
    std::vector<std::filesystem::path> systemRoots;      // %SystemRoot%, Windows Kits
};

class ToolchainTrustPolicy {
public:
    explicit ToolchainTrustPolicy(ToolchainTrustContext context);

    static ToolchainTrustContext buildContext(const AppPaths& paths,
                                              const std::vector<std::string>& workspaceRoots);

    // v1.4.1 (ACP-R10-01 / T2.1): trust context for the ACP discovery engine,
    // which runs before/independent of MainWindow services and therefore has no
    // AppPaths instance. Identical L1/L2/L3 rules as buildContext() (the exe
    // directory is deliberately never trusted, SB-C01).
    static ToolchainTrustContext buildContextForDiscovery(
        const std::vector<std::string>& workspaceRoots);

    // Classifies an executable path (canonicalized through junctions).
    TrustVerdict classify(const std::filesystem::path& candidate) const;

    // ACL heuristic for L2: rejects directories writable by Everyone / Users
    // (strict variant: also rejects "Authenticated Users" write access).
    static bool aclLooksSafe(const std::filesystem::path& directory, std::string* reason);

    // T2.2 / SR-21 (LSP-R9-02): precise write-scope of a directory's own DACL.
    //   World                 - Everyone or BUILTIN\Users may write (真世界可写)
    //   AuthenticatedUsers    - only NT AUTHORITY\Authenticated Users may write;
    //                           this is the default inherited ACE of non-system
    //                           drive roots and is treated as a normal logged-in
    //                           user permission (not world-writable).
    //   Safe                  - neither.
    enum class AclWriteScope : std::uint8_t { Safe = 0, AuthenticatedUsers = 1, World = 2 };
    static AclWriteScope aclWriteScope(const std::filesystem::path& directory);

    // T2.2 / SR-21: walks the resolved parent chain from `candidate` up to the
    // first matching root in `rootsA` / `rootsB` and reports whether every level
    // is ACL-safe. `rejectAuthenticatedUsersWrite=false` (L2 user tool roots,
    // the default) only rejects Everyone/Users write access so a tool installed
    // on D:\ or under %APPDATA%\npm is not blanketed as L3; pass `true` for the
    // stricter official-root policy.
    static bool aclSafeUpToRoot(const std::filesystem::path& candidate,
                                const std::vector<std::filesystem::path>& rootsA,
                                const std::vector<std::filesystem::path>& rootsB,
                                std::string* reason,
                                bool rejectAuthenticatedUsersWrite = false);

    // Authenticode verification for L1 critical entry points (vswhere.exe).
    // Returns true only when WinVerifyTrust succeeds with a Microsoft signer
    // subject. Results are cached per canonical path (SB-C01 L1 requirement).
    // Added in v1.0.1 (VULN-02 / SR-02).
    static bool isMicrosoftSigned(const std::filesystem::path& path, std::string* reason);

    // Controlled registration of an *official* VS/BuildTools/Windows Kits root
    // that was discovered through a verified Microsoft-signed source (vswhere)
    // or an HKLM administrator-protected install location (SB-C01 L1 row ①/③).
    // The root is canonicalized (junctions/symlinks followed) and lower-cased
    // into a thread-safe official-root list; classify() then grants L1 to
    // binaries below it. A root whose ACL grants Everyone/Users write access is
    // NOT promoted: classification logs a sanitized warning and falls back to
    // the normal L2/L3 path. Registration never re-opens environment variables
    // (VSINSTALLDIR / WindowsSdkDir / exeDir stay untrusted).
    // Added in v1.0.1 regression fix (SB-C01 official-root API).
    void addOfficialRoot(const std::filesystem::path& root, std::string* reason = nullptr);

    // Canonical storage key for an official root: junction/symlink-resolved,
    // long-path prefix removed, separators normalized and ASCII lower-cased.
    static std::string canonicalRootKey(const std::filesystem::path& root);

    // Explicit user escape hatch (L3 manual add, requires UI confirmation).
    TrustVerdict classifyManuallyApproved(const std::filesystem::path& candidate) const;

    const ToolchainTrustContext& context() const { return context_; }

private:
    ToolchainTrustContext context_;
    mutable std::mutex officialRootsMutex_;
    std::vector<std::string> officialRoots_;  // canonical lower-case UTF-8 keys
};

}  // namespace npide
