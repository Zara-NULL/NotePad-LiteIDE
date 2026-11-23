// SPDX-License-Identifier: MIT
// UI runtime services assembled by the application layer (src/app/App.cpp) and
// injected into the main window. All pointers are owned by the App instance and
// stay valid for the whole UI lifetime.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/Settings.hpp"

namespace npide {
class ThreadPool;
class WorkspaceTrust;
class DiagnosticBus;
class ToolchainProber;
class ToolchainCache;
class BuildEnvBuilder;
class BuildManager;
class WorkspaceSymbolIndex;
class CompletionEngine;
class LspManager;
class SessionManager;
class FileWatcher;
class SanitizedLogger;
class ContextDependencyResolver;
class WorkspaceSearcher;
}  // namespace npide

namespace npide::ui {

struct UiServices {
    // Pulls file paths forwarded by a second process through the single
    // instance pipe (may be empty). Called from the UI timer.
    std::function<std::vector<std::string>()> takeForwardedPaths;
    AppPaths paths;
    AppSettings settings;
    ConfigStore* config = nullptr;
    ThreadPool* pool = nullptr;
    SanitizedLogger* logger = nullptr;
    WorkspaceTrust* trust = nullptr;
    std::shared_ptr<DiagnosticBus> diagnostics;
    ToolchainProber* prober = nullptr;
    ToolchainCache* toolchainCache = nullptr;
    BuildEnvBuilder* envBuilder = nullptr;
    BuildManager* buildManager = nullptr;
    WorkspaceSymbolIndex* symbolIndex = nullptr;
    CompletionEngine* completion = nullptr;
    LspManager* lsp = nullptr;
    SessionManager* session = nullptr;
    FileWatcher* fileWatcher = nullptr;
    ContextDependencyResolver* dependencyResolver = nullptr;
    WorkspaceSearcher* workspaceSearcher = nullptr;

    bool safeMode = false;
    bool benchmarkMode = false;
    // Non-empty when AppPaths had to degrade to a fallback data layout.
    std::string startupFallbackReason;
};

}  // namespace npide::ui
