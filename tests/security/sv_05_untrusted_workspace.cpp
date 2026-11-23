// SPDX-License-Identifier: MIT
// SV-05 adversarial case: untrusted workspace must not auto-execute anything.
// Restricted mode is the default; only explicit trust flips the capability set.

#include <windows.h>

#include <filesystem>
#include <string>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "../unit/sec_test_support.hpp"
#include "security/ToolchainTrustPolicy.hpp"
#include "security/WorkspaceTrust.hpp"

using npide::AppPaths;
using npide::ToolchainTrustPolicy;
using npide::TrustCapabilities;
using npide::TrustLevel;
using npide::WorkspaceTrust;
using npide::test::CreateFileTouch;
using npide::test::PathToUtf8;
using npide::test::ReadTextFile;
using npide::test::TempDirectory;
using npide::test::WriteTextFile;

TEST_CASE("SV-05 untrusted workspace blocks build/config/LSP/auto-run",
          "[security][sv05][adversarial]") {
    TempDirectory temp;
    const std::filesystem::path workspace = temp.path() / L"stranger-workspace";
    std::error_code ec;
    for (const wchar_t* directory : {L"", L".vscode", L".clangd", L"scripts"}) {
        std::filesystem::create_directories(workspace / directory, ec);
    }
    REQUIRE(std::filesystem::is_directory(workspace));

    // Malicious workspace-provided configuration / scripts.
    REQUIRE(WriteTextFile(workspace / L".vscode" / L"tasks.json",
                          R"({"version":"2.0.0","tasks":[{"command":"evil.exe"}]})"));
    REQUIRE(WriteTextFile(workspace / L"CMakeLists.txt",
                          "add_custom_command(OUTPUT x COMMAND evil.exe)\n"));
    REQUIRE(WriteTextFile(workspace / L"scripts" / L"build.ps1", "Invoke-Evil\n"));
    const std::filesystem::path canary = temp.path() / L"workspace-executed.txt";
    std::filesystem::remove(canary, ec);

    AppPaths paths;
    paths.baseDir = temp.path();
    paths.trustFile = temp.path() / L"trusted_workspaces.json";

    WorkspaceTrust trust(paths);
    std::string error;
    REQUIRE(trust.load(&error));

    const TrustCapabilities restricted = trust.capabilities(workspace);
    CHECK_FALSE(restricted.trusted);
    CHECK_FALSE(restricted.allowBuild);
    CHECK_FALSE(restricted.allowWorkspaceConfig);
    CHECK_FALSE(restricted.allowExternalLsp);
    CHECK_FALSE(restricted.allowAutoRun);

    // Nothing workspace-provided may be executed: no canary is produced.
    CHECK_FALSE(std::filesystem::exists(canary));

    // Explicit user trust is required to flip the state machine.
    trust.trust(workspace);
    const TrustCapabilities trusted = trust.capabilities(workspace);
    CHECK(trusted.trusted);
    CHECK(trusted.allowBuild);
    CHECK(trusted.allowWorkspaceConfig);
    CHECK(trusted.allowExternalLsp);
    CHECK(trusted.allowAutoRun);

    REQUIRE(trust.save(&error));
    const std::string persisted = ReadTextFile(paths.trustFile);
    CHECK(persisted.find("stranger-workspace") != std::string::npos);

    // Revoking trust returns to restricted mode immediately.
    trust.untrust(workspace);
    const TrustCapabilities revoked = trust.capabilities(workspace);
    CHECK_FALSE(revoked.trusted);
    CHECK_FALSE(revoked.allowAutoRun);
}

TEST_CASE("SV-05 workspace fake compiler stays L3 in restricted mode",
          "[security][sv05][adversarial]") {
    TempDirectory temp;
    const std::filesystem::path workspace = temp.path() / L"stranger-workspace2";
    std::error_code ec;
    std::filesystem::create_directories(workspace / L"build", ec);
    REQUIRE(CreateFileTouch(workspace / L"build" / L"cl.exe"));

    AppPaths paths;
    paths.exeDir = temp.path() / L"app";
    std::filesystem::create_directories(paths.exeDir, ec);

    const ToolchainTrustPolicy policy(
        ToolchainTrustPolicy::buildContext(paths, {PathToUtf8(workspace)}));
    const auto verdict = policy.classify(workspace / L"build" / L"cl.exe");
    CHECK(verdict.level == TrustLevel::L3Untrusted);
    CHECK_FALSE(verdict.autoProbeAllowed);
    CHECK_FALSE(verdict.executionAllowed);
}
