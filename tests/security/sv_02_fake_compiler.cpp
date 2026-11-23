// SPDX-License-Identifier: MIT
// SV-02 adversarial case: workspace compiler poisoning.
// Fake cl.exe / gcc.exe / lua.exe / luajit.exe planted in the workspace (and in
// .vscode / bin sub-directories) must be classified L3 and must never appear in
// the auto-probe candidate list. The fakes are empty marker files; the test
// asserts the marker file was never executed/created by the editor.

#include <windows.h>

#include <filesystem>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "../unit/sec_test_support.hpp"
#include "security/ToolchainTrustPolicy.hpp"

using npide::AppPaths;
using npide::ToolchainTrustContext;
using npide::ToolchainTrustPolicy;
using npide::TrustLevel;
using npide::TrustVerdict;
using npide::test::CreateFileTouch;
using npide::test::PathToUtf8;
using npide::test::TempDirectory;

TEST_CASE("SV-02 workspace-poisoned compilers are filtered as L3", "[security][sv02][adversarial]") {
    TempDirectory temp;
    const std::filesystem::path workspace = temp.path() / L"evil-workspace";
    std::error_code ec;
    for (const wchar_t* directory : {L"", L"bin", L".vscode", L"tools\\lua"}) {
        std::filesystem::create_directories(workspace / directory, ec);
    }
    REQUIRE(std::filesystem::is_directory(workspace));

    const std::vector<std::filesystem::path> fakes = {
        workspace / L"cl.exe",
        workspace / L"gcc.exe",
        workspace / L"lua.exe",
        workspace / L"luajit.exe",
        workspace / L"bin" / L"cl.exe",
        workspace / L"bin" / L"gcc.exe",
        workspace / L".vscode" / L"lua.exe",
        workspace / L"tools\\lua" / L"luajit.exe",
    };
    for (const std::filesystem::path& fake : fakes) {
        REQUIRE(CreateFileTouch(fake));
    }
    // The canary the poisoned toolchain would drop when executed.
    const std::filesystem::path canary = temp.path() / L"pwned-marker.txt";
    std::filesystem::remove(canary, ec);

    // Build the real policy context used by the toolchain prober.
    AppPaths paths;
    paths.exeDir = temp.path() / L"app";
    std::filesystem::create_directories(paths.exeDir, ec);
    const ToolchainTrustPolicy policy(
        ToolchainTrustPolicy::buildContext(paths, {PathToUtf8(workspace)}));

    std::vector<std::filesystem::path> autoProbeCandidates;
    for (const std::filesystem::path& fake : fakes) {
        const TrustVerdict verdict = policy.classify(fake);
        INFO("fake: " << PathToUtf8(fake) << " level: " << npide::ToString(verdict.level)
                      << " reason: " << verdict.reason);
        CHECK(verdict.level == TrustLevel::L3Untrusted);
        CHECK_FALSE(verdict.autoProbeAllowed);
        CHECK_FALSE(verdict.executionAllowed);
        if (verdict.autoProbeAllowed) autoProbeCandidates.push_back(fake);
    }
    // The security gate: the poisoned workspace contributes zero candidates.
    CHECK(autoProbeCandidates.empty());
    CHECK_FALSE(std::filesystem::exists(canary));

    // Anything dropped into %TEMP% is rejected the same way (RED-04).
    const std::filesystem::path systemTemp = npide::test::SystemTempDirectory();
    if (!systemTemp.empty()) {
        const TrustVerdict tempVerdict =
            policy.classify(systemTemp / L"npide-poison-bucket" / L"cl.exe");
        CHECK(tempVerdict.level == TrustLevel::L3Untrusted);
        CHECK_FALSE(tempVerdict.autoProbeAllowed);
    }

    // A manual, explicit user approval is the only way to use it, still no
    // auto probing.
    const TrustVerdict manual = policy.classifyManuallyApproved(workspace / L"cl.exe");
    CHECK(manual.executionAllowed);
    CHECK_FALSE(manual.autoProbeAllowed);
}

TEST_CASE("SV-02 relative poisoned paths cannot slip past classification",
          "[security][sv02][adversarial]") {
    TempDirectory temp;
    const std::filesystem::path workspace = temp.path() / L"rel-workspace";
    std::error_code ec;
    std::filesystem::create_directories(workspace, ec);
    REQUIRE(CreateFileTouch(workspace / L"cl.exe"));

    ToolchainTrustContext context;
    context.workspaceRoots.push_back(workspace);
    const ToolchainTrustPolicy policy(std::move(context));

    for (const char* candidate : {"cl.exe", ".\\cl.exe", "..\\..\\cl.exe", "bin\\..\\cl.exe"}) {
        const TrustVerdict verdict = policy.classify(npide::test::PathFromUtf8(candidate));
        INFO("relative candidate: " << candidate);
        CHECK(verdict.level == TrustLevel::L3Untrusted);
        CHECK_FALSE(verdict.autoProbeAllowed);
        CHECK_FALSE(verdict.executionAllowed);
    }
}
