// SPDX-License-Identifier: MIT
// Real BuildManager integration tests (AC-06 / AC-07 / AC-11):
//   * real prober snapshot -> BuildManager -> real MSVC compile of samples/hello.cpp
//   * rebuild-skip cache path (< 50 ms, FR-27)
//   * Chinese directory / file path compile + Chinese diagnostic decoding
//   * syntax-error diagnostics carry complete click-to-jump information
//   * cancel() clears the whole cl.exe process tree in < 500 ms
// Everything runs against the real host toolchain; nothing is mocked.
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "core/Encoding.hpp"
#include "core/ThreadPool.hpp"
#include "security/ToolchainTrustPolicy.hpp"
#include "toolchain/BuildEnvBuilder.hpp"
#include "toolchain/BuildManager.hpp"
#include "toolchain/MsvcProber.hpp"
#include "toolchain/ToolchainCache.hpp"
#include "toolchain/ToolchainProber.hpp"
#include "toolchain/ToolchainTypes.hpp"

#include "toolchain_test_support.hpp"

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

std::string readTextFile(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

fs::path executableDirectory() {
    std::wstring buffer(32768, L'\0');
    const DWORD length =
        GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    buffer.resize(length);
    return fs::path(buffer).parent_path();
}

// Walks up from the test executable directory until a repo-relative file is
// found (works both for ctest and for direct exe invocation).
fs::path findRepoFile(std::string_view relative) {
    fs::path current = executableDirectory();
    for (int level = 0; level < 10 && !current.empty(); ++level) {
        const fs::path candidate = current / npide::test::widen(relative);
        if (fs::exists(candidate)) {
            return candidate;
        }
        const fs::path parent = current.parent_path();
        if (parent == current) {
            break;
        }
        current = parent;
    }
    return {};
}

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
    HANDLE process =
        OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (process == nullptr) {
        return false;
    }
    const DWORD wait = WaitForSingleObject(process, 0);
    CloseHandle(process);
    return wait == WAIT_TIMEOUT;
}

struct IntegrationFixture {
    npide::test::TempDirectory temp{"bm"};
    npide::AppPaths paths;
    npide::ThreadPool pool{4};
    std::shared_ptr<npide::ToolchainTrustPolicy> policy;
    std::shared_ptr<npide::ToolchainCache> cache;
    std::shared_ptr<npide::BuildEnvBuilder> envBuilder;
    std::shared_ptr<const npide::ToolchainSnapshot> snapshot;

    IntegrationFixture() {
        paths = npide::test::makeAppPaths(temp.child("app"));
        policy = std::make_shared<npide::ToolchainTrustPolicy>(
            npide::ToolchainTrustPolicy::buildContext(paths, {}));
        cache = std::make_shared<npide::ToolchainCache>(paths);
        envBuilder = std::make_shared<npide::BuildEnvBuilder>(paths, *cache);
        npide::resetVsInstanceCacheForTesting();
        npide::ToolchainProber prober(paths, policy, pool);
        std::promise<npide::ProbeReport> promise;
        std::future<npide::ProbeReport> future = promise.get_future();
        prober.probeAsync(
            [&promise](const npide::ProbeReport& report) { promise.set_value(report); });
        if (future.wait_for(30s) != std::future_status::ready) {
            throw std::runtime_error("toolchain probe timed out");
        }
        const npide::ProbeReport report = future.get();
        snapshot = prober.snapshot();
        if (!snapshot) {
            throw std::runtime_error("toolchain probe produced no snapshot");
        }
        (void)report;
    }
};

IntegrationFixture& fixture() {
    static IntegrationFixture instance;
    return instance;
}

std::unique_ptr<npide::BuildManager> makeBuildManager(IntegrationFixture& environment) {
    auto manager = std::make_unique<npide::BuildManager>(environment.paths, environment.cache,
                                                         environment.envBuilder, environment.pool);
    manager->setSnapshot(environment.snapshot);
    manager->setWorkspaceTrusted(true);
    return manager;
}

struct BuildRun {
    bool started = false;
    npide::BuildState state;
    std::string output;
    std::vector<npide::BuildDiagnostic> diagnostics;
    std::uint64_t wallMs = 0;
    std::string error;
};

BuildRun runBuild(npide::BuildManager& manager, const npide::BuildTarget& target,
                  std::uint32_t timeoutSeconds = 180) {
    BuildRun run;
    auto output = std::make_shared<std::string>();
    auto outputMutex = std::make_shared<std::mutex>();
    auto diagnostics = std::make_shared<std::vector<npide::BuildDiagnostic>>();
    auto diagnosticsMutex = std::make_shared<std::mutex>();
    auto promise = std::make_shared<std::promise<npide::BuildState>>();
    std::future<npide::BuildState> future = promise->get_future();
    const auto began = std::chrono::steady_clock::now();
    run.started = manager.startBuild(
        target,
        [output, outputMutex](std::string_view line, bool /*isStderr*/) {
            std::lock_guard<std::mutex> lock(*outputMutex);
            output->append(line);
            output->push_back('\n');
        },
        [diagnostics, diagnosticsMutex](const npide::BuildDiagnostic& diagnostic) {
            std::lock_guard<std::mutex> lock(*diagnosticsMutex);
            diagnostics->push_back(diagnostic);
        },
        [promise](const npide::BuildState& state) { promise->set_value(state); }, &run.error);
    if (!run.started) {
        return run;
    }
    if (future.wait_for(std::chrono::seconds(timeoutSeconds)) != std::future_status::ready) {
        manager.cancel();
        FAIL("build did not finish within the timeout");
    }
    run.state = future.get();
    run.wallMs =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - began)
                                       .count());
    {
        std::lock_guard<std::mutex> lock(*outputMutex);
        run.output = *output;
    }
    {
        std::lock_guard<std::mutex> lock(*diagnosticsMutex);
        run.diagnostics = *diagnostics;
    }
    return run;
}

const npide::BuildDiagnostic* firstError(const std::vector<npide::BuildDiagnostic>& diagnostics) {
    for (const npide::BuildDiagnostic& diagnostic : diagnostics) {
        if (diagnostic.severity == npide::Severity::Error) {
            return &diagnostic;
        }
    }
    return nullptr;
}

std::string generateSlowSource() {
    std::string source;
    source += "#include <algorithm>\n";
    source += "#include <iostream>\n";
    source += "#include <map>\n";
    source += "#include <string>\n";
    source += "#include <vector>\n\n";
    for (int index = 0; index < 600; ++index) {
        source += "int heavy_" + std::to_string(index) + "(int value) {\n";
        source += "    std::vector<std::string> parts;\n";
        source += "    std::map<int, std::string> table;\n";
        source += "    for (int k = 0; k < value; ++k) {\n";
        source += "        parts.push_back(std::to_string(k) + \"_suffix\");\n";
        source += "        table[k] = parts.back();\n";
        source += "    }\n";
        source += "    std::sort(parts.begin(), parts.end());\n";
        source += "    std::reverse(parts.begin(), parts.end());\n";
        source += "    return static_cast<int>(table.size() + parts.size());\n";
        source += "}\n\n";
    }
    source += "int main() { return heavy_0(3); }\n";
    return source;
}

}  // namespace

TEST_CASE("BuildManager compiles samples/hello.cpp and hits the rebuild cache",
          "[toolchain][buildmanager][real]") {
    IntegrationFixture& environment = fixture();
    REQUIRE(environment.snapshot != nullptr);
    const fs::path source = findRepoFile("samples/hello.cpp");
    REQUIRE_FALSE(source.empty());
    INFO("source: " << npide::test::narrow(source.wstring()));

    auto manager = makeBuildManager(environment);
    npide::BuildTarget target;
    target.sourceFile = source;
    target.debugBuild = true;
    target.runAfterBuild = false;

    // SB-I01: builds are rejected while the workspace is not trusted.
    auto untrusted = std::make_unique<npide::BuildManager>(
        environment.paths, environment.cache, environment.envBuilder, environment.pool);
    untrusted->setSnapshot(environment.snapshot);
    std::string error;
    CHECK_FALSE(untrusted->startBuild(target, {}, {}, {}, &error));
    CHECK(error.find("未信任") != std::string::npos);

    const BuildRun first = runBuild(*manager, target);
    REQUIRE(first.started);
    INFO("output:\n" << first.output);
    REQUIRE(first.state.lastOk);
    CHECK(first.state.exitCode == 0);
    CHECK(first.state.errorCount == 0);
    CHECK(first.state.warningCount == 0);
    CHECK(first.diagnostics.empty());
    CHECK(first.state.toolchainBanner.find("使用缓存工具链") != std::string::npos);
    REQUIRE_FALSE(first.state.outputExecutable.empty());
    CHECK(fs::exists(first.state.outputExecutable));
    CHECK(first.state.durationMs > 0);
    CHECK(manager->busy() == false);

    // FR-27: no source/flag change -> needsRebuild() false and a fast skip.
    CHECK_FALSE(manager->needsRebuild(target));
    auto secondStart = std::chrono::steady_clock::now();
    const BuildRun second = runBuild(*manager, target);
    const auto secondWall = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                              secondStart)
            .count());
    REQUIRE(second.started);
    CHECK(second.state.lastOk);
    CHECK(second.state.toolchainBanner.find("跳过编译") != std::string::npos);
    CHECK(second.diagnostics.empty());
    CHECK(secondWall < 50);
    INFO("first compile wall: " << first.wallMs << " ms, skip-rebuild wall: " << secondWall
                                << " ms, banner: " << second.state.toolchainBanner);
    CHECK(first.wallMs > 0);
    CHECK(second.state.errorCount == 0);
}

TEST_CASE("BuildManager compiles Chinese paths and decodes Chinese diagnostics",
          "[toolchain][buildmanager][real][encoding]") {
    IntegrationFixture& environment = fixture();
    REQUIRE(environment.snapshot != nullptr);
    const fs::path sample = findRepoFile("samples/hello.cpp");
    REQUIRE_FALSE(sample.empty());
    const std::string sampleBytes = readTextFile(sample);
    REQUIRE_FALSE(sampleBytes.empty());

    const fs::path chineseSource =
        environment.temp.writeFile("中文目录/测试.cpp", sampleBytes);
    auto manager = makeBuildManager(environment);
    npide::BuildTarget target;
    target.sourceFile = chineseSource;
    target.debugBuild = true;
    const BuildRun built = runBuild(*manager, target);
    REQUIRE(built.started);
    INFO("output:\n" << built.output);
    REQUIRE(built.state.lastOk);
    CHECK(built.state.errorCount == 0);
    CHECK(built.diagnostics.empty());
    REQUIRE_FALSE(built.state.outputExecutable.empty());
    CHECK(fs::exists(built.state.outputExecutable));
    CHECK(built.state.outputExecutable.wstring().find(L"测试") != std::wstring::npos);

    // A syntax error in the Chinese file must produce complete jump information
    // with a valid UTF-8 (non-mojibake) Chinese message.
    const fs::path brokenSource = environment.temp.writeFile(
        "中文目录/错误.cpp",
        "int main() {\n"
        "    int value = 1\n"
        "    return value;\n"
        "}\n");
    npide::BuildTarget brokenTarget;
    brokenTarget.sourceFile = brokenSource;
    brokenTarget.debugBuild = true;
    brokenTarget.forceRebuild = true;
    const BuildRun broken = runBuild(*manager, brokenTarget);
    REQUIRE(broken.started);
    REQUIRE_FALSE(broken.state.lastOk);
    CHECK(broken.state.errorCount >= 1);
    REQUIRE_FALSE(broken.diagnostics.empty());
    const npide::BuildDiagnostic* error = firstError(broken.diagnostics);
    REQUIRE(error != nullptr);
    INFO("diagnostic: file='" << error->file << "' line=" << error->line
                              << " col=" << error->column << " code='" << error->code
                              << "' message='" << error->message << "'");
    CHECK_FALSE(error->file.empty());
    const std::string chineseSuffix = "错误.cpp";
    CHECK(error->file.size() >= chineseSuffix.size());
    if (error->file.size() >= chineseSuffix.size()) {
        CHECK(error->file.compare(error->file.size() - chineseSuffix.size(),
                                  chineseSuffix.size(), chineseSuffix) == 0);
    }
    CHECK(error->line >= 2);
    CHECK(error->line <= 3);
    CHECK(error->column >= 0);
    CHECK(error->severity == npide::Severity::Error);
    CHECK_FALSE(error->code.empty());
    CHECK(error->code[0] == 'C');
    CHECK_FALSE(error->message.empty());
    CHECK_FALSE(error->raw.empty());
    CHECK(npide::Utf8IsValid(error->message));
    CHECK(error->message.find("\xEF\xBF\xBD") == std::string::npos);
    CHECK(manager->state().errorCount >= 1);
    CHECK_FALSE(manager->state().lastOk);
}

TEST_CASE("BuildManager reports a missing semicolon with clickable position",
          "[toolchain][buildmanager][real][diagnostics]") {
    IntegrationFixture& environment = fixture();
    REQUIRE(environment.snapshot != nullptr);
    const fs::path source = environment.temp.writeFile(
        "syntax_error.cpp",
        "#include <vector>\n"
        "int add(int a, int b) {\n"
        "    int sum = a + b\n"
        "    return sum;\n"
        "}\n"
        "int main() { return add(1, 2); }\n");
    auto manager = makeBuildManager(environment);
    npide::BuildTarget target;
    target.sourceFile = source;
    target.debugBuild = true;
    const BuildRun run = runBuild(*manager, target);
    REQUIRE(run.started);
    INFO("output:\n" << run.output);
    REQUIRE_FALSE(run.state.lastOk);
    const npide::BuildDiagnostic* error = firstError(run.diagnostics);
    REQUIRE(error != nullptr);
    INFO("diagnostic: file='" << error->file << "' line=" << error->line
                              << " col=" << error->column << " code='" << error->code
                              << "' message='" << error->message << "'");
    // Click-to-jump contract: file + 1-based line are always present, the
    // column may be 0 when the compiler does not report one.
    CHECK_FALSE(error->file.empty());
    CHECK(error->file.find("syntax_error.cpp") != std::string::npos);
    CHECK(error->line >= 3);
    CHECK(error->line <= 4);
    CHECK(error->column >= 0);
    CHECK(error->severity == npide::Severity::Error);
    CHECK_FALSE(error->code.empty());
    CHECK_FALSE(error->message.empty());
    CHECK(npide::Utf8IsValid(error->message));
    CHECK(run.state.errorCount >= 1);
    CHECK(run.state.exitCode != 0);
}

TEST_CASE("BuildManager executes a manually approved L3 toolchain (FR-28)",
          "[toolchain][buildmanager][trust]") {
    IntegrationFixture& environment = fixture();
    REQUIRE(environment.snapshot != nullptr);
    const npide::ToolchainInfo* msvc = nullptr;
    for (const npide::ToolchainInfo& candidate : environment.snapshot->toolchains) {
        if (candidate.kind == npide::ToolchainKind::Msvc &&
            candidate.arch == npide::TargetArch::X64) {
            msvc = &candidate;
            break;
        }
    }
    REQUIRE(msvc != nullptr);
    // Simulate the toolchain panel entry the user browsed to by hand: the same
    // real compiler living in an L3 (non-L1/L2) location.
    npide::ToolchainInfo manual = *msvc;
    manual.id = "manual-msvc-l3-test";
    manual.trust = npide::TrustLevel::L3Untrusted;
    manual.trustReason = "user browsed a high-risk path (test)";
    manual.manuallyApproved = false;

    const fs::path source = findRepoFile("samples/hello.cpp");
    REQUIRE_FALSE(source.empty());
    npide::ToolchainSnapshot manualSnapshot;
    manualSnapshot.createdAt = "test";
    manualSnapshot.hostArch = "x64";
    manualSnapshot.toolchains.push_back(manual);
    auto snapshotPtr = std::make_shared<const npide::ToolchainSnapshot>(manualSnapshot);

    npide::BuildManager manager(environment.paths, environment.cache, environment.envBuilder,
                                environment.pool);
    manager.setSnapshot(snapshotPtr);
    manager.setWorkspaceTrusted(true);
    npide::BuildTarget target;
    target.sourceFile = source;
    target.debugBuild = true;
    target.toolchainId = manual.id;
    target.forceRebuild = true;

    // Without manual approval the L3 entry must stay rejected (SB-C01/RED-04).
    std::string error;
    CHECK_FALSE(manager.startBuild(target, {}, {}, {}, &error));
    CHECK(error.find("L3") != std::string::npos);

    // FR-28: explicit registration from the toolchain panel marks it approved.
    std::string addError;
    REQUIRE(manager.addManualToolchain(manual, &addError));
    CHECK(addError.empty());
    const npide::ToolchainInfo* approved = manager.snapshot()->findById(manual.id);
    REQUIRE(approved != nullptr);
    CHECK(approved->manuallyApproved);
    REQUIRE(manager.manualToolchains().size() == 1);
    CHECK(manager.manualToolchains().front().id == manual.id);

    const BuildRun built = runBuild(manager, target);
    REQUIRE(built.started);
    INFO("output:\n" << built.output);
    REQUIRE(built.state.lastOk);
    CHECK(built.diagnostics.empty());
    CHECK(fs::exists(built.state.outputExecutable));
}

TEST_CASE("BuildManager cancel clears the cl.exe process tree in under 500 ms",
          "[toolchain][buildmanager][real][cancel]") {
    IntegrationFixture& environment = fixture();
    REQUIRE(environment.snapshot != nullptr);
    const fs::path slowSource =
        environment.temp.writeFile("slow_templates.cpp", generateSlowSource());

    auto manager = makeBuildManager(environment);
    npide::BuildTarget target;
    target.sourceFile = slowSource;
    target.debugBuild = false;  // /O2 keeps the compiler busy long enough
    target.forceRebuild = true;

    auto promise = std::make_shared<std::promise<npide::BuildState>>();
    std::future<npide::BuildState> future = promise->get_future();
    std::string startError;
    REQUIRE(manager->startBuild(
        target, [](std::string_view, bool) {},
        [](const npide::BuildDiagnostic&) {},
        [promise](const npide::BuildState& state) { promise->set_value(state); }, &startError));
    CHECK(manager->busy());

    // Find the cl.exe child spawned by the runner (the parent is this process).
    const DWORD self = GetCurrentProcessId();
    DWORD clProcess = 0;
    const auto spawnDeadline = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < spawnDeadline && clProcess == 0) {
        for (const DWORD child : childProcessIds(self)) {
            HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child);
            if (process == nullptr) {
                continue;
            }
            wchar_t imagePath[32768]{};
            DWORD size = static_cast<DWORD>(std::size(imagePath));
            if (QueryFullProcessImageNameW(process, 0, imagePath, &size) != 0) {
                const std::wstring image(imagePath, size);
                if (image.size() >= 6 && image.compare(image.size() - 6, 6, L"cl.exe") == 0) {
                    clProcess = child;
                }
            }
            CloseHandle(process);
            if (clProcess != 0) {
                break;
            }
        }
        if (clProcess == 0) {
            std::this_thread::sleep_for(10ms);
        }
    }
    INFO("cl.exe child pid: " << clProcess);
    REQUIRE(clProcess != 0);
    REQUIRE(processAlive(clProcess));
    std::this_thread::sleep_for(120ms);

    const auto cancelBegan = std::chrono::steady_clock::now();
    manager->cancel();
    bool processGone = false;
    std::uint64_t cleanupMs = 0;
    while (std::chrono::steady_clock::now() - cancelBegan < 5s) {
        cleanupMs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                  cancelBegan)
                .count());
        if (!processAlive(clProcess)) {
            processGone = true;
            break;
        }
        std::this_thread::sleep_for(5ms);
    }
    INFO("cl.exe tree cleanup: " << cleanupMs << " ms");
    CHECK(processGone);
    CHECK(cleanupMs < 500);

    REQUIRE(future.wait_for(5s) == std::future_status::ready);
    const npide::BuildState state = future.get();
    CHECK(state.cancelled);
    CHECK_FALSE(state.building);
    CHECK_FALSE(state.lastOk);
    CHECK_FALSE(manager->busy());
    // A cancelled build must not be recorded as a valid rebuild cache entry.
    CHECK((manager->needsRebuild(target) || state.lastOk));
}
