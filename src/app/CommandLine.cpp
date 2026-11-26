// SPDX-License-Identifier: MIT
// wWinMain command line parsing (NP-09 / FR-06): files, folders,
// file:line:col targets, single-instance/new-window modes and headless flags.
#include "app/CommandLine.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <string>

#include "core/Encoding.hpp"
#include "security/PathSanitizer.hpp"

namespace npide::app {
namespace {

std::string ToUtf8(const wchar_t* text) { return text == nullptr ? std::string() : Utf16ToUtf8(text); }

bool ParsePositiveInt(std::string_view text, int* out) {
    if (text.empty()) return false;
    int value = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') return false;
        value = value * 10 + (ch - '0');
        if (value > 3600000) return false;
    }
    *out = value;
    return true;
}

bool EndsWithLocation(std::string_view text, std::size_t* suffixStart) {
    // Matches ":line" or ":line:col" at the end.
    const std::size_t lastColon = text.rfind(':');
    if (lastColon == std::string_view::npos || lastColon + 1 >= text.size()) return false;
    std::size_t numbersStart = lastColon + 1;
    if (!std::all_of(text.begin() + static_cast<std::ptrdiff_t>(numbersStart), text.end(),
                     [](char ch) { return std::isdigit(static_cast<unsigned char>(ch)) != 0; })) {
        return false;
    }
    // Optional earlier ":line" part.
    const std::size_t previousColon = text.rfind(':', lastColon - 1);
    if (previousColon != std::string_view::npos && previousColon + 1 < lastColon) {
        const std::string_view maybeLine = text.substr(previousColon + 1, lastColon - previousColon - 1);
        if (std::all_of(maybeLine.begin(), maybeLine.end(), [](char ch) {
                return std::isdigit(static_cast<unsigned char>(ch)) != 0;
            })) {
            numbersStart = previousColon + 1;
        }
    }
    if (numbersStart == 0) return false;
    *suffixStart = numbersStart - 1;
    return true;
}

}  // namespace

bool CommandLine::splitLocationSuffix(std::string_view text, std::string* path,
                                      Position* position) {
    if (path == nullptr || position == nullptr) return false;
    std::size_t suffixStart = 0;
    if (!EndsWithLocation(text, &suffixStart)) return false;
    const std::string_view pathPart = text.substr(0, suffixStart);
    if (pathPart.empty()) return false;
    // Do not treat a bare drive letter ("C:") as a location suffix.
    if (pathPart.size() == 1 &&
        std::isalpha(static_cast<unsigned char>(pathPart.front())) != 0) {
        return false;
    }
    std::string_view numbers = text.substr(suffixStart + 1);
    const std::size_t colon = numbers.find(':');
    int line = 0;
    int column = 0;
    if (colon == std::string_view::npos) {
        if (!ParsePositiveInt(numbers, &line)) return false;
        column = 1;
    } else {
        if (!ParsePositiveInt(numbers.substr(0, colon), &line)) return false;
        if (!ParsePositiveInt(numbers.substr(colon + 1), &column)) return false;
    }
    if (line <= 0) return false;
    if (column <= 0) column = 1;
    *path = std::string(pathPart);
    position->line = static_cast<Size>(line - 1);
    position->column = static_cast<Size>(column - 1);
    return true;
}

CommandLineOptions CommandLine::parse(int argc, const wchar_t* const* argv) {
    CommandLineOptions options;
    std::vector<std::string> arguments;
    for (int i = 1; i < argc; ++i) {
        arguments.push_back(ToUtf8(argv[i]));
    }
    options.rawArguments = arguments;
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const std::string& argument = arguments[i];
        const bool hasNext = i + 1 < arguments.size();
        if (argument == "--help" || argument == "-h" || argument == "-?" || argument == "/?") {
            options.showHelp = true;
            continue;
        }
        if (argument == "--version" || argument == "-v") {
            options.showVersion = true;
            continue;
        }
        if (argument == "--print-version") {
            options.printVersion = true;
            continue;
        }
        if (argument == "--print-help") {
            options.printHelp = true;
            continue;
        }
        if (argument == "--open-settings") {
            options.openSettings = true;
            continue;
        }
        if (argument == "--self-test-config-lifecycle") {
            options.selfTestConfigLifecycle = true;
            continue;
        }
        if (argument == "--open-panel") {
            if (!hasNext) {
                options.error = "参数 --open-panel 缺少面板名称 (output|problems|search)";
                return options;
            }
            options.openPanel = arguments[++i];
            continue;
        }
        if (argument == "--open-toolchain") {
            options.openToolchain = true;
            continue;
        }
        if (argument == "--open-toolchain-presets") {
            // v1.4.1 (RAC-72): screenshot aid - open the toolchain manager with
            // the preset dropdown expanded so the overlay z-order can be captured.
            options.openToolchain = true;
            options.openToolchainPresets = true;
            continue;
        }
        if (argument == "--open-toolchain-field-menu") {
            // v1.4.2 (RAC-87): open the toolchain manager with one enum field
            // dropdown expanded (real field menu, not a blind cycle).
            options.openToolchain = true;
            options.openToolchainFieldMenu = true;
            continue;
        }
        if (argument == "--agent-demo-messages") {
            // v1.4.2 (RAC-84/RAC-85): seed the agent panel with a multi-line
            // launch path and an exit-code/stderr failure example.
            options.openAgentPanel = true;
            options.agentDemoMessages = true;
            continue;
        }
        if (argument == "--open-quickjump") {
            // v1.4.1 (RAC-83): screenshot aid - show the quick-jump popup with
            // demo candidates that reproduce the long-path two-column case.
            options.openQuickJump = true;
            continue;
        }
        if (argument == "--open-find") {
            options.openFind = true;
            continue;
        }
        if (argument == "--open-shortcuts") {
            options.openShortcuts = true;
            continue;
        }
        if (argument == "--fold-line") {
            // v1.4.0 (RAC-61): screenshot aid - fold this 1-based line at startup.
            if (hasNext) {
                int line = 0;
                if (ParsePositiveInt(arguments[i + 1], &line)) {
                    options.foldLine = line;
                    ++i;
                }
            }
            continue;
        }
        if (argument == "--open-menu") {
            if (hasNext) {
                int menuIndex = 0;
                if (ParsePositiveInt(arguments[i + 1], &menuIndex)) {
                    options.debugOpenMenu = menuIndex;
                    ++i;
                }
            }
            continue;
        }
        if (argument == "--menu-capture") {
            // Debug/screenshot aid: show the self-drawn menu modelessly so the
            // capture tool can PrintWindow the popup window; no command runs.
            if (hasNext) {
                int menuIndex = 0;
                if (ParsePositiveInt(arguments[i + 1], &menuIndex)) {
                    options.menuCaptureIndex = menuIndex;
                    ++i;
                }
            }
            continue;
        }
        if (argument == "--smoke") {
            options.smokeTest = true;
            if (hasNext) {
                int milliseconds = 0;
                if (ParsePositiveInt(arguments[i + 1], &milliseconds)) {
                    options.smokeMilliseconds = std::max(100, milliseconds);
                    ++i;
                }
            }
            continue;
        }
        if (argument == "--benchmark") {
            options.benchmarkMode = true;
            continue;
        }
        // v1.4.0 (SR-22 / ACP-R9-01): headless ACP server (mode B).
        if (argument == "--acp-server") {
            options.acpServer = true;
            continue;
        }
        if (argument == "--acp-workspace") {
            if (!hasNext) {
                options.error = "参数 --acp-workspace 缺少工作区目录";
                return options;
            }
            const std::string workspaceText = arguments[++i];
            const npide::PathValidation validation =
                npide::PathSanitizer::validateOpenPath(workspaceText);
            if (!validation.valid) {
                options.error = "无效的 --acp-workspace 目录: " + validation.reason;
                return options;
            }
            options.acpWorkspace = std::filesystem::path(Utf8ToWide(validation.normalized));
            continue;
        }
        if (argument == "--acp-print-caps") {
            options.acpPrintCaps = true;
            options.acpServer = true;  // headless: never open a window
            continue;
        }
        // v1.4.3 (EXT-AGENT-01 / BR-107): transparent stdio bridge to a live
        // GUI instance. Also headless: no window, no single-instance mutex.
        if (argument == "--acp-attach") {
            options.acpAttach = true;
            continue;
        }
        if (argument == "--pid") {
            if (!hasNext) {
                options.error = "参数 --pid 缺少进程号";
                return options;
            }
            int pid = 0;
            if (!ParsePositiveInt(arguments[++i], &pid) || pid <= 0 ||
                pid > 0x7FFFFFFF) {
                options.error = "无效的 --pid 进程号";
                return options;
            }
            options.acpAttachPid = pid;
            continue;
        }
        // v1.4.0 screenshot aids: open a feature panel right after startup.
        if (argument == "--open-agent-panel") {
            options.openAgentPanel = true;
            continue;
        }
        if (argument == "--open-lsp-panel") {
            options.openLspPanel = true;
            continue;
        }
        if (argument == "--ime-self-test") {
            options.imeSelfTest = true;
            continue;
        }
        if (argument == "--self-test-single-instance") {
            options.selfTestSingleInstance = true;
            continue;
        }
        if (argument == "--new-window" || argument == "-n") {
            options.newWindow = true;
            continue;
        }
        if (argument == "--safe-mode") {
            options.safeMode = true;
            continue;
        }
        if (argument == "--portable") {
            options.portable = true;
            continue;
        }
        if (argument == "--profile") {
            if (!hasNext) {
                options.error = "参数 --profile 缺少工具链预设名称";
                return options;
            }
            options.profile = arguments[++i];
            continue;
        }
        if (!argument.empty() && argument.front() == '-' && argument != "-") {
            options.error = "未知命令行参数: " + argument + "\n使用 --help 查看帮助。";
            return options;
        }
        OpenTarget target;
        std::string pathText;
        Position location;
        if (splitLocationSuffix(argument, &pathText, &location)) {
            target.path = std::filesystem::path(Utf8ToWide(pathText));
            target.position = location;
        } else {
            target.path = std::filesystem::path(Utf8ToWide(argument));
        }
        std::error_code ec;
        target.isDirectory = std::filesystem::is_directory(target.path, ec);
        if (target.isDirectory && options.workspaceDirectory.empty()) {
            options.workspaceDirectory = target.path;
        }
        options.targets.push_back(std::move(target));
    }
    if (options.targets.empty() && !options.workspaceDirectory.empty()) {
        OpenTarget folder;
        folder.path = options.workspaceDirectory;
        folder.isDirectory = true;
        options.targets.push_back(std::move(folder));
    }
    return options;
}

std::string CommandLine::usage() {
    return std::string(
        "NotePad-LiteIDE " NPIDE_VERSION_STRING " - 轻量化集成开发环境\n"
        "\n"
        "用法: NotePadLiteIDE.exe [选项] [文件或目录 ...]\n"
        "\n"
        "目标:\n"
        "  文件路径              打开单个文件（默认进入极简 Notepad 态）\n"
        "  目录路径              作为工作区打开（IDE 态，显示文件树与输出面板）\n"
        "  file.cpp:42:10        打开文件并定位到第 42 行第 10 列\n"
        "  多个文件              分别作为标签页打开\n"
        "\n"
        "选项:\n"
        "  -n, --new-window      强制新开一个独立窗口（绕过单实例转发）\n"
        "      --safe-mode       安全模式：不自动探测工具链、不启动 LSP\n"
        "      --profile <名称>  指定工具链预设名称\n"
        "      --portable        优先使用便携模式（同目录 userdata/）\n"
        "      --open-settings   启动后自动打开 userdata/config.json（调试/截图）\n"
        "      --open-shortcuts  启动后打开交互式键盘快捷方式映射（调试/截图）\n"
        "      --smoke [毫秒]    冒烟自检：创建窗口渲染若干帧后自动退出（默认 1500）\n"
        "      --benchmark       无交互基准：测量启动到首帧耗时与工作集后打印并退出\n"
        "      --acp-server      无头 ACP 被调用模式：stdin/stdout 上提供 NDJSON 工作区能力\n"
        "      --acp-workspace <目录>  配合 --acp-server 指定受信工作区根目录\n"
        "      --acp-print-caps  --acp-server 能力清单（单行 NDJSON 输出后退出，自检用）\n"
        "      --acp-attach      无头桥接进程：把 stdin/stdout NDJSON 双向转发到正在运行的\n"
        "                        活体 GUI 实例（配合 --pid，缺省读取 live-agent.json）\n"
        "      --pid <进程号>    配合 --acp-attach 指定目标 IDE 进程\n"
        "      --open-agent-panel  启动后自动打开 ACP Agent 助手面板（调试/截图）\n"
        "      --open-lsp-panel    启动后自动打开 LSP 状态诊断面板（调试/截图）\n"
        "      --open-toolchain-presets  打开工具链管理器并展开预设下拉（调试/截图）\n"
        "      --open-quickjump    以演示候选打开快速转跳弹窗（调试/截图）\n"
        "  -h, --help            显示本帮助\n"
        "  -v, --version         显示版本信息（弹窗）\n"
        "      --print-version   把版本信息写到 stdout 后退出（脚本友好）\n"
        "      --print-help      把帮助写到 stdout 后退出（脚本友好）\n"
        "      --self-test-config-lifecycle  配置生命周期自检（单行 JSON）\n"
        "\n"
        "快捷键: Ctrl+N/O/S/W/F/H/G, F7 编译, F5 编译运行, F12 定义,\n"
        "        Ctrl+Shift+O 大纲, Ctrl+Shift+F 全局搜索, Ctrl+. 快速修复, F11 专注模式\n");
}

std::string CommandLine::versionText() {
    std::string text = "NotePad-LiteIDE ";
    text += NPIDE_VERSION_STRING;
    text += " (C++20 Win32 / Direct2D / DirectWrite)\n";
    text += "独立洁净室实现，与 Microsoft 无关联。MIT License。";
    return text;
}

}  // namespace npide::app
