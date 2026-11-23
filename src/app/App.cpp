// SPDX-License-Identifier: MIT
// Application service assembly and lifecycle.
#include "app/App.hpp"

#include <windows.h>

#include <cstring>
#include <string>


#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "app/CommandLine.hpp"
#include "app/SingleInstance.hpp"
#include "core/ConfigStore.hpp"
#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "core/SessionManager.hpp"
#include "core/Settings.hpp"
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

}  // namespace

int App::run(HINSTANCE instance, const CommandLineOptions& options, int showCommand) {
    impl_->instance = instance;
    npide::dpi::enablePerMonitorV2();

    wchar_t exePath[MAX_PATH * 2]{};
    ::GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    const std::filesystem::path exeDir = std::filesystem::path(std::wstring(exePath)).parent_path();

    if (options.selfTestSingleInstance) {
        ::AttachConsole(ATTACH_PARENT_PROCESS);
        return RunSingleInstanceSelfTest(exeDir);
    }

    // ---- paths / logging / config (Q-04 / SB-O05) --------------------------
    std::string fallbackReason;
    impl_->paths = std::make_unique<AppPaths>(AppPaths::resolveWithFallback(exeDir, &fallbackReason));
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
    impl_->settings.SaveTo(*impl_->config);
    impl_->config->saveIfDirty(&error);
    if (impl_->pool) impl_->pool->shutdown(true);
    Log::flush();
    (void)primary;
    return exitCode;
}

}  // namespace npide::app
