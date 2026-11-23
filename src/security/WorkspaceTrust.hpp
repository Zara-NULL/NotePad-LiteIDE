// SPDX-License-Identifier: MIT
// Two-state Workspace Trust state machine (SB-I01 / UI-08 / FR-16).
#pragma once

#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "core/ConfigStore.hpp"  // AppPaths member requires the complete type

namespace npide {

struct AppPaths;

// What the editor is allowed to do inside a workspace.
struct TrustCapabilities {
    bool trusted = false;
    bool allowBuild = false;                // auto build / run tasks
    bool allowWorkspaceConfig = false;      // .clangd, .vscode/tasks.json, CMake presets
    bool allowExternalLsp = false;          // start workspace-associated LSP servers
    bool allowAutoRun = false;              // any workspace-provided executable
    std::string reason;
};

class WorkspaceTrust {
public:
    explicit WorkspaceTrust(AppPaths paths);

    bool load(std::string* error);
    bool save(std::string* error) const;

    // Trust is inherited by all sub-directories of a trusted root.
    bool isTrusted(const std::filesystem::path& path) const;
    TrustCapabilities capabilities(const std::filesystem::path& workspaceRoot) const;

    void trust(const std::filesystem::path& root);
    void untrust(const std::filesystem::path& root);
    void clear();
    std::vector<std::string> trustedRoots() const;

    // Normalization used for storage: canonical existing path, lower-cased.
    static std::string normalizeRoot(const std::filesystem::path& root);

private:
    AppPaths paths_;
    mutable std::mutex mutex_;
    std::vector<std::string> roots_;
};

}  // namespace npide
