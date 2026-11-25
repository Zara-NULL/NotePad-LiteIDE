// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01): ACP agent conversation dock implementation.
//
// Layout: a self-contained card docked to the right edge of the editor area.
// No Win32 window is created: MainWindow paints the card and forwards input
// while visible(). The ACP transport (AcpClient) runs on worker threads; every
// mutation of the shared conversation state takes Impl::mutex and then asks the
// host to invalidate (InvalidateRect is safe to call cross-thread).
#include "ui/AgentPanel.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "acp/AcpClient.hpp"
#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "security/ToolchainTrustPolicy.hpp"
#include "ui/CommandController.hpp"
#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/MainWindow.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

// ---------------------------------------------------------------- palette

struct AgentPalette {
    D2D1_COLOR_F card = ColorHex(0xF7F8FA);
    D2D1_COLOR_F cardBorder = ColorHex(0xD5D9E0);
    D2D1_COLOR_F header = ColorHex(0xEFE6D8);
    D2D1_COLOR_F foreground = ColorHex(0x1F2328);
    D2D1_COLOR_F muted = ColorHex(0x5B6472);
    D2D1_COLOR_F accent = ColorHex(0x1D6FE8);
    D2D1_COLOR_F accentText = ColorHex(0xFFFFFF);
    D2D1_COLOR_F field = ColorHex(0xFFFFFF);
    D2D1_COLOR_F fieldBorder = ColorHex(0xC9CED6);
    D2D1_COLOR_F button = ColorHex(0xE9ECF1);
    D2D1_COLOR_F buttonHover = ColorHex(0xDDE2EA);
    D2D1_COLOR_F danger = ColorHex(0xC62828);
    D2D1_COLOR_F success = ColorHex(0x1B7F3B);
    D2D1_COLOR_F warning = ColorHex(0xA05E00);
    D2D1_COLOR_F removedLine = ColorHex(0xC62828, 0.14f);
    D2D1_COLOR_F addedLine = ColorHex(0x1B7F3B, 0.14f);
    D2D1_COLOR_F codeBackground = ColorHex(0xF2F4F7);
};

AgentPalette MakePalette() {
    AgentPalette palette;
    if (ThemeManager::systemUsesDarkTheme()) {
        palette.card = ColorHex(0x20242B);
        palette.cardBorder = ColorHex(0x3A414C);
        palette.header = ColorHex(0x2A3039);
        palette.foreground = ColorHex(0xE8EAED);
        palette.muted = ColorHex(0x9AA3AF);
        palette.accent = ColorHex(0x4C9AFF);
        palette.field = ColorHex(0x1A1E24);
        palette.fieldBorder = ColorHex(0x3A414C);
        palette.button = ColorHex(0x2C323B);
        palette.buttonHover = ColorHex(0x38404B);
        palette.danger = ColorHex(0xF87171);
        palette.success = ColorHex(0x4ADE80);
        palette.warning = ColorHex(0xFBBF24);
        palette.removedLine = ColorHex(0xF87171, 0.20f);
        palette.addedLine = ColorHex(0x4ADE80, 0.18f);
        palette.codeBackground = ColorHex(0x171A20);
    }
    return palette;
}

std::string TrimAscii(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
                           text[begin] == '\n')) {
        ++begin;
    }
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                           text[end - 1] == '\r' || text[end - 1] == '\n')) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

std::vector<std::string> SplitArguments(std::string_view text) {
    std::vector<std::string> arguments;
    std::string current;
    bool quoted = false;
    for (const char ch : text) {
        if (ch == '"') {
            quoted = !quoted;
            continue;
        }
        if (!quoted && (ch == ' ' || ch == '\t')) {
            if (!current.empty()) arguments.push_back(current);
            current.clear();
            continue;
        }
        current.push_back(ch);
    }
    if (!current.empty()) arguments.push_back(current);
    return arguments;
}

std::vector<std::string> SplitLines(std::string_view text) {
    std::vector<std::string> lines;
    std::string current;
    for (const char ch : text) {
        if (ch == '\n') {
            lines.push_back(current);
            current.clear();
            continue;
        }
        if (ch == '\r') continue;
        current.push_back(ch);
    }
    lines.push_back(current);
    return lines;
}

void AppendUtf8(std::string& target, wchar_t character) {
    if (character < 0x20 && character != '\t') return;
    if (character > 0xFFFF) return;  // UI input is BMP; surrogate halves are ignored
    const int required =
        ::WideCharToMultiByte(CP_UTF8, 0, &character, 1, nullptr, 0, nullptr, nullptr);
    if (required <= 0) return;
    std::string encoded(static_cast<std::size_t>(required), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, &character, 1, encoded.data(), required, nullptr, nullptr);
    target += encoded;
}

void PopCodePoint(std::string& text) {
    if (text.empty()) return;
    std::size_t index = text.size() - 1;
    while (index > 0 && (static_cast<unsigned char>(text[index]) & 0xC0) == 0x80) --index;
    text.erase(index);
}

const char* RoleLabel(AgentMessageRole role) {
    switch (role) {
        case AgentMessageRole::User:
            return "你";
        case AgentMessageRole::Agent:
            return "Agent";
        case AgentMessageRole::Thought:
            return "思考";
        case AgentMessageRole::Tool:
            return "工具";
        case AgentMessageRole::System:
            return "系统";
    }
    return "";
}

D2D1_COLOR_F RoleColor(const AgentPalette& palette, AgentMessageRole role) {
    switch (role) {
        case AgentMessageRole::User:
            return palette.muted;
        case AgentMessageRole::Agent:
            return palette.accent;
        case AgentMessageRole::Thought:
            return palette.warning;
        case AgentMessageRole::Tool:
            return palette.success;
        case AgentMessageRole::System:
            return palette.danger;
    }
    return palette.foreground;
}

constexpr float kPadding = 12.0f;
constexpr float kLineHeight = 18.0f;
constexpr float kRoleLabelHeight = 16.0f;

float EstimateWrappedLines(std::string_view text, float width) {
    if (width <= 8.0f) return 1.0f;
    const float glyph = 6.6f;
    const int columns = std::max(8, static_cast<int>(width / glyph));
    const std::vector<std::string> lines = SplitLines(text);
    int wrapped = 0;
    for (const std::string& line : lines) {
        const int units = std::max(1, static_cast<int>(line.size()));
        wrapped += (units + columns - 1) / columns;
    }
    return static_cast<float>(std::max(1, wrapped));
}

}  // namespace

// ---------------------------------------------------------------- pure model

std::vector<AgentDiffLine> AgentPanel::BuildDiffPreview(const std::string& oldText,
                                                        const std::string& newText,
                                                        std::size_t maxLines) {
    const std::vector<std::string> oldLines = SplitLines(oldText);
    const std::vector<std::string> newLines = SplitLines(newText);
    // Trim the common prefix.
    std::size_t prefix = 0;
    while (prefix < oldLines.size() && prefix < newLines.size() &&
           oldLines[prefix] == newLines[prefix]) {
        ++prefix;
    }
    // Trim the common suffix.
    std::size_t suffix = 0;
    while (suffix < oldLines.size() - prefix && suffix < newLines.size() - prefix &&
           oldLines[oldLines.size() - 1 - suffix] == newLines[newLines.size() - 1 - suffix]) {
        ++suffix;
    }
    std::vector<AgentDiffLine> diff;
    const std::size_t removedCount = oldLines.size() - prefix - suffix;
    const std::size_t addedCount = newLines.size() - prefix - suffix;
    // A little context helps the reviewer, but the card stays bounded.
    const std::size_t context = (removedCount + addedCount <= 6 && prefix > 0) ? 1 : 0;
    if (context > 0 && prefix > 0) {
        diff.push_back(AgentDiffLine{AgentDiffLine::Kind::Context, oldLines[prefix - 1]});
    }
    for (std::size_t i = 0; i < removedCount; ++i) {
        diff.push_back(AgentDiffLine{AgentDiffLine::Kind::Removed, oldLines[prefix + i]});
    }
    for (std::size_t i = 0; i < addedCount; ++i) {
        diff.push_back(AgentDiffLine{AgentDiffLine::Kind::Added, newLines[prefix + i]});
    }
    if (context > 0 && suffix > 0) {
        diff.push_back(
            AgentDiffLine{AgentDiffLine::Kind::Context, oldLines[oldLines.size() - suffix]});
    }
    if (diff.empty()) {
        diff.push_back(AgentDiffLine{AgentDiffLine::Kind::Context, "(内容无变化)"});
    }
    if (diff.size() > maxLines) diff.resize(maxLines);
    return diff;
}

// ---------------------------------------------------------------- implementation

struct AgentPanel::Impl {
    MainWindow* owner = nullptr;
    AgentPanelHost host;
    CommandController* commands = nullptr;
    FontManager* fonts = nullptr;
    bool visible = false;

    std::shared_ptr<npide::acp::AcpClient> client;
    std::thread connectThread;
    std::thread promptThread;
    std::atomic<bool> connecting{false};
    std::atomic<bool> ready{false};
    std::atomic<bool> promptInFlight{false};
    std::atomic<bool> shuttingDown{false};

    std::string agentProgram;
    std::string agentArguments;
    std::string promptText;
    int focusedField = 0;  // 0 prompt, 1 executable, 2 arguments
    std::string statusMessage = "输入 ACP Agent 可执行文件后启动会话";

    mutable std::mutex mutex;
    std::vector<AgentMessageModel> messages;
    float scrollOffset = 0.0f;
    float contentHeight = 0.0f;
    float viewportHeight = 0.0f;
    bool scrollToBottom = false;

    // fs/write_text_file permission card.
    bool permissionVisible = false;
    npide::acp::AcpWriteRequest pendingWrite;
    std::vector<AgentDiffLine> pendingDiff;
    bool permissionFocusApprove = AgentPanel::DefaultPermissionFocusAccepts();
    bool permissionDecided = false;
    npide::acp::AcpPermissionDecision permissionDecision;
    std::condition_variable permissionCv;

    // Geometry (computed by paint, consumed by hit testing).
    RectF cardRect{};
    RectF headerRect{};
    RectF closeRect{};
    RectF launchRect{};
    RectF browseRect{};
    RectF programRect{};
    RectF argsRect{};
    RectF disconnectRect{};
    RectF messagesRect{};
    RectF inputRect{};
    RectF sendRect{};
    RectF cancelRect{};
    RectF permissionRect{};
    RectF approveRect{};
    RectF rejectRect{};
    int hoverKind = 0;

    ~Impl() {
        shuttingDown.store(true);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (permissionVisible) {
                permissionDecided = true;
                permissionDecision = npide::acp::AcpPermissionDecision{};
                permissionCv.notify_all();
            }
        }
        if (client) client->stop();
        if (connectThread.joinable()) connectThread.join();
        if (promptThread.joinable()) promptThread.join();
    }

    void Invalidate() {
        if (host.invalidate) {
            host.invalidate();
        } else if (owner != nullptr && owner->hwnd() != nullptr) {
            ::InvalidateRect(owner->hwnd(), nullptr, FALSE);
        }
    }

    // ---- conversation state -------------------------------------------

    void AddMessage(AgentMessageRole role, std::string text, std::string toolTitle = {},
                    std::string toolStatus = {}, std::string toolCallId = {}) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            AgentMessageModel message;
            message.role = role;
            message.text = std::move(text);
            message.toolTitle = std::move(toolTitle);
            message.toolStatus = std::move(toolStatus);
            message.toolCallId = std::move(toolCallId);
            messages.push_back(std::move(message));
            scrollToBottom = true;
        }
        Invalidate();
    }

    void AppendStream(AgentMessageRole role, const std::string& chunk) {
        if (chunk.empty()) return;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!messages.empty() && messages.back().role == role && messages.back().streaming) {
                messages.back().text += chunk;
            } else {
                AgentMessageModel message;
                message.role = role;
                message.text = chunk;
                message.streaming = true;
                messages.push_back(std::move(message));
            }
            scrollToBottom = true;
        }
        Invalidate();
    }

    void CloseStreamingMessages() {
        std::lock_guard<std::mutex> lock(mutex);
        for (AgentMessageModel& message : messages) message.streaming = false;
    }

    void SetStatus(std::string status) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            statusMessage = std::move(status);
        }
        Invalidate();
    }

    // ---- ACP callbacks ------------------------------------------------

    npide::acp::AcpPermissionDecision RequestWritePermission(
        const npide::acp::AcpWriteRequest& request) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            pendingWrite = request;
            pendingDiff = AgentPanel::BuildDiffPreview(request.oldContent, request.content);
            permissionVisible = true;
            permissionFocusApprove = AgentPanel::DefaultPermissionFocusAccepts();
            permissionDecided = false;
            permissionDecision = npide::acp::AcpPermissionDecision{};
        }
        Invalidate();
        std::unique_lock<std::mutex> lock(mutex);
        permissionCv.wait_for(lock, std::chrono::minutes(10), [this]() {
            return permissionDecided || shuttingDown.load();
        });
        npide::acp::AcpPermissionDecision decision =
            permissionDecided ? permissionDecision : npide::acp::AcpPermissionDecision{};
        permissionVisible = false;
        pendingDiff.clear();
        lock.unlock();
        Invalidate();
        return decision;
    }

    void HandleSessionUpdate(const nlohmann::json& params) {
        const nlohmann::json update =
            params.contains("update") && params["update"].is_object() ? params["update"]
                                                                       : params;
        const std::string kind =
            update.contains("sessionUpdate") && update["sessionUpdate"].is_string()
                ? update["sessionUpdate"].get<std::string>()
                : std::string();
        if (kind == "agent_message_chunk" || kind == "agent_thought_chunk") {
            std::string text;
            if (update.contains("content") && update["content"].is_object() &&
                update["content"].contains("text") &&
                update["content"]["text"].is_string()) {
                text = update["content"]["text"].get<std::string>();
            }
            AppendStream(kind == "agent_thought_chunk" ? AgentMessageRole::Thought
                                                       : AgentMessageRole::Agent,
                         text);
            return;
        }
        if (kind == "tool_call") {
            const std::string toolCallId = update.value("toolCallId", "");
            const std::string title = update.value("title", update.value("kind", "工具调用"));
            const std::string status = update.value("status", "pending");
            AddMessage(AgentMessageRole::Tool, title, title, status, toolCallId);
            return;
        }
        if (kind == "tool_call_update") {
            const std::string toolCallId = update.value("toolCallId", "");
            const std::string status = update.value("status", "");
            std::lock_guard<std::mutex> lock(mutex);
            for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
                if (it->role != AgentMessageRole::Tool) continue;
                if (!toolCallId.empty() && it->toolCallId != toolCallId) continue;
                if (!status.empty()) it->toolStatus = status;
                if (update.contains("title") && update["title"].is_string()) {
                    it->toolTitle = update["title"].get<std::string>();
                }
                break;
            }
        }
    }

    npide::acp::AcpClientCallbacks BuildCallbacks() {
        npide::acp::AcpClientCallbacks callbacks;
        callbacks.readTextFile = [this](const std::string& path, std::string* error) {
            if (!host.readTextFile) {
                if (error != nullptr) *error = "host does not expose the editor buffer";
                return std::optional<std::string>();
            }
            return host.readTextFile(path, error);
        };
        callbacks.requestWritePermission = [this](const npide::acp::AcpWriteRequest& request) {
            return RequestWritePermission(request);
        };
        callbacks.createTerminal = [this](const npide::acp::AcpTerminalRequest& request,
                                          std::string* error) {
            if (!host.runTerminal) {
                if (error != nullptr) *error = "terminal execution is not enabled";
                return false;
            }
            return host.runTerminal(request.command, request.arguments, request.cwd, error);
        };
        callbacks.onSessionUpdate = [this](const nlohmann::json& update) {
            HandleSessionUpdate(update);
        };
        callbacks.onProtocolError = [this](const std::string& error) {
            AddMessage(AgentMessageRole::System, "协议错误: " + error);
        };
        callbacks.onExit = [this](int exitCode, bool cancelled) {
            ready.store(false);
            connecting.store(false);
            promptInFlight.store(false);
            CloseStreamingMessages();
            SetStatus(cancelled ? "Agent 已取消" 
                                : ("Agent 已退出 (code " + std::to_string(exitCode) + ")"));
        };
        return callbacks;
    }

    // ---- session lifecycle -------------------------------------------

    void StopSession() {
        if (client) client->stop();
        if (connectThread.joinable()) connectThread.join();
        if (promptThread.joinable()) promptThread.join();
        client.reset();
        connecting.store(false);
        ready.store(false);
        promptInFlight.store(false);
        CloseStreamingMessages();
    }

    void Launch() {
        if (client != nullptr || connecting.load()) return;
        std::string program = TrimAscii(agentProgram);
        if (program.empty() && host.pickExecutable) program = host.pickExecutable();
        if (program.empty()) {
            SetStatus("请选择或输入 ACP Agent 可执行文件（如 Claude Code 的 ACP 入口）");
            return;
        }
        agentProgram = program;
        npide::acp::AcpClientOptions options;
        options.program = program;
        options.arguments = SplitArguments(agentArguments);
        const std::string workspace = host.workspaceRoot ? host.workspaceRoot() : std::string();
        options.workingDirectory = workspace;
        options.workspaceRoot = workspace;
        options.trustPolicy =
            host.trustPolicy ? static_cast<npide::ToolchainTrustPolicy*>(host.trustPolicy())
                             : nullptr;
        options.initializeTimeoutMs = 20'000;
        options.requestTimeoutMs = 30'000;

        auto newClient = std::make_shared<npide::acp::AcpClient>();
        newClient->setCallbacks(BuildCallbacks());
        client = newClient;
        connecting.store(true);
        ready.store(false);
        SetStatus("正在启动并握手 ACP Agent…");
        AddMessage(AgentMessageRole::System, "启动 Agent: " + program);
        // Joining a finished connect thread before reuse keeps the thread object
        // clean; connect never overlaps because client != nullptr gates launch.
        if (connectThread.joinable()) connectThread.join();
        connectThread = std::thread([this, newClient, options]() {
            std::string error;
            if (!newClient->start(options, &error)) {
                connecting.store(false);
                SetStatus("启动失败: " + error);
                AddMessage(AgentMessageRole::System, "启动失败: " + error);
                client.reset();
                return;
            }
            if (!newClient->initialize(&error)) {
                newClient->stop();
                connecting.store(false);
                SetStatus("initialize 失败: " + error);
                AddMessage(AgentMessageRole::System, "initialize 失败: " + error);
                return;
            }
            if (!newClient->newSession(&error)) {
                newClient->stop();
                connecting.store(false);
                SetStatus("session/new 失败: " + error);
                AddMessage(AgentMessageRole::System, "session/new 失败: " + error);
                return;
            }
            connecting.store(false);
            ready.store(true);
            SetStatus("已连接会话 " + newClient->sessionId());
            AddMessage(AgentMessageRole::System, "ACP 会话已就绪");
        });
    }

    void Disconnect() {
        CloseStreamingMessages();
        StopSession();
        SetStatus("已断开 ACP Agent");
        AddMessage(AgentMessageRole::System, "已断开 ACP Agent");
    }

    void SendPrompt() {
        if (!ready.load() || promptInFlight.load() || client == nullptr) return;
        std::string text;
        {
            std::lock_guard<std::mutex> lock(mutex);
            text = TrimAscii(promptText);
            promptText.clear();
        }
        if (text.empty()) return;
        focusedField = 0;
        AddMessage(AgentMessageRole::User, text);
        promptInFlight.store(true);
        SetStatus("等待 Agent 回复…");
        if (promptThread.joinable()) promptThread.join();
        auto activeClient = client;
        promptThread = std::thread([this, activeClient, text]() {
            std::string error;
            const bool ok = activeClient->prompt(text, &error);
            promptInFlight.store(false);
            CloseStreamingMessages();
            if (!ok) {
                SetStatus("提示失败: " + error);
                AddMessage(AgentMessageRole::System, "提示失败: " + error);
            } else {
                SetStatus("回复完成");
            }
        });
    }

    void CancelPrompt() {
        if (client && promptInFlight.load()) {
            std::string error;
            if (!client->cancelPrompt(&error)) SetStatus("取消失败: " + error);
            return;
        }
        Disconnect();
    }

    void DecidePermission(bool approve) {
        npide::acp::AcpWriteRequest write;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!permissionVisible || permissionDecided) return;
            write = pendingWrite;
            npide::acp::AcpPermissionDecision decision;
            if (approve) {
                std::string error;
                if (host.applyWrite && host.applyWrite(write.path, write.content, &error)) {
                    decision.approved = true;
                    decision.undoGroup = true;
                } else {
                    decision.approved = false;
                    decision.error = error.empty() ? "写入被拒绝或应用失败" : error;
                }
            } else {
                decision.approved = false;
                decision.error = "用户拒绝了该写入";
            }
            permissionDecision = decision;
            permissionDecided = true;
        }
        permissionCv.notify_all();
        SetStatus(approve ? "已批准并单步撤销应用" : "已拒绝 Agent 的写入请求");
        Invalidate();
    }

    // ---- layout -------------------------------------------------------

    void Layout(const RectF& bounds) {
        const float width = std::clamp(bounds.width() * 0.42f, 340.0f, 520.0f);
        cardRect = RectF::FromXYWH(std::max(bounds.left, bounds.right - width - 6.0f),
                                   bounds.top + 4.0f, width - 6.0f,
                                   std::max(120.0f, bounds.height() - 8.0f));
        headerRect = RectF::FromXYWH(cardRect.left + kPadding, cardRect.top + 6.0f,
                                     cardRect.width() - kPadding * 2.0f, 30.0f);
        const float closeSize = 22.0f;
        closeRect = RectF::FromXYWH(headerRect.right - closeSize, headerRect.top + 4.0f,
                                    closeSize, closeSize);
        float y = headerRect.bottom + 6.0f;
        launchRect = RectF::FromXYWH(cardRect.left + kPadding, y, 96.0f, 26.0f);
        disconnectRect = RectF::FromXYWH(launchRect.right + 8.0f, y, 84.0f, 26.0f);
        browseRect = RectF::FromXYWH(cardRect.right - kPadding - 64.0f, y, 64.0f, 26.0f);
        programRect = RectF::FromXYWH(launchRect.right + 8.0f, y,
                                      cardRect.right - kPadding - 72.0f - launchRect.right - 8.0f,
                                      26.0f);
        y += 32.0f;
        argsRect = RectF::FromXYWH(cardRect.left + kPadding, y, cardRect.width() - kPadding * 2.0f,
                                   26.0f);
        y += 32.0f;
        const float inputHeight = 32.0f;
        inputRect = RectF::FromXYWH(cardRect.left + kPadding, cardRect.bottom - 10.0f - inputHeight,
                                    cardRect.width() - kPadding * 2.0f - 64.0f, inputHeight);
        sendRect = RectF::FromXYWH(inputRect.right + 6.0f, inputRect.top, 58.0f, inputHeight);
        cancelRect = RectF::FromXYWH(cardRect.right - kPadding - 88.0f, inputRect.top - 32.0f,
                                     88.0f, 26.0f);
        // v1.4.0 (UI-R9-02): reserve the status row (18 DIP) between the connection
        // fields and the conversation list.
        const float messagesTop = y + 22.0f;
        const float messagesBottom = inputRect.top - 6.0f;
        messagesRect = RectF::FromLTRB(cardRect.left + kPadding, messagesTop,
                                       cardRect.right - kPadding, messagesBottom);
        viewportHeight = std::max(0.0f, messagesRect.height());

        // Permission dialog floats above the message area.
        const float cardWidth = std::min(messagesRect.width() - 8.0f, 460.0f);
        const float visibleDiffLines =
            std::min<float>(static_cast<float>(pendingDiff.size()), 9.0f);
        const float permissionHeight = 44.0f + visibleDiffLines * kLineHeight + 42.0f;
        permissionRect = RectF::FromXYWH(messagesRect.center().x - cardWidth * 0.5f,
                                         std::min(messagesRect.bottom - permissionHeight,
                                                  messagesRect.top + 20.0f),
                                         cardWidth, permissionHeight);
        approveRect = RectF::FromXYWH(permissionRect.right - kPadding - 132.0f,
                                      permissionRect.bottom - 36.0f, 132.0f, 28.0f);
        rejectRect = RectF::FromXYWH(approveRect.left - 6.0f - 96.0f,
                                     permissionRect.bottom - 36.0f, 96.0f, 28.0f);
    }

    float MessageHeight(const AgentMessageModel& message, float width) const {
        if (message.role == AgentMessageRole::Tool) {
            return 46.0f;
        }
        return kRoleLabelHeight + 6.0f +
               EstimateWrappedLines(message.text, width - 8.0f) * kLineHeight + 8.0f;
    }
};

// ---------------------------------------------------------------- panel API

AgentPanel::AgentPanel(MainWindow* owner) : impl_(std::make_shared<Impl>()) {
    impl_->owner = owner;
}

AgentPanel::~AgentPanel() { impl_->shuttingDown.store(true); }

void AgentPanel::bindHost(AgentPanelHost host, FontManager* fonts) {
    impl_->host = std::move(host);
    impl_->fonts = fonts;
}

void AgentPanel::setCommands(CommandController* commands) { impl_->commands = commands; }

void AgentPanel::show() {
    impl_->visible = true;
    impl_->Invalidate();
}

void AgentPanel::hide() {
    impl_->visible = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->permissionVisible) {
            impl_->permissionDecided = true;
            impl_->permissionDecision = npide::acp::AcpPermissionDecision{};
            impl_->permissionCv.notify_all();
        }
    }
    impl_->StopSession();
    impl_->Invalidate();
}

void AgentPanel::toggle() {
    if (impl_->visible) {
        hide();
    } else {
        show();
    }
}

bool AgentPanel::visible() const { return impl_->visible; }

void AgentPanel::paint(D2DContext& context, const RectF& bounds) {
    if (!impl_->visible || impl_->fonts == nullptr || bounds.empty()) return;
    Impl& impl = *impl_;
    impl.Layout(bounds);
    const AgentPalette palette = MakePalette();
    FontManager& fonts = *impl.fonts;

    context.fillRoundedRect(impl.cardRect, 10.0f, palette.card);
    context.strokeRoundedRect(impl.cardRect.inset(0.5f), 10.0f, palette.cardBorder, 1.0f);
    context.pushClip(impl.cardRect);

    // ---- header ----
    context.drawText("Agent 助手", fonts.uiBold(), impl.headerRect, palette.foreground,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
    {
        std::string hint = "Ctrl+Shift+A";
        if (impl.commands != nullptr) {
            const std::wstring shortcut =
                impl.commands->shortcutText(Command::ToggleAgentPanel);
            if (!shortcut.empty()) hint = npide::Utf16ToUtf8(shortcut);
        }
        const RectF hintRect = RectF::FromLTRB(impl.headerRect.left + 102.0f,
                                               impl.headerRect.top,
                                               impl.closeRect.left - 6.0f,
                                               impl.headerRect.bottom);
        context.drawText(hint, fonts.uiSmall(), hintRect, palette.muted,
                         DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                         false, true);
    }
    // close "x"
    context.fillRoundedRect(impl.closeRect, 5.0f,
                            impl.hoverKind == 1 ? palette.buttonHover : palette.button);
    context.drawText("\xC3\x97", fonts.ui(), impl.closeRect, palette.foreground,
                     DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);

    // ---- connection row ----
    const bool connected = impl.ready.load() || (impl.client != nullptr &&
                                                  !impl.connecting.load() &&
                                                  !impl.ready.load() && impl.client->running());
    const auto drawButton = [&](const RectF& rect, std::string_view label, bool primary,
                                bool hovered, bool focused) {
        if (focused) context.strokeRoundedRect(rect.inset(-1.5f), 6.0f, palette.accent, 2.0f);
        context.fillRoundedRect(rect, 5.0f,
                                primary ? palette.accent
                                        : (hovered ? palette.buttonHover : palette.button));
        context.drawText(label, fonts.uiSmall(), rect,
                         primary ? palette.accentText : palette.foreground,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                         false, true);
    };
    if (!connected) {
        drawButton(impl.launchRect, impl.connecting.load() ? "连接中…" : "启动 Agent", true,
                   impl.hoverKind == 2, false);
        context.fillRoundedRect(impl.programRect, 5.0f, palette.field);
        context.strokeRoundedRect(impl.programRect, 5.0f,
                                  impl.focusedField == 1 ? palette.accent : palette.fieldBorder,
                                  impl.focusedField == 1 ? 1.6f : 1.0f);
        context.drawTextEllipsis(
            impl.agentProgram.empty() ? std::string_view("Agent 可执行文件路径…")
                                      : std::string_view(impl.agentProgram),
            fonts.uiSmall(), impl.programRect.inset(6.0f, 0.0f), palette.foreground,
            DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        drawButton(impl.browseRect, "浏览…", false, impl.hoverKind == 3, false);
        context.fillRoundedRect(impl.argsRect, 5.0f, palette.field);
        context.strokeRoundedRect(impl.argsRect, 5.0f,
                                  impl.focusedField == 2 ? palette.accent : palette.fieldBorder,
                                  impl.focusedField == 2 ? 1.6f : 1.0f);
        context.drawTextEllipsis(
            impl.agentArguments.empty() ? std::string_view("启动参数（可选，ACP 入口参数）…")
                                        : std::string_view(impl.agentArguments),
            fonts.uiSmall(), impl.argsRect.inset(6.0f, 0.0f), palette.foreground,
            DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    } else {
        context.drawTextEllipsis("会话: " + impl.client->sessionId(), fonts.uiSmall(),
                                 impl.programRect, palette.success,
                                 DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        drawButton(impl.disconnectRect, "断开", false, impl.hoverKind == 2, false);
    }
    {
        std::string status;
        bool promptBusy = false;
        {
            std::lock_guard<std::mutex> lock(impl.mutex);
            status = impl.statusMessage;
            promptBusy = impl.promptInFlight.load();
        }
        // v1.4.0 (UI-R9-02): the status line used to be painted *inside* argsRect,
        // so it overlapped the "启动参数" input. Layout reserves a 18 DIP row below
        // the input row for it (messagesRect starts after that row).
        const RectF statusRect = RectF::FromXYWH(impl.argsRect.left, impl.argsRect.bottom + 2.0f,
                                                 impl.argsRect.width(), 18.0f);
        context.drawTextEllipsis(status, fonts.uiSmall(), statusRect, palette.muted,
                                 DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (promptBusy || impl.connecting.load()) {
            drawButton(impl.cancelRect, promptBusy ? "取消" : "停止", false,
                       impl.hoverKind == 5, false);
        }
    }

    // ---- conversation ----
    std::vector<AgentMessageModel> messages;
    bool permissionVisible = false;
    std::vector<AgentDiffLine> diff;
    bool focusApprove = false;
    std::string pendingPath;
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        messages = impl.messages;
        permissionVisible = impl.permissionVisible;
        diff = impl.pendingDiff;
        focusApprove = impl.permissionFocusApprove;
        pendingPath = impl.pendingWrite.path;
    }
    float contentHeight = 0.0f;
    const float messageWidth = impl.messagesRect.width() - 8.0f;
    for (const AgentMessageModel& message : messages) {
        contentHeight += impl.MessageHeight(message, messageWidth);
    }
    impl.contentHeight = contentHeight;
    const float maxScroll = std::max(0.0f, contentHeight - impl.messagesRect.height());
    if (impl.scrollToBottom) {
        impl.scrollOffset = maxScroll;
        impl.scrollToBottom = false;
    }
    impl.scrollOffset = std::clamp(impl.scrollOffset, 0.0f, maxScroll);

    context.fillRoundedRect(impl.messagesRect, 8.0f, palette.codeBackground);
    context.pushClip(impl.messagesRect);
    float y = impl.messagesRect.top + 6.0f - impl.scrollOffset;
    for (const AgentMessageModel& message : messages) {
        const float height = impl.MessageHeight(message, messageWidth);
        const RectF entry = RectF::FromXYWH(impl.messagesRect.left + 4.0f, y,
                                            messageWidth, height);
        if (entry.bottom >= impl.messagesRect.top && entry.top <= impl.messagesRect.bottom) {
            const D2D1_COLOR_F roleColor = RoleColor(palette, message.role);
            if (message.role == AgentMessageRole::Tool) {
                context.fillRoundedRect(entry, 6.0f, palette.card);
                context.strokeRoundedRect(entry, 6.0f, palette.cardBorder, 1.0f);
                context.drawTextEllipsis(message.toolTitle.empty() ? "工具调用"
                                                                   : message.toolTitle,
                                          fonts.uiSmall(),
                                          entry.inset(8.0f, 3.0f).inset(0.0f, 0.0f, 120.0f, 0.0f),
                                          palette.foreground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                          DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                context.drawText(message.toolStatus, fonts.uiSmall(),
                                 RectF::FromLTRB(entry.right - 112.0f, entry.top,
                                                 entry.right - 8.0f, entry.bottom),
                                 roleColor, DWRITE_TEXT_ALIGNMENT_TRAILING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            } else {
                context.drawText(RoleLabel(message.role), fonts.uiSmall(),
                                 RectF::FromXYWH(entry.left, entry.top, entry.width(),
                                                 kRoleLabelHeight),
                                 roleColor, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
                context.drawText(message.text, fonts.ui(),
                                 RectF::FromLTRB(entry.left, entry.top + kRoleLabelHeight + 4.0f,
                                                 entry.right, entry.bottom),
                                 message.role == AgentMessageRole::Thought ? palette.muted
                                                                           : palette.foreground,
                                 DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true, true);
            }
        }
        y += height;
    }
    if (messages.empty()) {
        context.drawText("尚无对话。选择受信 ACP Agent 并发送第一条提示。", fonts.uiSmall(),
                         impl.messagesRect.inset(12.0f), palette.muted,
                         DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true,
                         true);
    }
    context.popClip();

    // ---- input row ----
    context.fillRoundedRect(impl.inputRect, 6.0f, palette.field);
    context.strokeRoundedRect(impl.inputRect, 6.0f,
                              impl.focusedField == 0 ? palette.accent : palette.fieldBorder,
                              impl.focusedField == 0 ? 1.6f : 1.0f);
    {
        std::string text;
        {
            std::lock_guard<std::mutex> lock(impl.mutex);
            text = impl.promptText;
        }
        context.drawTextEllipsis(text.empty() ? std::string_view("向 Agent 发送提示…")
                                              : std::string_view(text),
                                 fonts.ui(), impl.inputRect.inset(8.0f, 0.0f),
                                 palette.foreground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    drawButton(impl.sendRect, "发送", true, impl.hoverKind == 4, false);

    // ---- permission card ----
    if (permissionVisible) {
        context.fillRect(impl.messagesRect, ColorHex(0x000000, 0.20f));
        context.fillRoundedRect(impl.permissionRect, 8.0f, palette.card);
        context.strokeRoundedRect(impl.permissionRect, 8.0f, palette.warning, 1.6f);
        context.drawTextEllipsis("权限请求: Agent 要写入 " +
                                     npide::path::FileName(pendingPath),
                                 fonts.uiBold(),
                                 RectF::FromLTRB(impl.permissionRect.left + kPadding,
                                                 impl.permissionRect.top + 4.0f,
                                                 impl.permissionRect.right - kPadding,
                                                 impl.permissionRect.top + 26.0f),
                                 palette.foreground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        float diffY = impl.permissionRect.top + 30.0f;
        const float diffBottom = impl.rejectRect.top - 6.0f;
        context.pushClip(RectF::FromLTRB(impl.permissionRect.left + kPadding, diffY,
                                         impl.permissionRect.right - kPadding, diffBottom));
        for (const AgentDiffLine& line : diff) {
            if (diffY + kLineHeight > diffBottom + kLineHeight) break;
            const RectF rowRect = RectF::FromXYWH(impl.permissionRect.left + kPadding, diffY,
                                                  impl.permissionRect.width() - kPadding * 2.0f,
                                                  kLineHeight);
            if (line.kind == AgentDiffLine::Kind::Removed) {
                context.fillRect(rowRect, palette.removedLine);
            } else if (line.kind == AgentDiffLine::Kind::Added) {
                context.fillRect(rowRect, palette.addedLine);
            }
            const char prefix = line.kind == AgentDiffLine::Kind::Removed
                                    ? '-'
                                    : (line.kind == AgentDiffLine::Kind::Added ? '+' : ' ');
            context.drawText(std::string(1, prefix) + " " + line.text, fonts.mono(11.0f),
                             rowRect.inset(4.0f, 0.0f),
                             line.kind == AgentDiffLine::Kind::Removed
                                 ? palette.danger
                                 : (line.kind == AgentDiffLine::Kind::Added ? palette.success
                                                                            : palette.foreground),
                             DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            diffY += kLineHeight;
        }
        context.popClip();
        drawButton(impl.rejectRect, "取消 (默认)", false, impl.hoverKind == 7,
                   !focusApprove);
        drawButton(impl.approveRect, "批准并单步应用", true, impl.hoverKind == 6,
                   focusApprove);
    }

    context.popClip();
}

// ---------------------------------------------------------------- input

bool AgentPanel::onMouseMove(PointF point) {
    Impl& impl = *impl_;
    if (!impl.cardRect.contains(point)) {
        if (impl.hoverKind != 0) {
            impl.hoverKind = 0;
            return true;
        }
        return false;
    }
    int kind = 0;
    if (impl.permissionVisible) {
        if (impl.approveRect.contains(point)) kind = 6;
        else if (impl.rejectRect.contains(point)) kind = 7;
    } else if (impl.closeRect.contains(point)) {
        kind = 1;
    } else if (impl.ready.load() && impl.disconnectRect.contains(point)) {
        kind = 2;
    } else if (!impl.ready.load() && impl.launchRect.contains(point)) {
        kind = 2;
    } else if (!impl.ready.load() && impl.browseRect.contains(point)) {
        kind = 3;
    } else if (impl.sendRect.contains(point)) {
        kind = 4;
    } else if (impl.cancelRect.contains(point) &&
               (impl.promptInFlight.load() || impl.connecting.load())) {
        kind = 5;
    }
    if (kind != impl.hoverKind) {
        impl.hoverKind = kind;
        return true;
    }
    return false;
}

bool AgentPanel::onMouseDown(PointF point, MouseButton button) {
    Impl& impl = *impl_;
    if (!impl.visible || !impl.cardRect.contains(point)) return false;
    if (button != MouseButton::Left) return true;  // swallow right/middle over the card
    if (impl.permissionVisible) {
        if (impl.approveRect.contains(point)) {
            impl.DecidePermission(true);
            return true;
        }
        if (impl.rejectRect.contains(point)) {
            impl.DecidePermission(false);
            return true;
        }
        return true;  // modal while a permission request is pending
    }
    if (impl.closeRect.contains(point)) {
        hide();
        return true;
    }
    if (!impl.ready.load() && impl.launchRect.contains(point)) {
        impl.Launch();
        return true;
    }
    if (!impl.ready.load() && impl.browseRect.contains(point)) {
        if (impl.host.pickExecutable) {
            const std::string picked = impl.host.pickExecutable();
            if (!picked.empty()) impl.agentProgram = picked;
            impl.Invalidate();
        }
        return true;
    }
    if (impl.ready.load() && impl.disconnectRect.contains(point)) {
        impl.Disconnect();
        return true;
    }
    if ((impl.promptInFlight.load() || impl.connecting.load()) &&
        impl.cancelRect.contains(point)) {
        impl.CancelPrompt();
        return true;
    }
    if (impl.sendRect.contains(point)) {
        impl.SendPrompt();
        return true;
    }
    if (impl.programRect.contains(point) && !impl.ready.load()) {
        impl.focusedField = 1;
        impl.Invalidate();
        return true;
    }
    if (impl.argsRect.contains(point) && !impl.ready.load()) {
        impl.focusedField = 2;
        impl.Invalidate();
        return true;
    }
    if (impl.inputRect.contains(point)) {
        impl.focusedField = 0;
        impl.Invalidate();
        return true;
    }
    return true;
}

bool AgentPanel::onMouseUp(PointF point, MouseButton) {
    if (!impl_->visible) return false;
    if (impl_->cardRect.contains(point)) {
        impl_->Invalidate();
        return true;
    }
    return false;
}

bool AgentPanel::onMouseWheel(PointF point, float delta) {
    Impl& impl = *impl_;
    if (!impl.visible || !impl.cardRect.contains(point)) return false;
    const float maxScroll = std::max(0.0f, impl.contentHeight - impl.messagesRect.height());
    impl.scrollOffset = std::clamp(impl.scrollOffset - delta * 48.0f, 0.0f, maxScroll);
    impl.Invalidate();
    return true;
}

bool AgentPanel::onKeyDown(WPARAM virtualKey) {
    Impl& impl = *impl_;
    if (!impl.visible) return false;
    if (impl.permissionVisible) {
        if (virtualKey == VK_LEFT) {
            impl.permissionFocusApprove = false;
            impl.Invalidate();
            return true;
        }
        if (virtualKey == VK_RIGHT) {
            impl.permissionFocusApprove = true;
            impl.Invalidate();
            return true;
        }
        if (virtualKey == VK_TAB) {
            impl.permissionFocusApprove = !impl.permissionFocusApprove;
            impl.Invalidate();
            return true;
        }
        if (virtualKey == VK_RETURN) {
            impl.DecidePermission(impl.permissionFocusApprove);
            return true;
        }
        if (virtualKey == VK_ESCAPE) {
            impl.DecidePermission(false);  // Esc = cancel (default deny)
            return true;
        }
        return true;  // modal while a permission request is pending
    }
    if (virtualKey == VK_ESCAPE) {
        hide();
        return true;
    }
    if (virtualKey == VK_RETURN) {
        if (impl.focusedField == 0) {
            impl.SendPrompt();
        } else if (impl.focusedField == 1 || impl.focusedField == 2) {
            impl.Launch();
        }
        return true;
    }
    if (virtualKey == VK_BACK) {
        std::lock_guard<std::mutex> lock(impl.mutex);
        if (impl.focusedField == 0) {
            PopCodePoint(impl.promptText);
        } else if (impl.focusedField == 1) {
            PopCodePoint(impl.agentProgram);
        } else {
            PopCodePoint(impl.agentArguments);
        }
        impl.Invalidate();
        return true;
    }
    if (virtualKey == VK_UP || virtualKey == VK_DOWN || virtualKey == VK_PRIOR ||
        virtualKey == VK_NEXT) {
        const float step = virtualKey == VK_UP || virtualKey == VK_DOWN ? 48.0f : 200.0f;
        const float maxScroll = std::max(0.0f, impl.contentHeight - impl.messagesRect.height());
        const float direction = (virtualKey == VK_UP || virtualKey == VK_PRIOR) ? -1.0f : 1.0f;
        impl.scrollOffset = std::clamp(impl.scrollOffset + direction * step, 0.0f, maxScroll);
        impl.Invalidate();
        return true;
    }
    return false;
}

void AgentPanel::onChar(wchar_t character) {
    Impl& impl = *impl_;
    if (!impl.visible || impl.permissionVisible) return;
    std::lock_guard<std::mutex> lock(impl.mutex);
    if (impl.focusedField == 0) {
        AppendUtf8(impl.promptText, character);
    } else if (impl.focusedField == 1) {
        AppendUtf8(impl.agentProgram, character);
    } else {
        AppendUtf8(impl.agentArguments, character);
    }
    impl.Invalidate();
}

}  // namespace npide::ui
