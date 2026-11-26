// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01): MainWindow-side wiring for the ACP agent dock.
//
// This file is the only place that knows about both the UI (MainWindow, editor
// documents) and the ACP client callbacks, so the panel itself stays a
// self-contained, testable widget:
//   * fs/read_text_file prefers the *unsaved live editor buffer* of an open tab
//     and falls back to the on-disk bytes (PathSanitizer already bounded the
//     request to the trusted workspace inside AcpClient);
//   * fs/write_text_file approvals are applied here as ONE undo group
//     (beginUndoGroup + applyEdits + endUndoGroup), or written through to disk
//     when the file is not open;
//   * terminal/create only runs trusted executables through ProcessRunner
//     (no shell, Job Object) inside the workspace;
//   * the trusted-agent gate is a live ToolchainTrustPolicy built from the same
//     AppPaths/workspace the rest of the app uses.
#include "ui/MainWindow.hpp"

#include <commdlg.h>

#include <algorithm>
#include <chrono>
#include <future>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "acp/AcpDiscovery.hpp"
#include "acp/AcpWorkspace.hpp"
#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "core/Types.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/DocumentAnalyzer.hpp"
#include "platform/ProcessRunner.hpp"
#include "security/Limits.hpp"
#include "security/ToolchainTrustPolicy.hpp"
#include "ui/AgentPanel.hpp"
#include "ui/FileDialogs.hpp"
#include "ui/Services.hpp"

namespace npide::ui {
namespace {

// v1.4.1 (ACP-R10-01): the generic source-file picker hides .exe/.cmd/.bat, so
// the Agent quick-settings "浏览…" button uses its own program filter instead.
std::string ShowAgentProgramDialog(HWND owner) {
    wchar_t buffer[MAX_PATH * 4]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrTitle = L"选择 ACP Agent 可执行文件";
    dialog.lpstrFilter =
        L"ACP Agent 程序 (*.exe;*.cmd;*.bat)\0*.exe;*.cmd;*.bat\0所有文件 (*.*)\0*.*\0";
    dialog.lpstrFile = buffer;
    dialog.nMaxFile = static_cast<DWORD>(std::size(buffer));
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
    if (::GetOpenFileNameW(&dialog) == FALSE) return std::string();
    return npide::path::PathToUtf8(std::filesystem::path(std::wstring(buffer)));
}

std::string ReadDiskFile(const std::string& path, std::string* error) {
    const std::filesystem::path file(npide::path::PathFromUtf8(path));
    std::error_code sizeError;
    const std::uintmax_t size = std::filesystem::file_size(file, sizeError);
    if (sizeError) {
        if (error != nullptr) *error = "文件不存在或不可读取";
        return {};
    }
    if (size > npide::limits::kAcpMaxFileBytes) {
        if (error != nullptr) *error = "文件超过 ACP 传输上限";
        return {};
    }
    std::ifstream input(file, std::ios::binary);
    if (!input.is_open()) {
        if (error != nullptr) *error = "文件无法打开";
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(input)),
                       std::istreambuf_iterator<char>());
}

}  // namespace

void MainWindow::toggleAgentPanel() {
    if (!agentPanel_) {
        agentPanel_ = std::make_unique<AgentPanel>(this);
        AgentPanelHost host;

        // fs/read_text_file: unsaved live buffer first, disk second.
        // v1.4.1 (ACP-R10-02 / RAC-75): the ACP transport invokes this from its
        // worker thread, but `tabs_` is UI-owned. Marshal to the UI thread and
        // wait with a bounded timeout (inline when already on the UI thread).
        host.readTextFile =
            [this](const std::string& path,
                   std::string* error) -> std::optional<std::string> {
            const auto compute = [this, path, error]() -> std::optional<std::string> {
                for (const TabState& tab : tabs_) {
                    if (!tab.document || tab.document->isUntitled()) continue;
                    if (!npide::path::EqualI(npide::path::PathToUtf8(tab.document->path()),
                                             path)) {
                        continue;
                    }
                    // SR-22: the agent must see exactly what the user sees,
                    // including unsaved edits (never a stale on-disk copy).
                    return tab.document->buffer().text();
                }
                std::string diskError;
                const std::string content = ReadDiskFile(path, &diskError);
                if (!diskError.empty()) {
                    if (error != nullptr) *error = diskError;
                    return std::nullopt;
                }
                return content;
            };
            const DWORD uiThread = ::GetWindowThreadProcessId(hwnd(), nullptr);
            if (::GetCurrentThreadId() == uiThread) return compute();
            auto promise = std::make_shared<std::promise<std::optional<std::string>>>();
            std::future<std::optional<std::string>> future = promise->get_future();
            queueUiTask([compute, promise]() { promise->set_value(compute()); });
            if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
                if (error != nullptr) *error = "读取实时缓冲超时";
                return std::nullopt;
            }
            return future.get();
        };

        // fs/write_text_file (after the permission card approval): one undo group.
        // v1.4.1 (ACP-R10-02 / RAC-75): marshal the document mutation to the UI
        // thread (tabs_/undo groups are UI-owned); 30 s bound, inline when the
        // caller already runs on the UI thread.
        host.applyWrite = [this](const std::string& path, const std::string& content,
                                 std::string* error) -> bool {
            const auto compute = [this, path, content, error]() -> bool {
            for (std::size_t index = 0; index < tabs_.size(); ++index) {
                TabState& tab = tabs_[index];
                if (!tab.document || tab.document->isUntitled()) continue;
                if (!npide::path::EqualI(npide::path::PathToUtf8(tab.document->path()),
                                         path)) {
                    continue;
                }
                if (tab.document->readOnly()) {
                    if (error != nullptr) *error = "文档为只读";
                    return false;
                }
                // RED-10: the whole write lands as a single reversible step.
                npide::TextEdit edit;
                edit.offset = 0;
                edit.length = tab.document->length();
                edit.text = content;
                tab.document->beginUndoGroup();
                tab.document->applyEdits({edit}, true);
                tab.document->endUndoGroup();
                tab.document->notifyStateChanged();
                if (tab.analyzer) tab.analyzer->notifyFullReload();
                editor_.invalidateLayout();
                setTransientMessage("Agent 写入已应用（可单步撤销）");
                relayoutAndPaint();
                return true;
            }
            const std::filesystem::path file(npide::path::PathFromUtf8(path));
            std::ofstream output(file, std::ios::binary | std::ios::trunc);
            if (!output.is_open()) {
                if (error != nullptr) *error = "目标文件无法写入";
                return false;
            }
            output.write(content.data(), static_cast<std::streamsize>(content.size()));
            output.flush();
            if (!output) {
                if (error != nullptr) *error = "写入失败";
                return false;
            }
            setTransientMessage("Agent 已写入文件（未在编辑器中打开）");
            return true;
            };
            const DWORD uiThread = ::GetWindowThreadProcessId(hwnd(), nullptr);
            if (::GetCurrentThreadId() == uiThread) return compute();
            auto promise = std::make_shared<std::promise<bool>>();
            std::future<bool> future = promise->get_future();
            queueUiTask([compute, promise]() { promise->set_value(compute()); });
            if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
                if (error != nullptr) *error = "应用写入超时";
                return false;
            }
            return future.get();
        };

        // terminal/create: trusted executable + ProcessRunner (no shell).
        // v1.4.1 (RAC-75): returns the bounded stdout+stderr tail and exit code
        // so AcpClient can answer terminal/output + terminal/wait_for_exit.
        host.runTerminal = [this](const std::string& command,
                                  const std::vector<std::string>& arguments,
                                  const std::string& cwd, std::string* output,
                                  int* exitCode, std::string* error) -> bool {
            if (services_ == nullptr) {
                if (error != nullptr) *error = "服务未就绪";
                return false;
            }
            // Build a live policy over the same app paths/workspace so the agent
            // can never launch an L3 executable through this path.
            npide::ToolchainTrustPolicy policy(npide::ToolchainTrustPolicy::buildContext(
                services_->paths, {npide::path::PathToUtf8(workspaceRoot_)}));
            const npide::TrustVerdict verdict = policy.classify(command);
            if (!verdict.executionAllowed) {
                if (error != nullptr) {
                    *error = std::string("终端可执行文件被信任策略拒绝 (") +
                             npide::ToString(verdict.level) + "): " + verdict.reason;
                }
                return false;
            }
            std::filesystem::path resolvedCwd;
            if (!npide::acp::ResolveWorkspacePath(workspaceRoot_, cwd, &resolvedCwd, error)) {
                return false;
            }
            npide::ProcessOptions options;
            options.executable = command;
            options.arguments = arguments;
            options.workingDirectory = npide::path::PathToUtf8(resolvedCwd);
            options.inheritParentEnvironment = true;
            options.captureStdout = true;
            options.captureStderr = true;
            options.hideWindow = true;
            options.requireJobObject = true;
            options.timeoutMs = 120'000;
            options.memoryLimitMb = npide::limits::kJobMemoryLimitMb;
            const npide::ProcessResult result = npide::ProcessRunner::run(options);
            if (!result.started) {
                if (error != nullptr) {
                    *error = result.error.empty() ? "终端命令启动失败" : result.error;
                }
                return false;
            }
            if (exitCode != nullptr) *exitCode = static_cast<int>(result.exitCode);
            if (output != nullptr) {
                // Keep the tail bounded (256 KB) and valid UTF-8; the ACP client
                // applies its own ring-buffer limit on top.
                *output = npide::ui::AgentPanel::BoundTerminalOutput(
                    result.stdoutBytes + result.stderrBytes, 256u * 1024u);
            }
            setTransientMessage(result.exitCode == 0
                                    ? "Agent 终端命令已执行"
                                    : ("Agent 终端命令退出码 " +
                                       std::to_string(result.exitCode)));
            return true;
        };

        // v1.4.1 (ACP-R10-02 / RAC-75): rebuild the trust policy from the *current*
        // workspace root on every launch/query. The old code built it once when
        // the panel was created, so switching folders kept a stale policy.
        // v1.4.2 (ACP-R11-01 / SR-27): return shared ownership instead of a raw
        // get(). AgentPanel copies the shared_ptr into AcpClientOptions, which the
        // async connectThread captures by value, so the policy can never dangle
        // when the workspace is switched (and rebuilt) mid-handshake.
        host.trustPolicy = [this]() -> std::shared_ptr<const npide::ToolchainTrustPolicy> {
            acpTrustPolicy_ = std::make_shared<npide::ToolchainTrustPolicy>(
                npide::ToolchainTrustPolicy::buildContext(
                    services_->paths, {npide::path::PathToUtf8(workspaceRoot_)}));
            return acpTrustPolicy_;
        };
        host.workspaceRoot = [this]() {
            return npide::path::PathToUtf8(workspaceRoot_);
        };
        host.pickExecutable = [this]() -> std::string {
            const std::string picked = ShowAgentProgramDialog(hwnd());
            if (!picked.empty()) return picked;
            std::filesystem::path fallback;
            if (!ShowOpenFileDialog(hwnd(), &fallback) || fallback.empty()) return {};
            return npide::path::PathToUtf8(fallback);
        };
        host.invalidate = [this]() { invalidateAll(); };

        // v1.4.1 (AGENT-R10-01 / BR-87): quick settings are persisted under the
        // config.json "acp" node through AppSettings::SaveTo; discovery stays
        // local-only (AcpDiscovery never touches the network).
        host.loadAcpSettings = [this]() -> npide::AcpSettings {
            return services_ != nullptr ? services_->settings.acp : npide::AcpSettings{};
        };
        host.saveAcpSettings = [this](const npide::AcpSettings& acp) {
            if (services_ == nullptr) return;
            services_->settings.acp = acp;
            if (services_->config == nullptr) return;
            services_->settings.SaveTo(*services_->config);
            std::string saveError;
            services_->config->save(&saveError);
        };
        host.discoverProfiles = [this]() -> std::vector<npide::acp::AcpAgentProfile> {
            if (services_ == nullptr) return std::vector<npide::acp::AcpAgentProfile>{};
            return npide::acp::DiscoverAcpAgents(services_->paths.baseDir, workspaceRoot_,
                                                 services_->settings.acp,
                                                 services_->settings.acp.autoDiscover);
        };
        // ThemeManager tokens (5 built-ins incl. High Contrast) drive the dock.
        host.theme = [this]() -> const Theme* { return &theme_.theme(); };

        agentPanel_->bindHost(std::move(host), &fonts_);
        agentPanel_->setCommands(&commands_);
    }
    agentPanel_->toggle();
    invalidateAll();
}

}  // namespace npide::ui
