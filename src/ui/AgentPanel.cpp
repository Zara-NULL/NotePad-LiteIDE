// SPDX-License-Identifier: MIT
// v1.4.1 (AGENT-R10-01 / AGENT-R10-02 / SR-26 / BR-87 / BR-88): ACP agent
// conversation dock implementation.
//
// Layout: a self-contained card docked to the right edge of the editor area.
// No Win32 window is created: MainWindow paints the card and forwards input
// while visible() (mouse/paint) or visible() && focused() (keys/char/IME).
// The ACP transport (AcpClient) runs on worker threads; every mutation of the
// shared conversation state takes Impl::mutex and then asks the host to
// invalidate (InvalidateRect is safe to call cross-thread).
//
// v1.4.1 changes (ten-round audit AGENT-R10-01/02):
//   * top quick-settings bar (Profile drop-down + refresh/probe + inline gear
//     popover with permission mode / terminal / auto-discover / clear chat +
//     save/delete preset), persisted through config.json "acp";
//   * connected capsule separated from [断开]/[新会话]; [取消]/[停止] live in a
//     dedicated status strip OUTSIDE messagesRect (never erased by the chat
//     background);
//   * ThemeManager tokens instead of the hard-coded MakePalette();
//   * hide() only hides the view (session survives Esc / Ctrl+Shift+A);
//   * explicit hasFocus_ + single-line edit fields with Win32 clipboard,
//     surrogate-safe WM_CHAR/IME input and precise IDWriteTextLayout wrapping.
#include "ui/AgentPanel.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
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
#include "ui/ModalCard.hpp"

namespace npide::ui {
namespace {

constexpr float kPadding = 12.0f;
constexpr float kLineHeight = 18.0f;
constexpr float kRoleLabelHeight = 16.0f;
constexpr float kRowHeight = 24.0f;
constexpr float kRowGap = 4.0f;
constexpr float kStatusHeight = 20.0f;
constexpr float kQuickPanelHeight = 58.0f;
constexpr float kInputHeight = 32.0f;

// Hover targets (kept as plain ints: the value is only a rendering hint).
enum HoverKind : int {
    kHoverNone = 0,
    kHoverClose,
    kHoverProfile,
    kHoverRefresh,
    kHoverSettings,
    kHoverSaveProfile,
    kHoverDeleteProfile,
    kHoverAsk,
    kHoverReadOnly,
    kHoverTerminal,
    kHoverAutoDiscover,
    kHoverClearChat,
    // v1.4.2 (BR-95): manual reset of the panel crash circuit.
    kHoverCrashReset,
    kHoverLaunch,
    kHoverBrowse,
    kHoverDisconnect,
    kHoverNewSession,
    kHoverCancel,
    kHoverSend,
    kHoverApprove,
    kHoverReject,
    kHoverProfileRow,  // + row index
};

bool IsHighSurrogate(wchar_t ch) { return ch >= 0xD800 && ch <= 0xDBFF; }
bool IsLowSurrogate(wchar_t ch) { return ch >= 0xDC00 && ch <= 0xDFFF; }

void AppendSanitized(std::wstring& target, std::wstring_view source) {
    for (std::size_t index = 0; index < source.size(); ++index) {
        const wchar_t ch = source[index];
        if (IsHighSurrogate(ch)) {
            if (index + 1 < source.size() && IsLowSurrogate(source[index + 1])) {
                target.push_back(ch);
                target.push_back(source[index + 1]);
                ++index;
            }
        } else if (!IsLowSurrogate(ch)) {
            target.push_back(ch);
        }
    }
}

// ---------------------------------------------------------------- palette

struct AgentPalette {
    D2D1_COLOR_F card{};
    D2D1_COLOR_F cardBorder{};
    D2D1_COLOR_F header{};
    D2D1_COLOR_F foreground{};
    D2D1_COLOR_F muted{};
    D2D1_COLOR_F accent{};
    D2D1_COLOR_F accentText{};
    D2D1_COLOR_F field{};
    D2D1_COLOR_F fieldBorder{};
    D2D1_COLOR_F button{};
    D2D1_COLOR_F buttonHover{};
    D2D1_COLOR_F danger{};
    D2D1_COLOR_F success{};
    D2D1_COLOR_F warning{};
    D2D1_COLOR_F removedLine{};
    D2D1_COLOR_F addedLine{};
    D2D1_COLOR_F codeBackground{};
    D2D1_COLOR_F selection{};
    D2D1_COLOR_F caret{};
    D2D1_COLOR_F popup{};
    D2D1_COLOR_F popupBorder{};
    D2D1_COLOR_F focusRing{};
};

AgentPalette MakePalette(const Theme& theme) {
    AgentPalette palette;
    palette.card = theme.surfaceRaised;
    palette.cardBorder = theme.panelBorder;
    palette.header = theme.panelHeaderBackground;
    palette.foreground = theme.panelForeground;
    palette.muted = theme.panelMutedForeground;
    palette.accent = theme.accent;
    palette.accentText = theme.accentForeground;
    palette.field = theme.controlBackground;
    palette.fieldBorder = theme.controlBorder;
    palette.button = theme.controlHoverBackground;
    palette.buttonHover = theme.panelHoverBackground;
    palette.danger = theme.error;
    palette.success = theme.badgeL1;
    palette.warning = theme.warning;
    palette.removedLine = theme.error;
    palette.removedLine.a = 0.16f;
    palette.addedLine = theme.badgeL1;
    palette.addedLine.a = 0.16f;
    palette.codeBackground = theme.code.editorBackground;
    palette.selection = theme.code.selectionBackground;
    palette.caret = theme.code.caret;
    palette.popup = theme.popupBackground;
    palette.popupBorder = theme.popupBorder;
    palette.focusRing = theme.focusRing;
    return palette;
}

int HoverForRow(int kind) { return kind >= kHoverProfileRow ? kind - kHoverProfileRow : -1; }

std::string TrimAscii(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end &&
           (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' || text[begin] == '\n')) {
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

std::string JoinArguments(const std::vector<std::string>& arguments) {
    std::string text;
    for (const std::string& argument : arguments) {
        if (!text.empty()) text.push_back(' ');
        const bool needsQuotes = argument.find(' ') != std::string::npos;
        if (needsQuotes) text.push_back('"');
        text += argument;
        if (needsQuotes) text.push_back('"');
    }
    return text;
}

// v1.4.2 (ACP-R11-02 / BR-99): human label out of the session/new agentInfo
// JSON ({"name": "..."} / {"title": "..."}) for the connected capsule. Never
// throws: malformed agent output simply yields an empty label.
std::string AgentLabelFromJson(std::string_view agentInfoJson) {
    if (agentInfoJson.empty()) return {};
    const nlohmann::json parsed =
        nlohmann::json::parse(agentInfoJson.begin(), agentInfoJson.end(), nullptr, false);
    if (!parsed.is_object()) return {};
    for (const char* key : {"name", "title", "agentName"}) {
        const auto it = parsed.find(key);
        if (it != parsed.end() && it->is_string()) {
            const std::string label = TrimAscii(it->get<std::string>());
            if (!label.empty()) return label;
        }
    }
    return {};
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

const char* RoleLabel(AgentMessageRole role) {
    switch (role) {
        case AgentMessageRole::User: return "你";
        case AgentMessageRole::Agent: return "Agent";
        case AgentMessageRole::Thought: return "思考";
        case AgentMessageRole::Tool: return "工具";
        case AgentMessageRole::System: return "系统";
    }
    return "";
}

D2D1_COLOR_F RoleColor(const AgentPalette& palette, AgentMessageRole role) {
    switch (role) {
        case AgentMessageRole::User: return palette.muted;
        case AgentMessageRole::Agent: return palette.accent;
        case AgentMessageRole::Thought: return palette.warning;
        case AgentMessageRole::Tool: return palette.success;
        case AgentMessageRole::System: return palette.danger;
    }
    return palette.foreground;
}

D2D1_COLOR_F BadgeColor(const AgentPalette& palette, std::string_view level) {
    if (level == "L1") return palette.success;
    if (level == "L3") return palette.warning;
    return palette.accent;
}

bool LooksLikeError(std::string_view status) {
    return status.find("失败") != std::string_view::npos ||
           status.find("错误") != std::string_view::npos ||
           status.find("拒绝") != std::string_view::npos ||
           status.find("无法") != std::string_view::npos;
}

// ---------------------------------------------------------------- clipboard

bool ReadClipboardUtf16(HWND owner, std::wstring* out) {
    if (out == nullptr) return false;
    if (!::OpenClipboard(owner)) return false;
    bool ok = false;
    if (HANDLE handle = ::GetClipboardData(CF_UNICODETEXT); handle != nullptr) {
        if (const wchar_t* data = static_cast<const wchar_t*>(::GlobalLock(handle))) {
            out->assign(data);
            ::GlobalUnlock(handle);
            ok = true;
        }
    }
    ::CloseClipboard();
    return ok;
}

bool WriteClipboardUtf16(HWND owner, std::wstring_view text) {
    if (!::OpenClipboard(owner)) return false;
    ::EmptyClipboard();
    const std::size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL handle = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    bool ok = false;
    if (handle != nullptr) {
        if (void* data = ::GlobalLock(handle)) {
            if (!text.empty()) std::memcpy(data, text.data(), text.size() * sizeof(wchar_t));
            static_cast<wchar_t*>(data)[text.size()] = L'\0';
            ::GlobalUnlock(handle);
            ok = ::SetClipboardData(CF_UNICODETEXT, handle) != nullptr;
        }
        if (!ok) ::GlobalFree(handle);
    }
    ::CloseClipboard();
    return ok;
}

}  // namespace

// ---------------------------------------------------------------- edit field

void AgentTextField::SetText(std::wstring text) {
    text_.clear();
    AppendSanitized(text_, text);
    caret_ = text_.size();
    anchor_ = caret_;
    pendingHighSurrogate_ = 0;
}

void AgentTextField::Clear() { SetText(std::wstring()); }

std::string AgentTextField::Utf8() const { return npide::Utf16ToUtf8(text_); }

std::size_t AgentTextField::selectionBegin() const { return std::min(caret_, anchor_); }
std::size_t AgentTextField::selectionEnd() const { return std::max(caret_, anchor_); }
bool AgentTextField::hasSelection() const { return caret_ != anchor_; }

bool AgentTextField::DeleteSelectionInternal() {
    if (!hasSelection()) return false;
    const std::size_t begin = selectionBegin();
    const std::size_t end = selectionEnd();
    text_.erase(begin, end - begin);
    caret_ = begin;
    anchor_ = begin;
    pendingHighSurrogate_ = 0;
    return true;
}

void AgentTextField::ClampSelection() {
    caret_ = std::min(caret_, text_.size());
    anchor_ = std::min(anchor_, text_.size());
    if (caret_ > 0 && caret_ < text_.size() && IsLowSurrogate(text_[caret_]) &&
        IsHighSurrogate(text_[caret_ - 1])) {
        --caret_;
    }
    if (anchor_ > 0 && anchor_ < text_.size() && IsLowSurrogate(text_[anchor_]) &&
        IsHighSurrogate(text_[anchor_ - 1])) {
        --anchor_;
    }
}

bool AgentTextField::Insert(std::wstring_view utf16) {
    std::wstring sanitized;
    AppendSanitized(sanitized, utf16);
    if (sanitized.empty()) return false;
    DeleteSelectionInternal();
    text_.insert(caret_, sanitized);
    caret_ += sanitized.size();
    anchor_ = caret_;
    pendingHighSurrogate_ = 0;
    ClampSelection();
    return true;
}

void AgentTextField::SetCaret(std::size_t index) {
    caret_ = std::min(index, text_.size());
    if (caret_ > 0 && caret_ < text_.size() && IsLowSurrogate(text_[caret_]) &&
        IsHighSurrogate(text_[caret_ - 1])) {
        --caret_;
    }
    anchor_ = caret_;
    pendingHighSurrogate_ = 0;
}

bool AgentTextField::AppendUtf16Unit(wchar_t unit) {
    if (IsHighSurrogate(unit)) {
        pendingHighSurrogate_ = unit;
        return false;
    }
    if (IsLowSurrogate(unit)) {
        if (pendingHighSurrogate_ == 0) return false;  // stray low half: never split
        const wchar_t pair[2] = {pendingHighSurrogate_, unit};
        pendingHighSurrogate_ = 0;
        return Insert(std::wstring_view(pair, 2));
    }
    pendingHighSurrogate_ = 0;
    return Insert(std::wstring_view(&unit, 1));
}

bool AgentTextField::Backspace() {
    pendingHighSurrogate_ = 0;
    if (DeleteSelectionInternal()) return true;
    if (caret_ == 0) return false;
    std::size_t begin = caret_ - 1;
    if (IsLowSurrogate(text_[begin]) && begin > 0 && IsHighSurrogate(text_[begin - 1])) {
        --begin;  // delete the whole surrogate pair, never half of it
    }
    text_.erase(begin, caret_ - begin);
    caret_ = begin;
    anchor_ = begin;
    return true;
}

bool AgentTextField::DeleteForward() {
    pendingHighSurrogate_ = 0;
    if (DeleteSelectionInternal()) return true;
    if (caret_ >= text_.size()) return false;
    std::size_t end = caret_ + 1;
    if (IsHighSurrogate(text_[caret_]) && end < text_.size() && IsLowSurrogate(text_[end])) {
        ++end;
    }
    text_.erase(caret_, end - caret_);
    anchor_ = caret_;
    return true;
}

bool AgentTextField::MoveLeft(bool extend) {
    pendingHighSurrogate_ = 0;
    if (caret_ == 0) {
        if (!extend) anchor_ = caret_;
        return false;
    }
    std::size_t target = caret_ - 1;
    if (IsLowSurrogate(text_[target]) && target > 0 && IsHighSurrogate(text_[target - 1])) {
        --target;
    }
    caret_ = target;
    if (!extend) anchor_ = caret_;
    return true;
}

bool AgentTextField::MoveRight(bool extend) {
    pendingHighSurrogate_ = 0;
    if (caret_ >= text_.size()) {
        if (!extend) anchor_ = caret_;
        return false;
    }
    std::size_t target = caret_ + 1;
    if (IsHighSurrogate(text_[caret_]) && target < text_.size() &&
        IsLowSurrogate(text_[target])) {
        ++target;
    }
    caret_ = target;
    if (!extend) anchor_ = caret_;
    return true;
}

bool AgentTextField::Home(bool extend) {
    pendingHighSurrogate_ = 0;
    caret_ = 0;
    if (!extend) anchor_ = caret_;
    return true;
}

bool AgentTextField::End(bool extend) {
    pendingHighSurrogate_ = 0;
    caret_ = text_.size();
    if (!extend) anchor_ = caret_;
    return true;
}

bool AgentTextField::SelectAll() {
    anchor_ = 0;
    caret_ = text_.size();
    pendingHighSurrogate_ = 0;
    return true;
}

std::wstring AgentTextField::SelectedText() const {
    if (!hasSelection()) return std::wstring();
    return text_.substr(selectionBegin(), selectionEnd() - selectionBegin());
}

bool AgentTextField::Copy(std::wstring* out) const {
    if (out == nullptr || !hasSelection()) return false;
    *out = SelectedText();
    return true;
}

bool AgentTextField::Cut(std::wstring* out) {
    if (!Copy(out)) return false;
    DeleteSelectionInternal();
    return true;
}

bool AgentTextField::Paste(std::wstring_view utf16) {
    return Insert(utf16);  // surrogate-safe, replaces the selection
}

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

std::string AgentPanel::PermissionModeId(AgentPermissionMode mode) {
    return mode == AgentPermissionMode::ReadOnly ? "readOnly" : "ask";
}

AgentPermissionMode AgentPanel::PermissionModeFromId(std::string_view id) {
    if (id == "readOnly" || id == "readonly" || id == "read-only" || id == "read_only") {
        return AgentPermissionMode::ReadOnly;
    }
    return AgentPermissionMode::Ask;
}

AgentPermissionMode AgentPanel::NextPermissionMode(AgentPermissionMode mode) {
    return mode == AgentPermissionMode::Ask ? AgentPermissionMode::ReadOnly
                                            : AgentPermissionMode::Ask;
}

std::vector<AgentProfileChoice> AgentPanel::BuildProfileChoices(
    const npide::AcpSettings& settings,
    const std::vector<npide::acp::AcpAgentProfile>& discovered,
    const npide::ToolchainTrustPolicy* policy) {
    std::vector<AgentProfileChoice> choices;
    // v1.4.2 (AGENT-R11-02 / BR-95): the saved-profile badge used to be a
    // hard-coded "L2" even for an L3 path that then popped the high-risk
    // confirmation on launch. Classify for real; no policy -> conservative L3.
    const auto classifyLevel = [policy](const std::string& program) -> std::string {
        if (policy == nullptr || program.empty()) return "L3";
        const npide::TrustVerdict verdict =
            policy->classify(npide::path::PathFromUtf8(program));
        return npide::ToString(verdict.level);
    };
    const auto sameLaunch = [](std::string_view leftProgram, std::string_view leftArgs,
                               std::string_view rightProgram, std::string_view rightArgs) {
        return npide::path::EqualI(leftProgram, rightProgram) && leftArgs == rightArgs;
    };
    for (const npide::AcpProfileSettings& saved : settings.savedProfiles) {
        if (saved.program.empty()) continue;
        const std::string args = JoinArguments(saved.arguments);
        bool duplicate = false;
        for (const AgentProfileChoice& existing : choices) {
            if (sameLaunch(existing.program, existing.argumentsText, saved.program, args)) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        AgentProfileChoice choice;
        choice.id = saved.id;
        choice.name = saved.name.empty() ? npide::path::FileName(saved.program) : saved.name;
        choice.program = saved.program;
        choice.argumentsText = args;
        choice.trustLevel = classifyLevel(saved.program);
        choice.source = "已保存预设";
        choice.saved = true;
        choice.env = npide::AcpProfileSettings::SanitizeEnv(saved.env);
        choices.push_back(std::move(choice));
    }
    for (const npide::acp::AcpAgentProfile& profile : discovered) {
        if (profile.program.empty()) continue;
        const std::string args = JoinArguments(profile.arguments);
        bool duplicate = false;
        for (const AgentProfileChoice& existing : choices) {
            if (sameLaunch(existing.program, existing.argumentsText, profile.program, args)) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        AgentProfileChoice choice;
        choice.id = profile.id.empty() ? profile.program : profile.id;
        choice.name = profile.name.empty() ? npide::path::FileName(profile.program) : profile.name;
        choice.program = profile.program;
        choice.argumentsText = args;
        choice.trustLevel = profile.trustLevel.empty() ? classifyLevel(profile.program)
                                                       : profile.trustLevel;
        choice.source = profile.source;
        choice.saved = false;
        choices.push_back(std::move(choice));
    }
    return choices;
}

// v1.4.2 (AGENT-R11-02 / BR-95): panel-owned crash circuit.

void AgentCrashCircuit::PruneLocked(
    std::vector<std::chrono::steady_clock::time_point>* times) const {
    if (times == nullptr) return;
    const auto now = std::chrono::steady_clock::now();
    const auto window = std::chrono::milliseconds(windowMs_);
    times->erase(std::remove_if(times->begin(), times->end(),
                                [&now, window](const std::chrono::steady_clock::time_point& t) {
                                    return now - t > window;
                                }),
                 times->end());
}

bool AgentCrashCircuit::ShouldBlock(std::string_view program) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = times_.find(std::string(program));
    if (found == times_.end()) return false;
    PruneLocked(&found->second);
    return found->second.size() >= threshold_;
}

void AgentCrashCircuit::Record(std::string_view program) {
    if (program.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::chrono::steady_clock::time_point>& times = times_[std::string(program)];
    PruneLocked(&times);
    times.push_back(std::chrono::steady_clock::now());
}

void AgentCrashCircuit::Reset(std::string_view program) {
    std::lock_guard<std::mutex> lock(mutex_);
    times_.erase(std::string(program));
}

void AgentCrashCircuit::ResetAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    times_.clear();
}

std::size_t AgentCrashCircuit::CrashCount(std::string_view program) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = times_.find(std::string(program));
    if (found == times_.end()) return 0;
    PruneLocked(&found->second);
    return found->second.size();
}

// v1.4.2 (AGENT-R11-01 / BR-93): single source of truth for the bubble height.
float AgentPanel::ComposeMessageHeight(float measuredTextHeight) {
    const float textHeight = measuredTextHeight > 0.0f ? measuredTextHeight : kLineHeight;
    // Role label + 6 DIP gap above the text + measured wrapped text height +
    // 4 DIP bottom padding (RAC-84: the next role label never overlaps).
    return kRoleLabelHeight + 6.0f + textHeight + 4.0f;
}

// v1.4.2 (AGENT-R11-02 / BR-95): the horizontal scroll DrawField() paints with.
float AgentPanel::FieldScrollOffset(float caretX, float areaWidth) {
    const float limit = std::max(10.0f, areaWidth - 2.0f);
    return caretX > limit ? caretX - limit : 0.0f;
}

// v1.4.3 (AGENT-R12-02 / BR-105 / RAC-96): DrawField() only scrolls while the
// field is focused, so a click that FIRST focuses an unfocused long path must be
// mapped in the scroll=0 text run (otherwise the caret lands `scroll` DIP off).
float AgentPanel::ClickCaretScroll(bool fieldWasFocused, float caretX, float areaWidth) {
    return fieldWasFocused ? FieldScrollOffset(caretX, areaWidth) : 0.0f;
}

std::size_t AgentPanel::CaretIndexForRunX(
    std::wstring_view text, float runX,
    const std::function<float(std::wstring_view)>& measurePrefixWidth) {
    if (!measurePrefixWidth) return 0;
    const float target = std::max(0.0f, runX);
    std::size_t low = 0;
    std::size_t high = text.size();
    while (low < high) {
        const std::size_t middle = (low + high + 1) / 2;
        const float width = measurePrefixWidth(text.substr(0, middle));
        if (width <= target) {
            low = middle;
        } else {
            high = middle - 1;
        }
    }
    return low;
}

// v1.4.2 (AGENT-R11-02 / BR-95): non-overlapping name / 30 DIP badge / source.
AgentProfileRowColumns AgentPanel::ProfileRowColumns(const RectF& row) {
    constexpr float kTextInset = 6.0f;
    constexpr float kBadgeWidth = 30.0f;
    constexpr float kColumnGap = 4.0f;
    constexpr float kSourceWidth = 76.0f;
    AgentProfileRowColumns columns;
    if (row.empty()) return columns;
    columns.badge = RectF::FromXYWH(row.right - kTextInset - kSourceWidth - kColumnGap -
                                        kBadgeWidth,
                                    row.center().y - 8.0f, kBadgeWidth, 16.0f);
    columns.name = RectF::FromLTRB(row.left + kTextInset, row.top,
                                   std::max(row.left + kTextInset,
                                            columns.badge.left - kColumnGap),
                                   row.bottom);
    columns.source = RectF::FromLTRB(columns.badge.right + kColumnGap, row.top,
                                     row.right - kTextInset, row.bottom);
    return columns;
}

std::string AgentPanel::SaveCurrentProfile(npide::AcpSettings* settings, std::string name,
                                           std::string program, std::string argumentsText,
                                           AgentPermissionMode mode) {
    if (settings == nullptr || program.empty()) return std::string();
    // One entry per distinct launch command: re-saving updates it in place, so
    // the drop-down never accumulates duplicates.
    for (npide::AcpProfileSettings& saved : settings->savedProfiles) {
        if (!npide::path::EqualI(saved.program, program)) continue;
        if (JoinArguments(saved.arguments) != argumentsText) continue;
        if (!name.empty()) saved.name = name;
        saved.permissionMode = PermissionModeId(mode);
        settings->activeProfileId = saved.id;
        return saved.id;
    }
    std::size_t next = 1;
    for (const npide::AcpProfileSettings& saved : settings->savedProfiles) {
        if (saved.id.rfind("saved-", 0) != 0) continue;
        const int number = std::atoi(saved.id.c_str() + 6);
        if (number >= static_cast<int>(next)) next = static_cast<std::size_t>(number + 1);
    }
    npide::AcpProfileSettings saved;
    saved.id = "saved-" + std::to_string(next);
    saved.name = name.empty() ? npide::path::FileName(program) : name;
    saved.program = program;
    saved.arguments = SplitArguments(argumentsText);
    saved.permissionMode = PermissionModeId(mode);
    settings->savedProfiles.push_back(std::move(saved));
    settings->activeProfileId = settings->savedProfiles.back().id;
    return settings->activeProfileId;
}

bool AgentPanel::DeleteSavedProfile(npide::AcpSettings* settings, std::string_view id) {
    if (settings == nullptr || id.empty()) return false;
    for (auto it = settings->savedProfiles.begin(); it != settings->savedProfiles.end(); ++it) {
        if (it->id != id) continue;
        settings->savedProfiles.erase(it);
        if (settings->activeProfileId == id) settings->activeProfileId.clear();
        return true;
    }
    return false;
}

AgentLaunchEnvironment AgentPanel::ResolveLaunchEnvironment(
    int selectedProfile, const std::vector<AgentProfileChoice>& choices,
    const std::string& program, const std::string& argumentsText,
    const std::vector<npide::AcpProfileSettings>& savedProfiles) {
    AgentLaunchEnvironment resolved;
    std::vector<std::string> profileEnv;
    // v1.4.3 (AGENT-R12-01 / SR-30): mandatory double factor. The index must be
    // live AND still point at the program being launched; a stale selection
    // (path edited / dropdown switched) is dropped so profile A's env can never
    // be injected into executable B.
    if (selectedProfile >= 0 &&
        static_cast<std::size_t>(selectedProfile) < choices.size() &&
        npide::path::EqualI(choices[static_cast<std::size_t>(selectedProfile)].program,
                            program)) {
        resolved.matchedProfile = selectedProfile;
        profileEnv = choices[static_cast<std::size_t>(selectedProfile)].env;
    }
    if (profileEnv.empty()) {
        // Fallback: only an exact (program, argumentsText) persisted-profile match
        // may contribute env. Matching by name/id alone is forbidden (SR-30).
        for (const npide::AcpProfileSettings& saved : savedProfiles) {
            if (!npide::path::EqualI(saved.program, program)) continue;
            if (JoinArguments(saved.arguments) != argumentsText) continue;
            profileEnv = saved.env;
            break;
        }
    }
    // `profileEnv` is already SanitizeEnv()-clean when it came from `choices`;
    // re-applying is idempotent and covers the direct savedProfiles path too.
    for (const std::string& entry : npide::AcpProfileSettings::SanitizeEnv(profileEnv)) {
        const std::size_t equals = entry.find('=');
        if (equals == std::string::npos) continue;
        resolved.variables.emplace_back(entry.substr(0, equals),
                                        entry.substr(equals + 1));
    }
    return resolved;
}

bool AgentPanel::EventEndsSession(SessionEvent event) {
    switch (event) {
        case SessionEvent::Show:
        case SessionEvent::Hide:
            return false;  // BR-87: Esc / Ctrl+Shift+A must keep the agent running
        case SessionEvent::Disconnect:
        case SessionEvent::SwitchProfile:
            return true;
    }
    return true;
}

// v1.4.3 (AGENT-R12-02 / BR-105 / RAC-96): the de-duplicated failure text.
namespace {

// First meaningful stderr line, bounded exactly like AcpClient's own cause.
std::string FirstMeaningfulStderrLine(std::string_view stderrTail) {
    std::size_t begin = 0;
    while (begin < stderrTail.size() &&
           (stderrTail[begin] == '\r' || stderrTail[begin] == '\n' ||
            stderrTail[begin] == ' ' || stderrTail[begin] == '\t')) {
        ++begin;
    }
    std::size_t end = begin;
    while (end < stderrTail.size() && stderrTail[end] != '\r' && stderrTail[end] != '\n') {
        ++end;
    }
    constexpr std::size_t kMaxCauseBytes = 400;
    if (end - begin > kMaxCauseBytes) end = begin + kMaxCauseBytes;
    return std::string(stderrTail.substr(begin, end - begin));
}

}  // namespace

bool AgentPanel::FailureTextHasExitCode(std::string_view text) {
    // AcpClient writes the ASCII marker (" (exit code N)"); the panel's own
    // suffix is Chinese ("（退出码 N）") - either one counts as "already present".
    return text.find("exit code ") != std::string_view::npos ||
           text.find("退出码") != std::string_view::npos;
}

bool AgentPanel::FailureTextHasStderrCause(std::string_view text) {
    return text.find("stderr:") != std::string_view::npos ||
           text.find("stderr 首因") != std::string_view::npos;
}

std::string AgentPanel::ComposeFailureDiagnosis(const std::string& error,
                                                std::optional<int> exitCode,
                                                std::string_view stderrTail) {
    // AcpClient already appended " (exit code N); stderr: <cause>" to a pre-reply
    // failure; never append a second copy of a marker that is already in there.
    std::string diagnosis = error;
    if (!FailureTextHasExitCode(diagnosis) && exitCode.has_value()) {
        diagnosis += "（退出码 " + std::to_string(*exitCode) + "）";
    }
    if (!FailureTextHasStderrCause(diagnosis)) {
        const std::string cause = FirstMeaningfulStderrLine(stderrTail);
        if (!cause.empty()) diagnosis += "\nstderr 首因: " + cause;
    }
    return diagnosis;
}

std::string AgentPanel::ComposeFailureStatus(const std::string& what, const std::string& error,
                                             std::optional<int> exitCode) {
    std::string status = what + ": " + error;
    if (exitCode.has_value() && !FailureTextHasExitCode(error)) {
        status += "（退出码 " + std::to_string(*exitCode) + "）";
    }
    return status;
}

AgentPanelLayout AgentPanel::ComputeLayout(const RectF& bounds, bool connected,
                                           bool quickSettingsExpanded) {
    AgentPanelLayout layout;
    if (bounds.empty()) return layout;
    const float width = std::clamp(bounds.width() * 0.42f, 340.0f, 520.0f);
    layout.card = RectF::FromXYWH(std::max(bounds.left, bounds.right - width - 6.0f),
                                  bounds.top + 4.0f, width - 6.0f,
                                  std::max(120.0f, bounds.height() - 8.0f));
    const float innerLeft = layout.card.left + kPadding;
    const float innerRight = layout.card.right - kPadding;
    const float innerWidth = std::max(0.0f, innerRight - innerLeft);

    layout.header = RectF::FromXYWH(innerLeft, layout.card.top + 6.0f, innerWidth, 30.0f);
    layout.close = RectF::FromXYWH(layout.header.right - 22.0f, layout.header.top + 4.0f, 22.0f,
                                   22.0f);

    // Row 1: Profile selector + probe + quick settings + save / delete preset.
    float y = layout.header.bottom + 4.0f;
    float x = innerRight;
    layout.deleteProfile = RectF::FromXYWH(x - 42.0f, y, 42.0f, kRowHeight);
    x = layout.deleteProfile.left - kRowGap;
    layout.saveProfile = RectF::FromXYWH(x - 52.0f, y, 52.0f, kRowHeight);
    x = layout.saveProfile.left - kRowGap;
    layout.settings = RectF::FromXYWH(x - 30.0f, y, 30.0f, kRowHeight);
    x = layout.settings.left - kRowGap;
    layout.refresh = RectF::FromXYWH(x - 46.0f, y, 46.0f, kRowHeight);
    x = layout.refresh.left - kRowGap;
    layout.profile = RectF::FromLTRB(innerLeft, y, std::max(innerLeft, x), y + kRowHeight);
    y += kRowHeight + kRowGap;

    // Inline quick-settings popover (row 1.5).
    if (quickSettingsExpanded) {
        layout.quickPanel = RectF::FromXYWH(innerLeft, y, innerWidth, kQuickPanelHeight);
        const float panelLeft = layout.quickPanel.left + 6.0f;
        const float panelTop = layout.quickPanel.top + 6.0f;
        // v1.4.2 (AGENT-R11-02 / BR-95): "逐次审批" needs >= 60 DIP; the old
        // 46 DIP rect clipped it to an ellipsis.
        layout.permissionAsk = RectF::FromXYWH(panelLeft, panelTop, 64.0f, 20.0f);
        layout.permissionReadOnly =
            RectF::FromXYWH(layout.permissionAsk.right + 4.0f, panelTop, 62.0f, 20.0f);
        layout.allowTerminal =
            RectF::FromXYWH(layout.permissionReadOnly.right + 8.0f, panelTop,
                            std::max(60.0f, innerRight - layout.permissionReadOnly.right - 14.0f),
                            20.0f);
        layout.clearChat = RectF::FromXYWH(panelLeft, panelTop + 24.0f, 84.0f, 20.0f);
        layout.autoDiscover = RectF::FromXYWH(layout.clearChat.right + 8.0f, panelTop + 24.0f,
                                              96.0f, 20.0f);
        // v1.4.2 (BR-95): manual reset for the panel crash circuit.
        layout.crashReset = RectF::FromXYWH(layout.autoDiscover.right + 8.0f, panelTop + 24.0f,
                                            84.0f, 20.0f);
        y += kQuickPanelHeight + kRowGap;
    }

    // Row 2: launch fields (not connected) or connected capsule + actions.
    if (!connected) {
        layout.launch = RectF::FromXYWH(innerRight - 78.0f, y, 78.0f, kRowHeight);
        layout.browse = RectF::FromXYWH(layout.launch.left - kRowGap - 54.0f, y, 54.0f,
                                        kRowHeight);
        layout.program = RectF::FromLTRB(innerLeft, y, layout.browse.left - kRowGap,
                                         y + kRowHeight);
        y += kRowHeight + kRowGap;
        layout.args = RectF::FromXYWH(innerLeft, y, innerWidth, kRowHeight);
        y += kRowHeight + kRowGap;
    } else {
        layout.newSession = RectF::FromXYWH(innerRight - 66.0f, y, 66.0f, kRowHeight);
        layout.disconnect = RectF::FromXYWH(layout.newSession.left - kRowGap - 52.0f, y, 52.0f,
                                            kRowHeight);
        layout.connectedPill = RectF::FromLTRB(innerLeft, y, layout.disconnect.left - 8.0f,
                                               y + kRowHeight);
        y += kRowHeight + kRowGap;
    }

    // Row 3: status/error strip. [取消]/[停止] sits in this strip, strictly
    // above messagesRect, so the conversation background can never erase it.
    layout.status = RectF::FromXYWH(innerLeft, y, innerWidth, kStatusHeight);
    layout.cancel = RectF::FromXYWH(innerRight - 52.0f, y, 52.0f, kStatusHeight);
    layout.status.right = std::max(layout.status.left, layout.cancel.left - 6.0f);
    y += kStatusHeight + 2.0f;

    // Composer pinned to the card bottom; the conversation fills the rest.
    layout.input = RectF::FromXYWH(innerLeft, layout.card.bottom - 10.0f - kInputHeight,
                                   std::max(0.0f, innerWidth - 64.0f), kInputHeight);
    layout.send = RectF::FromXYWH(layout.input.right + 6.0f, layout.input.top, 58.0f,
                                  kInputHeight);
    layout.messages = RectF::FromLTRB(innerLeft, y, innerRight, layout.input.top - 6.0f);
    return layout;
}

std::string AgentPanel::BoundTerminalOutput(std::string output, std::size_t limit) {
    const std::size_t cap = limit == 0 ? 256u * 1024u : limit;
    if (output.size() <= cap) return output;
    std::size_t start = output.size() - cap;
    // Never start in the middle of a UTF-8 sequence: skip continuation bytes so
    // the tail is always valid text (the agent may print CJK log lines).
    while (start < output.size() && (static_cast<unsigned char>(output[start]) & 0xC0) == 0x80) {
        ++start;
    }
    return output.substr(start);
}

// ---------------------------------------------------------------- implementation

struct AgentPanel::Impl {
    MainWindow* owner = nullptr;
    AgentPanelHost host;
    CommandController* commands = nullptr;
    FontManager* fonts = nullptr;
    bool visible = false;
    bool hasFocus = false;

    std::shared_ptr<npide::acp::AcpClient> client;
    std::thread connectThread;
    std::thread promptThread;
    std::atomic<bool> connecting{false};
    std::atomic<bool> ready{false};
    std::atomic<bool> promptInFlight{false};
    std::atomic<bool> shuttingDown{false};

    AgentTextField promptField;
    AgentTextField programField;
    AgentTextField argsField;
    int focusedField = 0;  // 0 prompt, 1 executable, 2 arguments
    std::wstring imeComposition;
    // v1.4.3 (AGENT-R12-02 / RAC-96): pre-click focus state of the latest field
    // click, captured BEFORE hasFocus/focusedField are updated.
    bool lastCaretClickWasFocused = false;

    npide::AcpSettings acpSettings;
    std::vector<npide::acp::AcpAgentProfile> discovered;
    std::vector<AgentProfileChoice> choices;
    bool settingsLoaded = false;
    bool profileMenuOpen = false;
    bool quickSettingsExpanded = false;
    int selectedProfile = -1;
    std::atomic<bool> allowTerminalEnabled{true};
    std::atomic<int> permissionMode{0};  // AgentPermissionMode as int

    // v1.4.2 (AGENT-R11-02 / BR-95): the crash circuit lives on the panel, not
    // on an AcpClient instance, because Launch() creates a new client per attempt.
    AgentCrashCircuit crashCircuit;
    // Program of the current/last launch (guarded by `mutex`); the crash circuit
    // is keyed by it.
    std::string launchProgram;
    // v1.4.2 (ACP-R11-02 / BR-99): display label parsed from session/new
    // agentInfo, shown in the connected capsule (guarded by `mutex`).
    std::string sessionAgentLabel;

    mutable std::mutex mutex;
    std::string statusMessage = "选择或输入 ACP Agent 可执行文件后启动会话";
    std::vector<AgentMessageModel> messages;
    float scrollOffset = 0.0f;
    float contentHeight = 0.0f;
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
    AgentPanelLayout layout;
    std::vector<RectF> profileRowRects;
    RectF permissionRect{};
    RectF approveRect{};
    RectF rejectRect{};
    RectF caretRect{};
    int hoverKind = kHoverNone;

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
        std::shared_ptr<npide::acp::AcpClient> active;
        {
            std::lock_guard<std::mutex> lock(mutex);
            active = std::move(client);
        }
        if (active) active->stop();
        if (connectThread.joinable()) connectThread.join();
        if (promptThread.joinable()) promptThread.join();
    }

    const Theme& ActiveTheme() const {
        if (host.theme) {
            if (const Theme* theme = host.theme()) return *theme;
        }
        static const Theme fallback = ThemeManager::MakeNotepadLightTheme();
        return fallback;
    }

    void Invalidate() {
        if (host.invalidate) {
            host.invalidate();
        } else if (owner != nullptr && owner->hwnd() != nullptr) {
            ::InvalidateRect(owner->hwnd(), nullptr, FALSE);
        }
    }

    // v1.4.3 (AGENT-R12-01 / SR-30 / RAC-93): EVERY user edit of the executable
    // path immediately invalidates the selected profile so its per-profile env
    // can never leak into a different program. Launch() re-validates the pair as
    // the second factor in case a settings/discovery refresh re-selected a stale
    // index while the field already held another path.
    void InvalidateSelectedProfileIfProgramEdited(const AgentTextField& field) {
        if (&field == &programField) selectedProfile = -1;
    }

    // The one Ctrl+V implementation (also driven by the RAC-93 evidence hook):
    // paste into the focused field, then apply the program-edit invalidation.
    bool PasteIntoFocusedField(std::wstring_view text) {
        if (!visible || !hasFocus || permissionVisible) return false;
        AgentTextField& field = focusedField == 1 && !Connected()
                                    ? programField
                                    : (focusedField == 2 && !Connected() ? argsField
                                                                         : promptField);
        if (!field.Paste(text)) return false;
        InvalidateSelectedProfileIfProgramEdited(field);
        Invalidate();
        return true;
    }

    std::shared_ptr<npide::acp::AcpClient> ClientCopy() {
        std::lock_guard<std::mutex> lock(mutex);
        return client;
    }

    bool Connected() {
        if (ready.load()) return true;
        const std::shared_ptr<npide::acp::AcpClient> active = ClientCopy();
        return active != nullptr && active->running();
    }

    std::string SessionId() {
        const std::shared_ptr<npide::acp::AcpClient> active = ClientCopy();
        return active != nullptr ? active->sessionId() : std::string();
    }

    HWND OwnerWindow() const {
        return owner != nullptr ? owner->hwnd() : nullptr;
    }

    // ---- settings -----------------------------------------------------

    void ApplySettingsMirrors() {
        allowTerminalEnabled.store(acpSettings.allowTerminal);
        permissionMode.store(static_cast<int>(AgentPanel::PermissionModeFromId(
            acpSettings.permissionMode)));
    }

    void PersistSettings() {
        if (host.saveAcpSettings) host.saveAcpSettings(acpSettings);
    }

    void RestoreSettings() {
        acpSettings = host.loadAcpSettings ? host.loadAcpSettings() : npide::AcpSettings{};
        ApplySettingsMirrors();
        settingsLoaded = true;
    }

    void RefreshChoices() {
        // v1.4.2 (BR-95): classify saved profiles with the live trust policy.
        std::shared_ptr<const npide::ToolchainTrustPolicy> policy;
        if (host.trustPolicy) {
            try {
                policy = host.trustPolicy();
            } catch (...) {
                policy.reset();
            }
        }
        choices = AgentPanel::BuildProfileChoices(acpSettings, discovered, policy.get());
        selectedProfile = -1;
        if (!acpSettings.activeProfileId.empty()) {
            for (std::size_t index = 0; index < choices.size(); ++index) {
                if (choices[index].id == acpSettings.activeProfileId) {
                    selectedProfile = static_cast<int>(index);
                    break;
                }
            }
        }
        if (selectedProfile >= 0 && programField.text().empty()) {
            programField.SetText(npide::Utf8ToWide(choices[static_cast<std::size_t>(selectedProfile)].program));
            argsField.SetText(npide::Utf8ToWide(choices[static_cast<std::size_t>(selectedProfile)].argumentsText));
        }
    }

    void RefreshProfiles() {
        discovered = host.discoverProfiles ? host.discoverProfiles()
                                           : std::vector<npide::acp::AcpAgentProfile>{};
        RefreshChoices();
        Invalidate();
    }

    AgentPermissionMode CurrentPermissionMode() const {
        return static_cast<AgentPermissionMode>(permissionMode.load());
    }

    void SetPermissionMode(AgentPermissionMode mode) {
        permissionMode.store(static_cast<int>(mode));
        acpSettings.permissionMode = AgentPanel::PermissionModeId(mode);
        if (selectedProfile >= 0 && choices[static_cast<std::size_t>(selectedProfile)].saved) {
            const std::string id = choices[static_cast<std::size_t>(selectedProfile)].id;
            for (npide::AcpProfileSettings& saved : acpSettings.savedProfiles) {
                if (saved.id == id) saved.permissionMode = acpSettings.permissionMode;
            }
        }
        PersistSettings();
        SetStatus(mode == AgentPermissionMode::ReadOnly ? "权限模式：只读分析（自动拒绝写入）"
                                                        : "权限模式：逐次审批");
        Invalidate();
    }

    void SetAllowTerminal(bool allowed) {
        allowTerminalEnabled.store(allowed);
        acpSettings.allowTerminal = allowed;
        PersistSettings();
        SetStatus(allowed ? "允许 Agent 在本工作区执行终端命令" : "已关闭 Agent 终端许可");
        Invalidate();
    }

    void SetAutoDiscover(bool enabled) {
        acpSettings.autoDiscover = enabled;
        PersistSettings();
        if (enabled) RefreshProfiles();
        Invalidate();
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

    void ClearConversation() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            messages.clear();
            scrollOffset = 0.0f;
            scrollToBottom = false;
        }
        SetStatus("对话已清空（会话保持连接）");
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
        permissionCv.wait_for(lock, std::chrono::minutes(10),
                              [this]() { return permissionDecided || shuttingDown.load(); });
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
            params.contains("update") && params["update"].is_object() ? params["update"] : params;
        const std::string kind =
            update.contains("sessionUpdate") && update["sessionUpdate"].is_string()
                ? update["sessionUpdate"].get<std::string>()
                : std::string();
        if (kind == "agent_message_chunk" || kind == "agent_thought_chunk") {
            std::string text;
            if (update.contains("content") && update["content"].is_object() &&
                update["content"].contains("text") && update["content"]["text"].is_string()) {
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
            {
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
            Invalidate();  // AGENT-R10-01: tool_call_update must repaint immediately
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
            // ReadOnly analysis mode: never even show the approval card.
            if (static_cast<AgentPermissionMode>(permissionMode.load()) ==
                AgentPermissionMode::ReadOnly) {
                npide::acp::AcpPermissionDecision denied;
                denied.approved = false;
                denied.error = "当前为只读分析模式，已拒绝 Agent 的写入请求";
                AddMessage(AgentMessageRole::System, denied.error);
                return denied;
            }
            return RequestWritePermission(request);
        };
        callbacks.createTerminal = [this](npide::acp::AcpTerminalRequest& request,
                                          std::string* error) {
            if (!allowTerminalEnabled.load()) {
                if (error != nullptr) *error = "终端许可已关闭（Agent 快捷设置）";
                return false;
            }
            if (!host.runTerminal) {
                if (error != nullptr) *error = "terminal execution is not enabled";
                return false;
            }
            std::string output;
            int exitCode = 0;
            if (!host.runTerminal(request.command, request.arguments, request.cwd, &output,
                                  &exitCode, error)) {
                return false;
            }
            // RAC-75 / ACP-R10-02: report the captured tail + exit status back
            // so terminal/output and terminal/wait_for_exit are not empty.
            request.output = AgentPanel::BoundTerminalOutput(
                std::move(output), request.outputByteLimit);
            request.exitCode = exitCode;
            request.exited = true;
            request.timedOut = false;
            return true;
        };
        // RAC-75: terminal/kill. The host runner is synchronous (ProcessRunner
        // run() returns only after the process exited or timed out), so there is
        // no live terminal left to hard-kill; fail closed and say so.
        callbacks.killTerminal = [this](const std::string& terminalId) {
            AddMessage(AgentMessageRole::System,
                       "terminal/kill：同步执行的终端进程已结束，无可终止句柄 (" + terminalId +
                           ")");
            return false;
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
            {
                std::lock_guard<std::mutex> lock(mutex);
                client.reset();  // the process is gone: allow a clean relaunch
            }
            // v1.4.2 (AGENT-R11-02 / BR-95): one panel-persistent crash record
            // per abnormal exit (cancel/clean exit 0 do not trip the circuit).
            if (!cancelled && exitCode != 0) RecordCrashForCurrentProgram();
            SetStatus(cancelled ? "Agent 已取消"
                                : ("Agent 已退出 (code " + std::to_string(exitCode) + ")"));
        };
        return callbacks;
    }

    // ---- session lifecycle -------------------------------------------

    void StopSession() {
        std::shared_ptr<npide::acp::AcpClient> active;
        {
            std::lock_guard<std::mutex> lock(mutex);
            active = std::move(client);
        }
        if (active) active->stop();
        if (connectThread.joinable()) connectThread.join();
        if (promptThread.joinable()) promptThread.join();
        connecting.store(false);
        ready.store(false);
        promptInFlight.store(false);
        CloseStreamingMessages();
    }

    // v1.4.2 (ACP-R11-01 / SR-27): one composable diagnostic line. The old code
    // overwrote the exit code set by onExit with a generic "... exited before
    // replying" and dropped the sanitized stderr (the real EPERM was invisible).
    // v1.4.3 (AGENT-R12-02 / BR-105 / RAC-96): the formatting/deduplication now
    // lives in AgentPanel::ComposeFailureDiagnosis/Status so it is unit-testable
    // and can never append a second copy of what AcpClient already wrote into
    // `error` (" (exit code N); stderr: ...").

    // Records an abnormal exit for the panel-level crash circuit (keyed by the
    // program of the launch that just failed).
    void RecordCrashForCurrentProgram() {
        std::string program;
        {
            std::lock_guard<std::mutex> lock(mutex);
            program = launchProgram;
        }
        if (!program.empty()) crashCircuit.Record(program);
    }

    void FailLaunch(const std::shared_ptr<npide::acp::AcpClient>& failed, const std::string& what,
                    const std::string& error) {
        // Chat bubble = full readable diagnosis; status strip = short form. Both
        // carry the exit code / stderr first cause exactly once (RAC-96): when
        // AcpClient already embedded them in `error`, nothing is appended.
        const std::optional<int> exitCode =
            failed != nullptr ? failed->lastExitCode() : std::nullopt;
        const std::string stderrTail = failed != nullptr ? failed->recentStderr() : std::string();
        const std::string diagnosis =
            AgentPanel::ComposeFailureDiagnosis(error, exitCode, stderrTail);
        if (failed != nullptr) failed->stop();
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (client == failed) client.reset();  // AGENT-R10-01: allow retry
        }
        connecting.store(false);
        ready.store(false);
        SetStatus(AgentPanel::ComposeFailureStatus(what, error, exitCode));
        // Single system message in the conversation with the full diagnosis.
        AddMessage(AgentMessageRole::System, what + ": " + diagnosis);
    }

    // ACP-R10-01: an executable the trust policy cannot classify as L1/L2 (or a
    // manually typed/browsed path) needs one explicit human confirmation; only
    // then is it forwarded as `manuallyApproved` to AcpClient.
    bool ConfirmUntrustedLaunch(const std::string& program, const std::string& reason) {
        if (owner == nullptr || owner->hwnd() == nullptr) return true;
        ModalCardSpec spec;
        spec.title = "启动未受信 ACP Agent？";
        spec.lines.push_back(ModalLine{"程序: " + program, ModalLineStyle::Mono});
        spec.lines.push_back(ModalLine{
            reason.empty() ? "该可执行文件未被自动信任（L3），仅在确认来源可信后继续。"
                           : reason,
            ModalLineStyle::Error});
        spec.lines.push_back(ModalLine{"确认后本次启动将以「手工批准」标记传给信任策略。",
                                       ModalLineStyle::Muted});
        spec.buttons.push_back(ModalButton{0, "取消", false, true, true});
        spec.buttons.push_back(ModalButton{1, "仍然启动", true, false, false});
        spec.footerHint = "默认焦点在「取消」；Esc 取消。";
        return ModalCard::show(owner->hwnd(), spec) == 1;
    }

    void Launch() {
        if (ClientCopy() != nullptr || connecting.load()) return;
        std::string program = TrimAscii(programField.Utf8());
        if (program.empty() && host.pickExecutable) program = host.pickExecutable();
        if (program.empty()) {
            SetStatus("请选择或输入 ACP Agent 可执行文件（如 Claude Code 的 ACP 入口）");
            return;
        }
        programField.SetText(npide::Utf8ToWide(program));
        const std::string workspace = host.workspaceRoot ? host.workspaceRoot() : std::string();
        // v1.4.2 (ACP-R11-01 / SR-27): no trusted workspace is a user-actionable
        // state, not the client's English "no trusted working directory" error.
        if (workspace.empty()) {
            const std::string guidance =
                "未打开受信工作区，无法启动 ACP Agent。\n请先通过「文件 → 打开文件夹…」"
                "打开一个受信工作区（或在设置中选择工作区根目录），再启动 Agent。";
            SetStatus("未打开受信工作区：请先通过「文件 → 打开文件夹…」打开工作区");
            AddMessage(AgentMessageRole::System, guidance);
            return;
        }
        // v1.4.2 (AGENT-R11-02 / BR-95): the crash circuit lives on the panel, so
        // it survives the per-attempt AcpClient rebuild. Three abnormal exits in
        // the window block automatic starts until the user resets the cooldown.
        if (crashCircuit.ShouldBlock(program)) {
            const std::string blocked =
                "Agent「" + program + "」最近连续崩溃 " +
                std::to_string(crashCircuit.CrashCount(program)) + " 次（窗口 " +
                std::to_string(crashCircuit.windowMs() / 1000) +
                " 秒），已触发崩溃熔断并拦截自动启动。\n请检查安装/权限后，展开 ⚙ "
                "快捷设置点击「重置熔断」再重试。";
            SetStatus("已拦截启动：崩溃熔断已打开（可点 ⚙ → 重置熔断）");
            AddMessage(AgentMessageRole::System, blocked);
            return;
        }
        npide::acp::AcpClientOptions options;
        options.program = program;
        options.arguments = SplitArguments(TrimAscii(argsField.Utf8()));
        options.workingDirectory = workspace;
        options.workspaceRoot = workspace;
        options.initializeTimeoutMs = 20'000;
        options.requestTimeoutMs = 30'000;
        options.permissionMode = acpSettings.permissionMode;
        // v1.4.2 (ACP-R11-02 / BR-99): a configured session/update bound must
        // actually reach AcpClient (it was previously ignored).
        options.maxSessionUpdates =
            acpSettings.maxSessionUpdates > 0
                ? static_cast<std::size_t>(acpSettings.maxSessionUpdates)
                : 0;
        // v1.4.2 (ACP-R11-01 / BR-94): controlled per-profile environment.
        // v1.4.3 (AGENT-R12-01 / SR-30 / RAC-93): resolved through a MANDATORY
        // double factor - the index must be live AND its program must still equal
        // the program being launched (path::EqualI). A stale selection is cleared
        // here; only an exact (program, argumentsText) saved-profile match may
        // then contribute env (matching by name/id alone is forbidden), so an old
        // profile's env can never leak into a different executable.
        {
            const std::string argumentsText = TrimAscii(argsField.Utf8());
            AgentLaunchEnvironment inherited = AgentPanel::ResolveLaunchEnvironment(
                selectedProfile, choices, program, argumentsText, acpSettings.savedProfiles);
            selectedProfile = inherited.matchedProfile;
            options.environment = std::move(inherited.variables);
        }
        // v1.4.2 (ACP-R11-01 / SR-27): shared_ptr by value: the connectThread
        // below copies `options`, so the policy outlives any workspace rebuild.
        std::shared_ptr<const npide::ToolchainTrustPolicy> policy;
        if (host.trustPolicy) policy = host.trustPolicy();
        options.trustPolicy = policy;
        // L3 / manual paths: one explicit human confirmation before launch.
        bool requireApproval =
            selectedProfile >= 0 && static_cast<std::size_t>(selectedProfile) < choices.size() &&
            choices[static_cast<std::size_t>(selectedProfile)].trustLevel == "L3";
        std::string approvalReason;
        if (policy != nullptr) {
            const npide::TrustVerdict verdict =
                policy->classify(npide::path::PathFromUtf8(program));
            if (!verdict.executionAllowed) {
                requireApproval = true;
                approvalReason = verdict.reason;
            }
        } else {
            requireApproval = true;  // no policy: fail closed, ask the user
        }
        options.manuallyApproved = false;
        if (requireApproval) {
            if (!ConfirmUntrustedLaunch(program, approvalReason)) {
                SetStatus("已取消启动（未受信 Agent 未获手工批准）");
                return;
            }
            options.manuallyApproved = true;
        }

        // v1.4.3 (RAC-93 evidence): the host may observe the fully resolved
        // launch options on the UI thread right before AcpClient::start(). Null
        // in production; it never alters the launch.
        if (host.launchOptionsObserver) host.launchOptionsObserver(options);

        {
            std::lock_guard<std::mutex> lock(mutex);
            launchProgram = program;
            sessionAgentLabel.clear();
        }
        auto newClient = std::make_shared<npide::acp::AcpClient>();
        newClient->setCallbacks(BuildCallbacks());
        {
            std::lock_guard<std::mutex> lock(mutex);
            client = newClient;
        }
        connecting.store(true);
        ready.store(false);
        SetStatus("正在启动并握手 ACP Agent…");
        AddMessage(AgentMessageRole::System, "启动 Agent: " + program);
        focusedField = 0;
        if (connectThread.joinable()) connectThread.join();
        connectThread = std::thread([this, newClient, options]() {
            std::string error;
            if (!newClient->start(options, &error)) {
                FailLaunch(newClient, "启动失败", error);
                return;
            }
            if (!newClient->initialize(&error)) {
                FailLaunch(newClient, "initialize 失败", error);
                return;
            }
            if (!newClient->newSession(&error)) {
                FailLaunch(newClient, "session/new 失败", error);
                return;
            }
            // v1.4.2 (ACP-R11-02 / BR-99): retain and surface agentInfo / model
            // options from session/new instead of discarding them.
            const std::string agentLabel = AgentLabelFromJson(newClient->agentInfoJson());
            {
                std::lock_guard<std::mutex> lock(mutex);
                sessionAgentLabel = agentLabel;
            }
            connecting.store(false);
            ready.store(true);
            std::string readyStatus = "已连接会话 " + newClient->sessionId();
            if (!agentLabel.empty()) readyStatus += " · " + agentLabel;
            SetStatus(readyStatus);
            AddMessage(AgentMessageRole::System,
                       agentLabel.empty() ? "ACP 会话已就绪"
                                          : "ACP 会话已就绪（Agent: " + agentLabel + "）");
        });
    }

    void NewSession() {
        const std::shared_ptr<npide::acp::AcpClient> active = ClientCopy();
        if (active == nullptr || !ready.load() || promptInFlight.load()) {
            SetStatus("当前无法新建会话（Agent 未就绪或正在回复）");
            return;
        }
        ready.store(false);
        connecting.store(true);
        SetStatus("正在新建 ACP 会话…");
        if (connectThread.joinable()) connectThread.join();
        connectThread = std::thread([this, active]() {
            std::string error;
            if (!active->newSession(&error)) {
                FailLaunch(active, "新建会话失败", error);
                return;
            }
            const std::string agentLabel = AgentLabelFromJson(active->agentInfoJson());
            {
                std::lock_guard<std::mutex> lock(mutex);
                sessionAgentLabel = agentLabel;
            }
            connecting.store(false);
            ready.store(true);
            SetStatus("已连接会话 " + active->sessionId());
            AddMessage(AgentMessageRole::System, "已新建 ACP 会话");
        });
    }

    void DisconnectInternal(bool announce) {
        CloseStreamingMessages();
        StopSession();
        focusedField = 0;
        if (announce) {
            SetStatus("已断开 ACP Agent");
            AddMessage(AgentMessageRole::System, "已断开 ACP Agent");
        }
    }

    void Disconnect() { DisconnectInternal(true); }

    void SendPrompt() {
        const std::shared_ptr<npide::acp::AcpClient> active = ClientCopy();
        if (!ready.load() || promptInFlight.load() || active == nullptr) return;
        const std::string text = TrimAscii(promptField.Utf8());
        if (text.empty()) return;
        promptField.Clear();
        focusedField = 0;
        AddMessage(AgentMessageRole::User, text);
        promptInFlight.store(true);
        SetStatus("等待 Agent 回复…");
        if (promptThread.joinable()) promptThread.join();
        promptThread = std::thread([this, active, text]() {
            std::string error;
            const bool ok = active->prompt(text, &error);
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
        const std::shared_ptr<npide::acp::AcpClient> active = ClientCopy();
        if (active != nullptr && promptInFlight.load()) {
            std::string error;
            if (!active->cancelPrompt(&error)) SetStatus("取消失败: " + error);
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

    // ---- quick settings actions --------------------------------------

    void SelectProfile(int index) {
        if (index < 0 || static_cast<std::size_t>(index) >= choices.size()) return;
        if (Connected() || connecting.load()) {
            if (AgentPanel::EventEndsSession(AgentPanel::SessionEvent::SwitchProfile)) {
                DisconnectInternal(false);
                AddMessage(AgentMessageRole::System, "切换 Agent Profile：原会话已结束");
            }
        }
        const AgentProfileChoice& choice = choices[static_cast<std::size_t>(index)];
        // v1.4.3 (AGENT-R12-01 / SR-30): a drop-down switch rewrites programField,
        // so the previous selection is invalidated first. Only a persisted
        // (saved) profile may re-establish the index; a discovered local-path row
        // keeps selectedProfile = -1 and therefore never inherits an env block.
        programField.SetText(npide::Utf8ToWide(choice.program));
        argsField.SetText(npide::Utf8ToWide(choice.argumentsText));
        selectedProfile = choice.saved ? index : -1;
        acpSettings.activeProfileId = choice.id;
        if (choice.saved) {
            for (const npide::AcpProfileSettings& saved : acpSettings.savedProfiles) {
                if (saved.id != choice.id) continue;
                acpSettings.permissionMode = saved.permissionMode;
                ApplySettingsMirrors();
                break;
            }
        }
        PersistSettings();
        profileMenuOpen = false;
        SetStatus("已选择 Profile: " + choice.name);
        Invalidate();
    }

    void SaveCurrentAsProfile() {
        const std::string program = TrimAscii(programField.Utf8());
        if (program.empty()) {
            SetStatus("请先选择/输入 Agent 可执行文件，再保存为预设");
            return;
        }
        const std::string arguments = TrimAscii(argsField.Utf8());
        const std::string id = AgentPanel::SaveCurrentProfile(
            &acpSettings, npide::path::FileName(program), program, arguments,
            CurrentPermissionMode());
        PersistSettings();
        RefreshChoices();
        selectedProfile = -1;
        for (std::size_t index = 0; index < choices.size(); ++index) {
            if (choices[index].id == id) {
                selectedProfile = static_cast<int>(index);
                break;
            }
        }
        SetStatus("已保存当前配置为预设（config.json acp.savedProfiles）");
    }

    void DeleteSelectedProfile() {
        if (selectedProfile < 0 || static_cast<std::size_t>(selectedProfile) >= choices.size() ||
            !choices[static_cast<std::size_t>(selectedProfile)].saved) {
            SetStatus("当前没有可删除的自存预设（自动探测项不可删除）");
            return;
        }
        const std::string id = choices[static_cast<std::size_t>(selectedProfile)].id;
        AgentPanel::DeleteSavedProfile(&acpSettings, id);
        PersistSettings();
        RefreshChoices();
        selectedProfile = -1;
        SetStatus("已删除预设");
        Invalidate();
    }

    // ---- layout helpers ----------------------------------------------

    float MessageHeight(const AgentMessageModel& message, float width) const {
        if (message.role == AgentMessageRole::Tool) return 46.0f;
        float textHeight = 0.0f;
        if (fonts != nullptr && !message.text.empty()) {
            // v1.4.2 (AGENT-R11-01 / BR-93): FontManager::measureHeight() now
            // applies the same WRAP as the drawText(..., wrap=true) call below,
            // so a wrapped path / multi-paragraph reply returns its real height.
            textHeight = fonts->measureHeight(npide::Utf8ToWide(message.text), fonts->ui(),
                                              std::max(20.0f, width), true);
        }
        return AgentPanel::ComposeMessageHeight(textHeight);
    }

    RectF TextArea(const RectF& rect) const { return rect.inset(7.0f, 0.0f); }

    void DrawField(D2DContext& context, const RectF& rect, AgentTextField& field,
                   const char* placeholder, const AgentPalette& palette, bool keyboardFocus) {
        const RectF area = TextArea(rect);
        context.fillRoundedRect(rect, 5.0f, palette.field);
        context.strokeRoundedRect(rect, 5.0f,
                                  keyboardFocus ? palette.accent : palette.fieldBorder,
                                  keyboardFocus ? 1.6f : 1.0f);
        if (fonts == nullptr || area.empty()) return;
        IDWriteTextFormat* format = fonts->uiSmall();
        const std::wstring& text = field.text();
        if (text.empty()) {
            context.drawTextEllipsis(std::string_view(placeholder), format, area, palette.muted,
                                     DWRITE_TEXT_ALIGNMENT_LEADING,
                                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (keyboardFocus) {
                const RectF caret =
                    RectF::FromXYWH(area.left, area.top + 4.0f, 1.5f,
                                    std::max(2.0f, area.height() - 8.0f));
                context.fillRect(caret, palette.caret);
                caretRect = caret;
            }
            return;
        }
        const float caretX = fonts->measureWidth(
            std::wstring_view(text).substr(0, field.caret()), format);
        // v1.4.2 (AGENT-R11-02 / BR-95): shared with PlaceCaret() so a click and
        // the painted caret use exactly the same horizontal scroll offset.
        const float scroll =
            keyboardFocus ? AgentPanel::FieldScrollOffset(caretX, area.width()) : 0.0f;
        context.pushClip(area);
        if (field.hasSelection()) {
            const float beginX = fonts->measureWidth(
                std::wstring_view(text).substr(0, field.selectionBegin()), format);
            const float endX = fonts->measureWidth(
                std::wstring_view(text).substr(0, field.selectionEnd()), format);
            const RectF selection =
                RectF::FromLTRB(area.left + beginX - scroll, area.top + 3.0f,
                                area.left + endX - scroll, area.bottom - 3.0f)
                    .intersect(area);
            if (!selection.empty()) context.fillRect(selection, palette.selection);
        }
        context.drawText(
            std::wstring_view(text), format,
            RectF::FromLTRB(area.left - scroll, area.top, area.left - scroll + 1.0e6f,
                            area.bottom),
            palette.foreground, DWRITE_TEXT_ALIGNMENT_LEADING,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        if (keyboardFocus) {
            const float x = area.left + caretX - scroll;
            if (x >= area.left - 1.0f && x <= area.right + 1.0f) {
                const RectF caret =
                    RectF::FromXYWH(x, area.top + 4.0f, 1.5f,
                                    std::max(2.0f, area.height() - 8.0f));
                context.fillRect(caret, palette.caret);
                caretRect = caret;
                if (!imeComposition.empty()) {
                    context.drawText(
                        std::wstring_view(imeComposition), format,
                        RectF::FromLTRB(x, area.top, area.right, area.bottom), palette.accent,
                        DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                        true);
                    const float endX =
                        std::min(area.right,
                                 x + fonts->measureWidth(std::wstring_view(imeComposition), format));
                    context.drawLine(PointF{x, area.bottom - 3.0f},
                                     PointF{std::max(x + 1.0f, endX), area.bottom - 3.0f},
                                     palette.accent, 1.0f);
                }
            }
        }
        context.popClip();
    }

    // v1.4.3 (AGENT-R12-02 / BR-105 / RAC-96): `fieldWasFocused` is the state
    // captured by onMouseDown() BEFORE it set hasFocus/focusedField. DrawField()
    // only scrolls a focused field, so a click that first focuses an unfocused
    // long path must map the caret at scroll 0; later clicks keep the
    // scroll-corrected mapping so the caret stays under the pointer.
    void PlaceCaret(AgentTextField& field, const RectF& rect, float pointX,
                    bool fieldWasFocused) {
        lastCaretClickWasFocused = fieldWasFocused;
        if (fonts == nullptr) {
            field.End(false);
            return;
        }
        IDWriteTextFormat* format = fonts->uiSmall();
        const RectF area = TextArea(rect);
        const std::wstring& text = field.text();
        // v1.4.2 (AGENT-R11-02 / BR-95): DrawField() paints the text shifted left
        // by the horizontal scroll needed to keep the caret visible. The click
        // position must be converted back into that scrolled text-run space or a
        // long absolute path places the caret `scroll` DIP to the left.
        const float caretX = fonts->measureWidth(
            std::wstring_view(text).substr(0, field.caret()), format);
        const float scroll =
            AgentPanel::ClickCaretScroll(fieldWasFocused, caretX, area.width());
        const float target = pointX - area.left + scroll;
        const auto measurePrefix = [this, format](std::wstring_view prefix) {
            return fonts != nullptr ? fonts->measureWidth(prefix, format) : 0.0f;
        };
        field.SetCaret(AgentPanel::CaretIndexForRunX(text, target, measurePrefix));
    }
};

// ---------------------------------------------------------------- panel API

AgentPanel::AgentPanel(MainWindow* owner) : impl_(std::make_shared<Impl>()) {
    impl_->owner = owner;
}

AgentPanel::~AgentPanel() {
    impl_->shuttingDown.store(true);
    impl_->StopSession();  // AGENT-R10-01: destruction is the only silent stop
}

void AgentPanel::bindHost(AgentPanelHost host, FontManager* fonts) {
    impl_->host = std::move(host);
    impl_->fonts = fonts;
}

void AgentPanel::setCommands(CommandController* commands) { impl_->commands = commands; }

void AgentPanel::show() {
    Impl& impl = *impl_;
    impl.visible = true;
    if (!impl.settingsLoaded) impl.RestoreSettings();
    if (impl.choices.empty() && impl.host.discoverProfiles) impl.RefreshProfiles();
    impl.Invalidate();
}

void AgentPanel::hide() {
    Impl& impl = *impl_;
    if (!impl.visible) return;
    impl.visible = false;
    impl.hasFocus = false;
    impl.profileMenuOpen = false;
    impl.imeComposition.clear();
    // BR-87: hiding is a pure view operation; the ACP session is preserved.
    if (EventEndsSession(AgentPanel::SessionEvent::Hide)) impl.StopSession();
    impl.Invalidate();
}

void AgentPanel::toggle() {
    if (impl_->visible) {
        hide();
    } else {
        show();
    }
}

bool AgentPanel::visible() const { return impl_->visible; }

void AgentPanel::setFocused(bool focused) {
    if (impl_->hasFocus == focused) return;
    impl_->hasFocus = focused;
    if (!focused) {
        impl_->imeComposition.clear();
        impl_->profileMenuOpen = false;
    }
    impl_->Invalidate();
}

bool AgentPanel::focused() const { return impl_->hasFocus; }

bool AgentPanel::onImeStartComposition() {
    Impl& impl = *impl_;
    if (!impl.visible || !impl.hasFocus) return false;
    impl.imeComposition.clear();
    impl.Invalidate();
    return true;
}

bool AgentPanel::onImeComposition(std::wstring_view text, bool commit) {
    Impl& impl = *impl_;
    if (!impl.visible || !impl.hasFocus) return false;
    if (commit) {
        if (!text.empty()) {
            AgentTextField& field =
                impl.focusedField == 1   ? impl.programField
                : impl.focusedField == 2 ? impl.argsField
                                         : impl.promptField;
            // v1.4.3 (AGENT-R12-01 / SR-30): an IME commit that rewrites the
            // executable path invalidates the selected profile immediately.
            if (field.Insert(text)) {  // UTF-16 -> UTF-8 happens as one conversion
                impl.InvalidateSelectedProfileIfProgramEdited(field);
            }
        }
        impl.imeComposition.clear();
    } else {
        impl.imeComposition.assign(text);
    }
    impl.Invalidate();
    return true;
}

bool AgentPanel::onImeEndComposition() {
    Impl& impl = *impl_;
    if (!impl.visible || !impl.hasFocus) return false;
    impl.imeComposition.clear();
    impl.Invalidate();
    return true;
}

RectF AgentPanel::imeCaretRect() const { return impl_->caretRect; }

std::string AgentPanel::promptTextUtf8() const { return impl_->promptField.Utf8(); }

void AgentPanel::showCaptureDemoMessages() {
    Impl& impl = *impl_;
    show();  // make the dock visible so the screenshot shows the entries
    // RAC-84: a long absolute launch path must wrap to >= 2 lines instead of
    // being clipped to a single line height.
    impl.AddMessage(AgentMessageRole::System,
                    "启动 Agent: D:\\DSh workspace\\NotePad-LiteIDE-1.4.1-acp-backup\\"
                    "dsh-acp-launcher.exe");
    // RAC-85: an abnormal exit must be shown with its exit code and the
    // sanitized stderr first cause instead of a generic one-liner.
    impl.AddMessage(
        AgentMessageRole::System,
        "Agent 已退出 (code 1)：Error: EPERM: operation not permitted, open "
        "'C:\\Users\\31162\\.dsh\\profiles\\acp\\cordis.yml'");
    impl.SetStatus("演示消息已注入：多行折行 + 退出码/stderr 诊断");
}

std::vector<AgentMessageModel> AgentPanel::conversationMessages() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->messages;
}

// ---- v1.4.3 (RAC-93 / RAC-96) evidence accessors --------------------------

void AgentPanel::installLayoutForTest(const RectF& bounds, bool connected) {
    Impl& impl = *impl_;
    // Exactly what paint() installs, so onMouseDown() hit testing is exercised
    // without a D2D device or an HWND.
    impl.layout = ComputeLayout(bounds, connected, impl.quickSettingsExpanded);
}

int AgentPanel::selectedProfileIndexForTest() const { return impl_->selectedProfile; }

std::string AgentPanel::programTextUtf8() const { return impl_->programField.Utf8(); }

void AgentPanel::setProgramTextForTest(std::wstring_view text) {
    Impl& impl = *impl_;
    impl.programField.SetText(std::wstring(text));
    // Same invalidation a user edit performs: the path was rewritten.
    impl.InvalidateSelectedProfileIfProgramEdited(impl.programField);
    impl.Invalidate();
}

bool AgentPanel::pasteFocusedFieldForTest(std::wstring_view text) {
    return impl_->PasteIntoFocusedField(text);
}

bool AgentPanel::selectProfileForTest(int index) {
    Impl& impl = *impl_;
    if (index < 0 || static_cast<std::size_t>(index) >= impl.choices.size()) return false;
    impl.SelectProfile(index);
    return true;
}

bool AgentPanel::lastCaretClickWasFocusedForTest() const {
    return impl_->lastCaretClickWasFocused;
}

// ---------------------------------------------------------------- painting

void AgentPanel::paint(D2DContext& context, const RectF& bounds) {
    if (!impl_->visible || impl_->fonts == nullptr || bounds.empty()) return;
    Impl& impl = *impl_;
    FontManager& fonts = *impl.fonts;

    const bool connected = impl.Connected();
    const AgentPanelLayout layout =
        AgentPanel::ComputeLayout(bounds, connected, impl.quickSettingsExpanded);
    impl.layout = layout;
    impl.caretRect = RectF{};
    const AgentPalette palette = MakePalette(impl.ActiveTheme());
    const Theme& theme = impl.ActiveTheme();

    context.fillRoundedRect(layout.card, 10.0f, palette.card);
    context.strokeRoundedRect(layout.card.inset(0.5f), 10.0f, palette.cardBorder, 1.0f);
    context.pushClip(layout.card);

    const auto drawButton = [&](const RectF& rect, std::string_view label, int kind,
                                bool primary, bool enabled) {
        if (rect.empty()) return;
        const bool hovered = impl.hoverKind == kind;
        if (hovered && enabled) {
            context.strokeRoundedRect(rect.inset(-1.5f), 6.0f, palette.focusRing, 1.6f);
        }
        context.fillRoundedRect(rect, 5.0f,
                                primary ? (enabled ? palette.accent : palette.button)
                                        : (hovered && enabled ? palette.buttonHover
                                                             : palette.button));
        context.drawTextEllipsis(label, fonts.uiSmall(), rect.inset(3.0f, 0.0f),
                                 primary && enabled ? palette.accentText
                                                    : (enabled ? palette.foreground
                                                               : palette.muted),
                                 DWRITE_TEXT_ALIGNMENT_CENTER,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    };
    const auto drawToggle = [&](const RectF& rect, std::string_view label, bool checked,
                                int kind) {
        const bool hovered = impl.hoverKind == kind;
        context.fillRoundedRect(rect, 5.0f, hovered ? palette.buttonHover : palette.button);
        const RectF box = RectF::FromXYWH(rect.left + 6.0f, rect.center().y - 6.0f, 12.0f, 12.0f);
        context.strokeRoundedRect(box, 3.0f, checked ? palette.accent : palette.fieldBorder, 1.2f);
        if (checked) context.fillRoundedRect(box.inset(2.5f), 2.0f, palette.accent);
        context.drawTextEllipsis(label, fonts.uiSmall(),
                                 RectF::FromLTRB(box.right + 6.0f, rect.top, rect.right - 4.0f,
                                                 rect.bottom),
                                 palette.foreground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    };
    const auto drawBadge = [&](const RectF& rect, std::string_view level) {
        if (rect.empty()) return;
        context.fillRoundedRect(rect, 3.0f, BadgeColor(palette, level));
        context.drawTextEllipsis(level, fonts.uiSmall(), rect, palette.accentText,
                                 DWRITE_TEXT_ALIGNMENT_CENTER,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    };

    // ---- header ----
    context.drawText("Agent 助手", fonts.uiBold(), layout.header, palette.foreground,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
    {
        std::string hint = "Ctrl+Shift+A";
        if (impl.commands != nullptr) {
            const std::wstring shortcut =
                impl.commands->shortcutText(Command::ToggleAgentPanel);
            if (!shortcut.empty()) hint = npide::Utf16ToUtf8(shortcut);
        }
        const RectF hintRect =
            RectF::FromLTRB(layout.header.left + 102.0f, layout.header.top,
                            layout.close.left - 6.0f, layout.header.bottom);
        context.drawText(hint, fonts.uiSmall(), hintRect, palette.muted,
                         DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                         false, true);
    }
    context.fillRoundedRect(layout.close, 5.0f,
                            impl.hoverKind == kHoverClose ? palette.buttonHover : palette.button);
    context.drawText("\xC3\x97", fonts.ui(), layout.close, palette.foreground,
                     DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);

    // ---- row 1: profile quick-settings bar ----
    {
        std::string label = "Profile: ";
        if (impl.selectedProfile >= 0 &&
            static_cast<std::size_t>(impl.selectedProfile) < impl.choices.size()) {
            label += impl.choices[static_cast<std::size_t>(impl.selectedProfile)].name;
        } else {
            const std::string program = TrimAscii(impl.programField.Utf8());
            label += program.empty() ? "自动探测（未选择）" : npide::path::FileName(program);
        }
        label += "  ▼";
        drawButton(layout.profile, label, kHoverProfile, false, true);
        drawButton(layout.refresh, "↻ 探测", kHoverRefresh, false, true);
        drawButton(layout.settings, "⚙", kHoverSettings, false, true);
        drawButton(layout.saveProfile, "＋预设", kHoverSaveProfile, false, true);
        const bool canDelete =
            impl.selectedProfile >= 0 &&
            static_cast<std::size_t>(impl.selectedProfile) < impl.choices.size() &&
            impl.choices[static_cast<std::size_t>(impl.selectedProfile)].saved;
        drawButton(layout.deleteProfile, "删除", kHoverDeleteProfile, false, canDelete);
    }

    // ---- inline quick-settings popover ----
    if (impl.quickSettingsExpanded && !layout.quickPanel.empty()) {
        context.fillRoundedRect(layout.quickPanel, 6.0f, palette.header);
        context.strokeRoundedRect(layout.quickPanel, 6.0f, palette.cardBorder, 1.0f);
        const AgentPermissionMode mode = impl.CurrentPermissionMode();
        drawButton(layout.permissionAsk, "逐次审批",
                   kHoverAsk, mode == AgentPermissionMode::Ask, true);
        drawButton(layout.permissionReadOnly, "只读分析",
                   kHoverReadOnly, mode == AgentPermissionMode::ReadOnly, true);
        drawToggle(layout.allowTerminal, "允许终端", impl.allowTerminalEnabled.load(),
                   kHoverTerminal);
        drawButton(layout.clearChat, "清空对话", kHoverClearChat, false, true);
        drawToggle(layout.autoDiscover, "自动探测", impl.acpSettings.autoDiscover,
                   kHoverAutoDiscover);
        // v1.4.2 (BR-95): manual crash-circuit cooldown reset.
        drawButton(layout.crashReset, "重置熔断", kHoverCrashReset, false, true);
    }

    // ---- row 2: launch fields / connected capsule ----
    if (!connected) {
        impl.DrawField(context, layout.program, impl.programField,
                       "Agent 可执行文件路径…", palette, impl.hasFocus && impl.focusedField == 1);
        drawButton(layout.browse, "浏览…", kHoverBrowse, false, true);
        drawButton(layout.launch, impl.connecting.load() ? "连接中…" : "启动 Agent",
                   kHoverLaunch, true, true);
        impl.DrawField(context, layout.args, impl.argsField,
                       "启动参数（可选，ACP 入口参数）…", palette,
                       impl.hasFocus && impl.focusedField == 2);
    } else {
        const std::string sessionId = impl.SessionId();
        // v1.4.2 (ACP-R11-02 / BR-99): show the session/new agentInfo label.
        std::string agentLabel;
        {
            std::lock_guard<std::mutex> lock(impl.mutex);
            agentLabel = impl.sessionAgentLabel;
        }
        std::string capsule = "● 已连接 ";
        if (impl.selectedProfile >= 0 &&
            static_cast<std::size_t>(impl.selectedProfile) < impl.choices.size()) {
            capsule += impl.choices[static_cast<std::size_t>(impl.selectedProfile)].name;
        } else {
            capsule += "ACP Agent";
        }
        capsule += " · " + (sessionId.empty() ? std::string("(session)") : sessionId);
        if (!agentLabel.empty()) capsule += " · " + agentLabel;
        context.fillRoundedRect(layout.connectedPill, 12.0f,
                                ColorHex(0x1B7F3B, theme.dark ? 0.20f : 0.10f));
        context.strokeRoundedRect(layout.connectedPill, 12.0f, palette.success, 1.0f);
        context.drawTextEllipsis(capsule, fonts.uiSmall(), layout.connectedPill.inset(10.0f, 0.0f),
                                 palette.success, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        drawButton(layout.disconnect, "断开", kHoverDisconnect, false, true);
        drawButton(layout.newSession, "新会话", kHoverNewSession, false, true);
    }

    // ---- row 3: status/error strip + stop/cancel (outside messagesRect) ----
    {
        std::string status;
        bool promptBusy = false;
        {
            std::lock_guard<std::mutex> lock(impl.mutex);
            status = impl.statusMessage;
            promptBusy = impl.promptInFlight.load();
        }
        const bool busy = promptBusy || impl.connecting.load();
        const bool error = LooksLikeError(status);
        context.drawTextEllipsis(status, fonts.uiSmall(), layout.status,
                                 error ? palette.danger : palette.muted,
                                 DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (busy) {
            drawButton(layout.cancel, promptBusy ? "取消" : "停止", kHoverCancel, false, true);
        }
    }

    // ---- conversation (precise IDWriteTextLayout heights) ----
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
    std::vector<float> heights;
    heights.reserve(messages.size());
    float contentHeight = 0.0f;
    const float messageWidth = std::max(20.0f, layout.messages.width() - 8.0f);
    for (const AgentMessageModel& message : messages) {
        const float height = impl.MessageHeight(message, messageWidth);
        heights.push_back(height);
        contentHeight += height;
    }
    impl.contentHeight = contentHeight;
    const float maxScroll = std::max(0.0f, contentHeight - layout.messages.height());
    if (impl.scrollToBottom) {
        impl.scrollOffset = maxScroll;
        impl.scrollToBottom = false;
    }
    impl.scrollOffset = std::clamp(impl.scrollOffset, 0.0f, maxScroll);

    context.fillRoundedRect(layout.messages, 8.0f, palette.codeBackground);
    context.pushClip(layout.messages);
    float y = layout.messages.top + 6.0f - impl.scrollOffset;
    for (std::size_t index = 0; index < messages.size(); ++index) {
        const AgentMessageModel& message = messages[index];
        const float height = heights[index];
        const RectF entry = RectF::FromXYWH(layout.messages.left + 4.0f, y, messageWidth,
                                            height);
        if (entry.bottom >= layout.messages.top && entry.top <= layout.messages.bottom) {
            const D2D1_COLOR_F roleColor = RoleColor(palette, message.role);
            if (message.role == AgentMessageRole::Tool) {
                context.fillRoundedRect(entry, 6.0f, palette.card);
                context.strokeRoundedRect(entry, 6.0f, palette.cardBorder, 1.0f);
                context.drawTextEllipsis(
                    message.toolTitle.empty() ? std::string_view("工具调用")
                                              : std::string_view(message.toolTitle),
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
                         layout.messages.inset(12.0f), palette.muted,
                         DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true,
                         true);
    }
    context.popClip();

    // ---- composer ----
    if (connected) {
        impl.DrawField(context, layout.input, impl.promptField, "向 Agent 发送提示…", palette,
                       impl.hasFocus && impl.focusedField == 0);
    } else {
        impl.DrawField(context, layout.input, impl.promptField,
                       "启动 Agent 后可发送提示…", palette,
                       impl.hasFocus && impl.focusedField == 0);
    }
    drawButton(layout.send, "发送", kHoverSend, connected, connected);

    // ---- permission card (overlay above the conversation) ----
    if (permissionVisible) {
        const float cardWidth = std::min(layout.messages.width() - 8.0f, 460.0f);
        const float visibleDiff =
            std::min<float>(static_cast<float>(diff.size()), 9.0f);
        const float permissionHeight = 44.0f + visibleDiff * kLineHeight + 44.0f;
        impl.permissionRect =
            RectF::FromXYWH(layout.messages.center().x - cardWidth * 0.5f,
                            std::min(layout.messages.bottom - permissionHeight,
                                     layout.messages.top + 20.0f),
                            cardWidth, permissionHeight);
        impl.approveRect = RectF::FromXYWH(impl.permissionRect.right - kPadding - 132.0f,
                                           impl.permissionRect.bottom - 36.0f, 132.0f, 28.0f);
        impl.rejectRect = RectF::FromXYWH(impl.approveRect.left - 6.0f - 96.0f,
                                          impl.permissionRect.bottom - 36.0f, 96.0f, 28.0f);
        context.fillRect(layout.messages, ColorHex(0x000000, 0.20f));
        context.fillRoundedRect(impl.permissionRect, 8.0f, palette.card);
        context.strokeRoundedRect(impl.permissionRect, 8.0f, palette.warning, 1.6f);
        context.drawTextEllipsis(
            "权限请求: Agent 要写入 " + npide::path::FileName(pendingPath), fonts.uiBold(),
            RectF::FromLTRB(impl.permissionRect.left + kPadding, impl.permissionRect.top + 4.0f,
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
        drawButton(impl.rejectRect, "取消 (默认)", kHoverReject, false, true);
        drawButton(impl.approveRect, "批准并单步应用", kHoverApprove, true, true);
    }

    // ---- profile drop-down overlay (drawn last, opaque) ----
    impl.profileRowRects.clear();
    if (impl.profileMenuOpen) {
        const float rowHeight = 22.0f;
        const std::size_t maxRows = std::min<std::size_t>(impl.choices.size(), 8);
        const float menuHeight =
            maxRows == 0 ? rowHeight + 4.0f : static_cast<float>(maxRows) * rowHeight + 4.0f;
        RectF menu = RectF::FromXYWH(layout.profile.left, layout.profile.bottom + 2.0f,
                                     layout.profile.width() + 46.0f + 30.0f + 52.0f + 42.0f +
                                         4.0f * kRowGap,
                                     menuHeight);
        if (menu.right > layout.card.right - 4.0f) {
            menu.right = layout.card.right - 4.0f;
            menu.left = std::max(layout.card.left + 4.0f, menu.right - 260.0f);
        }
        if (menu.bottom > layout.card.bottom - 4.0f) {
            menu.top = std::max(layout.card.top + 4.0f, menu.bottom - menuHeight);
            menu.bottom = std::min(layout.card.bottom - 4.0f, menu.top + menuHeight);
        }
        context.fillRoundedRect(menu, 6.0f, palette.popup);
        context.strokeRoundedRect(menu, 6.0f, palette.popupBorder, 1.0f);
        if (impl.choices.empty()) {
            context.drawTextEllipsis("未发现 Agent。点击「↻ 探测」重新扫描，或手动填写路径。",
                                     fonts.uiSmall(), menu.inset(8.0f, 0.0f), palette.muted,
                                     DWRITE_TEXT_ALIGNMENT_LEADING,
                                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        } else {
            for (std::size_t index = 0; index < maxRows; ++index) {
                const RectF row = RectF::FromXYWH(menu.left + 2.0f,
                                                  menu.top + 2.0f +
                                                      static_cast<float>(index) * rowHeight,
                                                  menu.width() - 4.0f, rowHeight);
                impl.profileRowRects.push_back(row);
                const bool hovered = HoverForRow(impl.hoverKind) == static_cast<int>(index);
                if (hovered) context.fillRoundedRect(row, 4.0f, palette.buttonHover);
                const AgentProfileChoice& choice = impl.choices[index];
                // v1.4.2 (AGENT-R11-02 / BR-95): fixed columns so the 30 DIP
                // trust badge can never cover the source text, and the level is
                // no longer duplicated as a "[Lx] " text prefix.
                const AgentProfileRowColumns columns = AgentPanel::ProfileRowColumns(row);
                context.drawTextEllipsis(choice.name, fonts.uiSmall(), columns.name,
                                         palette.foreground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                const std::string detail =
                    choice.saved ? std::string("已保存") : choice.source;
                context.drawTextEllipsis(detail, fonts.uiSmall(), columns.source,
                                         palette.muted, DWRITE_TEXT_ALIGNMENT_TRAILING,
                                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                drawBadge(columns.badge, choice.trustLevel);
            }
        }
    }

    context.popClip();
}

// ---------------------------------------------------------------- input

bool AgentPanel::onMouseMove(PointF point) {
    Impl& impl = *impl_;
    if (!impl.visible) return false;
    if (!impl.layout.card.contains(point)) {
        if (impl.hoverKind != kHoverNone) {
            impl.hoverKind = kHoverNone;
            return true;
        }
        return false;
    }
    int kind = kHoverNone;
    if (impl.profileMenuOpen) {
        for (std::size_t index = 0; index < impl.profileRowRects.size(); ++index) {
            if (impl.profileRowRects[index].contains(point)) {
                kind = kHoverProfileRow + static_cast<int>(index);
                break;
            }
        }
    } else if (impl.permissionVisible) {
        if (impl.approveRect.contains(point)) {
            kind = kHoverApprove;
        } else if (impl.rejectRect.contains(point)) {
            kind = kHoverReject;
        }
    } else {
        const AgentPanelLayout& layout = impl.layout;
        if (layout.close.contains(point)) {
            kind = kHoverClose;
        } else if (layout.profile.contains(point)) {
            kind = kHoverProfile;
        } else if (layout.refresh.contains(point)) {
            kind = kHoverRefresh;
        } else if (layout.settings.contains(point)) {
            kind = kHoverSettings;
        } else if (layout.saveProfile.contains(point)) {
            kind = kHoverSaveProfile;
        } else if (layout.deleteProfile.contains(point)) {
            kind = kHoverDeleteProfile;
        } else if (!layout.quickPanel.empty() && layout.quickPanel.contains(point)) {
            if (layout.permissionAsk.contains(point)) kind = kHoverAsk;
            else if (layout.permissionReadOnly.contains(point)) kind = kHoverReadOnly;
            else if (layout.allowTerminal.contains(point)) kind = kHoverTerminal;
            else if (layout.clearChat.contains(point)) kind = kHoverClearChat;
            else if (layout.autoDiscover.contains(point)) kind = kHoverAutoDiscover;
            else if (layout.crashReset.contains(point)) kind = kHoverCrashReset;
        } else if (impl.Connected()) {
            if (layout.disconnect.contains(point)) kind = kHoverDisconnect;
            else if (layout.newSession.contains(point)) kind = kHoverNewSession;
        } else {
            if (layout.launch.contains(point)) kind = kHoverLaunch;
            else if (layout.browse.contains(point)) kind = kHoverBrowse;
        }
        if (kind == kHoverNone) {
            if (layout.cancel.contains(point) &&
                (impl.promptInFlight.load() || impl.connecting.load())) {
                kind = kHoverCancel;
            } else if (layout.send.contains(point)) {
                kind = kHoverSend;
            }
        }
    }
    if (kind != impl.hoverKind) {
        impl.hoverKind = kind;
        return true;
    }
    return false;
}

bool AgentPanel::onMouseDown(PointF point, MouseButton button) {
    Impl& impl = *impl_;
    if (!impl.visible || !impl.layout.card.contains(point)) return false;
    // v1.4.3 (AGENT-R12-02 / BR-105 / RAC-96): capture the PRE-click focus state
    // before the click itself takes keyboard ownership. A first click on an
    // unfocused long path is painted at scroll=0 (DrawField), so its caret must
    // be mapped at scroll=0 too (<= 1 px drift).
    const bool wasFocusedBeforeClick = impl.hasFocus;
    // Clicking anywhere inside the dock takes keyboard/IME ownership (SR-26).
    impl.hasFocus = true;
    if (button != MouseButton::Left) return true;  // swallow right/middle over the card
    if (impl.profileMenuOpen) {
        for (std::size_t index = 0; index < impl.profileRowRects.size(); ++index) {
            if (impl.profileRowRects[index].contains(point)) {
                impl.SelectProfile(static_cast<int>(index));
                impl.Invalidate();
                return true;
            }
        }
        impl.profileMenuOpen = false;
        impl.Invalidate();
        return true;
    }
    if (impl.permissionVisible) {
        if (impl.approveRect.contains(point)) {
            impl.DecidePermission(true);
        } else if (impl.rejectRect.contains(point)) {
            impl.DecidePermission(false);
        }
        return true;  // modal while a permission request is pending
    }
    const AgentPanelLayout& layout = impl.layout;
    if (layout.close.contains(point)) {
        hide();
        return true;
    }
    if (layout.profile.contains(point)) {
        impl.profileMenuOpen = !impl.profileMenuOpen;
        if (impl.profileMenuOpen && impl.choices.empty() && impl.host.discoverProfiles) {
            impl.RefreshProfiles();
        }
        impl.Invalidate();
        return true;
    }
    if (layout.refresh.contains(point)) {
        impl.RefreshProfiles();
        impl.SetStatus("已重新探测本机 ACP Agent");
        return true;
    }
    if (layout.settings.contains(point)) {
        impl.quickSettingsExpanded = !impl.quickSettingsExpanded;
        impl.Invalidate();
        return true;
    }
    if (layout.saveProfile.contains(point)) {
        impl.SaveCurrentAsProfile();
        impl.Invalidate();
        return true;
    }
    if (layout.deleteProfile.contains(point)) {
        impl.DeleteSelectedProfile();
        return true;
    }
    if (!layout.quickPanel.empty() && layout.quickPanel.contains(point)) {
        if (layout.permissionAsk.contains(point)) {
            impl.SetPermissionMode(AgentPermissionMode::Ask);
        } else if (layout.permissionReadOnly.contains(point)) {
            impl.SetPermissionMode(AgentPermissionMode::ReadOnly);
        } else if (layout.allowTerminal.contains(point)) {
            impl.SetAllowTerminal(!impl.allowTerminalEnabled.load());
        } else if (layout.clearChat.contains(point)) {
            impl.ClearConversation();
        } else if (layout.autoDiscover.contains(point)) {
            impl.SetAutoDiscover(!impl.acpSettings.autoDiscover);
        } else if (layout.crashReset.contains(point)) {
            // v1.4.2 (BR-95): manual cooldown reset for the panel crash circuit.
            impl.crashCircuit.ResetAll();
            impl.SetStatus("已重置 ACP 崩溃熔断冷却，可重新启动 Agent");
            impl.Invalidate();
        }
        return true;
    }
    if (impl.Connected()) {
        if (layout.disconnect.contains(point)) {
            impl.Disconnect();
            return true;
        }
        if (layout.newSession.contains(point)) {
            impl.NewSession();
            return true;
        }
    } else {
        if (layout.launch.contains(point)) {
            impl.Launch();
            return true;
        }
        if (layout.browse.contains(point)) {
            if (impl.host.pickExecutable) {
                const std::string picked = impl.host.pickExecutable();
                if (!picked.empty()) {
                    // v1.4.3 (AGENT-R12-01 / SR-30): browsing replaces the
                    // executable path -> the old selected profile is invalid.
                    impl.programField.SetText(npide::Utf8ToWide(picked));
                    impl.selectedProfile = -1;
                }
                impl.Invalidate();
            }
            return true;
        }
        if (layout.program.contains(point)) {
            const bool fieldWasFocused = wasFocusedBeforeClick && impl.focusedField == 1;
            impl.focusedField = 1;
            impl.PlaceCaret(impl.programField, layout.program, point.x, fieldWasFocused);
            impl.Invalidate();
            return true;
        }
        if (layout.args.contains(point)) {
            const bool fieldWasFocused = wasFocusedBeforeClick && impl.focusedField == 2;
            impl.focusedField = 2;
            impl.PlaceCaret(impl.argsField, layout.args, point.x, fieldWasFocused);
            impl.Invalidate();
            return true;
        }
    }
    if ((impl.promptInFlight.load() || impl.connecting.load()) &&
        layout.cancel.contains(point)) {
        impl.CancelPrompt();
        return true;
    }
    if (layout.send.contains(point)) {
        impl.SendPrompt();
        return true;
    }
    if (layout.input.contains(point)) {
        const bool fieldWasFocused = wasFocusedBeforeClick && impl.focusedField == 0;
        impl.focusedField = 0;
        impl.PlaceCaret(impl.promptField, layout.input, point.x, fieldWasFocused);
        impl.Invalidate();
        return true;
    }
    return true;  // click inside the dock is always consumed
}

bool AgentPanel::onMouseUp(PointF point, MouseButton) {
    Impl& impl = *impl_;
    if (!impl.visible) return false;
    if (impl.layout.card.contains(point)) {
        impl.Invalidate();
        return true;
    }
    return false;
}

bool AgentPanel::onMouseWheel(PointF point, float delta) {
    Impl& impl = *impl_;
    if (!impl.visible || !impl.layout.card.contains(point)) return false;
    const float maxScroll = std::max(0.0f, impl.contentHeight - impl.layout.messages.height());
    impl.scrollOffset = std::clamp(impl.scrollOffset - delta * 48.0f, 0.0f, maxScroll);
    impl.Invalidate();
    return true;
}

bool AgentPanel::onKeyDown(WPARAM virtualKey) {
    Impl& impl = *impl_;
    if (!impl.visible) return false;
    // SR-26: while the editor owns the keyboard the dock only handles Esc.
    if (!impl.hasFocus) {
        if (virtualKey == VK_ESCAPE) {
            hide();
            return true;
        }
        return false;
    }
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
    const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
    if (impl.profileMenuOpen && virtualKey == VK_ESCAPE) {
        impl.profileMenuOpen = false;
        impl.Invalidate();
        return true;
    }
    if (virtualKey == VK_ESCAPE) {
        if (impl.quickSettingsExpanded) {
            impl.quickSettingsExpanded = false;
            impl.Invalidate();
            return true;
        }
        hide();
        return true;
    }
    const bool programEditable = !impl.Connected();
    AgentTextField& field =
        impl.focusedField == 1 && programEditable
            ? impl.programField
            : (impl.focusedField == 2 && programEditable ? impl.argsField : impl.promptField);
    if (impl.focusedField != 0 && !programEditable) impl.focusedField = 0;

    // Standard clipboard chords: fully consumed, never leak into the editor.
    if (ctrl && !shift && !alt) {
        if (virtualKey == 'A') {
            field.SelectAll();
            impl.Invalidate();
            return true;
        }
        if (virtualKey == 'C') {
            std::wstring selection;
            if (field.Copy(&selection)) WriteClipboardUtf16(impl.OwnerWindow(), selection);
            return true;
        }
        if (virtualKey == 'X') {
            std::wstring selection;
            if (field.Cut(&selection)) {
                WriteClipboardUtf16(impl.OwnerWindow(), selection);
                // v1.4.3 (AGENT-R12-01 / SR-30): cutting the path edits it.
                impl.InvalidateSelectedProfileIfProgramEdited(field);
                impl.Invalidate();
            }
            return true;
        }
        if (virtualKey == 'V') {
            std::wstring clipboard;
            if (ReadClipboardUtf16(impl.OwnerWindow(), &clipboard)) {
                // Shared implementation: paste + program-edit invalidation.
                impl.PasteIntoFocusedField(clipboard);
            }
            return true;
        }
    }
    switch (virtualKey) {
        case VK_LEFT:
            field.MoveLeft(shift);
            impl.Invalidate();
            return true;
        case VK_RIGHT:
            field.MoveRight(shift);
            impl.Invalidate();
            return true;
        case VK_HOME:
            field.Home(shift);
            impl.Invalidate();
            return true;
        case VK_END:
            field.End(shift);
            impl.Invalidate();
            return true;
        case VK_BACK:
            if (field.Backspace()) impl.InvalidateSelectedProfileIfProgramEdited(field);
            impl.Invalidate();
            return true;
        case VK_DELETE:
            if (field.DeleteForward()) impl.InvalidateSelectedProfileIfProgramEdited(field);
            impl.Invalidate();
            return true;
        case VK_TAB: {
            const int maxField = programEditable ? 2 : 0;
            impl.focusedField = shift ? (impl.focusedField <= 0 ? maxField
                                                                : impl.focusedField - 1)
                                      : (impl.focusedField >= maxField ? 0
                                                                       : impl.focusedField + 1);
            impl.Invalidate();
            return true;
        }
        case VK_RETURN:
            if (impl.focusedField == 0) {
                impl.SendPrompt();
            } else if (impl.focusedField == 1 || impl.focusedField == 2) {
                impl.Launch();
            }
            return true;
        case VK_UP:
        case VK_DOWN:
        case VK_PRIOR:
        case VK_NEXT: {
            const float step = virtualKey == VK_UP || virtualKey == VK_DOWN ? 48.0f : 200.0f;
            const float maxScroll =
                std::max(0.0f, impl.contentHeight - impl.layout.messages.height());
            const float direction =
                (virtualKey == VK_UP || virtualKey == VK_PRIOR) ? -1.0f : 1.0f;
            impl.scrollOffset =
                std::clamp(impl.scrollOffset + direction * step, 0.0f, maxScroll);
            impl.Invalidate();
            return true;
        }
        default:
            break;
    }
    // Unhandled plain keys are consumed (never leak into the source buffer);
    // Ctrl/Alt chords fall through so app-wide shortcuts (Ctrl+Shift+A, ...)
    // keep working while the dock has focus.
    return !(ctrl || alt);
}

void AgentPanel::onChar(wchar_t character) {
    Impl& impl = *impl_;
    if (!impl.visible || !impl.hasFocus || impl.permissionVisible) return;
    AgentTextField& field =
        impl.focusedField == 1 && !impl.Connected()
            ? impl.programField
            : (impl.focusedField == 2 && !impl.Connected() ? impl.argsField : impl.promptField);
    // v1.4.3 (AGENT-R12-01 / SR-30): every WM_CHAR that actually lands in the
    // executable field invalidates the selected profile before the next launch.
    if (field.AppendUtf16Unit(character)) {  // high surrogate cached until the low half
        impl.InvalidateSelectedProfileIfProgramEdited(field);
    }
    impl.Invalidate();
}

}  // namespace npide::ui
