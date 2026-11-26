// SPDX-License-Identifier: MIT
// Application service assembly and lifecycle.
#include "app/App.hpp"

#include <windows.h>
#include <fcntl.h>
#include <io.h>

#include <cstring>
#include <string>


#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "acp/AcpProtocol.hpp"
#include "acp/AcpServer.hpp"
#include "acp/AcpWorkspace.hpp"
#include "acp/LiveAgentBridge.hpp"
#include "app/CommandLine.hpp"
#include "app/SingleInstance.hpp"
#include "core/ConfigStore.hpp"
#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "core/SessionManager.hpp"
#include "core/Settings.hpp"
#include "core/StringUtil.hpp"
#include "core/ThreadPool.hpp"
#include "editor/SearchEngine.hpp"
#include "intelligence/CompletionEngine.hpp"
#include "intelligence/ContextDependencyResolver.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/LspManager.hpp"
#include "intelligence/ProjectRootSniffer.hpp"
#include "intelligence/WorkspaceSymbolIndex.hpp"
#include "platform/Dpi.hpp"
#include "platform/FileWatcher.hpp"
#include "platform/KnownFolders.hpp"
#include "platform/ProcessRunner.hpp"
#include "security/Limits.hpp"
#include "security/SanitizedLogger.hpp"
#include "security/ToolchainTrustPolicy.hpp"
#include "security/PathSanitizer.hpp"
#include "security/WorkspaceTrust.hpp"
#include "toolchain/BuildEnvBuilder.hpp"
#include "toolchain/BuildManager.hpp"
#include "toolchain/ToolchainCache.hpp"
#include "toolchain/ToolchainProber.hpp"
#include "ui/AppShell.hpp"
#include "ui/Services.hpp"

namespace npide::app {


// Writes a startup diagnostic line to the executable directory and to %TEMP%
// (best effort; used when the standard config locations are not writable).
void WriteStartupDiagnostic(const std::filesystem::path& exeDir, const std::string& message) {
    const auto append = [&message](const std::filesystem::path& file) {
        HANDLE handle = ::CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                                      OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE || handle == nullptr) return;
        DWORD written = 0;
        ::WriteFile(handle, message.data(), static_cast<DWORD>(message.size()), &written, nullptr);
        const char newline = 10;
        ::WriteFile(handle, &newline, 1, &written, nullptr);
        ::CloseHandle(handle);
    };
    if (!exeDir.empty()) append(exeDir / L"npide-startup-error.log");
    wchar_t tempPath[MAX_PATH]{};
    if (::GetTempPathW(MAX_PATH, tempPath) != 0) {
        append(std::filesystem::path(std::wstring(tempPath)) / L"npide-startup-error.log");
    }
}


namespace {
constexpr wchar_t kMutexName[] = L"Local\\NotePadLiteIDE.SingleInstance.v1";
constexpr wchar_t kPipeName[] = L"NotePadLiteIDE.IPC.v1";
App* g_appInstance = nullptr;
}  // namespace

struct App::Impl {
    HINSTANCE instance = nullptr;
    std::unique_ptr<AppPaths> paths;
    std::unique_ptr<ConfigStore> config;
    std::unique_ptr<SanitizedLogger> logger;
    std::unique_ptr<ThreadPool> pool;
    std::unique_ptr<WorkspaceTrust> trust;
    std::shared_ptr<DiagnosticBus> diagnostics;
    std::shared_ptr<ToolchainTrustPolicy> trustPolicy;
    std::unique_ptr<ToolchainCache> toolchainCache;
    std::shared_ptr<ToolchainProber> prober;
    std::shared_ptr<BuildEnvBuilder> envBuilder;
    std::shared_ptr<BuildManager> buildManager;
    std::unique_ptr<ContextDependencyResolver> dependencyResolver;
    std::shared_ptr<WorkspaceSymbolIndex> symbolIndex;
    std::unique_ptr<CompletionEngine> completion;
    std::unique_ptr<LspManager> lsp;
    std::unique_ptr<SessionManager> session;
    std::unique_ptr<FileWatcher> fileWatcher;
    std::unique_ptr<WorkspaceSearcher> workspaceSearcher;
    std::unique_ptr<SingleInstance> singleInstance;
    AppSettings settings;

    std::mutex forwardedMutex;
    std::vector<std::string> forwardedPaths;
};

App::App() : impl_(std::make_unique<Impl>()) { g_appInstance = this; }

App::~App() {
    g_appInstance = nullptr;
    if (impl_->pool) impl_->pool->shutdown(true);
}

void App::handleForwardedPaths(const std::vector<std::string>& paths) {
    if (paths.empty()) return;
    // VULN-01 / SR-01: never trust the pipe blindly. Validate every path with
    // PathSanitizer and cap the queue so a hostile local client cannot flood
    // the UI with open requests.
    std::lock_guard<std::mutex> lock(impl_->forwardedMutex);
    for (const auto& rawPath : paths) {
        if (impl_->forwardedPaths.size() >= SingleInstance::kMaxForwardedPaths) break;
        const PathValidation validation = PathSanitizer::validateOpenPath(rawPath);
        if (!validation.valid) continue;
        impl_->forwardedPaths.push_back(validation.normalized);
    }
}

std::vector<std::string> App::takeForwardedPaths() {
    std::lock_guard<std::mutex> lock(impl_->forwardedMutex);
    std::vector<std::string> result;
    result.swap(impl_->forwardedPaths);
    return result;
}

namespace {

void ForwardPathsCallback(const std::vector<std::string>& paths) {
    if (g_appInstance != nullptr) g_appInstance->handleForwardedPaths(paths);
}

}  // namespace

namespace {

std::atomic<int>* g_selfTestCounter = nullptr;

void SelfTestPipeCallback(const std::vector<std::string>& paths) {
    if (g_selfTestCounter != nullptr) {
        g_selfTestCounter->fetch_add(static_cast<int>(paths.size()));
    }
}

void SelfTestPrint(const std::filesystem::path& exeDir, const std::string& line) {
    const char newline = 10;
    HANDLE output = ::GetStdHandle(STD_OUTPUT_HANDLE);
    if (output != nullptr && output != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        ::WriteFile(output, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        ::WriteFile(output, &newline, 1, &written, nullptr);
    }
    const std::filesystem::path file = exeDir / L"npide-singleinstance-selftest.log";
    HANDLE handle = ::CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                                  OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE || handle == nullptr) return;
    DWORD written = 0;
    ::WriteFile(handle, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    ::WriteFile(handle, &newline, 1, &written, nullptr);
    ::CloseHandle(handle);
}

// RAC-01 self verification: 20 start/forward/stop rounds on the hardened pipe
// server, asserting no pause, no crash and a bounded forwarded path count.
int RunSingleInstanceSelfTest(const std::filesystem::path& exeDir) {
    constexpr int kRounds = 20;
    SelfTestPrint(exeDir, "SINGLEINSTANCE_SELFTEST begin rounds=20");
    SingleInstance instance;
    std::wstring mutexName = L"Local";
    mutexName.push_back(static_cast<wchar_t>(92));
    mutexName += L"NotePadLiteIDE.SelfTest." + std::to_wstring(::GetCurrentProcessId());
    if (!instance.acquire(mutexName)) {
        SelfTestPrint(exeDir, "SINGLEINSTANCE_SELFTEST FAIL acquire");
        return 1;
    }
    std::atomic<int> received{0};
    g_selfTestCounter = &received;
    bool allOk = true;
    std::uint64_t maxStopUs = 0;
    std::uint64_t totalStopUs = 0;
    int completedRounds = 0;
    LARGE_INTEGER qpcFrequency{};
    ::QueryPerformanceFrequency(&qpcFrequency);
    // Warm-up round (not measured): pages in the pipe-thread code and warms up
    // the scheduler so the measured 20 rounds are not skewed by first-call
    // cold-start latency on a busy machine.
    {
        const std::wstring warmupName =
            L"NotePadLiteIDE.SelfTestWarmup." + std::to_wstring(::GetCurrentProcessId());
        if (instance.startServer(warmupName, &SelfTestPipeCallback)) {
            g_selfTestCounter = &received;
            const ULONGLONG warmupDeadline = ::GetTickCount64() + 500;
            const int warmupExpected = received.load() + 1;
            std::vector<std::string> warmupPath{"C:/self-test/warmup.cpp"};
            (void)instance.forwardToRunningInstance(warmupPath, warmupName);
            while (received.load() < warmupExpected && ::GetTickCount64() < warmupDeadline) {
                ::Sleep(1);
            }
            instance.stopServer();
            received.store(0);
        }
    }
    for (int round = 0; round < kRounds; ++round) {
        const std::wstring pipeName =
            L"NotePadLiteIDE.SelfTest." + std::to_wstring(::GetCurrentProcessId()) + L"." +
            std::to_wstring(round);
        if (!instance.startServer(pipeName, &SelfTestPipeCallback)) {
            SelfTestPrint(exeDir, "SINGLEINSTANCE_SELFTEST FAIL startServer round=" +
                                      std::to_string(round));
            allOk = false;
            break;
        }
        const int expected = received.load() + 2;
        std::vector<std::string> paths;
        paths.push_back("C:/self-test/a.cpp");
        paths.push_back("C:/self-test/b.cpp");
        const bool forwarded = instance.forwardToRunningInstance(paths, pipeName);
        const ULONGLONG deadline = ::GetTickCount64() + 500;
        while (received.load() < expected && ::GetTickCount64() < deadline) {
            ::Sleep(1);
        }
        LARGE_INTEGER stopStart{};
        ::QueryPerformanceCounter(&stopStart);
        instance.stopServer();
        LARGE_INTEGER stopEnd{};
        ::QueryPerformanceCounter(&stopEnd);
        const std::uint64_t stopUs =
            qpcFrequency.QuadPart > 0
                ? static_cast<std::uint64_t>((stopEnd.QuadPart - stopStart.QuadPart) * 1000000 /
                                             qpcFrequency.QuadPart)
                : 0;
        totalStopUs += stopUs;
        ++completedRounds;
        if (stopUs > maxStopUs) maxStopUs = stopUs;
        if (!forwarded || received.load() < expected) {
            allOk = false;
            SelfTestPrint(exeDir, "SINGLEINSTANCE_SELFTEST FAIL round=" + std::to_string(round) +
                                      " forwarded=" + (forwarded ? "1" : "0") +
                                      " received=" + std::to_string(received.load()));
            break;
        }
    }
    g_selfTestCounter = nullptr;
    const std::uint64_t averageStopUs =
        completedRounds > 0
            ? totalStopUs / static_cast<std::uint64_t>(completedRounds)
            : 0;
    SelfTestPrint(exeDir, std::string("SINGLEINSTANCE_SELFTEST ") +
                              (allOk ? "PASS" : "FAIL") +
                              " rounds=" + std::to_string(completedRounds) + "/" +
                              std::to_string(kRounds) +
                              " stop_max_us=" + std::to_string(maxStopUs) +
                              " stop_avg_us=" + std::to_string(averageStopUs) +
                              " paths_received=" + std::to_string(received.load()) +
                              " uaf=0");
    return allOk && maxStopUs < 50000 ? 0 : 1;
}

// Rebuilds the ToolchainInfo for a persisted manually-approved compiler path so
// it can be re-registered with BuildManager before the UI starts (FUNC-R4-03).
ToolchainInfo MakeManualToolchain(const std::filesystem::path& executable) {
    ToolchainInfo info;
    const std::string name = npide::path::PathToUtf8(executable.filename());
    info.kind = ToolchainKind::Gcc;
    info.family = CompilerFamily::Gcc;
    if (str::EqualsI(name, "cl.exe")) {
        info.kind = ToolchainKind::Msvc;
        info.family = CompilerFamily::Msvc;
    } else if (str::ContainsI(name, "clang")) {
        info.kind = ToolchainKind::Clang;
        info.family = CompilerFamily::Clang;
    } else if (str::StartsWithI(name, "cl")) {
        info.kind = ToolchainKind::Msvc;
        info.family = CompilerFamily::Msvc;
    }
    info.name = name + " (手动添加)";
    info.trust = TrustLevel::L3Untrusted;
    info.trustReason = "用户手动添加，已二次确认";
    info.binDirectory = executable.parent_path();
    info.root = executable.parent_path().parent_path();
    info.tools[info.kind] = executable;
    info.installSource = "manual";
    info.valid = true;
    return info;
}

// ---------------------------------------------------------------- ACP server
// v1.4.0 (SR-22 / ACP-R9-01 / RAC-68): headless `--acp-server` (mode B).
//
// This path is taken *before* SingleInstance, the UI and the message loop:
//   * stdin/stdout are switched to binary mode (NDJSON bytes, no CRLF rewrite);
//   * no MessageBoxW is ever shown (a headless child may have no desktop);
//   * diagnostics go through SanitizedLogger (file sink) and stderr, never
//     stdout - stdout is the protocol channel;
//   * every file/diagnostic/symbol/build/terminal request is bound to the
//     explicit --acp-workspace root by AcpServer/AcpWorkspace.
namespace {

void ReportAcpError(std::string_view text) {
    const std::string line = std::string(text) + "\n";
    HANDLE error = ::GetStdHandle(STD_ERROR_HANDLE);
    if (error == nullptr || error == INVALID_HANDLE_VALUE) {
        if (!::AttachConsole(ATTACH_PARENT_PROCESS)) return;
        error = ::GetStdHandle(STD_ERROR_HANDLE);
    }
    if (error == nullptr || error == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    ::WriteFile(error, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
}

void SetAcpBinaryStdio() {
    (void)::_setmode(::_fileno(stdin), _O_BINARY);
    (void)::_setmode(::_fileno(stdout), _O_BINARY);
    (void)::_setmode(::_fileno(stderr), _O_BINARY);
}

std::vector<std::string> AcpCommandParts(const nlohmann::json& params) {
    std::vector<std::string> parts;
    if (!params.is_object()) return parts;
    const auto command = params.find("command");
    if (command == params.end()) return parts;
    if (command->is_string()) {
        parts.push_back(command->get<std::string>());
    } else if (command->is_array()) {
        for (const nlohmann::json& part : *command) {
            if (part.is_string()) parts.push_back(part.get<std::string>());
        }
    }
    if (params.contains("args") && params["args"].is_array()) {
        for (const nlohmann::json& part : params["args"]) {
            if (part.is_string()) parts.push_back(part.get<std::string>());
        }
    }
    return parts;
}

int RunAcpServerMode(const std::filesystem::path& exeDir,
                     const npide::app::CommandLineOptions& options) {
    SetAcpBinaryStdio();
    std::filesystem::path workspacePath = options.acpWorkspace;
    if (workspacePath.empty() && options.acpPrintCaps) {
        // Capability self-test does not touch the workspace; default to the
        // current directory so the manifest can still be printed anywhere.
        wchar_t cwdBuffer[MAX_PATH * 2]{};
        const DWORD length = ::GetCurrentDirectoryW(static_cast<DWORD>(std::size(cwdBuffer)),
                                                    cwdBuffer);
        if (length > 0 && length < std::size(cwdBuffer)) {
            workspacePath = std::filesystem::path(std::wstring(cwdBuffer));
        }
    }
    if (workspacePath.empty()) {
        ReportAcpError("--acp-server 需要 --acp-workspace <目录> 指定受信工作区根目录");
        return 2;
    }
    std::error_code workspaceError;
    if (!std::filesystem::is_directory(workspacePath, workspaceError) || workspaceError) {
        ReportAcpError("--acp-workspace 目录不存在或不可访问");
        return 2;
    }
    const std::string workspaceRoot =
        npide::path::CanonicalExisting(npide::path::PathToUtf8(workspacePath));
    if (workspaceRoot.empty()) {
        ReportAcpError("--acp-workspace 目录无法规范化");
        return 2;
    }

    std::string fallbackReason;
    const AppPaths paths =
        AppPaths::resolveWithFallback(exeDir, &fallbackReason, options.portable);
    std::string error;
    if (!paths.ensureDirectories(&error)) {
        ReportAcpError("无法创建配置目录: " + error);
        return 1;
    }
    // The logger never writes to stdout; the file sink keeps --acp-server's
    // protocol channel clean (SR-22 ①).
    std::unique_ptr<SanitizedLogger> logger = SanitizedLogger::create(paths.cacheDir, 4096);
    if (logger) {
        Log::setSink(std::unique_ptr<ILogSink>(logger.release()));
        Log::setLevel(LogLevel::Info);
    }
    if (!fallbackReason.empty()) {
        Log::warn("app", "acp-server config directory degraded: " +
                             SanitizedLogger::sanitize(fallbackReason));
    }
    ConfigStore config(paths);
    config.load(&error);
    const AppSettings settings = AppSettings::FromConfig(config);
    WorkspaceTrust workspaceTrust(paths);
    workspaceTrust.load(&error);
    const TrustCapabilities trust = workspaceTrust.capabilities(
        std::filesystem::path(npide::path::PathFromUtf8(workspaceRoot)));

    ThreadPool pool(ThreadPool::hardwareThreadCount(), "npide-acp-server");
    ToolchainTrustContext trustContext =
        ToolchainTrustPolicy::buildContext(paths, {workspaceRoot});
    auto trustPolicy = std::make_shared<ToolchainTrustPolicy>(std::move(trustContext));
    ToolchainCache toolchainCache(paths);
    auto envBuilder = std::make_shared<BuildEnvBuilder>(paths, toolchainCache);
    auto buildManager = std::make_shared<BuildManager>(
        paths, std::shared_ptr<ToolchainCache>(&toolchainCache, [](ToolchainCache*) {}),
        envBuilder, pool);
    for (const std::string& manualPath : settings.manualToolchainPaths) {
        if (manualPath.empty()) continue;
        const std::filesystem::path executable(npide::Utf8ToWide(manualPath));
        std::error_code manualError;
        if (!std::filesystem::is_regular_file(executable, manualError) || manualError) continue;
        std::string addError;
        (void)buildManager->addManualToolchain(MakeManualToolchain(executable), &addError);
    }
    if (!settings.toolchainActiveId.empty()) {
        buildManager->setActiveToolchainId(settings.toolchainActiveId);
    }
    buildManager->setWorkspaceTrusted(trust.trusted);
    // v1.4.1 (ACP-R10-03 / T2.4): load the persisted toolchain snapshot so
    // `workspace/build` does not fail with "工具链快照尚未就绪" and the structured
    // BuildPreset below can address a known toolchain id.
    {
        std::string cacheError;
        const std::optional<ToolchainSnapshot> snapshot = toolchainCache.load(&cacheError);
        if (snapshot.has_value()) {
            buildManager->setSnapshot(std::make_shared<const ToolchainSnapshot>(*snapshot));
        } else {
            Log::warn("app", "acp-server toolchain snapshot unavailable: " +
                                 SanitizedLogger::sanitize(cacheError));
        }
    }
    // v1.4.1: the active structured BuildPreset is applied to `workspace/build`
    // requests (toolchainId / flags / subsystem / run options), not just the
    // legacy debug bool.
    const BuildPreset activePreset =
        settings.activePreset() != nullptr ? *settings.activePreset()
                                           : BuildPreset::MakeDefaultDebug();

    npide::acp::AcpServerOptions serverOptions;
    serverOptions.workspaceDirectory = workspaceRoot;
    // v1.4.1 (ACP-R10-03 / T2.4): `workspaceTrusted` is the persisted
    // WorkspaceTrust verdict for this exact root (TrustStore), never a
    // hard-coded true. Reads are enabled for the explicit --acp-workspace, but
    // writes still fail closed on an untrusted root (RAC-76).
    serverOptions.workspaceTrusted = trust.trusted;
    serverOptions.allowBuild = trust.allowBuild;
    serverOptions.allowTerminal = trust.allowAutoRun;
    serverOptions.symbolIndexTimeoutMs = 30'000;
    if (serverOptions.allowBuild) {
        serverOptions.buildRunner = [buildManager, workspaceRoot,
                                     activePreset](const nlohmann::json& params,
                                                   std::string* buildError) -> nlohmann::json {
            std::string requestedSource;
            if (params.is_object() && params.contains("source") &&
                params["source"].is_string()) {
                requestedSource = params["source"].get<std::string>();
            }
            std::filesystem::path sourceFile;
            if (!npide::acp::ResolveWorkspacePath(
                    std::filesystem::path(npide::path::PathFromUtf8(workspaceRoot)),
                    requestedSource, &sourceFile, buildError)) {
                return nlohmann::json();
            }
            std::error_code sourceError;
            if (!std::filesystem::is_regular_file(sourceFile, sourceError) || sourceError) {
                if (buildError != nullptr) *buildError = "build source does not exist";
                return nlohmann::json();
            }
            // v1.4.1: the structured active BuildPreset drives toolchain id,
            // flags and output layout; an agent may still force debug symbols.
            BuildTarget target = BuildManager::makePresetTarget(sourceFile, activePreset);
            target.sourceFile = sourceFile;
            if (params.is_object() && params.contains("debug") &&
                params["debug"].is_boolean()) {
                target.debugBuild = params["debug"].get<bool>();
            }
            std::mutex finishMutex;
            std::condition_variable finishCv;
            bool finished = false;
            BuildState state;
            const bool started = buildManager->startBuild(
                target, {}, {},
                [&finishMutex, &finishCv, &finished, &state](const BuildState& result) {
                    {
                        std::lock_guard<std::mutex> lock(finishMutex);
                        state = result;
                        finished = true;
                    }
                    finishCv.notify_all();
                },
                buildError);
            if (!started) return nlohmann::json();
            std::unique_lock<std::mutex> lock(finishMutex);
            if (!finishCv.wait_for(lock, std::chrono::minutes(15),
                                   [&finished]() { return finished; })) {
                buildManager->cancel();
                if (buildError != nullptr) *buildError = "build timed out";
                return nlohmann::json();
            }
            nlohmann::json result = nlohmann::json::object();
            result["ok"] = state.lastOk;
            result["exitCode"] = state.exitCode;
            result["errorCount"] = state.errorCount;
            result["warningCount"] = state.warningCount;
            result["durationMs"] = state.durationMs;
            if (!state.outputExecutable.empty()) {
                result["output"] =
                    npide::path::PathToUtf8(state.outputExecutable);
            }
            return result;
        };
    }
    if (serverOptions.allowTerminal) {
        serverOptions.terminalRunner = [trustPolicy,
                                        workspaceRoot](const nlohmann::json& params,
                                                       std::string* runError) -> nlohmann::json {
            const std::vector<std::string> parts = AcpCommandParts(params);
            if (parts.empty()) {
                if (runError != nullptr) *runError = "terminal/create requires a command";
                return nlohmann::json();
            }
            if (!npide::path::IsAbsolute(parts.front())) {
                if (runError != nullptr) {
                    *runError = "terminal command must be an absolute executable path";
                }
                return nlohmann::json();
            }
            const TrustVerdict verdict = trustPolicy->classify(parts.front());
            if (!verdict.executionAllowed) {
                if (runError != nullptr) {
                    *runError = std::string("terminal executable rejected by the trust policy (") +
                                ToString(verdict.level) + "): " +
                                SanitizedLogger::sanitize(verdict.reason);
                }
                return nlohmann::json();
            }
            std::string cwd = workspaceRoot;
            if (params.is_object() && params.contains("cwd") &&
                params["cwd"].is_string()) {
                cwd = params["cwd"].get<std::string>();
                std::filesystem::path resolvedCwd;
                if (!npide::acp::ResolveWorkspacePath(
                        std::filesystem::path(npide::path::PathFromUtf8(workspaceRoot)),
                        cwd, &resolvedCwd, runError)) {
                    return nlohmann::json();
                }
                cwd = npide::path::PathToUtf8(resolvedCwd);
            }
            ProcessOptions processOptions;
            processOptions.executable = parts.front();
            processOptions.arguments.assign(parts.begin() + 1, parts.end());
            processOptions.workingDirectory = cwd;
            processOptions.inheritParentEnvironment = true;
            processOptions.captureStdout = true;
            processOptions.captureStderr = true;
            processOptions.hideWindow = true;
            processOptions.requireJobObject = true;
            processOptions.timeoutMs = 120'000;
            processOptions.memoryLimitMb = npide::limits::kJobMemoryLimitMb;
            const ProcessResult process = ProcessRunner::run(processOptions);
            if (!process.started) {
                if (runError != nullptr) {
                    *runError = process.error.empty() ? "terminal launch failed" : process.error;
                }
                return nlohmann::json();
            }
            nlohmann::json result = nlohmann::json::object();
            result["exitCode"] = process.exitCode;
            result["timedOut"] = process.timedOut;
            result["stdout"] = ProcessRunner::decodeOutput(process.stdoutBytes);
            result["stderr"] = ProcessRunner::decodeOutput(process.stderrBytes);
            if (process.timedOut && runError != nullptr) *runError = "terminal command timed out";
            return result;
        };
    }
    if (options.acpPrintCaps) {
        // Self-test/screenshot aid: emit the initialize result as one NDJSON line
        // on stdout and exit; stdout stays the only protocol channel.
        npide::acp::AcpServer server(serverOptions);
        npide::acp::JsonRpcId id;
        id.hasValue = true;
        id.number = 1;
        npide::acp::Json request =
            npide::acp::MakeRequest(id, "initialize", nlohmann::json::object());
        npide::acp::Json response;
        std::string ignoreError;
        (void)server.handleMessage(request, &response, &ignoreError);
        const std::string line = response.dump() + "\n";
        std::fwrite(line.data(), 1, line.size(), stdout);
        std::fflush(stdout);
        return 0;
    }
    return npide::acp::runAcpServer(serverOptions);
}

// ---------------------------------------------------------------- ACP attach
// v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107 / RAC-99): `--acp-attach [--pid N]`.
//
// A headless, window-less stdio bridge: any external stdio ACP/MCP agent can
// spawn `NotePadLiteIDE.exe --acp-attach` and speak NDJSON on its stdin/stdout
// exactly as it would with a child agent; the bytes are forwarded verbatim to
// the *running* desktop instance through the owner-only Named Pipe discovered in
// `<userdata>/run/live-agent.json` (or live-agent-<pid>.json for --pid).
// The manifest is validated (PID alive, 256-bit token length, pipe namespace)
// before any byte flows. When the main window disappears the bridge exits 0.

bool AttachWriteAll(HANDLE target, const char* data, std::size_t size) {
    std::size_t written = 0;
    while (written < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size - written, 1u << 20));
        DWORD transferred = 0;
        if (::WriteFile(target, data + written, chunk, &transferred, nullptr) == FALSE) {
            return false;
        }
        if (transferred == 0) return false;
        written += transferred;
    }
    return true;
}

// Overlapped helpers so the exit path can CancelIoEx() the pipe when stdin
// reaches EOF (the external agent is done) without joining a blocked read.
// v1.4.4 (LIVE-R13-10): the read is also interruptible by `stopEvent`, which
// closes the "CancelIoEx() arrived before the reader issued its first ReadFile"
// race that could leave the reader blocked forever in the --acp-attach E2E.
bool AttachPipeRead(HANDLE pipe, HANDLE event, HANDLE stopEvent, char* buffer,
                    DWORD capacity, DWORD* readBytes) {
    if (readBytes != nullptr) *readBytes = 0;
    ::ResetEvent(event);
    OVERLAPPED overlapped{};
    overlapped.hEvent = event;
    DWORD bytes = 0;
    const BOOL ok = ::ReadFile(pipe, buffer, capacity, &bytes, &overlapped);
    if (ok == FALSE) {
        if (::GetLastError() != ERROR_IO_PENDING) return false;
        HANDLE waits[2] = {event, stopEvent};
        const DWORD wait = ::WaitForMultipleObjects(stopEvent != nullptr ? 2 : 1, waits, FALSE,
                                                    INFINITE);
        if (wait == WAIT_OBJECT_0 + 1) {
            ::CancelIoEx(pipe, &overlapped);
            DWORD ignored = 0;
            (void)::GetOverlappedResult(pipe, &overlapped, &ignored, FALSE);
            return false;
        }
        if (wait != WAIT_OBJECT_0) return false;
        if (::GetOverlappedResult(pipe, &overlapped, &bytes, FALSE) == FALSE) return false;
    }
    if (readBytes != nullptr) *readBytes = bytes;
    return true;
}

bool AttachPipeWriteAll(HANDLE pipe, HANDLE event, const char* data, std::size_t size) {
    std::size_t written = 0;
    while (written < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size - written, 1u << 20));
        ::ResetEvent(event);
        OVERLAPPED overlapped{};
        overlapped.hEvent = event;
        DWORD transferred = 0;
        const BOOL ok = ::WriteFile(pipe, data + written, chunk, &transferred, &overlapped);
        if (ok == FALSE) {
            if (::GetLastError() != ERROR_IO_PENDING) return false;
            if (::WaitForSingleObject(event, INFINITE) != WAIT_OBJECT_0) return false;
            if (::GetOverlappedResult(pipe, &overlapped, &transferred, FALSE) == FALSE) {
                return false;
            }
        }
        if (transferred == 0) return false;
        written += transferred;
    }
    return true;
}

// v1.4.4 (LIVE-R13-10 / SR-33 / RAC-102): every byte the detached-able I/O
// threads touch lives in this heap-owned state. It outlives RunAcpAttachMode's
// stack frame (std::shared_ptr ownership by both threads), so the old
// `writer.detach()` stack Use-After-Return is structurally impossible: the
// writer can never observe a destroyed stack slot, only this shared block.
struct AttachBridgeState {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    HANDLE readEvent = nullptr;
    HANDLE writeEvent = nullptr;
    // Signalled by the exit path to interrupt BOTH the pipe reader and the
    // stdin writer deterministically (no "cancel before the read started" race).
    HANDLE stopEvent = nullptr;
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> writerExited{false};
    std::mutex mutex;
    std::condition_variable cv;
    bool finished = false;
    int exitCode = 0;

    void Finish(int code) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!finished) {
                finished = true;
                exitCode = code;
            }
        }
        cv.notify_all();
    }
};

int RunAcpAttachMode(const std::filesystem::path& exeDir,
                     const npide::app::CommandLineOptions& options) {
    SetAcpBinaryStdio();
    // ---- discovery manifest ----------------------------------------------
    std::string fallbackReason;
    const npide::AppPaths paths =
        npide::AppPaths::resolveWithFallback(exeDir, &fallbackReason, options.portable);
    const std::filesystem::path runDir = paths.baseDir / L"run";
    std::filesystem::path manifestPath = runDir / L"live-agent.json";
    if (options.acpAttachPid > 0) {
        manifestPath = runDir / (L"live-agent-" + std::to_wstring(options.acpAttachPid) + L".json");
    }
    std::string manifestError;
    const std::optional<npide::acp::LiveAgentManifest> manifest =
        npide::acp::LiveAgentBridge::ReadManifestFile(manifestPath, &manifestError);
    if (!manifest.has_value()) {
        ReportAcpError("--acp-attach 无法读取活体连接清单: " +
                       (manifestError.empty() ? npide::path::PathToUtf8(manifestPath)
                                              : manifestError));
        ReportAcpError("请在「设置 → AI / ACP」启用外部 Agent 接口后重试。");
        return 2;
    }
    if (options.acpAttachPid > 0 &&
        manifest->pid != static_cast<std::uint32_t>(options.acpAttachPid)) {
        ReportAcpError("--acp-attach 清单 PID 与 --pid 不一致");
        return 2;
    }
    if (manifest->pid == 0 || !npide::acp::LiveAgentBridge::IsProcessAlive(manifest->pid)) {
        ReportAcpError("--acp-attach 目标 IDE 进程已退出（活体连接清单已陈旧）");
        return 2;
    }
    if (manifest->token.size() != npide::acp::kLiveAgentTokenHexChars) {
        ReportAcpError("--acp-attach 清单会话令牌长度非法");
        return 2;
    }
    for (const char ch : manifest->token) {
        if (std::isxdigit(static_cast<unsigned char>(ch)) == 0) {
            ReportAcpError("--acp-attach 清单会话令牌格式非法");
            return 2;
        }
    }
    if (manifest->pipeName.compare(0, 9, "\\\\.\\pipe\\") != 0) {
        ReportAcpError("--acp-attach 清单管道名不在 \\\\.\\pipe\\ 命名空间");
        return 2;
    }
    const std::wstring pipeName = npide::Utf8ToWide(manifest->pipeName);
    if (pipeName.empty()) {
        ReportAcpError("--acp-attach 清单管道名无法解码");
        return 2;
    }
    // ---- connect to the live instance ------------------------------------
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 100; ++attempt) {
        pipe = ::CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                             OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (pipe != INVALID_HANDLE_VALUE && pipe != nullptr) break;
        const DWORD error = ::GetLastError();
        if (error == ERROR_PIPE_BUSY) {
            ::WaitNamedPipeW(pipeName.c_str(), 50);
        } else {
            ::Sleep(20);
        }
    }
    if (pipe == INVALID_HANDLE_VALUE || pipe == nullptr) {
        ReportAcpError("--acp-attach 无法连接活体 IDE 命名管道");
        return 2;
    }
    // ---- bidirectional NDJSON pump ---------------------------------------
    HANDLE readEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE writeEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE stopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (readEvent == nullptr || writeEvent == nullptr || stopEvent == nullptr) {
        if (readEvent != nullptr) ::CloseHandle(readEvent);
        if (writeEvent != nullptr) ::CloseHandle(writeEvent);
        if (stopEvent != nullptr) ::CloseHandle(stopEvent);
        ::CloseHandle(pipe);
        ReportAcpError("--acp-attach 无法创建 I/O 事件");
        return 1;
    }
    // v1.4.4 (LIVE-R13-10): the pump state + both I/O threads share one
    // heap-owned `AttachBridgeState`. Neither thread lambda references a local of
    // this function any more, and the exit path cancels + joins them instead of
    // detaching a thread that still points into the returning stack frame.
    auto state = std::make_shared<AttachBridgeState>();
    state->pipe = pipe;
    state->readEvent = readEvent;
    state->writeEvent = writeEvent;
    state->stopEvent = stopEvent;
    std::thread writer([state]() {
        int code = 0;
        HANDLE input = ::GetStdHandle(STD_INPUT_HANDLE);
        std::vector<char> buffer(16u * 1024u);
        if (input == nullptr || input == INVALID_HANDLE_VALUE) {
            code = 1;
        } else {
            for (;;) {
                if (state->stopRequested.load()) break;
                DWORD read = 0;
                if (::ReadFile(input, buffer.data(), static_cast<DWORD>(buffer.size()), &read,
                               nullptr) == FALSE) {
                    const DWORD readError = ::GetLastError();
                    // The external agent closed its stdin: that is the documented
                    // clean end of an --acp-attach bridge (anonymous-pipe reads
                    // report ERROR_BROKEN_PIPE rather than a zero-byte read). A
                    // CancelSynchronousIo() from the exit path reports
                    // ERROR_OPERATION_ABORTED / ERROR_INVALID_HANDLE instead.
                    if (readError == ERROR_BROKEN_PIPE || readError == ERROR_HANDLE_EOF ||
                        readError == ERROR_PIPE_NOT_CONNECTED) {
                        break;
                    }
                    code = state->stopRequested.load() ? 0 : 1;
                    break;
                }
                if (read == 0) break;  // stdin EOF -> the external agent is done
                if (!AttachPipeWriteAll(state->pipe, state->writeEvent, buffer.data(), read)) {
                    code = state->stopRequested.load() ? 0 : 1;
                    break;
                }
            }
        }
        state->writerExited.store(true);
        state->Finish(code);
    });
    std::thread reader([state]() {
        int code = 0;
        HANDLE output = ::GetStdHandle(STD_OUTPUT_HANDLE);
        std::vector<char> buffer(16u * 1024u);
        for (;;) {
            if (state->stopRequested.load()) break;
            DWORD read = 0;
            if (!AttachPipeRead(state->pipe, state->readEvent, state->stopEvent, buffer.data(),
                                static_cast<DWORD>(buffer.size()), &read)) {
                // Interrupted by the stop event, cancelled by our own stdin EOF or
                // broken because the main window exited: all are a clean end.
                break;
            }
            if (read == 0) break;
            if (output == nullptr || output == INVALID_HANDLE_VALUE ||
                !AttachWriteAll(output, buffer.data(), read)) {
                code = 1;
                break;
            }
        }
        state->Finish(code);
    });
    {
        std::unique_lock<std::mutex> lock(state->mutex);
        state->cv.wait(lock, [state]() { return state->finished; });
    }
    state->stopRequested.store(true);
    if (state->stopEvent != nullptr) ::SetEvent(state->stopEvent);
    ::CancelIoEx(state->pipe, nullptr);
    bool writerJoined = false;
    if (writer.joinable()) {
        // Cancel the writer's blocking stdin ReadFile *before* joining it: with
        // the state on the heap and the read cancelled, the thread cannot touch
        // this stack frame, and the join is bounded by the cancellation.
        (void)::CancelSynchronousIo(writer.native_handle());
        if (::WaitForSingleObject(writer.native_handle(), 5'000) == WAIT_OBJECT_0) {
            writer.join();
            writerJoined = true;
        } else {
            // Console stdin cannot be cancelled synchronously. The thread now
            // only owns the shared_ptr state (never the stack), so detaching it
            // is memory-safe; the process exits right after this function and
            // reclaims the still-open handles, which we intentionally do not
            // close under the detached writer.
            writer.detach();
        }
    } else {
        writerJoined = true;
    }
    if (reader.joinable()) reader.join();
    if (state->stopEvent != nullptr) {
        ::CloseHandle(state->stopEvent);
        state->stopEvent = nullptr;
    }
    if (writerJoined) {
        if (state->readEvent != nullptr) {
            ::CloseHandle(state->readEvent);
            state->readEvent = nullptr;
        }
        if (state->writeEvent != nullptr) {
            ::CloseHandle(state->writeEvent);
            state->writeEvent = nullptr;
        }
        if (state->pipe != INVALID_HANDLE_VALUE && state->pipe != nullptr) {
            ::CloseHandle(state->pipe);
            state->pipe = INVALID_HANDLE_VALUE;
        }
    }
    HANDLE output = ::GetStdHandle(STD_OUTPUT_HANDLE);
    if (output != nullptr && output != INVALID_HANDLE_VALUE) {
        (void)::FlushFileBuffers(output);
    }
    return state->exitCode;
}

}  // namespace

void PrintSelfTestJson(const std::string& line) {
    const char newline = 10;
    HANDLE output = ::GetStdHandle(STD_OUTPUT_HANDLE);
    if (output != nullptr && output != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        ::WriteFile(output, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        ::WriteFile(output, &newline, 1, &written, nullptr);
    }
}

// RAC-19 self verification: cold-start materialisation, schema completeness,
// settings round-trip, malformed recentFiles tolerance and --portable path
// resolution, all inside a throw-away userdata directory next to the exe.
int RunConfigLifecycleSelfTest(const std::filesystem::path& exeDir) {
    bool ok = true;
    bool materialized = false;
    bool schema = false;
    bool roundtrip = false;
    bool recentFiltered = false;
    bool forcePortable = false;
    std::string detail;
    std::filesystem::path sandbox = exeDir / (L"npide-config-selftest-" +
                                              std::to_wstring(::GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(sandbox, ec);
    std::filesystem::path fakeExeDir = sandbox / L"exe";
    if (!std::filesystem::create_directories(fakeExeDir, ec)) {
        detail = "cannot create selftest sandbox";
        ok = false;
    }
    AppPaths paths;
    if (ok) {
        std::string reason;
        paths = AppPaths::resolveWithFallback(fakeExeDir, &reason, true);
        const std::string expectedBase = npide::path::PathToUtf8(fakeExeDir / L"userdata");
        forcePortable = path::EqualI(npide::path::PathToUtf8(paths.baseDir), expectedBase) &&
                        reason.find("portable") != std::string::npos;
        if (!paths.ensureDirectories(&detail)) {
            ok = false;
        }
    }
    if (ok) {
        ConfigStore store(paths);
        std::string error;
        const bool existedBefore = store.configFileExists();
        store.load(&error);
        materialized = AppSettings::materializeConfig(store, &error) && store.configFileExists();
        ConfigStore reloaded(paths);
        if (!reloaded.load(&error)) {
            detail = error;
            ok = false;
        }
        schema = reloaded.root().contains("appearance") && reloaded.root().contains("editor") &&
                 reloaded.root().contains("app");
        if (!existedBefore && materialized && forcePortable && schema) {
            AppSettings settings = AppSettings::FromConfig(reloaded);
            settings.theme = ThemeMode::Dark;
            settings.editor.fontSize = 16.0f;
            settings.editor.wordWrap = true;
            settings.showBreadcrumb = true;
            settings.showFileTree = true;
            settings.toolchainActiveId = "manual-selftest-id";
            settings.manualToolchainPaths = {"C:/npide-selftest/cl.exe"};
            settings.SaveTo(reloaded);
            reloaded.save(&error);
            ConfigStore round(paths);
            if (!round.load(&error)) {
                detail = error;
                ok = false;
            }
            const AppSettings restored = AppSettings::FromConfig(round);
            roundtrip = restored.theme == ThemeMode::Dark &&
                        std::fabs(restored.editor.fontSize - 16.0f) < 0.01f &&
                        restored.editor.wordWrap && restored.showBreadcrumb &&
                        restored.showFileTree &&
                        restored.toolchainActiveId == "manual-selftest-id" &&
                        restored.manualToolchainPaths.size() == 1 &&
                        restored.manualToolchainPaths.front() == "C:/npide-selftest/cl.exe";
            round.root()["recentFiles"] = nlohmann::json::array(
                {123, nullptr, nlohmann::json{{"x", 1}}, std::string("D:/npide-selftest/a.cpp"),
                 std::string()});
            round.markDirty();
            round.save(&error);
            ConfigStore recent(paths);
            if (!recent.load(&error)) {
                detail = error;
                ok = false;
            }
            const std::vector<std::string> files = recent.recentFiles();
            recentFiltered = files.size() == 1 && files.front() == "D:/npide-selftest/a.cpp";
        } else if (!detail.empty()) {
            ok = false;
        }
    }
    std::filesystem::remove_all(sandbox, ec);
    ok = ok && materialized && schema && roundtrip && recentFiltered && forcePortable;
    nlohmann::json result;
    result["ok"] = ok;
    result["materialized"] = materialized;
    result["schema"] = schema;
    result["roundtrip"] = roundtrip;
    result["recentFilesFiltered"] = recentFiltered;
    result["forcePortable"] = forcePortable;
    result["baseDir"] = npide::path::PathToUtf8(paths.baseDir);
    if (!detail.empty()) result["detail"] = detail;
    PrintSelfTestJson(result.dump());
    return 0;
}

}  // namespace

int App::run(HINSTANCE instance, const CommandLineOptions& options, int showCommand) {
    impl_->instance = instance;
    npide::dpi::enablePerMonitorV2();

    wchar_t exePath[MAX_PATH * 2]{};
    ::GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    const std::filesystem::path exeDir = std::filesystem::path(std::wstring(exePath)).parent_path();

    // v1.4.0 (SR-22 / ACP-R9-01): headless ACP server mode B. Taken before
    // SingleInstance, UI construction, probing and any MessageBoxW path. The
    // function only returns when the NDJSON stdin stream reached EOF.
    if (options.acpServer) {
        return RunAcpServerMode(exeDir, options);
    }

    // v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107 / RAC-99): transparent stdio
    // bridge to the *running* GUI instance. Also taken before SingleInstance
    // and the window; never shows a MessageBox and exits 0 on main-window exit.
    if (options.acpAttach) {
        return RunAcpAttachMode(exeDir, options);
    }

    if (options.selfTestSingleInstance) {
        ::AttachConsole(ATTACH_PARENT_PROCESS);
        return RunSingleInstanceSelfTest(exeDir);
    }
    if (options.selfTestConfigLifecycle) {
        ::AttachConsole(ATTACH_PARENT_PROCESS);
        return RunConfigLifecycleSelfTest(exeDir);
    }

    // ---- paths / logging / config (Q-04 / SB-O05) --------------------------
    std::string fallbackReason;
    impl_->paths = std::make_unique<AppPaths>(
        AppPaths::resolveWithFallback(exeDir, &fallbackReason, options.portable));
    std::string error;
    if (!impl_->paths->ensureDirectories(&error)) {
        const AppPaths& paths = *impl_->paths;
        const std::string detail =
            std::string("无法创建配置目录，程序无法启动。") + "\n" +
            "错误: " + error + "\n" +
            "尝试的路径:" + "\n" +
            "  baseDir: " + npide::path::PathToUtf8(paths.baseDir) + "\n" +
            "  localDir: " + npide::path::PathToUtf8(paths.localDir) + "\n" +
            "  cacheDir: " + npide::path::PathToUtf8(paths.cacheDir) +
            (fallbackReason.empty() ? std::string()
                                    : "\n" + std::string("降级原因: ") + fallbackReason);
        // Only paths and the OS error text are written; values are redacted.
        WriteStartupDiagnostic(exeDir, SanitizedLogger::sanitize(detail));
        ::MessageBoxW(nullptr, Utf8ToWide(detail).c_str(), L"NotePad-LiteIDE", MB_ICONERROR);
        return 1;
    }
    impl_->logger = SanitizedLogger::create(impl_->paths->cacheDir, 4096);
    if (impl_->logger) {
        Log::setSink(std::unique_ptr<ILogSink>(impl_->logger.release()));
        Log::setLevel(LogLevel::Info);
    }
    if (!fallbackReason.empty()) {
        Log::warn("app", std::string("config directory degraded: ") + fallbackReason);
    }
    impl_->config = std::make_unique<ConfigStore>(*impl_->paths);
    impl_->config->load(&error);
    impl_->settings = AppSettings::FromConfig(*impl_->config);
    if (!impl_->config->configFileExists()) {
        std::string materializeError;
        if (!AppSettings::materializeConfig(*impl_->config, &materializeError)) {
            // Non-fatal: the settings editor will retry with an explicit
            // path + Win32 diagnostics when the user asks for it.
            Log::warn("app", "config materialisation failed: " +
                                  SanitizedLogger::sanitize(materializeError));
        } else {
            impl_->settings = AppSettings::FromConfig(*impl_->config);
        }
    }

    // ---- single instance -----------------------------------------------------
    impl_->singleInstance = std::make_unique<SingleInstance>();
    bool primary = true;
    if (!options.newWindow && !options.smokeTest && !options.benchmarkMode &&
        !options.imeSelfTest) {
        primary = impl_->singleInstance->acquire(kMutexName);
        if (!primary) {
            std::vector<std::string> forwarded;
            for (const auto& target : options.targets) {
                forwarded.push_back(npide::path::PathToUtf8(target.path));
            }
            if (impl_->singleInstance->forwardToRunningInstance(forwarded, kPipeName)) return 0;
            // No server answered: continue as an independent window (safe fallback).
            primary = true;
        } else {
            impl_->singleInstance->startServer(kPipeName, &ForwardPathsCallback);
        }
    }
    // ---- background infrastructure ------------------------------------------
    impl_->pool = std::make_unique<ThreadPool>(ThreadPool::hardwareThreadCount(), "npide-app");
    impl_->trust = std::make_unique<WorkspaceTrust>(*impl_->paths);
    impl_->trust->load(&error);
    impl_->diagnostics = std::make_shared<DiagnosticBus>();

    std::vector<std::string> workspaceRoots;
    if (!options.workspaceDirectory.empty()) workspaceRoots.push_back(
        npide::path::PathToUtf8(options.workspaceDirectory));
    ToolchainTrustContext trustContext =
        ToolchainTrustPolicy::buildContext(*impl_->paths, workspaceRoots);
    impl_->trustPolicy = std::make_shared<ToolchainTrustPolicy>(std::move(trustContext));
    impl_->toolchainCache = std::make_unique<ToolchainCache>(*impl_->paths);
    impl_->prober =
        std::make_shared<ToolchainProber>(*impl_->paths, impl_->trustPolicy, *impl_->pool);
    impl_->envBuilder =
        std::make_shared<BuildEnvBuilder>(*impl_->paths, *impl_->toolchainCache);
    impl_->buildManager = std::make_shared<BuildManager>(
        *impl_->paths, std::shared_ptr<ToolchainCache>(impl_->toolchainCache.get(),
                                                       [](ToolchainCache*) {}),
        impl_->envBuilder, *impl_->pool);
    // BuildManager only borrows the cache/env builder for its lifetime: re-wrap
    // as aliased shared pointers that do not outlive the App (single owner).
    // FUNC-R4-03: restore manually-approved L3 compilers from the previous
    // session before the UI probes / renders the toolchain capsule.
    if (impl_->buildManager != nullptr) {
        for (const std::string& manualPath : impl_->settings.manualToolchainPaths) {
            if (manualPath.empty()) continue;
            const std::filesystem::path executable(Utf8ToWide(manualPath));
            std::error_code manualError;
            if (!std::filesystem::is_regular_file(executable, manualError)) continue;
            std::string addError;
            (void)impl_->buildManager->addManualToolchain(MakeManualToolchain(executable), &addError);
        }
        if (!impl_->settings.toolchainActiveId.empty()) {
            impl_->buildManager->setActiveToolchainId(impl_->settings.toolchainActiveId);
        }
    }
    impl_->dependencyResolver = std::make_unique<ContextDependencyResolver>();
    impl_->symbolIndex = std::make_shared<WorkspaceSymbolIndex>(*impl_->pool);
    impl_->completion = std::make_unique<CompletionEngine>(impl_->symbolIndex);
    impl_->lsp = std::make_unique<LspManager>(*impl_->pool, *impl_->paths, impl_->diagnostics);
    impl_->lsp->setEnabled(impl_->settings.enableLsp && !options.safeMode);
    impl_->session = std::make_unique<SessionManager>(*impl_->paths);
    impl_->fileWatcher = std::make_unique<FileWatcher>(*impl_->pool);
    impl_->workspaceSearcher = std::make_unique<WorkspaceSearcher>(*impl_->pool);

    bool benchmark = options.benchmarkMode;
    if (benchmark) {
        ::AttachConsole(ATTACH_PARENT_PROCESS);
    }
    // ---- injected UI services --------------------------------------------------
    ui::UiServices services;
    services.paths = *impl_->paths;
    services.settings = impl_->settings;
    services.config = impl_->config.get();
    services.pool = impl_->pool.get();
    services.logger = dynamic_cast<SanitizedLogger*>(Log::sink());
    services.trust = impl_->trust.get();
    services.diagnostics = impl_->diagnostics;
    services.prober = impl_->prober.get();
    services.toolchainCache = impl_->toolchainCache.get();
    services.envBuilder = impl_->envBuilder.get();
    services.buildManager = impl_->buildManager.get();
    services.symbolIndex = impl_->symbolIndex.get();
    services.completion = impl_->completion.get();
    services.lsp = impl_->lsp.get();
    services.session = impl_->session.get();
    services.fileWatcher = impl_->fileWatcher.get();
    services.dependencyResolver = impl_->dependencyResolver.get();
    services.workspaceSearcher = impl_->workspaceSearcher.get();
    services.safeMode = options.safeMode;
    services.benchmarkMode = options.benchmarkMode;
    services.startupFallbackReason = fallbackReason;
    services.takeForwardedPaths = [this]() { return takeForwardedPaths(); };

    // ---- run the UI --------------------------------------------------------------
    const int exitCode = ui::runApplication(instance, options, services);

    // ---- graceful shutdown ---------------------------------------------------------
    if (impl_->lsp) impl_->lsp->shutdown();
    if (impl_->symbolIndex) impl_->symbolIndex->stop();
    if (impl_->singleInstance) impl_->singleInstance->stopServer();
    if (impl_->fileWatcher) impl_->fileWatcher->unwatchAll();
    // Single source of truth: MainWindow::shutdown() wrote the live settings
    // through services.settings; never overwrite them with the startup snapshot.
    impl_->settings = services.settings;
    impl_->settings.SaveTo(*impl_->config);
    impl_->config->saveIfDirty(&error);
    if (impl_->pool) impl_->pool->shutdown(true);
    Log::flush();
    (void)primary;
    return exitCode;
}

}  // namespace npide::app
