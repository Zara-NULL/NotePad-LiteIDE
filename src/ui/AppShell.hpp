// SPDX-License-Identifier: MIT
// UI entry point used by the application layer (UI authors own the internals).
#pragma once

#include <windows.h>

namespace npide::app {
struct CommandLineOptions;
}

namespace npide::ui {

// Creates the main window, restores the session, runs the message loop and
// returns the process exit code.
int runApplication(HINSTANCE instance, const npide::app::CommandLineOptions& options);

}  // namespace npide::ui
