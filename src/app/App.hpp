// SPDX-License-Identifier: MIT
// Application object: owns every long-lived service, wires them together and
// drives the UI. Created once by wWinMain.
#pragma once

#include <windows.h>

#include <memory>
#include <string>
#include <vector>

namespace npide::app {
struct CommandLineOptions;
class SingleInstance;

class App {
public:
    App();
    ~App();

    App(const App&) = delete;
    App& operator=(const App&) = delete;

    // Resolves paths, installs logging, probes the host toolchain, restores the
    // session and runs the main window message loop. Returns the exit code.
    int run(HINSTANCE instance, const CommandLineOptions& options, int showCommand);

    // Single instance pipe callback (called on the pipe thread).
    void handleForwardedPaths(const std::vector<std::string>& paths);
    std::vector<std::string> takeForwardedPaths();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace npide::app
