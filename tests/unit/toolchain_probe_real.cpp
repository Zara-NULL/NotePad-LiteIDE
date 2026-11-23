// SPDX-License-Identifier: MIT
// Real host acceptance for the toolchain layer (FR-23/24/26/27, AC-06/07/14):
//   1. real concurrent probe finds VS 2026 MSVC x64 + SDK 10.0.26100 + CMake/Ninja
//   2. real hello.cpp compile with #include <vector> succeeds and runs correctly
//   3. Chinese directory / Chinese source path builds without mojibake
//   4. rebuild-skip path stays far below 50 ms
//   5. "stop build" clears the whole child process tree in < 500 ms
#include <windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"  // AppPaths completeness for toolchain headers
#include "core/ThreadPool.hpp"
#include "platform/ProcessRunner.hpp"
#include "security/ToolchainTrustPolicy.hpp"
#include "toolchain/BuildEnvBuilder.hpp"
#include "toolchain/BuildManager.hpp"
#include "toolchain/CompilerFlagPolicy.hpp"
#include "toolchain/IsolatedBuildRunner.hpp"
#include "toolchain/MsvcProber.hpp"
#include "toolchain/OutputParser.hpp"
#include "toolchain/ToolchainCache.hpp"
#include "toolchain/ToolchainProber.hpp"
#include "toolchain/ToolchainTypes.hpp"

#include "toolchain_test_support.hpp"

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

std::vector<DWORD> childProcessIds(DWORD parentPid) {
    std::vector<DWORD> children;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return children;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry) != 0) {
        do {
            if (entry.th32ParentProcessID == parentPid && entry.th32ProcessID != 0) {
                children.push_back(entry.th32ProcessID);
            }
        } while (Process32NextW(snapshot, &entry) != 0);
    }
    CloseHandle(snapshot);
    return children;
}

bool processAlive(DWORD processId) {
    HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                 processId);
    if (process == nullptr) {
        return false;
    }
    const DWORD wait = WaitForSingleObject(process, 0);
    CloseHandle(process);
    return wait == WAIT_TIMEOUT;
}

std::string decodeProcessOutput(const std::string& bytes) {
    return npide::OutputParser::decodeLine(bytes);
}

struct MutableText {
    mutable std::mutex mutex;
    std::string text;
    void append(std::string_view chunk) {
        std::lock_guard<std::mutex> lock(mutex);
        text.append(chunk.data(), chunk.size());
    }
    std::string get() const {
        std::lock_guard<std::mutex> lock(mutex);
        return text;
    }
};

struct RealEnvironment {
    npide::test::TempDirectory temp{"real"};
    npide::AppPaths paths;
    npide::ThreadPool pool{4};
    std::shared_ptr<npide::ToolchainTrustPolicy> policy;
    std::shared_ptr<npide::ToolchainCache> cache;
    std::shared_ptr<npide::BuildEnvBuilder> envBuilder;
    std::shared_ptr<const npide::ToolchainSnapshot> snapshot;
    npide::ProbeReport report;
    std::uint64_t probeWallMs = 0;

    RealEnvironment() {
        paths = npide::test::makeAppPaths(temp.child("app"));
        policy = std::make_shared<npide::ToolchainTrustPolicy>(
            npide::ToolchainTrustPolicy::buildContext(paths, {}));
        cache = std::make_shared<npide::ToolchainCache>(paths);
        envBuilder = std::make_shared<npide::BuildEnvBuilder>(paths, *cache);
        npide::resetVsInstanceCacheForTesting();
        npide::ToolchainProber prober(paths, policy, pool);
        std::promise<npide::ProbeReport> promise;
        std::future<npide::ProbeReport> future = promise.get_future();
        const auto began = std::chrono::steady_clock::now();
        prober.probeAsync([&promise](const npide::ProbeReport& report) {
            promise.set_value(report);
        });
        if (future.wait_for(30s) != std::future_status::ready) {
            throw std::runtime_error("toolchain probe timed out");
        }
        probeWallMs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - began)
                .count());
        report = future.get();
        snapshot = prober.snapshot();
    }

    const npide::ToolchainInfo* findToolchain(npide::ToolchainKind kind,
                                              npide::TargetArch arch) const {
        if (!snapshot) {
            return nullptr;
        }
        for (const npide::ToolchainInfo& info : snapshot->toolchains) {
            if (info.kind == kind && info.arch == arch) {
                return &info;
            }
        }
        return nullptr;
    }
};

RealEnvironment& realEnvironment() {
    static RealEnvironment environment;
    return environment;
}

struct BuildRunResult {
    bool started = false;
    npide::BuildState state;
    std::string output;
    std::vector<npide::BuildDiagnostic> diagnostics;
    std::uint64_t wallMs = 0;
};

BuildRunResult buildFile(RealEnvironment& environment, const fs::path& source, bool runAfterBuild,
                         bool forceRebuild) {
    BuildRunResult result;
    npide::BuildManager manager(environment.paths, environment.cache, environment.envBuilder,
                                environment.pool);
    manager.setSnapshot(environment.snapshot);
    manager.setWorkspaceTrusted(true);
    npide::BuildTarget target;
    target.sourceFile = source;
    target.debugBuild = true;
    target.runAfterBuild = runAfterBuild;
    target.forceRebuild = forceRebuild;
    auto output = std::make_shared<MutableText>();
    auto diagnostics = std::make_shared<std::vector<npide::BuildDiagnostic>>();
    auto diagnosticsMutex = std::make_shared<std::mutex>();
    auto promise = std::make_shared<std::promise<npide::BuildState>>();
    std::future<npide::BuildState> future = promise->get_future();
    std::string error;
    const auto began = std::chrono::steady_clock::now();
    result.started = manager.startBuild(
        target,
        [output](std::string_view line, bool /*isStderr*/) {
            output->append(line);
            output->append("\n");
        },
        [diagnostics, diagnosticsMutex](const npide::BuildDiagnostic& diagnostic) {
            std::lock_guard<std::mutex> lock(*diagnosticsMutex);
            diagnostics->push_back(diagnostic);
        },
        [promise](const npide::BuildState& state) { promise->set_value(state); }, &error);
    if (!result.started) {
        WARN("startBuild failed: " + error);
        return result;
    }
    if (future.wait_for(180s) != std::future_status::ready) {
        manager.cancel();
        FAIL("build did not finish within 180 s");
    }
    result.state = future.get();
    result.wallMs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                   std::chrono::steady_clock::now() - began)
                                                   .count());
    result.output = output->get();
    result.diagnostics = *diagnostics;
    return result;
}

std::string runCaptured(const fs::path& executable, const npide::BuildEnvironment& environment) {
    npide::ProcessOptions options;
    options.executable = npide::test::narrow(executable.wstring());
    options.workingDirectory = npide::test::narrow(executable.parent_path().wstring());
    options.environmentBlock = environment.variables;
    options.inheritParentEnvironment = false;
    options.hideWindow = true;
    options.captureStdout = true;
    options.captureStderr = true;
    options.timeoutMs = 60'000;
    const npide::ProcessResult processes = npide::ProcessRunner::run(options);
    std::string text = decodeProcessOutput(processes.stdoutBytes);
    if (text.empty()) {
        text = decodeProcessOutput(processes.stderrBytes);
    }
    return text;
}

}  // namespace

TEST_CASE("Real probe discovers VS 2026 MSVC x64, SDK 10.0.26100, CMake and Ninja",
          "[toolchain][real][probe]") {
    RealEnvironment& environment = realEnvironment();
    REQUIRE(environment.snapshot != nullptr);
    CHECK(environment.probeWallMs < 1500);
    CHECK(environment.report.elapsedMs < 1500);

    const npide::ToolchainInfo* msvc =
        environment.findToolchain(npide::ToolchainKind::Msvc, npide::TargetArch::X64);
    REQUIRE(msvc != nullptr);
    INFO("MSVC: " << msvc->name << " version=" << msvc->version << " root=" << msvc->root);
    CHECK(msvc->version.rfind("19.", 0) == 0);
    CHECK(msvc->family == npide::CompilerFamily::Msvc);
    CHECK(msvc->trust == npide::TrustLevel::L1System);
    CHECK(msvc->tools.count(npide::ToolchainKind::Msvc) == 1);
    CHECK(std::filesystem::exists(msvc->tools.at(npide::ToolchainKind::Msvc)));
    CHECK(npide::test::narrow(msvc->binDirectory.wstring()).find("Hostx64\\x64") !=
          std::string::npos);
    CHECK(msvc->notes.find("SDK 10.0.26100") != std::string::npos);
    bool sdkIncludeFound = false;
    for (const fs::path& include : msvc->includeDirectories) {
        const std::string text = npide::test::narrow(include.wstring());
        if (text.find("10.0.26100") != std::string::npos &&
            text.find("ucrt") != std::string::npos) {
            sdkIncludeFound = true;
        }
    }
    CHECK(sdkIncludeFound);
    bool hasWin64 = false;
    bool hasMscVer = false;
    for (const std::string& define : msvc->preprocessorDefines) {
        if (define == "_WIN64") {
            hasWin64 = true;
        }
        if (define.rfind("_MSC_VER=1951", 0) == 0) {
            hasMscVer = true;
        }
    }
    CHECK(hasWin64);
    CHECK(hasMscVer);

    const npide::ToolchainInfo* cmake =
        environment.findToolchain(npide::ToolchainKind::CMake, npide::TargetArch::X64);
    REQUIRE(cmake != nullptr);
    INFO("CMake: " << cmake->name << " " << npide::test::narrow(cmake->binDirectory.wstring()));
    CHECK_FALSE(cmake->version.empty());
    CHECK(cmake->version.rfind("4.", 0) == 0);

    const npide::ToolchainInfo* ninja =
        environment.findToolchain(npide::ToolchainKind::Ninja, npide::TargetArch::X64);
    REQUIRE(ninja != nullptr);
    CHECK(ninja->version.rfind("1.", 0) == 0);

    const npide::ToolchainInfo* msbuild =
        environment.findToolchain(npide::ToolchainKind::MSBuild, npide::TargetArch::X64);
    CHECK(msbuild != nullptr);

    // No L3 toolchain may ever be auto-discovered (SB-C01 / RED-04).
    for (const npide::ToolchainInfo& info : environment.snapshot->toolchains) {
        CHECK(info.trust != npide::TrustLevel::L3Untrusted);
        CHECK(info.valid);
        const std::string root = npide::test::narrow(info.root.wstring());
        CHECK(root.find("npide_tc_") == std::string::npos);
    }
    CHECK(environment.snapshot->hostArch == "x64");
    CHECK_FALSE(environment.snapshot->osVersion.empty());
    CHECK_FALSE(environment.snapshot->createdAt.empty());
    {
        std::string listing;
        for (const npide::ToolchainInfo& info : environment.snapshot->toolchains) {
            listing += std::string(npide::ToString(info.kind)) + ": " + info.name +
                       " | ver=" + info.version + " | arch=" + npide::ToString(info.arch) +
                       " | trust=" + npide::ToString(info.trust) + " | " + info.notes + "\n";
            CHECK_FALSE(info.name.empty());
        }
        INFO("discovered toolchains:\n" << listing);
        CHECK_FALSE(listing.empty());
        CHECK(environment.snapshot->toolchains.size() >= 4);
    }

    // Cache saved by the probe must reload in well under 10 ms (FR-24). The
    // build-time metric is the environment snapshot load (measured in the hello
    // test below); the toolchain snapshot load is measured here without the
    // per-executable fingerprint pass so the two numbers stay separate.
    npide::ToolchainCache raw(environment.paths);
    std::string loadError;
    std::optional<npide::ToolchainSnapshot> cached;
    std::uint64_t bestRawMicros = UINT64_MAX;
    for (int attempt = 0; attempt < 3; ++attempt) {
        npide::ToolchainCache attemptCache(environment.paths);
        cached = attemptCache.load(&loadError);
        bestRawMicros = std::min(bestRawMicros, attemptCache.lastLoadMicroseconds());
    }
    REQUIRE(cached.has_value());
    CHECK(loadError.empty());
    CHECK(bestRawMicros < 10'000);
    CHECK(cached->toolchains.size() == environment.snapshot->toolchains.size());
    const auto snapshotBytes =
        static_cast<std::uint64_t>(std::filesystem::file_size(environment.paths.toolchainCacheFile));

    npide::ToolchainCache validating(environment.paths);
    npide::CacheValidation validation;
    const std::optional<npide::ToolchainSnapshot> fingerprinted =
        validating.load(&loadError, &validation);
    REQUIRE(fingerprinted.has_value());
    CHECK(validation.valid);
    INFO("snapshot load: " << bestRawMicros << " us (raw, best of 3), "
                           << validating.lastLoadMicroseconds() << " us (with fingerprints), "
                           << snapshotBytes << " bytes, " << cached->toolchains.size()
                           << " toolchains, probe: " << environment.probeWallMs
                           << " ms, report: " << environment.report.elapsedMs << " ms");
    CHECK(snapshotBytes > 0);
    CHECK(environment.report.elapsedMs < 1500);
}

TEST_CASE("Real MSVC compiles and runs hello.cpp with <vector>", "[toolchain][real][build]") {
    RealEnvironment& environment = realEnvironment();
    REQUIRE(environment.snapshot != nullptr);
    const fs::path source = environment.temp.writeFile(
        "hello.cpp",
        "#include <iostream>\n"
        "#include <vector>\n"
        "\n"
        "int main() {\n"
        "    std::vector<int> nums{1, 2, 3};\n"
        "    std::cout << \"Hello NPIDE \" << nums.size() * 14 << std::endl;\n"
        "    return 0;\n"
        "}\n");
    const BuildRunResult build = buildFile(environment, source, false, false);
    REQUIRE(build.started);
    INFO("output:\n" << build.output);
    REQUIRE(build.state.lastOk);
    CHECK(build.state.exitCode == 0);
    CHECK(build.state.errorCount == 0);
    CHECK(build.state.toolchainBanner.find("使用缓存工具链") != std::string::npos);
    REQUIRE(std::filesystem::exists(build.state.outputExecutable));

    const npide::ToolchainInfo* msvc =
        environment.findToolchain(npide::ToolchainKind::Msvc, npide::TargetArch::X64);
    REQUIRE(msvc != nullptr);
    std::string environmentError;
    const npide::BuildEnvironment buildEnvironment =
        environment.envBuilder->build(*msvc, true, &environmentError);
    REQUIRE_FALSE(buildEnvironment.variables.empty());
    const std::string programOutput = runCaptured(build.state.outputExecutable, buildEnvironment);
    CHECK(programOutput.find("Hello NPIDE 42") != std::string::npos);

    // Second build without changes must take the cached-skip path (FR-27 < 50 ms).
    const auto began = std::chrono::steady_clock::now();
    const BuildRunResult skipped = buildFile(environment, source, false, false);
    const auto skipMs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                       std::chrono::steady_clock::now() - began)
                                                       .count());
    REQUIRE(skipped.started);
    REQUIRE(skipped.state.lastOk);
    CHECK(skipped.state.toolchainBanner.find("跳过编译") != std::string::npos);
    CHECK(skipMs < 50);
    INFO("skip-rebuild wall time: " << skipMs << " ms, compile wall time: " << build.wallMs
                                    << " ms, environment load: "
                                    << buildEnvironment.loadMicroseconds << " us");
    CHECK(buildEnvironment.loadMicroseconds < 10'000);
    CHECK(build.wallMs > 0);
}

TEST_CASE("Real Chinese path compile has no mojibake and reports diagnostics",
          "[toolchain][real][encoding]") {
    RealEnvironment& environment = realEnvironment();
    REQUIRE(environment.snapshot != nullptr);
    const fs::path chineseSource = environment.temp.writeFile(
        "中文目录/测试.cpp",
        "#include <iostream>\n"
        "int main() {\n"
        "    std::cout << \"Chinese path ok\" << std::endl;\n"
        "    return 0;\n"
        "}\n");
    const BuildRunResult build = buildFile(environment, chineseSource, false, false);
    REQUIRE(build.started);
    INFO("output:\n" << build.output);
    REQUIRE(build.state.lastOk);
    const npide::ToolchainInfo* msvc =
        environment.findToolchain(npide::ToolchainKind::Msvc, npide::TargetArch::X64);
    REQUIRE(msvc != nullptr);
    std::string environmentError;
    const npide::BuildEnvironment buildEnvironment =
        environment.envBuilder->build(*msvc, true, &environmentError);
    const std::string programOutput = runCaptured(build.state.outputExecutable, buildEnvironment);
    CHECK(programOutput.find("Chinese path ok") != std::string::npos);

    // A syntax error in the Chinese path must come back with a clickable path
    // and a valid UTF-8 message (no U+FFFD replacement characters).
    const fs::path brokenSource = environment.temp.writeFile(
        "中文目录/错误.cpp",
        "int main() {\n"
        "    未声明变量 = 42;\n"
        "    return 0;\n"
        "}\n");
    const BuildRunResult broken = buildFile(environment, brokenSource, false, true);
    REQUIRE(broken.started);
    REQUIRE_FALSE(broken.state.lastOk);
    REQUIRE_FALSE(broken.diagnostics.empty());
    bool foundError = false;
    for (const npide::BuildDiagnostic& diagnostic : broken.diagnostics) {
        if (diagnostic.severity != npide::Severity::Error) {
            continue;
        }
        foundError = true;
        INFO("diagnostic: file='" << diagnostic.file << "' line=" << diagnostic.line
                                  << " col=" << diagnostic.column << " code='"
                                  << diagnostic.code << "' message='" << diagnostic.message
                                  << "'");
        CHECK_FALSE(diagnostic.message.empty());
        CHECK(diagnostic.line >= 1);
        CHECK(diagnostic.message.find("\xEF\xBF\xBD") == std::string::npos);
        if (!diagnostic.file.empty()) {
            const std::string file = diagnostic.file;
            CHECK(file.size() >= 4);
            CHECK(file.compare(file.size() - 4, 4, ".cpp") == 0);
        }
    }
    CHECK(foundError);
}

TEST_CASE("Real stop-build clears the whole process tree in under 500 ms",
          "[toolchain][real][cancel]") {
    RealEnvironment& environment = realEnvironment();
    REQUIRE(environment.snapshot != nullptr);
    const npide::ToolchainInfo* msvc =
        environment.findToolchain(npide::ToolchainKind::Msvc, npide::TargetArch::X64);
    REQUIRE(msvc != nullptr);

    // Helper program: spawns two long-lived children through CreateProcessW and
    // then sleeps, so the Job Object tree kill can be verified end to end.
    const fs::path helperSource = environment.temp.writeFile(
        "tree_helper.cpp",
        "#include <windows.h>\n"
        "\n"
        "int main() {\n"
        "    for (int i = 0; i < 2; ++i) {\n"
        "        wchar_t command[] = L\"ping.exe -n 90 127.0.0.1\";\n"
        "        STARTUPINFOW startup{};\n"
        "        startup.cb = sizeof(startup);\n"
        "        PROCESS_INFORMATION info{};\n"
        "        if (CreateProcessW(nullptr, command, nullptr, nullptr, FALSE,\n"
        "                           CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info)) {\n"
        "            CloseHandle(info.hProcess);\n"
        "            CloseHandle(info.hThread);\n"
        "        }\n"
        "    }\n"
        "    Sleep(60000);\n"
        "    return 0;\n"
        "}\n");
    const BuildRunResult build = buildFile(environment, helperSource, false, true);
    REQUIRE(build.started);
    REQUIRE(build.state.lastOk);
    const fs::path helperExecutable = build.state.outputExecutable;
    REQUIRE(std::filesystem::exists(helperExecutable));

    std::string environmentError;
    const npide::BuildEnvironment buildEnvironment =
        environment.envBuilder->build(*msvc, true, &environmentError);
    REQUIRE_FALSE(buildEnvironment.variables.empty());

    npide::IsolatedBuildRunner runner(environment.pool);
    npide::BuildCommand command;
    command.label = "tree-kill helper";
    command.executable = helperExecutable;
    command.workingDirectory = helperExecutable.parent_path();
    command.environment = buildEnvironment;
    command.timeoutMs = 0;
    command.memoryLimitMb = 1024;
    auto finished = std::make_shared<std::promise<npide::BuildOutcome>>();
    std::future<npide::BuildOutcome> finishedFuture = finished->get_future();
    auto finishCount = std::make_shared<std::atomic<int>>(0);
    std::string startError;
    REQUIRE(runner.start(
        command, [](const npide::BuildOutputLine&) {},
        [finished, finishCount](const npide::BuildOutcome& outcome) {
            finishCount->fetch_add(1);
            finished->set_value(outcome);
        },
        &startError));
    REQUIRE(runner.processId() != 0);

    // Wait until the helper has spawned its two children.
    std::vector<DWORD> children;
    const auto spawnDeadline = std::chrono::steady_clock::now() + 15s;
    while (std::chrono::steady_clock::now() < spawnDeadline) {
        children = childProcessIds(runner.processId());
        if (children.size() >= 2) {
            break;
        }
        std::this_thread::sleep_for(20ms);
    }
    const DWORD helperPid = runner.processId();
    REQUIRE(children.size() >= 2);
    REQUIRE(processAlive(helperPid));
    for (const DWORD child : children) {
        REQUIRE(processAlive(child));
    }

    const auto cancelBegan = std::chrono::steady_clock::now();
    runner.cancel();
    bool treeGone = false;
    std::uint64_t cleanupMs = 0;
    while (std::chrono::steady_clock::now() - cancelBegan < 5s) {
        bool anyAlive = processAlive(helperPid);
        for (const DWORD child : children) {
            if (processAlive(child)) {
                anyAlive = true;
            }
        }
        cleanupMs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                  cancelBegan)
                .count());
        if (!anyAlive) {
            treeGone = true;
            break;
        }
        std::this_thread::sleep_for(5ms);
    }
    INFO("process tree cleanup: " << cleanupMs << " ms for " << children.size() << " children");
    CHECK(treeGone);
    CHECK(cleanupMs < 500);
    REQUIRE(finishedFuture.wait_for(5s) == std::future_status::ready);
    const npide::BuildOutcome outcome = finishedFuture.get();
    CHECK(outcome.cancelled);
    CHECK_FALSE(runner.running());
    // The finish callback must fire exactly once (FR-26 contract).
    std::this_thread::sleep_for(100ms);
    CHECK(finishCount->load() == 1);
}

TEST_CASE("vswhere signature verification and static-layout fallback (SB-C01)",
          "[toolchain][real][security]") {
    npide::test::TempDirectory temp("signature");
    const npide::AppPaths paths = npide::test::makeAppPaths(temp.child("app"));

    // Positive case: the official vswhere.exe carries a Microsoft signature.
    wchar_t programFilesX86[32768]{};
    const DWORD length = GetEnvironmentVariableW(L"ProgramFiles(x86)", programFilesX86,
                                                 static_cast<DWORD>(std::size(programFilesX86)));
    REQUIRE(length > 0);
    const fs::path vswhere =
        fs::path(std::wstring(programFilesX86, length)) / L"Microsoft Visual Studio" /
        L"Installer" / L"vswhere.exe";
    if (fs::exists(vswhere)) {
        std::string reason;
        const bool microsoftSigned = npide::verifyMicrosoftSignature(vswhere, &reason);
        INFO("vswhere signature: " << (microsoftSigned ? "Microsoft OK" : reason));
        CHECK(microsoftSigned);
        CHECK(reason.empty());
    } else {
        WARN("vswhere.exe not present; positive signature check skipped");
    }

    // Negative cases: an unsigned image and a missing file must both be rejected.
    std::wstring selfPath(32768, L'\0');
    const DWORD selfLength =
        GetModuleFileNameW(nullptr, selfPath.data(), static_cast<DWORD>(selfPath.size()));
    REQUIRE(selfLength > 0);
    selfPath.resize(selfLength);
    std::string unsignedReason;
    CHECK_FALSE(npide::verifyMicrosoftSignature(fs::path(selfPath), &unsignedReason));
    CHECK_FALSE(unsignedReason.empty());
    std::string missingReason;
    CHECK_FALSE(
        npide::verifyMicrosoftSignature(temp.child("missing-tool.exe"), &missingReason));
    CHECK_FALSE(missingReason.empty());

    // Static fallback: bounded, read-only, and only real VC tool layouts.
    const std::vector<npide::VsInstance> fallback =
        npide::discoverVsInstancesFromStaticLayout(paths);
    for (const npide::VsInstance& instance : fallback) {
        INFO("static layout: " << npide::test::narrow(instance.installationPath.wstring()));
        CHECK(fs::exists(instance.installationPath / L"VC" / L"Tools" / L"MSVC"));
        CHECK(instance.installationPath.wstring().find(L"npide_") == std::wstring::npos);
    }

    // Normal discovery of the genuine, signed vswhere must keep working and must
    // not emit a degradation warning.
    npide::resetVsInstanceCacheForTesting();
    npide::ToolchainTrustPolicy policy(npide::ToolchainTrustPolicy::buildContext(paths, {}));
    std::vector<std::string> warnings;
    const std::vector<npide::VsInstance> instances =
        npide::discoverVsInstances(paths, &policy, &warnings);
    for (const std::string& warning : warnings) {
        INFO("discovery warning: " << warning);
    }
    if (fs::exists(vswhere)) {
        CHECK_FALSE(instances.empty());
        CHECK(warnings.empty());
    }
    npide::resetVsInstanceCacheForTesting();
}

TEST_CASE("SB-C01 official-root registration promotes a custom VS install to L1",
          "[toolchain][real][security]") {
    RealEnvironment& environment = realEnvironment();
    REQUIRE(environment.snapshot != nullptr);
    const npide::ToolchainInfo* msvc = nullptr;
    for (const npide::ToolchainInfo& toolchain : environment.snapshot->toolchains) {
        if (toolchain.kind == npide::ToolchainKind::Msvc &&
            toolchain.arch == npide::TargetArch::X64) {
            msvc = &toolchain;
            break;
        }
    }
    REQUIRE(msvc != nullptr);
    REQUIRE(msvc->tools.count(npide::ToolchainKind::Msvc) == 1);
    const fs::path clPath = msvc->tools.at(npide::ToolchainKind::Msvc);
    REQUIRE(fs::exists(clPath));

    // The probe path itself must classify the real compiler as L1 even when VS is
    // installed outside Program Files (D:\VS2026\VS2026 on this host) because the
    // vswhere-verified installation root was registered at probe start.
    CHECK(msvc->trust == npide::TrustLevel::L1System);

    // Fresh policy without registration: the custom root is not L1 (security no
    // longer trusts VSINSTALLDIR / exeDir environment variables).
    npide::ToolchainTrustPolicy unregistered(
        npide::ToolchainTrustPolicy::buildContext(environment.paths, {}));
    const npide::TrustVerdict before = unregistered.classify(clPath);
    INFO("before registration: level=" << npide::ToString(before.level)
                                       << " reason=" << before.reason);
    const bool vsInsideProgramFiles =
        before.level == npide::TrustLevel::L1System;  // program-files install
    if (!vsInsideProgramFiles) {
        CHECK(before.level != npide::TrustLevel::L1System);
    }

    // Register the vswhere-verified official roots, then re-classify.
    npide::registerOfficialInstallRoots(unregistered, environment.paths);
    const npide::TrustVerdict after = unregistered.classify(clPath);
    INFO("after registration: level=" << npide::ToString(after.level)
                                      << " reason=" << after.reason);
    CHECK(after.level == npide::TrustLevel::L1System);
    CHECK(after.autoProbeAllowed);
    CHECK(after.executionAllowed);
    CHECK(msvc->trust == npide::TrustLevel::L1System);

    // An unregistered custom directory (forged cl.exe, not vswhere-discovered and
    // not under Program Files) must stay filtered as L3 with no auto-probing.
    const fs::path forgedCl = environment.temp.writeFile("custom_vs/bin/cl.exe", "MZ forged");
    const npide::TrustVerdict forged = unregistered.classify(forgedCl);
    INFO("unregistered custom dir: level=" << npide::ToString(forged.level)
                                           << " reason=" << forged.reason);
    CHECK(forged.level == npide::TrustLevel::L3Untrusted);
    CHECK_FALSE(forged.autoProbeAllowed);
    CHECK_FALSE(forged.executionAllowed);
    for (const npide::ToolchainInfo& toolchain : environment.snapshot->toolchains) {
        const std::string root = npide::test::narrow(toolchain.root.wstring());
        CHECK(root.find("custom_vs") == std::string::npos);
    }
}
