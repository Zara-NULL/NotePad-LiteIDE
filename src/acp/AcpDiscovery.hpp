// SPDX-License-Identifier: MIT
// v1.4.1 (ACP-R10-01 / SR-24 / BR-85): local-only, zero-network discovery of
// installed ACP agent profiles.
//
// The discovery merges (highest priority first):
//   1. manually saved profiles from config.json ("acp.savedProfiles"),
//   2. the IDE user manifest: %APPDATA%/NotePad-LiteIDE/acp-agents.json,
//   3. standard user ACP manifests: ~/.acp/agents.json,
//   4. Zed agent registrations: %APPDATA%/Zed/settings.json (agent_servers) and
//      %LOCALAPPDATA%/Zed/external_agents,
//   5. the embedded built-in templates (resources/acp/agents.json),
//   6. automatic PATH / package-manager directory probing.
//
// RED-11 (zero network): every step only reads local files or enumerates local
// directories; there is no HTTP/socket/registry-online lookup anywhere.
// RED-05: a discovered `.cmd`/`.bat` shim is never executed; resolution goes
// through platform::BatchShimResolver which statically extracts the Node entry
// and launches node.exe directly.
//
// Owned by the acp-core work package: implement the declarations in
// AcpDiscovery.cpp. The header is the stable contract used by AgentPanel and by
// the unit tests.
#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "core/Settings.hpp"

namespace npide::acp {

// Convenience alias: the persisted ACP settings struct lives in the core layer
// (npide::AcpSettings in core/Settings.hpp); ACP-facing code refers to it as
// npide::acp::AcpSettings.
using AcpSettings = ::npide::AcpSettings;

enum class AcpProfileOrigin {
    SavedProfile = 0,  // config.json "acp.savedProfiles"
    UserManifest,      // %APPDATA%/NotePad-LiteIDE/acp-agents.json or ~/.acp/agents.json
    ZedExternal,       // Zed settings.json agent_servers / external_agents
    BuiltinTemplate,   // embedded resources/acp/agents.json
    EnvironmentProbe,  // PATH and package-manager directories
};

// One discovered agent candidate. `program` is either an absolute executable
// path or (for environment probes) a bare command name resolved on PATH.
struct AcpAgentProfile {
    std::string id;
    std::string name;
    std::string program;
    std::vector<std::string> arguments;
    std::string source;              // human-readable origin label
    AcpProfileOrigin origin = AcpProfileOrigin::BuiltinTemplate;
    int priority = 0;                // 3 manual > 2 user > 1 zed > 0 auto
    bool available = false;          // executable actually present on this host
    bool needsApproval = false;      // L3: manual risk confirmation required
    std::string trustLevel;          // "L1" / "L2" / "L3"
    std::string version;             // optional probe result, may be empty
};

// The embedded built-in template manifest (compact JSON, CMake-embedded).
std::string_view embeddedAgentsJson();

// Discovers local ACP profiles. `baseDir` is the application data directory
// (portable mode: <exeDir>/userdata), `workspaceRoot` may be empty. When
// `includeEnvironment` is false only saved/external manifests are read (used by
// tests and by the "off" quick setting). Never throws; on any I/O error the
// affected source is skipped. Result order is deterministic: priority desc,
// then id asc; duplicates (same executable + same language-agnostic command) are
// collapsed keeping the highest priority entry.
std::vector<AcpAgentProfile> DiscoverAcpAgents(const std::filesystem::path& baseDir,
                                               const std::filesystem::path& workspaceRoot,
                                               const AcpSettings& settings,
                                               bool includeEnvironment = true);

// Resolves one profile to a launchable program (absolute native executable or a
// `.cmd`/`.bat` shim converted to `node.exe <entry.js>` via the shared batch-shim
// resolver). Returns false and sets `error` when the program cannot be launched
// safely (fail-closed; never falls back to cmd.exe/ShellExecute).
bool ResolveAcpLaunchProgram(const AcpAgentProfile& profile, std::string* program,
                             std::vector<std::string>* arguments, std::string* error);

// Trust / presence helpers reused by the AgentPanel quick-settings UI.
bool ProbeAcpProgramAvailable(const std::string& program);

}  // namespace npide::acp
