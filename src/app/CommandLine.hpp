// SPDX-License-Identifier: MIT
// Command line parsing for wWinMain: files, folders, file:line:col, flags.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "core/Types.hpp"

namespace npide::app {

struct OpenTarget {
    std::filesystem::path path;
    bool isDirectory = false;
    std::optional<Position> position;   // from file.cpp:42:10 (0-based internally)
};

struct CommandLineOptions {
    std::vector<OpenTarget> targets;
    std::filesystem::path workspaceDirectory;
    std::string profile;                // --profile <name> toolchain preset
    bool newWindow = false;             // -n / --new-window
    bool safeMode = false;              // --safe-mode (no LSP / no probing)
    bool benchmarkMode = false;         // --benchmark (headless exit)
    bool smokeTest = false;             // --smoke (create window, exit after N ms)
    bool showHelp = false;              // --help
    bool showVersion = false;           // --version
    bool portable = false;
    bool printVersion = false;               // --print-version (stdout, exit 0)
    bool printHelp = false;                  // --print-help (stdout, exit 0)
    bool openSettings = false;               // --open-settings (debug/screenshot)
    bool selfTestConfigLifecycle = false;    // --self-test-config-lifecycle
    int debugOpenMenu = -1;                  // --open-menu <index> (screenshot aid)
    int menuCaptureIndex = -1;               // --menu-capture <index> (modeless, screenshot aid)
    std::string openPanel;                   // --open-panel output|problems|search
    bool openToolchain = false;              // --open-toolchain
    bool openFind = false;                   // --open-find
    // v1.3.0 (BR-59 / RAC-54): screenshot/interaction aid that opens the
    // interactive keyboard-shortcut map once the main window is ready.
    bool openShortcuts = false;              // --open-shortcuts
    bool imeSelfTest = false;                // --ime-self-test (headless IME probe)
    bool selfTestSingleInstance = false;     // --self-test-single-instance
    int smokeMilliseconds = 1500;
    std::vector<std::string> rawArguments;
    std::string error;                  // non-empty when parsing failed
};

class CommandLine {
public:
    static CommandLineOptions parse(int argc, const wchar_t* const* argv);
    static std::string usage();
    static std::string versionText();
    // Parses "file.cpp:42:10" / "file.cpp:42" suffixes.
    static bool splitLocationSuffix(std::string_view text, std::string* path,
                                    Position* position);
};

}  // namespace npide::app
