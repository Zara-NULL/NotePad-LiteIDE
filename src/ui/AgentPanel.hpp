// SPDX-License-Identifier: MIT
// v1.4.1 (AGENT-R10-01 / AGENT-R10-02 / SR-26 / BR-87 / BR-88): ACP agent
// conversation dock (mode A) with a top quick-settings bar, persisted profile
// selection, explicit keyboard/IME focus isolation and a precise DirectWrite
// conversation layout.
//
// The panel is a self-contained overlay card docked to the right edge of the
// editor workspace. MainWindow forwards paint/mouse/keyboard/IME while the
// relevant condition holds:
//   * paint/mouse: visible(),
//   * keyboard + WM_CHAR + WM_IME_*: visible() && focused().
// Everything that must be regression-tested without a D2D device or an HWND
// (profile model, permission mode, lifecycle policy, single-line edit field,
// layout geometry) is a pure function/class in this header.
#pragma once

#include <windows.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "acp/AcpDiscovery.hpp"
#include "security/Limits.hpp"
#include "ui/ThemeManager.hpp"
#include "ui/UiTypes.hpp"

namespace npide {
class ToolchainTrustPolicy;
}  // namespace npide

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

// v1.4.1 (BR-87): permission policy exposed by the quick-settings popover.
enum class AgentPermissionMode : std::uint8_t { Ask = 0, ReadOnly = 1 };

// v1.4.1 (BR-87): one row of the Profile drop-down. Built from the persisted
// `acp.savedProfiles` list plus the locally discovered agents (L1/L2/L3 badge).
struct AgentProfileChoice {
    std::string id;
    std::string name;
    std::string program;
    std::string argumentsText;
    std::string trustLevel;  // "L1" / "L2" / "L3"
    std::string source;      // human-readable origin
    bool saved = false;      // persisted in config.json "acp.savedProfiles"
    // v1.4.2 (BR-94): controlled environment of a persisted profile.
    std::vector<std::string> env;
};

// v1.4.3 (AGENT-R12-01 / SR-30 / RAC-93): environment inherited by ONE launch.
// `matchedProfile` is the `choices` index that was actually honored (-1 when the
// previous selection was stale and had to be dropped); `variables` is exactly
// the sanitized KEY/VALUE list copied verbatim into AcpClientOptions::environment.
struct AgentLaunchEnvironment {
    int matchedProfile = -1;
    std::vector<std::pair<std::string, std::string>> variables;
};

// v1.4.2 (AGENT-R11-02 / BR-95): non-overlapping columns of one Profile
// drop-down row. Extracted as a pure function so the "文字/徽章/来源互不压盖"
// acceptance (RAC-86) is unit-tested without rendering.
struct AgentProfileRowColumns {
    RectF name{};
    RectF badge{};
    RectF source{};
};

// v1.4.2 (AGENT-R11-02 / BR-95): panel-owned ACP crash circuit keyed by the
// agent program. The old per-AcpClient vector was reset whenever Launch()
// created a fresh client, so kAcpCrashCircuitThreshold could never be reached.
// The circuit is persistent for the panel lifetime and can be reset manually
// from the quick-settings popover ("重置熔断").
class AgentCrashCircuit {
public:
    explicit AgentCrashCircuit(
        std::size_t threshold = static_cast<std::size_t>(npide::limits::kAcpCrashCircuitThreshold),
        std::uint32_t windowMs = npide::limits::kAcpCrashCircuitWindowMs)
        : threshold_(threshold == 0 ? 1 : threshold), windowMs_(windowMs) {}

    // Prunes the sliding window, then reports whether the circuit is open.
    bool ShouldBlock(std::string_view program) const;
    // Records one abnormal exit for `program` (pruning first).
    void Record(std::string_view program);
    // Manual "cool down" reset: one program / every program.
    void Reset(std::string_view program);
    void ResetAll();
    std::size_t CrashCount(std::string_view program) const;
    std::size_t threshold() const { return threshold_; }
    std::uint32_t windowMs() const { return windowMs_; }

private:
    void PruneLocked(std::vector<std::chrono::steady_clock::time_point>* times) const;
    std::size_t threshold_;
    std::uint32_t windowMs_;
    mutable std::mutex mutex_;
    // Mutable: the const queries prune the sliding window before answering.
    mutable std::unordered_map<std::string,
                               std::vector<std::chrono::steady_clock::time_point>>
        times_;
};

// v1.4.1 (BR-87): geometry of the dock. Pure so the "no overlap" acceptance
// (RAC-77: 断开/新会话分离, [取消] outside the conversation area) is unit
// tested without rendering. Rects that are not applicable are `empty()`.
struct AgentPanelLayout {
    RectF card{};
    RectF header{};
    RectF close{};
    // Row 1: quick settings bar.
    RectF profile{};
    RectF refresh{};
    RectF settings{};
    RectF saveProfile{};
    RectF deleteProfile{};
    // Inline quick-settings popover (row 1.5, only when expanded).
    RectF quickPanel{};
    RectF permissionAsk{};
    RectF permissionReadOnly{};
    RectF allowTerminal{};
    RectF clearChat{};
    RectF autoDiscover{};
    // v1.4.2 (BR-95): manual "重置熔断" action for the panel crash circuit.
    RectF crashReset{};
    // Row 2: launch fields (not connected) or connected capsule + actions.
    RectF program{};
    RectF browse{};
    RectF launch{};
    RectF args{};
    RectF connectedPill{};
    RectF disconnect{};
    RectF newSession{};
    // Row 3: status/error strip with the stop/cancel action kept outside the
    // conversation list (never erased by the messages background).
    RectF status{};
    RectF cancel{};
    // Conversation + composer.
    RectF messages{};
    RectF input{};
    RectF send{};
};

// v1.4.1 (SR-26 / BR-88): single-line input model. Text is kept in UTF-16 (the
// Win32 / IME native encoding) with a caret + selection in UTF-16 units; Utf8()
// converts the whole buffer in one call so surrogate pairs (emoji / high code
// points) are never split into two invalid UTF-8 sequences. All operations are
// pure and unit-testable; the panel supplies the Win32 clipboard bridge.
class AgentTextField {
public:
    const std::wstring& text() const { return text_; }
    void SetText(std::wstring text);
    void Clear();
    std::string Utf8() const;
    std::size_t caret() const { return caret_; }
    std::size_t selectionBegin() const;
    std::size_t selectionEnd() const;
    bool hasSelection() const;

    // Editing. `Insert`/`Paste` sanitize lone surrogates; `AppendUtf16Unit` is
    // the WM_CHAR path and caches a high surrogate until its low half arrives.
    bool Insert(std::wstring_view utf16);
    void SetCaret(std::size_t index);  // clamped to a code-point boundary
    bool AppendUtf16Unit(wchar_t unit);
    bool Backspace();
    bool DeleteForward();
    bool MoveLeft(bool extend);
    bool MoveRight(bool extend);
    bool Home(bool extend);
    bool End(bool extend);
    bool SelectAll();
    std::wstring SelectedText() const;
    bool Copy(std::wstring* out) const;
    bool Cut(std::wstring* out);
    bool Paste(std::wstring_view utf16);

private:
    bool DeleteSelectionInternal();
    void ClampSelection();

    std::wstring text_;
    std::size_t caret_ = 0;
    std::size_t anchor_ = 0;  // selection anchor; == caret_ when no selection
    wchar_t pendingHighSurrogate_ = 0;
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
    // v1.4.1 (RAC-75 / ACP-R10-02): reports the bounded stdout+stderr tail and
    // an exit code instead of only launching fire-and-forget, so the panel can
    // fill AcpTerminalRequest for terminal/output + terminal/wait_for_exit.
    std::function<bool(const std::string& command,
                       const std::vector<std::string>& arguments, const std::string& cwd,
                       std::string* output, int* exitCode, std::string* error)>
        runTerminal;
    // Live trust policy. v1.4.2 (ACP-R11-01 / SR-27): shared ownership so the
    // asynchronous connectThread keeps the policy alive even when the host
    // rebuilds it after a workspace switch (previously a dangling raw pointer).
    std::function<std::shared_ptr<const npide::ToolchainTrustPolicy>()> trustPolicy;
    std::function<std::string()> workspaceRoot;
    // Optional native "choose agent executable" picker.
    std::function<std::string()> pickExecutable;
    // Repaint request (thread-safe; the host implements it with InvalidateRect).
    std::function<void()> invalidate;

    // ---- v1.4.1 (AGENT-R10-01 / BR-87) quick settings + theme --------------
    // Persisted config.json "acp" node. Missing callbacks -> built-in defaults
    // (nothing is persisted, the panel still works for the session).
    std::function<npide::AcpSettings()> loadAcpSettings;
    std::function<void(const npide::AcpSettings&)> saveAcpSettings;
    // Local-only discovery (acp/AcpDiscovery): saved profiles are merged by the
    // panel; an empty/shared callback simply yields "no discovered agents".
    std::function<std::vector<npide::acp::AcpAgentProfile>()> discoverProfiles;
    // v1.4.3 (RAC-93 evidence, optional): observes the fully resolved launch
    // options on the UI thread right before AcpClient::start(). Null in
    // production; tests use it to assert the inherited environment. It never
    // changes the launch itself.
    std::function<void(const npide::acp::AcpClientOptions&)> launchOptionsObserver;
    // Active ThemeManager tokens (5 built-ins + High Contrast); nullptr when
    // the host has no theme manager -> built-in light tokens.
    std::function<const Theme*()> theme;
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
    // v1.4.1 (BR-87): hiding the dock only hides the view. The ACP session is
    // ended exclusively by Disconnect(), by switching Profile while connected,
    // or by ~AgentPanel().
    void hide();
    void toggle();
    bool visible() const;

    // v1.4.1 (SR-26): explicit keyboard/IME ownership. MainWindow sets this to
    // true when the user clicks inside the card and to false when the user
    // clicks the editor / tab bar / sidebar. `onChar`/`onKeyDown` only consume
    // input while focused.
    void setFocused(bool focused);
    bool focused() const;

    // WM_IME_* bridge (MainWindow routes only when visible() && focused()).
    // `onImeComposition(text, commit)`: commit=true inserts the GCS_RESULTSTR
    // string, false stores the GCS_COMPSTR preview shown at the caret.
    bool onImeStartComposition();
    bool onImeComposition(std::wstring_view text, bool commit);
    bool onImeEndComposition();
    // Caret rectangle of the focused field in DIP (candidate window anchor).
    RectF imeCaretRect() const;

    void paint(D2DContext& context, const RectF& bounds);
    bool onMouseDown(PointF point, MouseButton button);
    bool onMouseUp(PointF point, MouseButton button);
    bool onMouseMove(PointF point);
    bool onMouseWheel(PointF point, float delta);
    bool onKeyDown(WPARAM virtualKey);
    // v1.4.0: lead forwards WM_CHAR here for the prompt/executable fields.
    void onChar(wchar_t character);

    // Current prompt text as UTF-8 (host integration + regression tests).
    std::string promptTextUtf8() const;

    // v1.4.2 (RAC-84 / RAC-85 evidence): injects two demo System messages used
    // by the `--agent-demo-messages` CLI switch for screenshot evidence:
    //   1) a long absolute agent launch path (multi-line wrapped bubble),
    //   2) an abnormal-exit diagnosis carrying exitCode + the sanitized stderr
    //      first cause (EPERM ... cordis.yml).
    // The panel is shown first so the injected entries are visible immediately.
    void showCaptureDemoMessages();
    // Test/evidence accessor: a snapshot of the rendered conversation model.
    std::vector<AgentMessageModel> conversationMessages() const;

    // ---- v1.4.3 (RAC-93 / RAC-96) evidence accessors (no HWND/D2D needed) --
    // Installs the dock geometry paint() would compute so the hit-test paths are
    // unit-testable without rendering; `connected` selects the row-2 variant.
    void installLayoutForTest(const RectF& bounds, bool connected);
    // Currently selected profile index (-1 = none / stale selection dropped).
    int selectedProfileIndexForTest() const;
    // Current executable-path field text (UTF-8).
    std::string programTextUtf8() const;
    // Rewrites the executable path through the exact "program field edited"
    // invalidation a user edit performs (typing / paste / browse / IME commit).
    void setProgramTextForTest(std::wstring_view text);
    // Drives the exact Ctrl+V paste edit path with caller-supplied clipboard
    // text (the unit test never touches the real Win32 clipboard).
    bool pasteFocusedFieldForTest(std::wstring_view text);
    // Selects one Profile drop-down row exactly like a click on that row.
    bool selectProfileForTest(int index);
    // Pre-click focus state captured by the latest field click in onMouseDown(),
    // i.e. whether PlaceCaret() may add back the horizontal scroll offset.
    bool lastCaretClickWasFocusedForTest() const;

    // ---- pure, UI-free model helpers (unit-testable) -------------------
    // Line diff for the permission card: common prefix/suffix trimmed, the
    // removed lines are red and the added lines green (bounded to maxLines).
    static std::vector<AgentDiffLine> BuildDiffPreview(const std::string& oldText,
                                                       const std::string& newText,
                                                       std::size_t maxLines = 40);
    // "拒绝" must be the default focus of a permission request (SB-D01/USV-10).
    static bool DefaultPermissionFocusAccepts() { return false; }

    // v1.4.1 quick-settings model (BR-87).
    static std::string PermissionModeId(AgentPermissionMode mode);
    static AgentPermissionMode PermissionModeFromId(std::string_view id);
    static AgentPermissionMode NextPermissionMode(AgentPermissionMode mode);
    // Saved profiles first (trusted, user-approved), then discovered profiles
    // that do not duplicate a saved one (same program + arguments).
    // v1.4.2 (BR-95): the saved profile badge is no longer hard-coded "L2"; when
    // `policy` is supplied every program is classified for real
    // (L1/L2/L3), otherwise the conservative "L3" fallback is used.
    static std::vector<AgentProfileChoice> BuildProfileChoices(
        const npide::AcpSettings& settings,
        const std::vector<npide::acp::AcpAgentProfile>& discovered,
        const npide::ToolchainTrustPolicy* policy = nullptr);
    // Upserts the current program/arguments/permission into savedProfiles and
    // marks it active. Returns the stable profile id (never empty).
    static std::string SaveCurrentProfile(npide::AcpSettings* settings,
                                          std::string name, std::string program,
                                          std::string argumentsText,
                                          AgentPermissionMode mode);
    static bool DeleteSavedProfile(npide::AcpSettings* settings, std::string_view id);
    // v1.4.3 (AGENT-R12-01 / SR-30 / RAC-93): resolves the environment of ONE
    // launch with a mandatory double factor. A selected profile index is honored
    // only when it is in range AND its program still equals the program being
    // launched (`npide::path::EqualI`); otherwise it is dropped and only an
    // exact (program, argumentsText) saved-profile match may contribute env.
    // Matching by name/id alone is forbidden, so a stale selection can never
    // leak one executable's env into another program.
    static AgentLaunchEnvironment ResolveLaunchEnvironment(
        int selectedProfile, const std::vector<AgentProfileChoice>& choices,
        const std::string& program, const std::string& argumentsText,
        const std::vector<npide::AcpProfileSettings>& savedProfiles);
    // Session-preserving visibility policy (BR-87): only Disconnect / profile
    // switch / destruction may end the ACP session.
    enum class SessionEvent : std::uint8_t { Show, Hide, Disconnect, SwitchProfile };
    static bool EventEndsSession(SessionEvent event);
    // v1.4.3 (AGENT-R12-02 / BR-105 / RAC-96): a single, de-duplicated launch
    // failure text. AcpClient already appends " (exit code N); stderr: <cause>"
    // to a pre-reply failure; these helpers never append a second copy of a
    // marker that is already present, so the chat bubble and the status strip
    // each carry the exit code / stderr first cause exactly once.
    static bool FailureTextHasExitCode(std::string_view text);
    static bool FailureTextHasStderrCause(std::string_view text);
    static std::string ComposeFailureDiagnosis(const std::string& error,
                                               std::optional<int> exitCode,
                                               std::string_view stderrTail);
    static std::string ComposeFailureStatus(const std::string& what,
                                            const std::string& error,
                                            std::optional<int> exitCode);
    // Pure dock geometry; `quickSettingsExpanded` includes the inline popover.
    static AgentPanelLayout ComputeLayout(const RectF& bounds, bool connected,
                                          bool quickSettingsExpanded);
    // v1.4.2 (AGENT-R11-01 / BR-93): composed bubble height from the measured
    // text height (role label + 6 DIP top gap + text + 4 DIP bottom padding, so
    // the next system label never overlaps the wrapped text).
    static float ComposeMessageHeight(float measuredTextHeight);
    // v1.4.2 (AGENT-R11-02 / BR-95): exactly the horizontal scroll DrawField()
    // paints with; PlaceCaret() adds it back so a click on a long path lands on
    // the intended character (<= 1 px drift).
    static float FieldScrollOffset(float caretX, float areaWidth);
    // v1.4.3 (AGENT-R12-02 / BR-105 / RAC-96): the scroll a click must add back.
    // DrawField() only scrolls while the field is focused, so the FIRST click on
    // a long path that is still unfocused is painted at scroll 0 and must map the
    // caret at scroll 0 as well; a click on an already-focused field keeps the
    // scroll-corrected mapping.
    static float ClickCaretScroll(bool fieldWasFocused, float caretX, float areaWidth);
    // Maps a click position expressed in text-run coordinates (already
    // scroll-corrected) to the nearest UTF-16 caret index. `measurePrefixWidth`
    // returns the rendered width of a text prefix (DirectWrite in production).
    static std::size_t CaretIndexForRunX(
        std::wstring_view text, float runX,
        const std::function<float(std::wstring_view)>& measurePrefixWidth);
    // v1.4.2 (AGENT-R11-02 / BR-95): dropdown row columns (name / 30 DIP badge
    // / source) that provably never overlap.
    static AgentProfileRowColumns ProfileRowColumns(const RectF& row);
    // v1.4.1 (RAC-75): bounds a captured terminal output to the tail of at most
    // `limit` bytes, never leaving a truncated UTF-8 lead byte / continuation
    // half at the front. `limit == 0` uses the 256 KB default.
    static std::string BoundTerminalOutput(std::string output, std::size_t limit);

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace npide::ui
