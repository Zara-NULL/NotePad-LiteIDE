// SPDX-License-Identifier: MIT
// UI entry point. The full application path injects services from src/app/App;
// the two-argument overload builds a minimal local runtime so the UI can also be
// hosted by test harnesses without the application layer.
#include "ui/AppShell.hpp"

#include <windows.h>

#include <memory>
#include <string>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/Settings.hpp"
#include "core/SessionManager.hpp"
#include "core/ThreadPool.hpp"
#include "intelligence/CompletionEngine.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/WorkspaceSymbolIndex.hpp"
#include "platform/FileWatcher.hpp"
#include "security/SanitizedLogger.hpp"
#include "security/WorkspaceTrust.hpp"
#include "ui/Services.hpp"

#include "ui/MainWindow.hpp"

namespace npide::ui {
namespace {

struct MinimalRuntime {
    std::unique_ptr<ConfigStore> config;
    std::unique_ptr<ThreadPool> pool;
    std::unique_ptr<WorkspaceTrust> trust;
    std::shared_ptr<DiagnosticBus> diagnostics;
    std::unique_ptr<SessionManager> session;
    std::shared_ptr<WorkspaceSymbolIndex> symbolIndex;
    std::unique_ptr<CompletionEngine> completion;
    std::unique_ptr<FileWatcher> fileWatcher;
    std::unique_ptr<SanitizedLogger> logger;
};

MinimalRuntime* BuildMinimalRuntime(UiServices* services) {
    static MinimalRuntime runtime;
    wchar_t exePath[MAX_PATH * 2]{};
    ::GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    const std::filesystem::path exeDir = std::filesystem::path(std::wstring(exePath)).parent_path();
    std::string fallbackReason;
    services->paths = AppPaths::resolveWithFallback(exeDir, &fallbackReason);
    std::string error;
    services->paths.ensureDirectories(&error);
    runtime.logger = SanitizedLogger::create(services->paths.cacheDir, 1024);
    runtime.config = std::make_unique<ConfigStore>(services->paths);
    runtime.config->load(&error);
    services->config = runtime.config.get();
    services->settings = AppSettings::FromConfig(*runtime.config);
    runtime.pool = std::make_unique<ThreadPool>(2, "npide-ui");
    services->pool = runtime.pool.get();
    runtime.trust = std::make_unique<WorkspaceTrust>(services->paths);
    runtime.trust->load(&error);
    services->trust = runtime.trust.get();
    runtime.diagnostics = std::make_shared<DiagnosticBus>();
    services->diagnostics = runtime.diagnostics;
    runtime.session = std::make_unique<SessionManager>(services->paths);
    services->session = runtime.session.get();
    runtime.symbolIndex = std::make_shared<WorkspaceSymbolIndex>(*runtime.pool);
    runtime.completion = std::make_unique<CompletionEngine>(runtime.symbolIndex);
    services->completion = runtime.completion.get();
    runtime.fileWatcher = std::make_unique<FileWatcher>(*runtime.pool);
    services->fileWatcher = runtime.fileWatcher.get();
    return &runtime;
}

}  // namespace

int runApplication(HINSTANCE instance, const npide::app::CommandLineOptions& options,
                   UiServices& services) {
    MainWindow window(instance, options, &services);
    int showCommand = SW_SHOWDEFAULT;
    if (options.smokeTest) showCommand = SW_SHOWNORMAL;
    return window.run(showCommand);
}

int runApplication(HINSTANCE instance, const npide::app::CommandLineOptions& options) {
    static UiServices services;
    static bool initialized = false;
    if (!initialized) {
        BuildMinimalRuntime(&services);
        initialized = true;
    }
    return runApplication(instance, options, services);
}

}  // namespace npide::ui
