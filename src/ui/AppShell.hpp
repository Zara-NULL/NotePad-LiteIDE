// SPDX-License-Identifier: MIT
// UI entry point used by the application layer (UI authors own the internals).
#pragma once

#include <windows.h>

namespace npide::app {
struct CommandLineOptions;
}

namespace npide::ui {

struct UiServices;

// Creates the main window, restores the session, runs the message loop and
// returns the process exit code.
int runApplication(HINSTANCE instance, const npide::app::CommandLineOptions& options);

// Appended by the ui/app author: full-service entry point. The application
// layer assembles every service (toolchain, LSP, session...) and injects it
// here; the two-argument overload above builds a minimal fallback runtime.
int runApplication(HINSTANCE instance, const npide::app::CommandLineOptions& options,
                   UiServices& services);

}  // namespace npide::ui
