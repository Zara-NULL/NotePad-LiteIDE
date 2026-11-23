// SPDX-License-Identifier: MIT
// L1/L2/L3 trust classification (SB-C01 / RED-04 / SV-02) as consumed by the
// toolchain probers: forged workspace binaries must never be auto-probed.
#include <windows.h>

#include <filesystem>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "security/ToolchainTrustPolicy.hpp"

#include "toolchain_test_support.hpp"

using npide::ToolchainTrustContext;
using npide::ToolchainTrustPolicy;
using npide::TrustLevel;
using npide::TrustVerdict;
using npide::test::makeAppPaths;
using npide::test::makePlaceholderFile;
using npide::test::TempDirectory;

namespace {

std::filesystem::path environmentPath(const wchar_t* name) {
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetEnvironmentVariableW(name, buffer.data(),
                                                 static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    buffer.resize(length);
    return std::filesystem::path(buffer);
}

std::filesystem::path localAppDataPath() {
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer.data(),
                                                 static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    buffer.resize(length);
    return std::filesystem::path(buffer);
}

}  // namespace

TEST_CASE("Trust policy rejects forged workspace compilers as L3",
          "[toolchain][trust][security]") {
    TempDirectory temp("trust_workspace");
    const std::filesystem::path workspace = temp.ensureDirectory("workspace");
    const std::filesystem::path forgedCl = makePlaceholderFile(workspace / L"bin" / L"cl.exe");
    const std::filesystem::path forgedLua = makePlaceholderFile(workspace / L"lua.exe");
    const std::filesystem::path forgedGcc = makePlaceholderFile(workspace / L"bin" / L"gcc.exe");

    const npide::AppPaths paths = makeAppPaths(temp.child("app"));
    const ToolchainTrustContext context =
        ToolchainTrustPolicy::buildContext(paths, {npide::test::narrow(workspace.wstring())});
    const ToolchainTrustPolicy policy(context);

    for (const std::filesystem::path& forged : {forgedCl, forgedLua, forgedGcc}) {
        const TrustVerdict verdict = policy.classify(forged);
        CHECK(verdict.level == TrustLevel::L3Untrusted);
        CHECK_FALSE(verdict.autoProbeAllowed);
        CHECK_FALSE(verdict.executionAllowed);
        CHECK_FALSE(verdict.reason.empty());
    }
}

TEST_CASE("Trust policy rejects relative, UNC and forbidden locations",
          "[toolchain][trust][security]") {
    TempDirectory temp("trust_paths");
    const npide::AppPaths paths = makeAppPaths(temp.child("app"));
    const ToolchainTrustPolicy policy(ToolchainTrustPolicy::buildContext(paths, {}));

    for (const char* relative : {"cl.exe", ".", "..", ".\\bin\\cl.exe", "..\\evil\\gcc.exe",
                                 "bin/gcc.exe"}) {
        const TrustVerdict verdict = policy.classify(std::filesystem::path(relative));
        CHECK(verdict.level == TrustLevel::L3Untrusted);
        CHECK_FALSE(verdict.autoProbeAllowed);
    }
    const TrustVerdict unc = policy.classify(std::filesystem::path(L"\\\\server\\share\\cl.exe"));
    CHECK(unc.level == TrustLevel::L3Untrusted);
    CHECK_FALSE(unc.autoProbeAllowed);

    // %TEMP% is always L3 (defense in depth, independent of the injected roots).
    const std::filesystem::path tempCompiler = makePlaceholderFile(temp.child("cl.exe"));
    const TrustVerdict tempVerdict = policy.classify(tempCompiler);
    CHECK(tempVerdict.level == TrustLevel::L3Untrusted);
    CHECK_FALSE(tempVerdict.autoProbeAllowed);

    const std::filesystem::path randomCompiler(L"C:\\not-a-real-install-root\\cl.exe");
    const TrustVerdict randomVerdict = policy.classify(randomCompiler);
    CHECK(randomVerdict.level == TrustLevel::L3Untrusted);
    CHECK_FALSE(randomVerdict.autoProbeAllowed);
}

TEST_CASE("Trust policy accepts official Program Files / system installs as L1",
          "[toolchain][trust]") {
    TempDirectory temp("trust_l1");
    const npide::AppPaths paths = makeAppPaths(temp.child("app"));
    const ToolchainTrustPolicy policy(ToolchainTrustPolicy::buildContext(paths, {}));

    const std::filesystem::path programFiles = environmentPath(L"ProgramFiles");
    REQUIRE_FALSE(programFiles.empty());
    const std::filesystem::path dotnet = programFiles / L"dotnet" / L"dotnet.exe";
    if (std::filesystem::exists(dotnet)) {
        const TrustVerdict verdict = policy.classify(dotnet);
        CHECK(verdict.level == TrustLevel::L1System);
        CHECK(verdict.autoProbeAllowed);
        CHECK(verdict.executionAllowed);
    } else {
        WARN("C:\\Program Files\\dotnet\\dotnet.exe not present; L1 check uses System32 only");
    }

    const std::filesystem::path systemRoot = environmentPath(L"SystemRoot");
    REQUIRE_FALSE(systemRoot.empty());
    const std::filesystem::path where = systemRoot / L"System32" / L"where.exe";
    if (std::filesystem::exists(where)) {
        const TrustVerdict verdict = policy.classify(where);
        CHECK(verdict.level == TrustLevel::L1System);
        CHECK(verdict.autoProbeAllowed);
    }
}

TEST_CASE("Trust policy classifies safe user package roots as L2",
          "[toolchain][trust]") {
    TempDirectory temp("trust_l2");
    const std::filesystem::path localAppData = localAppDataPath();
    if (localAppData.empty()) {
        WARN("LOCALAPPDATA unavailable; L2 check skipped");
        return;
    }
    const std::filesystem::path toolRoot =
        localAppData / (L"npide_tc_l2_" + std::to_wstring(npide::test::processId()));
    std::error_code error;
    std::filesystem::create_directories(toolRoot, error);
    const std::filesystem::path fakeCompiler = makePlaceholderFile(toolRoot / L"gcc.exe");

    const npide::AppPaths paths = makeAppPaths(temp.child("app"));
    ToolchainTrustContext context = ToolchainTrustPolicy::buildContext(paths, {});
    context.userToolRoots.push_back(toolRoot);  // simulate a curated user tool root
    const ToolchainTrustPolicy policy(context);
    std::string aclReason;
    const bool safe = ToolchainTrustPolicy::aclLooksSafe(toolRoot, &aclReason);
    const TrustVerdict verdict = policy.classify(fakeCompiler);
    if (safe) {
        CHECK(verdict.level == TrustLevel::L2User);
        CHECK(verdict.autoProbeAllowed);
        CHECK(verdict.executionAllowed);
    } else {
        // A user directory writable by Everyone/Users must degrade to L3.
        CHECK(verdict.level == TrustLevel::L3Untrusted);
        CHECK_FALSE(verdict.autoProbeAllowed);
    }

    std::filesystem::remove_all(toolRoot, error);
}

TEST_CASE("Trust policy manual approval only unlocks execution, never auto-probing",
          "[toolchain][trust][security]") {
    TempDirectory temp("trust_manual");
    const std::filesystem::path workspace = temp.ensureDirectory("workspace");
    const std::filesystem::path forgedCl = makePlaceholderFile(workspace / L"cl.exe");
    const npide::AppPaths paths = makeAppPaths(temp.child("app"));
    const ToolchainTrustPolicy policy(
        ToolchainTrustPolicy::buildContext(paths, {npide::test::narrow(workspace.wstring())}));

    const TrustVerdict automatic = policy.classify(forgedCl);
    REQUIRE(automatic.level == TrustLevel::L3Untrusted);
    const TrustVerdict manual = policy.classifyManuallyApproved(forgedCl);
    CHECK_FALSE(manual.autoProbeAllowed);
    CHECK(manual.executionAllowed);
    CHECK(manual.level != TrustLevel::L1System);
    CHECK_FALSE(manual.reason.empty());

    // A normal L1 candidate is not degraded by the manual path.
    const std::filesystem::path programFiles = environmentPath(L"ProgramFiles");
    if (!programFiles.empty()) {
        const std::filesystem::path dotnet = programFiles / L"dotnet" / L"dotnet.exe";
        if (std::filesystem::exists(dotnet)) {
            const TrustVerdict approved = policy.classifyManuallyApproved(dotnet);
            CHECK(approved.level == TrustLevel::L1System);
            CHECK(approved.autoProbeAllowed);
        }
    }
}

TEST_CASE("Trust context captures workspace roots", "[toolchain][trust]") {
    TempDirectory temp("trust_context");
    const std::filesystem::path workspace = temp.ensureDirectory("workspace");
    const npide::AppPaths paths = makeAppPaths(temp.child("app"));
    const ToolchainTrustContext context =
        ToolchainTrustPolicy::buildContext(paths, {npide::test::narrow(workspace.wstring())});
    CHECK_FALSE(context.workspaceRoots.empty());
    CHECK_FALSE(context.programFilesRoots.empty());
    CHECK_FALSE(context.systemRoots.empty());
}
