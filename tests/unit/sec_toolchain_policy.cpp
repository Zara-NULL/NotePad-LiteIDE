// SPDX-License-Identifier: MIT
// ToolchainTrustPolicy / SB-C01 / SV-02 unittest: three-level path trust model,
// ACL heuristic and manual-approval escape hatch.

#include <windows.h>
#include <aclapi.h>

#include <filesystem>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "core/PathUtil.hpp"
#include "sec_test_support.hpp"
#include "security/ToolchainTrustPolicy.hpp"

using npide::ToolchainTrustContext;
using npide::ToolchainTrustPolicy;
using npide::TrustLevel;
using npide::TrustVerdict;
using npide::test::CreateFileTouch;
using npide::test::PathFromUtf8;
using npide::test::PathToUtf8;
using npide::test::TempDirectory;

namespace {

std::filesystem::path MakeDirectory(const std::filesystem::path& parent, const wchar_t* name) {
    const std::filesystem::path path = parent / name;
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return path;
}

struct Fixture {
    TempDirectory temp;
    std::filesystem::path workspace;
    std::filesystem::path workspaceBin;
    std::filesystem::path releaseRoot;
    std::filesystem::path userToolRoot;
    std::filesystem::path systemRoot;
    std::filesystem::path removableRoot;
    std::filesystem::path scratchRoot;

    Fixture() {
        workspace = MakeDirectory(temp.path(), L"ws");
        workspaceBin = MakeDirectory(workspace, L"bin");
        releaseRoot = MakeDirectory(temp.path(), L"release");
        userToolRoot = MakeDirectory(temp.path(), L"usertools");
        systemRoot = MakeDirectory(temp.path(), L"windows");
        removableRoot = MakeDirectory(temp.path(), L"removable");
        scratchRoot = MakeDirectory(temp.path(), L"scratch");

        // Hosts may inherit Authenticated-Users modify ACLs from the parent
        // directory (e.g. a workspace drive); pin explicit test ACLs so the L2
        // heuristic has deterministic input.
        npide::test::SetTestAcl(releaseRoot, false);
        npide::test::SetTestAcl(userToolRoot, false);

        CreateFileTouch(workspace / L"cl.exe");
        CreateFileTouch(workspaceBin / L"gcc.exe");
        CreateFileTouch(releaseRoot / L"cl.exe");
        CreateFileTouch(userToolRoot / L"clang.exe");
        CreateFileTouch(systemRoot / L"cmd.exe");
        CreateFileTouch(removableRoot / L"lua.exe");
        CreateFileTouch(scratchRoot / L"luajit.exe");
    }

    ToolchainTrustContext Context() const {
        ToolchainTrustContext context;
        context.workspaceRoots.push_back(workspace);
        context.programFilesRoots.push_back(releaseRoot);
        context.userToolRoots.push_back(userToolRoot);
        context.systemRoots.push_back(systemRoot);
        context.extraBlockedRoots.push_back(removableRoot);
        return context;
    }
};

}  // namespace

TEST_CASE("ToolchainTrustPolicy classifies L1/L2/L3 paths", "[security][toolchain]") {
    Fixture fixture;
    const ToolchainTrustPolicy policy(fixture.Context());

    SECTION("workspace paths are L3 and never auto-probed") {
        for (const std::filesystem::path& candidate :
             {fixture.workspace / L"cl.exe", fixture.workspaceBin / L"gcc.exe"}) {
            const TrustVerdict verdict = policy.classify(candidate);
            INFO("candidate: " << PathToUtf8(candidate) << " reason: " << verdict.reason);
            CHECK(verdict.level == TrustLevel::L3Untrusted);
            CHECK_FALSE(verdict.autoProbeAllowed);
            CHECK_FALSE(verdict.executionAllowed);
            CHECK_FALSE(verdict.reason.empty());
        }
    }

    SECTION("TEMP is L3 even when it is not part of the workspace") {
        const TrustVerdict scratchVerdict = policy.classify(fixture.scratchRoot / L"luajit.exe");
        CHECK(scratchVerdict.level == TrustLevel::L3Untrusted);
        CHECK_FALSE(scratchVerdict.autoProbeAllowed);

        const std::filesystem::path systemTemp = npide::test::SystemTempDirectory();
        if (!systemTemp.empty()) {
            const TrustVerdict tempVerdict =
                policy.classify(systemTemp / L"npide-poison" / L"cl.exe");
            CHECK(tempVerdict.level == TrustLevel::L3Untrusted);
            CHECK_FALSE(tempVerdict.autoProbeAllowed);
            CHECK_FALSE(tempVerdict.executionAllowed);
        }
    }

    SECTION("official install locations are L1") {
        const TrustVerdict release = policy.classify(fixture.releaseRoot / L"cl.exe");
        CHECK(release.level == TrustLevel::L1System);
        CHECK(release.autoProbeAllowed);
        CHECK(release.executionAllowed);
        CHECK(release.reason.find("L1") != std::string::npos);

        const TrustVerdict system = policy.classify(fixture.systemRoot / L"cmd.exe");
        CHECK(system.level == TrustLevel::L1System);
        CHECK(system.autoProbeAllowed);
    }

    SECTION("safe curated user locations are L2") {
        REQUIRE(ToolchainTrustPolicy::aclLooksSafe(fixture.userToolRoot, nullptr));
        const TrustVerdict verdict = policy.classify(fixture.userToolRoot / L"clang.exe");
        CHECK(verdict.level == TrustLevel::L2User);
        CHECK(verdict.autoProbeAllowed);
        CHECK(verdict.executionAllowed);
        CHECK(verdict.reason.find("L2") != std::string::npos);
    }

    SECTION("removable / blocked roots are L3") {
        const TrustVerdict verdict = policy.classify(fixture.removableRoot / L"lua.exe");
        CHECK(verdict.level == TrustLevel::L3Untrusted);
        CHECK_FALSE(verdict.executionAllowed);
    }

    SECTION("relative, UNC, empty and device paths are L3") {
        CHECK(policy.classify(PathFromUtf8(".\\cl.exe")).level == TrustLevel::L3Untrusted);
        CHECK(policy.classify(PathFromUtf8("..\\bin\\cl.exe")).level == TrustLevel::L3Untrusted);
        CHECK(policy.classify(PathFromUtf8("cl.exe")).level == TrustLevel::L3Untrusted);
        CHECK(policy.classify(PathFromUtf8("\\\\server\\share\\cl.exe")).level ==
              TrustLevel::L3Untrusted);
        CHECK(policy.classify(PathFromUtf8("\\\\?\\UNC\\server\\share\\cl.exe")).level ==
              TrustLevel::L3Untrusted);
        CHECK(policy.classify(std::filesystem::path()).level == TrustLevel::L3Untrusted);
        CHECK_FALSE(policy.classify(PathFromUtf8("\\\\server\\share\\cl.exe")).autoProbeAllowed);
    }

    SECTION("unknown absolute locations are L3") {
        const TrustVerdict verdict =
            policy.classify(PathFromUtf8("C:\\npide-unknown-toolchain\\cl.exe"));
        CHECK(verdict.level == TrustLevel::L3Untrusted);
        CHECK_FALSE(verdict.autoProbeAllowed);
    }
}

TEST_CASE("ToolchainTrustPolicy rejects L2 roots writable by Everyone", "[security][toolchain]") {
    Fixture fixture;
    REQUIRE(npide::test::SetTestAcl(fixture.userToolRoot, true));

    std::string reason;
    CHECK_FALSE(ToolchainTrustPolicy::aclLooksSafe(fixture.userToolRoot, &reason));
    CHECK_FALSE(reason.empty());

    const ToolchainTrustPolicy policy(fixture.Context());
    const TrustVerdict verdict = policy.classify(fixture.userToolRoot / L"clang.exe");
    CHECK(verdict.level == TrustLevel::L3Untrusted);
    CHECK_FALSE(verdict.autoProbeAllowed);
    CHECK_FALSE(verdict.executionAllowed);
}

TEST_CASE("ToolchainTrustPolicy classifies sanitized PATH roots as L2",
          "[security][toolchain]") {
    Fixture fixture;
    const std::filesystem::path pathRoot = MakeDirectory(fixture.temp.path(), L"pathroot");
    REQUIRE(npide::test::SetTestAcl(pathRoot, false));
    REQUIRE(CreateFileTouch(pathRoot / L"ninja.exe"));

    ToolchainTrustContext context;
    context.workspaceRoots.push_back(fixture.workspace);
    context.userPathRoots.push_back(pathRoot);
    const ToolchainTrustPolicy policy(std::move(context));

    const TrustVerdict verdict = policy.classify(pathRoot / L"ninja.exe");
    CHECK(verdict.level == TrustLevel::L2User);
    CHECK(verdict.autoProbeAllowed);
    CHECK(verdict.executionAllowed);

    // A PATH root written by Everyone is rejected even though it is in PATH.
    REQUIRE(npide::test::SetTestAcl(pathRoot, true));
    const TrustVerdict poisoned = policy.classify(pathRoot / L"ninja.exe");
    CHECK(poisoned.level == TrustLevel::L3Untrusted);
    CHECK_FALSE(poisoned.autoProbeAllowed);
}

TEST_CASE("ToolchainTrustPolicy manual approval enables execution but not auto-probe",
          "[security][toolchain]") {
    Fixture fixture;
    const ToolchainTrustPolicy policy(fixture.Context());
    const std::filesystem::path fakeCompiler = fixture.workspace / L"cl.exe";

    const TrustVerdict automatic = policy.classify(fakeCompiler);
    REQUIRE(automatic.level == TrustLevel::L3Untrusted);

    const TrustVerdict manual = policy.classifyManuallyApproved(fakeCompiler);
    CHECK(manual.executionAllowed);
    CHECK_FALSE(manual.autoProbeAllowed);
    CHECK_FALSE(manual.reason.empty());

    // An L1 path keeps its classification under manual approval.
    const TrustVerdict official = policy.classifyManuallyApproved(fixture.releaseRoot / L"cl.exe");
    CHECK(official.level == TrustLevel::L1System);
}

TEST_CASE("ToolchainTrustPolicy buildContext wires real system roots", "[security][toolchain]") {
    Fixture fixture;
    npide::AppPaths paths;
    paths.exeDir = MakeDirectory(fixture.temp.path(), L"app");
    CreateFileTouch(fixture.temp.path() / L"app" / L"NotePadLiteIDE.exe");

    const ToolchainTrustContext context =
        ToolchainTrustPolicy::buildContext(paths, {PathToUtf8(fixture.workspace)});
    const ToolchainTrustPolicy policy(context);

    CHECK(context.workspaceRoots.size() == 1);
    CHECK_FALSE(context.systemRoots.empty());
    CHECK_FALSE(context.programFilesRoots.empty());

    // Fake compiler inside the workspace stays L3.
    CHECK(policy.classify(fixture.workspace / L"cl.exe").level == TrustLevel::L3Untrusted);
    // Fake compiler inside %TEMP% stays L3.
    const std::filesystem::path systemTemp = npide::test::SystemTempDirectory();
    if (!systemTemp.empty()) {
        const TrustVerdict tempVerdict =
            policy.classify(systemTemp / L"npide-workspace" / L"cl.exe");
        CHECK(tempVerdict.level == TrustLevel::L3Untrusted);
        CHECK_FALSE(tempVerdict.autoProbeAllowed);
    }

    // A real system binary resolves to L1 through %SystemRoot%.
    wchar_t systemRootBuffer[MAX_PATH] = {};
    const DWORD length =
        ::GetEnvironmentVariableW(L"SystemRoot", systemRootBuffer, MAX_PATH);
    if (length > 0 && length < MAX_PATH) {
        const std::filesystem::path cmd =
            std::filesystem::path(systemRootBuffer) / L"System32" / L"cmd.exe";
        const TrustVerdict verdict = policy.classify(cmd);
        CHECK(verdict.level == TrustLevel::L1System);
        CHECK(verdict.autoProbeAllowed);
    }

    // Our own installation directory is trusted.
    const TrustVerdict ownExe =
        policy.classify(fixture.temp.path() / L"app" / L"NotePadLiteIDE.exe");
    CHECK(ownExe.level == TrustLevel::L1System);
}

TEST_CASE("ToolchainTrustPolicy aclLooksSafe on missing directories fails closed",
          "[security][toolchain]") {
    Fixture fixture;
    std::string reason;
    CHECK_FALSE(
        ToolchainTrustPolicy::aclLooksSafe(fixture.temp.path() / L"does-not-exist", &reason));
    CHECK_FALSE(reason.empty());
    CHECK(ToolchainTrustPolicy::aclLooksSafe(fixture.releaseRoot, nullptr));
}

TEST_CASE("TrustLevel names are stable for UI display", "[security][toolchain]") {
    CHECK(std::string(npide::ToString(TrustLevel::L1System)) == "L1");
    CHECK(std::string(npide::ToString(TrustLevel::L2User)) == "L2");
    CHECK(std::string(npide::ToString(TrustLevel::L3Untrusted)) == "L3");
}
