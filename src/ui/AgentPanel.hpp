// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01): ACP agent conversation dock (mode A).
//
// The panel is a self-contained overlay card docked to the right edge of the
// editor workspace. MainWindow forwards paint/mouse/keyboard while visible()
// is true; the ACP transport (AcpClient) runs on its own thread and every
// streamed `session/update` is rendered here:
//   * streamed agent/thought message chunks and tool-call blocks,
//   * a cancel button while a prompt is in flight,
//   * a trusted-agent launch entry (executable + command line, ToolchainTrust
//     enforced by AcpClient::start),
//   * the fs/write_text_file permission card: red/green diff preview, default
//     focus on 取消, and an approved write applied by the host as ONE undo group.
//
// The diff model + labels are pure functions so the behaviour can be unit tested
// without a D2D device; the panel itself owns no Win32 window.
#pragma once

#include <windows.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "ui/UiTypes.hpp"

namespace npide::acp {
struct AcpClientOptions;
struct AcpWriteRequest;
struct AcpPermissionDecision;
}  // namespace npide::acp

namespace npide::ui {

class MainWindow;
class D2DContext;
class CommandController;
class FontManager;

enum class AgentMessageRole : std::uint8_t {
    User = 0,
    Agent,
    Thought,
    Tool,
    System,
};

// One rendered entry of the conversation stream.
struct AgentMessageModel {
    AgentMessageRole role = AgentMessageRole::Agent;
    std::string text;
    std::string toolCallId;  // role == Tool
    std::string toolTitle;   // role == Tool
    std::string toolStatus;  // "pending" / "in_progress" / "completed" / "failed"
    bool streaming = false;
};

// One line of the red/green permission diff preview.
struct AgentDiffLine {
    enum class Kind : std::uint8_t { Context = 0, Removed, Added };
    Kind kind = Kind::Context;
    std::string text;
};

// Host (MainWindow) services the panel needs. All callbacks run on the UI
// thread except readTextFile/requestWritePermission which may be invoked from
// the ACP transport thread (readTextFile must therefore only touch documents
// through the host's own locking contract).
struct AgentPanelHost {
    // Preferred: the editor's unsaved live buffer; falls back to disk.
    std::function<std::optional<std::string>(const std::string& path, std::string* error)>
        readTextFile;
    // Applies an approved fs/write_text_file as ONE undo group.
    std::function<bool(const std::string& path, const std::string& content,
                       std::string* error)>
        applyWrite;
    // Trusted terminal execution (ProcessRunner, no shell). Empty -> deny.
    std::function<bool(const std::string& command,
                       const std::vector<std::string>& arguments,
                       const std::string& cwd, std::string* error)>
        runTerminal;
    // Live ToolchainTrustPolicy* (returned as void* to keep this header UI-only).
    std::function<void*()> trustPolicy;
    std::function<std::string()> workspaceRoot;
    // Optional native "choose agent executable" picker.
    std::function<std::string()> pickExecutable;
    // Repaint request (thread-safe; the host implements it with InvalidateRect).
    std::function<void()> invalidate;
};

class AgentPanel {
public:
    explicit AgentPanel(MainWindow* owner);
    ~AgentPanel();

    AgentPanel(const AgentPanel&) = delete;
    AgentPanel& operator=(const AgentPanel&) = delete;

    // Called once by MainWindowAcpWiring.cpp::toggleAgentPanel().
    void bindHost(AgentPanelHost host, FontManager* fonts);
    // Optional: shortcut text for the header hint (rebindable Ctrl+Shift+A).
    void setCommands(CommandController* commands);

    void show();
    void hide();
    void toggle();
    bool visible() const;

    void paint(D2DContext& context, const RectF& bounds);
    bool onMouseDown(PointF point, MouseButton button);
    bool onMouseUp(PointF point, MouseButton button);
    bool onMouseMove(PointF point);
    bool onMouseWheel(PointF point, float delta);
    bool onKeyDown(WPARAM virtualKey);
    // v1.4.0: lead forwards WM_CHAR here for the prompt/executable fields.
    void onChar(wchar_t character);

    // ---- pure, UI-free model helpers (unit-testable) -------------------
    // Line diff for the permission card: common prefix/suffix trimmed, the
    // removed lines are red and the added lines green (bounded to maxLines).
    static std::vector<AgentDiffLine> BuildDiffPreview(const std::string& oldText,
                                                       const std::string& newText,
                                                       std::size_t maxLines = 40);
    // "拒绝" must be the default focus of a permission request (SB-D01/USV-10).
    static bool DefaultPermissionFocusAccepts() { return false; }

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace npide::ui
