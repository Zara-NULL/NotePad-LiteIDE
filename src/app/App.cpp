// SPDX-License-Identifier: MIT
// Application service assembly and lifecycle.
#include "app/App.hpp"

#include <windows.h>

#include <cstring>
#include <string>


#include <algorithm>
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
    std::lock_guard<std::mutex> lock(impl_->forwardedMutex);
    impl_->forwardedPaths.insert(impl_->forwardedPaths.end(), paths.begin(), paths.end());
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

int App::run(HINSTANCE instance, const CommandLineOptions& options, int showCommand) {
    impl_->instance = instance;
    npide::dpi::enablePerMonitorV2();

    wchar_t exePath[MAX_PATH * 2]{};
    ::GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    const std::filesystem::path exeDir = std::filesystem::path(std::wstring(exePath)).parent_path();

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
            "  baseDir: " + paths.baseDir.string() + "\n" +
            "  localDir: " + paths.localDir.string() + "\n" +
            "  cacheDir: " + paths.cacheDir.string() +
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
    if (!options.newWindow && !options.smokeTest && !options.benchmarkMode) {
        primary = impl_->singleInstance->acquire(kMutexName);
        if (!primary) {
            std::vector<std::string> forwarded;
            for (const auto& target : options.targets) {
                forwarded.push_back(target.path.string());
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
        options.workspaceDirectory.string());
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
