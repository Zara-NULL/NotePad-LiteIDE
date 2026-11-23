// SPDX-License-Identifier: MIT
// ToolchainTrustPolicy / SB-C01 / SV-02 unittest: three-level path trust model,
// ACL heuristic and manual-approval escape hatch.

#include <windows.h>
#include <aclapi.h>

#include <atomic>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"
#include "platform/ProcessRunner.hpp"
#include "sec_test_support.hpp"
#include "security/ToolchainTrustPolicy.hpp"

using npide::ToolchainTrustContext;
using npide::ToolchainTrustPolicy;
using npide::TrustLevel;
using npide::TrustVerdict;
using npide::test::CreateFileTouch;
using npide::test::GetEnvironmentVariableUtf8;
using npide::test::PathFromUtf8;
using npide::test::PathToUtf8;
using npide::test::SetEnvironmentVariableUtf8;
using npide::test::SetObjectAceDacl;
using npide::test::SetTestAcl;
using npide::test::SetTruncatedObjectAceDacl;
using npide::test::TempDirectory;
using npide::test::TryCreateDirectoryLink;
using npide::test::WriteTextFile;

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

    // VULN-02 / SR-02: the application's own directory must NOT be promoted to
    // an L1 trust root (a portable install can live in a user-writable path).
    const TrustVerdict ownExe =
        policy.classify(fixture.temp.path() / L"app" / L"NotePadLiteIDE.exe");
    CHECK(ownExe.level == TrustLevel::L3Untrusted);
    CHECK_FALSE(ownExe.autoProbeAllowed);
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

// Real-world regression (v1.0.1): a Visual Studio installation on a custom
// drive (not under Program Files) must become L1 once its officially discovered
// root is registered through addOfficialRoot() - this is exactly the
// toolchain_probe_real scenario that regressed when L1 was tightened.
std::filesystem::path FindVswhereClExe() {
    const std::string programFilesX86 = npide::test::GetEnvironmentVariableUtf8("ProgramFiles(x86)");
    if (programFilesX86.empty()) return {};
    const std::filesystem::path vswhere = npide::test::PathFromUtf8(programFilesX86) /
                                          L"Microsoft Visual Studio" / L"Installer" /
                                          L"vswhere.exe";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(vswhere, ec) || ec) return {};
    npide::ProcessOptions options;
    options.executable = npide::test::PathToUtf8(vswhere);
    options.arguments = {"-latest",
                         "-products",
                         "*",
                         "-requires",
                         "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                         "-find",
                         "VC\\Tools\\MSVC\\**\\bin\\Hostx64\\x64\\cl.exe"};
    options.workingDirectory = npide::test::PathToUtf8(npide::test::SystemTempDirectory());
    options.timeoutMs = 20000;
    options.captureStdout = true;
    options.captureStderr = true;
    options.mergeStderrIntoStdout = true;
    const npide::ProcessResult result = npide::ProcessRunner::run(options);
    if (!result.started || !result.completed) return {};
    std::string output = result.stdoutBytes + result.stderrBytes;
    std::size_t start = 0;
    while (start < output.size()) {
        const std::size_t end = output.find_first_of("\r\n", start);
        const std::string line = npide::str::TrimCopy(
            output.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (!line.empty()) {
            const std::filesystem::path candidate = npide::test::PathFromUtf8(line);
            if (std::filesystem::is_regular_file(candidate, ec) && !ec) return candidate;
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return {};
}

TEST_CASE("vswhere-discovered custom-drive VS root becomes L1 after registration",
          "[security][toolchain][officialroot][real]") {
    const std::filesystem::path clExe = FindVswhereClExe();
    if (clExe.empty()) {
        SUCCEED("no vswhere-located MSVC toolset on this host; real-root regression skipped");
        return;
    }
    // <vsRoot>\VC\Tools\MSVC\<ver>\bin\Hostx64\x64\cl.exe -> walk up to the
    // "VC" component and take its parent as the VS installation root.
    std::filesystem::path vsRoot = clExe.parent_path();
    for (int guard = 0; guard < 12 && !vsRoot.empty() &&
                        vsRoot.filename() != L"VC"; ++guard) {
        vsRoot = vsRoot.parent_path();
    }
    if (!vsRoot.empty() && vsRoot.filename() == L"VC") vsRoot = vsRoot.parent_path();
    REQUIRE_FALSE(vsRoot.empty());
    REQUIRE(npide::path::IsUnder(npide::test::PathToUtf8(clExe), npide::test::PathToUtf8(vsRoot)));

    ToolchainTrustContext context;  // no static Program Files roots at all
    ToolchainTrustPolicy policy(context);
    const TrustVerdict before = policy.classify(clExe);
    WARN("real vswhere cl.exe root: " << npide::test::PathToUtf8(vsRoot)
                                      << " before=" << npide::ToString(before.level));
    CHECK(before.level == TrustLevel::L3Untrusted);

    std::string reason;
    policy.addOfficialRoot(vsRoot, &reason);
    INFO("registration: " << reason);
    const TrustVerdict after = policy.classify(clExe);
    WARN("real vswhere cl.exe after registration: " << npide::ToString(after.level)
                                                    << " reason=" << after.reason);
    CHECK(after.level == TrustLevel::L1System);
    CHECK(after.autoProbeAllowed);
    CHECK(after.executionAllowed);
    CHECK_FALSE(after.reason.empty());
}

// ===========================================================================
// v1.0.1 regression fix: controlled official-root registration (SB-C01 L1 ①)
// ===========================================================================

namespace {

// Builds a fake "custom drive" VS layout: <root>/VC/Tools/MSVC/<ver>/bin/.../cl.exe
std::filesystem::path MakeCustomVsRoot(const std::filesystem::path& parent) {
    const std::filesystem::path root = MakeDirectory(parent, L"custom-drive-VS2026");
    if (!SetTestAcl(root, false)) return {};
    const std::filesystem::path bin = root / L"VC" / L"Tools" / L"MSVC" / L"14.99" / L"bin" /
                                      L"Hostx64" / L"x64";
    std::error_code ec;
    std::filesystem::create_directories(bin, ec);
    if (ec) return {};
    CreateFileTouch(bin / L"cl.exe");
    CreateFileTouch(bin / L"link.exe");
    return root;
}

}  // namespace

TEST_CASE("addOfficialRoot promotes a vswhere-derived custom VS root to L1",
          "[security][toolchain][officialroot]") {
    TempDirectory temp;
    const std::filesystem::path vsRoot = MakeCustomVsRoot(temp.path());
    REQUIRE_FALSE(vsRoot.empty());
    const std::filesystem::path clExe =
        vsRoot / L"VC" / L"Tools" / L"MSVC" / L"14.99" / L"bin" / L"Hostx64" / L"x64" / L"cl.exe";
    REQUIRE(std::filesystem::is_regular_file(clExe));

    ToolchainTrustContext context;  // no static Program Files / system roots
    ToolchainTrustPolicy policy(context);
    const TrustVerdict before = policy.classify(clExe);
    INFO("before registration: " << before.reason);
    CHECK(before.level == TrustLevel::L3Untrusted);

    std::string reason;
    policy.addOfficialRoot(vsRoot, &reason);
    CHECK(reason == "official root registered");

    const TrustVerdict after = policy.classify(clExe);
    INFO("after registration: " << after.reason);
    CHECK(after.level == TrustLevel::L1System);
    CHECK(after.autoProbeAllowed);
    CHECK(after.executionAllowed);
    CHECK(after.reason.find("official") != std::string::npos);

    // Nested binaries below the registered root are L1 too.
    const std::filesystem::path linkExe = clExe.parent_path() / L"link.exe";
    CHECK(policy.classify(linkExe).level == TrustLevel::L1System);

    // An unregistered custom-drive path stays untrusted (no blanket D:\ trust).
    const std::filesystem::path unregistered =
        MakeDirectory(temp.path(), L"unregistered-VS2026");
    CreateFileTouch(unregistered / L"cl.exe");
    const TrustVerdict unknown = policy.classify(unregistered / L"cl.exe");
    CHECK(unknown.level != TrustLevel::L1System);
    CHECK_FALSE(unknown.autoProbeAllowed);

    // Duplicate registration is idempotent and invalid roots are rejected.
    policy.addOfficialRoot(vsRoot, &reason);
    CHECK(reason.find("already registered") != std::string::npos);
    std::string emptyReason;
    policy.addOfficialRoot(std::filesystem::path(), &emptyReason);
    CHECK_FALSE(emptyReason.empty());
}

TEST_CASE("official root with a globally writable directory is downgraded",
          "[security][toolchain][officialroot]") {
    TempDirectory temp;
    const std::filesystem::path vsRoot = MakeCustomVsRoot(temp.path());
    REQUIRE_FALSE(vsRoot.empty());
    const std::filesystem::path writable = MakeDirectory(vsRoot, L"writable-tools");
    REQUIRE(SetTestAcl(writable, true));  // Everyone: read + write
    const std::filesystem::path poisonedExe = writable / L"cl.exe";
    REQUIRE(CreateFileTouch(poisonedExe));

    ToolchainTrustContext context;
    ToolchainTrustPolicy policy(context);
    policy.addOfficialRoot(vsRoot);

    // The executable inside the registered root but below an Everyone-writable
    // directory must NOT become L1 (downgraded, RAC-02 requirement).
    const TrustVerdict verdict = policy.classify(poisonedExe);
    INFO("downgraded verdict: " << npide::ToString(verdict.level) << " reason: "
                                << verdict.reason);
    CHECK(verdict.level != TrustLevel::L1System);
    CHECK_FALSE(verdict.autoProbeAllowed);
    CHECK_FALSE(verdict.executionAllowed);

    // A safe sibling inside the same official root is still L1 (the downgrade
    // is local to the writable subtree, not the whole root).
    const std::filesystem::path safeExe =
        vsRoot / L"VC" / L"Tools" / L"MSVC" / L"14.99" / L"bin" / L"Hostx64" / L"x64" / L"cl.exe";
    CHECK(policy.classify(safeExe).level == TrustLevel::L1System);
}

TEST_CASE("official root keys are canonicalized and classification is thread safe",
          "[security][toolchain][officialroot]") {
    TempDirectory temp;
    const std::filesystem::path vsRoot = MakeCustomVsRoot(temp.path());
    REQUIRE_FALSE(vsRoot.empty());
    const std::filesystem::path clExe =
        vsRoot / L"VC" / L"Tools" / L"MSVC" / L"14.99" / L"bin" / L"Hostx64" / L"x64" / L"cl.exe";

    const std::string key = ToolchainTrustPolicy::canonicalRootKey(vsRoot);
    REQUIRE_FALSE(key.empty());
    CHECK(key == npide::str::ToLowerAscii(key));
    CHECK(key.back() != '\\');
    CHECK(key.find("custom-drive-vs2026") != std::string::npos);
    CHECK(ToolchainTrustPolicy::canonicalRootKey(vsRoot / L".") == key);
    CHECK(ToolchainTrustPolicy::canonicalRootKey(
              npide::test::PathFromUtf8(npide::test::PathToUtf8(vsRoot) + "\\")) == key);
    CHECK(ToolchainTrustPolicy::canonicalRootKey(std::filesystem::path()).empty());
    CHECK(ToolchainTrustPolicy::canonicalRootKey(std::filesystem::path()).empty());

    // Junction/symlink registration: the canonical key resolves to the target,
    // so classification matches the real path as well.
    const std::filesystem::path link = temp.path() / L"vs-link";
    if (TryCreateDirectoryLink(link, vsRoot)) {
        CHECK(ToolchainTrustPolicy::canonicalRootKey(link) == key);
        ToolchainTrustContext context;
        ToolchainTrustPolicy policy(context);
        policy.addOfficialRoot(link);
        CHECK(policy.classify(clExe).level == TrustLevel::L1System);
        CHECK(policy.classify(link / L"VC" / L"Tools" / L"MSVC" / L"14.99" / L"bin" /
                              L"Hostx64" / L"x64" / L"cl.exe")
                  .level == TrustLevel::L1System);
    } else {
        SUCCEED("host cannot create directory links; canonicalization covered by key checks");
    }

    // Concurrent classify() while readers run (mutex-protected snapshot).
    ToolchainTrustContext context2;
    ToolchainTrustPolicy sharedPolicy(context2);
    sharedPolicy.addOfficialRoot(vsRoot);
    std::atomic<int> l1Count{0};
    std::vector<std::thread> workers;
    for (int worker = 0; worker < 4; ++worker) {
        workers.emplace_back([&sharedPolicy, &clExe, &l1Count] {
            for (int iteration = 0; iteration < 50; ++iteration) {
                if (sharedPolicy.classify(clExe).level == TrustLevel::L1System) ++l1Count;
            }
        });
    }
    for (std::thread& worker : workers) worker.join();
    CHECK(l1Count.load() == 200);
}


// ===========================================================================
// v1.0.1 R0.2 / VULN-02 / VULN-03 regressions
// ===========================================================================

TEST_CASE("buildContext ignores user-controlled L1 sources", "[security][toolchain][vuln02]") {
    TempDirectory temp;
    const std::filesystem::path fakeVs = MakeDirectory(temp.path(), L"fake-vs");
    const std::filesystem::path fakeSdk = MakeDirectory(temp.path(), L"fake-sdk");
    const std::filesystem::path fakeApp = MakeDirectory(temp.path(), L"fake-app");
    const std::filesystem::path fakeProgramFiles = MakeDirectory(temp.path(), L"fake-pf");
    CreateFileTouch(fakeVs / L"cl.exe");
    CreateFileTouch(fakeSdk / L"cl.exe");
    CreateFileTouch(fakeApp / L"NotePadLiteIDE.exe");
    CreateFileTouch(fakeProgramFiles / L"cl.exe");

    const std::string oldVs = GetEnvironmentVariableUtf8("VSINSTALLDIR");
    const std::string oldSdk = GetEnvironmentVariableUtf8("WindowsSdkDir");
    const std::string oldPf = GetEnvironmentVariableUtf8("ProgramFiles");
    const std::string oldW6432 = GetEnvironmentVariableUtf8("ProgramW6432");
    SetEnvironmentVariableUtf8("VSINSTALLDIR", PathToUtf8(fakeVs).c_str());
    SetEnvironmentVariableUtf8("WindowsSdkDir", PathToUtf8(fakeSdk).c_str());
    SetEnvironmentVariableUtf8("ProgramFiles", PathToUtf8(fakeProgramFiles).c_str());
    SetEnvironmentVariableUtf8("ProgramW6432", PathToUtf8(fakeProgramFiles).c_str());

    npide::AppPaths paths;
    paths.exeDir = fakeApp;
    const ToolchainTrustContext context = ToolchainTrustPolicy::buildContext(
        paths, {PathToUtf8(MakeDirectory(temp.path(), L"ws"))});

    SetEnvironmentVariableUtf8("VSINSTALLDIR", oldVs.empty() ? nullptr : oldVs.c_str());
    SetEnvironmentVariableUtf8("WindowsSdkDir", oldSdk.empty() ? nullptr : oldSdk.c_str());
    SetEnvironmentVariableUtf8("ProgramFiles", oldPf.empty() ? nullptr : oldPf.c_str());
    SetEnvironmentVariableUtf8("ProgramW6432", oldW6432.empty() ? nullptr : oldW6432.c_str());

    // None of the poisoned environment directories may appear as an L1 root.
    for (const std::filesystem::path& root : context.programFilesRoots) {
        const std::string rootUtf8 = PathToUtf8(root);
        INFO("L1 root: " << rootUtf8);
        CHECK(npide::path::IsUnder(rootUtf8, PathToUtf8(fakeVs)) == false);
        CHECK(npide::path::IsUnder(rootUtf8, PathToUtf8(fakeSdk)) == false);
        CHECK(npide::path::IsUnder(rootUtf8, PathToUtf8(fakeProgramFiles)) == false);
        CHECK(npide::path::IsUnder(rootUtf8, PathToUtf8(fakeApp)) == false);
    }

    const ToolchainTrustPolicy policy(context);
    CHECK(policy.classify(fakeVs / L"cl.exe").level == TrustLevel::L3Untrusted);
    CHECK(policy.classify(fakeSdk / L"cl.exe").level == TrustLevel::L3Untrusted);
    CHECK(policy.classify(fakeProgramFiles / L"cl.exe").level == TrustLevel::L3Untrusted);
    const TrustVerdict ownExe = policy.classify(fakeApp / L"NotePadLiteIDE.exe");
    CHECK(ownExe.level == TrustLevel::L3Untrusted);
    CHECK_FALSE(ownExe.autoProbeAllowed);
}

TEST_CASE("L2 ACL chain validates every parent up to the trust root",
          "[security][toolchain][vuln02]") {
    TempDirectory temp;
    const std::filesystem::path root = MakeDirectory(temp.path(), L"chain-root");
    const std::filesystem::path middle = MakeDirectory(root, L"mid");
    const std::filesystem::path deep = MakeDirectory(middle, L"deep");
    REQUIRE(SetTestAcl(root, false));
    REQUIRE(SetTestAcl(deep, false));
    REQUIRE(SetTestAcl(middle, true));  // globally writable intermediate directory
    CreateFileTouch(deep / L"ninja.exe");

    ToolchainTrustContext context;
    context.userToolRoots.push_back(root);
    const ToolchainTrustPolicy policy(context);

    const TrustVerdict blocked = policy.classify(deep / L"ninja.exe");
    INFO("reason: " << blocked.reason);
    CHECK(blocked.level == TrustLevel::L3Untrusted);
    CHECK_FALSE(blocked.autoProbeAllowed);

    // Control: once the intermediate directory is protected the same binary is
    // accepted as L2, proving the chain walk itself (not a blanket rejection).
    REQUIRE(SetTestAcl(middle, false));
    const TrustVerdict allowed = policy.classify(deep / L"ninja.exe");
    INFO("reason: " << allowed.reason);
    CHECK(allowed.level == TrustLevel::L2User);
    CHECK(allowed.autoProbeAllowed);
}

TEST_CASE("L2 junction cannot hide a globally writable directory",
          "[security][toolchain][vuln02]") {
    TempDirectory temp;
    const std::filesystem::path root = MakeDirectory(temp.path(), L"jroot");
    const std::filesystem::path writableOutside = MakeDirectory(temp.path(), L"jwritable");
    REQUIRE(SetTestAcl(root, false));
    REQUIRE(SetTestAcl(writableOutside, true));
    CreateFileTouch(writableOutside / L"clang.exe");

    ToolchainTrustContext context;
    context.userToolRoots.push_back(root);
    const ToolchainTrustPolicy policy(context);

    const std::filesystem::path escapeLink = root / L"link";
    if (!TryCreateDirectoryLink(escapeLink, writableOutside)) {
        SUCCEED("host cannot create directory links; covered by parent-chain test");
        return;
    }
    const TrustVerdict escaped = policy.classify(escapeLink / L"clang.exe");
    INFO("reason: " << escaped.reason);
    CHECK(escaped.level == TrustLevel::L3Untrusted);
    CHECK_FALSE(escaped.autoProbeAllowed);

    // A junction pointing at a writable directory that still lives inside the
    // trust root must be rejected by the resolved-parent ACL chain as well.
    const std::filesystem::path innerWritable = MakeDirectory(root, L"inner-writable");
    REQUIRE(SetTestAcl(innerWritable, true));
    CreateFileTouch(innerWritable / L"gcc.exe");
    const std::filesystem::path innerLink = root / L"inner-link";
    if (TryCreateDirectoryLink(innerLink, innerWritable)) {
        const TrustVerdict inner = policy.classify(innerLink / L"gcc.exe");
        INFO("reason: " << inner.reason);
        CHECK(inner.level == TrustLevel::L3Untrusted);
        CHECK_FALSE(inner.autoProbeAllowed);
    }
}

TEST_CASE("L1 vswhere.exe requires a Microsoft Authenticode signature",
          "[security][toolchain][vuln02]") {
    TempDirectory temp;
    const std::filesystem::path fakeRoot = MakeDirectory(temp.path(), L"l1-root");
    REQUIRE(WriteTextFile(fakeRoot / L"vswhere.exe", "MZ fake unsigned binary"));
    CreateFileTouch(fakeRoot / L"cl.exe");

    std::string reason;
    CHECK_FALSE(
        ToolchainTrustPolicy::isMicrosoftSigned(fakeRoot / L"vswhere.exe", &reason));
    CHECK_FALSE(reason.empty());
    INFO("reason: " << reason);

    ToolchainTrustContext context;
    context.programFilesRoots.push_back(fakeRoot);
    const ToolchainTrustPolicy policy(context);
    const TrustVerdict fake = policy.classify(fakeRoot / L"vswhere.exe");
    INFO("verdict reason: " << fake.reason);
    CHECK(fake.level == TrustLevel::L3Untrusted);
    CHECK_FALSE(fake.autoProbeAllowed);
    CHECK(fake.reason.find("signature") != std::string::npos);

    // Only the critical L1 entry point is signature-gated; other L1 binaries
    // keep their classification (avoids downgrading unsigned-but-official tools
    // such as MinGW/LLVM builds).
    CHECK(policy.classify(fakeRoot / L"cl.exe").level == TrustLevel::L1System);

    // The real vswhere.exe shipped by Visual Studio must verify successfully.
    wchar_t programFilesX86[MAX_PATH * 2] = {};
    const DWORD length = ::GetEnvironmentVariableW(L"ProgramFiles(x86)", programFilesX86,
                                                  static_cast<DWORD>(std::size(programFilesX86)));
    if (length > 0 && length < std::size(programFilesX86)) {
        const std::filesystem::path realVswhere =
            std::filesystem::path(programFilesX86) / L"Microsoft Visual Studio" / L"Installer" /
            L"vswhere.exe";
        std::error_code ec;
        if (std::filesystem::is_regular_file(realVswhere, ec) && !ec) {
            std::string realReason;
            CHECK(ToolchainTrustPolicy::isMicrosoftSigned(realVswhere, &realReason));
            INFO("real vswhere reason: " << realReason);
            const ToolchainTrustPolicy realPolicy(
                ToolchainTrustPolicy::buildContext(npide::AppPaths{}, {}));
            CHECK(realPolicy.classify(realVswhere).level == TrustLevel::L1System);
        }
    }
}

TEST_CASE("aclLooksSafe parses object ACE variants with dynamic GUID offsets",
          "[security][toolchain][vuln03][acl]") {
    TempDirectory temp;
    for (const int guidCount : {0, 1, 2}) {
        const std::filesystem::path directory =
            temp.path() / (L"objace-" + std::to_wstring(guidCount));
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        REQUIRE(std::filesystem::is_directory(directory));
        REQUIRE(SetObjectAceDacl(directory, guidCount, GENERIC_WRITE));
        std::string reason;
        CHECK_FALSE(ToolchainTrustPolicy::aclLooksSafe(directory, &reason));
        CHECK_FALSE(reason.empty());
        // Restore an owner-writable DACL so TempDirectory can clean the fixture
        // up (the synthetic ACL intentionally locks the owner out).
        (void)SetTestAcl(directory, false);
    }

    // A read-only object ACE must not be reported as a global-write DACL
    // (proves the parser does not mis-read the dynamic SID offset either way).
    const std::filesystem::path readOnly = temp.path() / L"objace-readonly";
    std::error_code ec;
    std::filesystem::create_directories(readOnly, ec);
    REQUIRE(SetObjectAceDacl(readOnly, 1, GENERIC_READ));
    CHECK(ToolchainTrustPolicy::aclLooksSafe(readOnly, nullptr));
    (void)SetTestAcl(readOnly, false);

    // A truncated/forged ACE size must Fail-Closed (treated as unsafe), never
    // read past the ACE. Hosts that refuse to store the malformed ACL skip.
    const std::filesystem::path truncated = temp.path() / L"objace-truncated";
    std::filesystem::create_directories(truncated, ec);
    if (SetTruncatedObjectAceDacl(truncated)) {
        CHECK_FALSE(ToolchainTrustPolicy::aclLooksSafe(truncated, nullptr));
        (void)SetTestAcl(truncated, false);
    } else {
        SUCCEED("host rejected the malformed ACL fixture; parser covered by the 3 legal forms");
    }
}
