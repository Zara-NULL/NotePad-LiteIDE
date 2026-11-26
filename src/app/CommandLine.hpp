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
    // v1.4.0 (SR-22 / ACP-R9-01): headless ACP server mode B. `--acp-server`
    // bypasses SingleInstance, never opens a window or a MessageBoxW and uses
    // stdin/stdout as the NDJSON protocol channel; `--acp-workspace <dir>` names
    // the trusted workspace root exposed to the upstream agent.
    bool acpServer = false;             // --acp-server
    std::filesystem::path acpWorkspace; // --acp-workspace <dir>
    // v1.4.0 (SR-22 / ACP-R9-01): print the ACP server capability manifest as one
    // NDJSON line on stdout and exit (screenshot / CI self-test aid).
    bool acpPrintCaps = false;          // --acp-print-caps
    // v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107): transparent stdio <-> Named Pipe
    // bridge to the *running* GUI instance (`--acp-attach [--pid N]`). Taken
    // before SingleInstance/UI creation; never opens a window or a MessageBox.
    bool acpAttach = false;             // --acp-attach
    int acpAttachPid = 0;               // --pid <N> (0 -> latest live-agent.json)
    // Screenshot/debug aids (lead wires them in the MainWindow startup hook).
    bool openAgentPanel = false;        // --open-agent-panel
    bool openLspPanel = false;          // --open-lsp-panel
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
    bool openToolchainPresets = false;       // --open-toolchain-presets (screenshot aid)
    bool openToolchainFieldMenu = false;     // --open-toolchain-field-menu (screenshot aid)
    bool agentDemoMessages = false;          // --agent-demo-messages (screenshot aid)
    bool openQuickJump = false;              // --open-quickjump (screenshot aid)
    bool openFind = false;                   // --open-find
    // v1.3.0 (BR-59 / RAC-54): screenshot/interaction aid that opens the
    // interactive keyboard-shortcut map once the main window is ready.
    bool openShortcuts = false;              // --open-shortcuts
    // v1.4.0 (RAC-61): screenshot aid - fold the given 1-based document line once
    // the initial analysis has produced fold ranges (used to prove that a folded
    // viewport keeps rendering code after scrolling).
    int foldLine = -1;                       // --fold-line <line>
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
