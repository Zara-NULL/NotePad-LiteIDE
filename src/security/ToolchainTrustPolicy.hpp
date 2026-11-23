// SPDX-License-Identifier: MIT
// Three-level toolchain path trust model (SB-C01 / RED-04 / SV-02).
//   L1 = official/system install locations (vswhere, Program Files, HKLM ACLs)
//   L2 = curated user package-manager / PATH locations
//   L3 = never auto-probed: workspace, TEMP, Downloads/Desktop, UNC, removable
#pragma once

#include <filesystem>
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

    // Classifies an executable path (canonicalized through junctions).
    TrustVerdict classify(const std::filesystem::path& candidate) const;

    // ACL heuristic for L2: rejects directories writable by Everyone / Users.
    static bool aclLooksSafe(const std::filesystem::path& directory, std::string* reason);

    // Explicit user escape hatch (L3 manual add, requires UI confirmation).
    TrustVerdict classifyManuallyApproved(const std::filesystem::path& candidate) const;

    const ToolchainTrustContext& context() const { return context_; }

private:
    ToolchainTrustContext context_;
};

}  // namespace npide
