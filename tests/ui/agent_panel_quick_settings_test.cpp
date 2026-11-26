// SPDX-License-Identifier: MIT
// v1.4.1 (AGENT-R10-02 / SR-26 / BR-88 / RAC-78): window-free regression tests
// for the AgentPanel focus isolation, IME routing, single-line edit field and
// the win32-free clipboard model. No HWND / D2D device is created, so this runs
// in the regular npide_test_ui binary.
#include <string>
#include <string_view>
#include <vector>

#include "catch_amalgamated.hpp"
#include "acp/AcpClient.hpp"
#include "ui/AgentPanel.hpp"

using namespace npide::ui;

namespace {

// Explicit UTF-16 surrogate constants: the test never relies on the compiler
// encoding a source literal, it simulates the two WM_CHAR halves Windows sends.
constexpr wchar_t kHighSurrogate = 0xD83D;   // U+1F600 high half
constexpr wchar_t kLowSurrogate = 0xDE00;    // U+1F600 low half
constexpr std::string_view kEmojiUtf8 = "\xF0\x9F\x98\x80";

}  // namespace

TEST_CASE("AgentPanel permission mode ids round-trip",
          "[ui][agentpanel][quicksettings][v141]") {
    using Mode = AgentPermissionMode;
    CHECK(AgentPanel::PermissionModeId(Mode::Ask) == "ask");
    CHECK(AgentPanel::PermissionModeId(Mode::ReadOnly) == "readOnly");
    CHECK(AgentPanel::PermissionModeFromId("ask") == Mode::Ask);
    CHECK(AgentPanel::PermissionModeFromId("readOnly") == Mode::ReadOnly);
    CHECK(AgentPanel::PermissionModeFromId("read-only") == Mode::ReadOnly);
    CHECK(AgentPanel::PermissionModeFromId("") == Mode::Ask);
    CHECK(AgentPanel::PermissionModeFromId("garbage") == Mode::Ask);
    CHECK(AgentPanel::NextPermissionMode(Mode::Ask) == Mode::ReadOnly);
    CHECK(AgentPanel::NextPermissionMode(Mode::ReadOnly) == Mode::Ask);
}

TEST_CASE("AgentPanel hides the dock without ending the session policy",
          "[ui][agentpanel][quicksettings][v141]") {
    // BR-87: Esc / Ctrl+Shift+A only hides the view; only explicit disconnect,
    // profile switch or destruction may end the ACP session.
    CHECK_FALSE(AgentPanel::EventEndsSession(AgentPanel::SessionEvent::Show));
    CHECK_FALSE(AgentPanel::EventEndsSession(AgentPanel::SessionEvent::Hide));
    CHECK(AgentPanel::EventEndsSession(AgentPanel::SessionEvent::Disconnect));
    CHECK(AgentPanel::EventEndsSession(AgentPanel::SessionEvent::SwitchProfile));
}

TEST_CASE("AgentPanel profile choices merge saved presets and discovered agents",
          "[ui][agentpanel][quicksettings][v141]") {
    npide::AcpSettings settings;
    npide::AcpProfileSettings saved;
    saved.id = "saved-1";
    saved.name = "My Claude";
    saved.program = "C:/tools/claude.cmd";
    saved.arguments = {"--acp"};
    saved.permissionMode = "ask";
    settings.savedProfiles.push_back(saved);
    settings.activeProfileId = "saved-1";

    std::vector<npide::acp::AcpAgentProfile> discovered;
    npide::acp::AcpAgentProfile duplicate;  // same launch as the saved preset
    duplicate.id = "disc-claude";
    duplicate.name = "Claude";
    duplicate.program = "c:/tools/CLAUDE.cmd";  // case-insensitive duplicate
    duplicate.arguments = {"--acp"};
    duplicate.trustLevel = "L1";
    duplicate.source = "PATH";
    discovered.push_back(duplicate);
    npide::acp::AcpAgentProfile local;
    local.id = "disc-local";
    local.name = "Local Agent";
    local.program = "C:/agents/local.exe";
    local.trustLevel = "L3";
    local.needsApproval = true;
    local.source = "Zed";
    discovered.push_back(local);

    const std::vector<AgentProfileChoice> choices =
        AgentPanel::BuildProfileChoices(settings, discovered);
    REQUIRE(choices.size() == 2);
    CHECK(choices[0].saved);
    CHECK(choices[0].id == "saved-1");
    CHECK(choices[0].name == "My Claude");
    CHECK(choices[0].source == "已保存预设");
    // v1.4.2 (BR-95): no trust policy supplied here -> conservative L3 fallback
    // instead of the old unconditional "L2" (which disguised real L3 paths).
    CHECK(choices[0].trustLevel == "L3");
    CHECK_FALSE(choices[1].saved);
    CHECK(choices[1].id == "disc-local");
    CHECK(choices[1].trustLevel == "L3");
    CHECK(choices[1].source == "Zed");
    CHECK(choices[1].program == "C:/agents/local.exe");
}

TEST_CASE("AgentPanel save/delete preset round-trips through AcpSettings",
          "[ui][agentpanel][quicksettings][v141]") {
    npide::AcpSettings settings;
    const std::string first = AgentPanel::SaveCurrentProfile(
        &settings, "Agent A", "C:/a/agent.exe", "", AgentPermissionMode::Ask);
    CHECK(first == "saved-1");
    REQUIRE(settings.savedProfiles.size() == 1);
    CHECK(settings.savedProfiles[0].name == "Agent A");
    CHECK(settings.savedProfiles[0].permissionMode == "ask");
    CHECK(settings.activeProfileId == first);

    const std::string second = AgentPanel::SaveCurrentProfile(
        &settings, "Agent B", "C:/b/agent.exe", "--acp --verbose",
        AgentPermissionMode::ReadOnly);
    CHECK(second == "saved-2");
    REQUIRE(settings.savedProfiles.size() == 2);
    CHECK(settings.savedProfiles[1].permissionMode == "readOnly");
    REQUIRE(settings.savedProfiles[1].arguments.size() == 2);

    // Re-saving the same launch command updates the existing preset instead of
    // growing the drop-down with duplicates.
    const std::string same = AgentPanel::SaveCurrentProfile(
        &settings, "Agent A (renamed)", "C:/a/agent.exe", "", AgentPermissionMode::Ask);
    CHECK(same == first);
    CHECK(settings.savedProfiles.size() == 2);
    CHECK(settings.savedProfiles[0].name == "Agent A (renamed)");

    CHECK(AgentPanel::DeleteSavedProfile(&settings, first));
    CHECK(settings.savedProfiles.size() == 1);
    CHECK(settings.activeProfileId.empty());
    CHECK_FALSE(AgentPanel::DeleteSavedProfile(&settings, first));
    CHECK_FALSE(AgentPanel::DeleteSavedProfile(nullptr, "saved-1"));
}

TEST_CASE("AgentTextField edits by code point and never splits surrogate pairs",
          "[ui][agentpanel][textfield][v141]") {
    AgentTextField field;
    std::wstring withEmoji = L"ab";
    withEmoji.push_back(kHighSurrogate);
    withEmoji.push_back(kLowSurrogate);
    withEmoji += L"cd";
    field.SetText(withEmoji);
    CHECK(field.text().size() == 6);  // 4 BMP units + 2 surrogate units
    const std::string utf8 = field.Utf8();
    CHECK(utf8.size() == 8);  // 4 ASCII bytes + 4-byte emoji
    CHECK(utf8.find(kEmojiUtf8) != std::string::npos);

    // Caret movement steps over the pair as one glyph.
    field.SetCaret(2);
    CHECK(field.MoveRight(false));
    CHECK(field.caret() == 4);
    CHECK(field.MoveLeft(false));
    CHECK(field.caret() == 2);

    // Backspace at position 4 removes the WHOLE pair (never half of it).
    field.SetCaret(4);
    CHECK(field.Backspace());
    CHECK(field.text() == L"abcd");
    CHECK(field.Utf8().find(kEmojiUtf8) == std::string::npos);

    // WM_CHAR delivers the two surrogate halves as separate calls.
    AgentTextField viaUnits;
    CHECK_FALSE(viaUnits.AppendUtf16Unit(kHighSurrogate));  // cached, nothing yet
    CHECK(viaUnits.text().empty());
    CHECK(viaUnits.AppendUtf16Unit(kLowSurrogate));
    CHECK(viaUnits.Utf8() == std::string(kEmojiUtf8));

    // A stray low half is dropped, never encoded as an invalid sequence.
    AgentTextField stray;
    CHECK_FALSE(stray.AppendUtf16Unit(kLowSurrogate));
    CHECK(stray.text().empty());
}

TEST_CASE("AgentTextField selection, copy, cut and paste are UTF-16 safe",
          "[ui][agentpanel][textfield][v141]") {
    AgentTextField field;
    field.SetText(L"one two");
    CHECK(field.SelectAll());
    CHECK(field.hasSelection());
    std::wstring copied;
    CHECK(field.Copy(&copied));
    CHECK(copied == L"one two");

    field.SetCaret(0);
    field.End(true);  // extend selection from 0 to end
    CHECK(field.Cut(&copied));
    CHECK(field.text().empty());

    std::wstring emoji;
    emoji.push_back(kHighSurrogate);
    emoji.push_back(kLowSurrogate);
    CHECK(field.Paste(emoji));
    CHECK(field.Utf8() == std::string(kEmojiUtf8));
    CHECK(field.caret() == 2);

    // Deleting the selection while pasting replaces it atomically.
    field.SetText(L"abc");
    field.SelectAll();
    CHECK(field.Paste(L"xy"));
    CHECK(field.text() == L"xy");
}

TEST_CASE("AgentPanel focus state gates typing and IME input",
          "[ui][agentpanel][focus][v141]") {
    AgentPanel panel(nullptr);
    CHECK_FALSE(panel.visible());
    CHECK_FALSE(panel.focused());
    panel.show();
    CHECK(panel.visible());
    CHECK_FALSE(panel.focused());

    // Not focused: characters and IME never touch the dock fields (the editor
    // keeps the keyboard, AGENT-R10-02 root cause).
    panel.onChar(L'x');
    CHECK(panel.promptTextUtf8().empty());
    CHECK_FALSE(panel.onImeComposition(L"中文", true));
    CHECK(panel.promptTextUtf8().empty());

    panel.setFocused(true);
    CHECK(panel.focused());
    panel.onChar(L'a');
    CHECK(panel.promptTextUtf8() == "a");
    CHECK(panel.onKeyDown(VK_LEFT));  // consumed, never leaks to the editor
    CHECK(panel.onKeyDown(VK_END));
    CHECK(panel.onKeyDown(VK_BACK));
    CHECK(panel.promptTextUtf8().empty());

    // IME composition preview then a committed result string (CJK + emoji).
    CHECK(panel.onImeStartComposition());
    CHECK(panel.onImeComposition(L"中", false));
    std::wstring committed = L"中文";
    committed.push_back(kHighSurrogate);
    committed.push_back(kLowSurrogate);
    CHECK(panel.onImeComposition(committed, true));
    CHECK(panel.onImeEndComposition());
    const std::string text = panel.promptTextUtf8();
    CHECK(text.find("中文") != std::string::npos);
    CHECK(text.find(kEmojiUtf8) != std::string::npos);

    // Hiding the dock releases the keyboard ownership (session itself keeps
    // running per BR-87; the lifecycle policy is covered separately).
    panel.hide();
    CHECK_FALSE(panel.visible());
    CHECK_FALSE(panel.focused());
    CHECK_FALSE(panel.onImeComposition(L"x", true));
}

TEST_CASE("AgentPanel layout keeps the connected actions and stop button clear",
          "[ui][agentpanel][layout][v141]") {
    const RectF bounds = RectF::FromXYWH(0.0f, 32.0f, 1280.0f, 800.0f);
    const AgentPanelLayout connected =
        AgentPanel::ComputeLayout(bounds, /*connected=*/true, /*quickSettingsExpanded=*/false);
    REQUIRE_FALSE(connected.card.empty());
    CHECK(connected.card.right <= bounds.right);
    // Green capsule and [断开]/[新会话] never overlap each other or the border.
    CHECK(connected.connectedPill.right <= connected.disconnect.left);
    CHECK(connected.disconnect.right <= connected.newSession.left);
    CHECK(connected.newSession.right <= connected.card.right);
    CHECK_FALSE(connected.connectedPill.empty());
    // [取消]/[停止] live in the status strip, strictly OUTSIDE messagesRect.
    CHECK(connected.status.bottom <= connected.messages.top);
    CHECK(connected.cancel.bottom <= connected.messages.top);
    CHECK_FALSE(connected.status.intersects(connected.messages));
    CHECK_FALSE(connected.cancel.intersects(connected.messages));
    CHECK_FALSE(connected.status.intersects(connected.cancel));
    CHECK(connected.messages.bottom <= connected.input.top);

    // Row 1 buttons tile without overlap.
    CHECK(connected.profile.right <= connected.refresh.left);
    CHECK(connected.refresh.right <= connected.settings.left);
    CHECK(connected.settings.right <= connected.saveProfile.left);
    CHECK(connected.saveProfile.right <= connected.deleteProfile.left);
    CHECK(connected.deleteProfile.right <= connected.card.right);

    // Not connected: program/args fields and [浏览…]/[启动 Agent] do not overlap.
    const AgentPanelLayout launch =
        AgentPanel::ComputeLayout(bounds, /*connected=*/false, /*quickSettingsExpanded=*/true);
    CHECK(launch.program.right <= launch.browse.left);
    CHECK(launch.browse.right <= launch.launch.left);
    CHECK(launch.launch.right <= launch.card.right);
    CHECK(launch.program.bottom <= launch.args.top);
    CHECK_FALSE(launch.quickPanel.empty());
    CHECK(launch.quickPanel.bottom <= launch.program.top);
    CHECK(launch.permissionAsk.right <= launch.permissionReadOnly.left);
    CHECK(launch.permissionReadOnly.right <= launch.allowTerminal.left);
    CHECK(launch.clearChat.right <= launch.autoDiscover.left);
    CHECK(launch.status.bottom <= launch.messages.top);
    CHECK_FALSE(launch.cancel.intersects(launch.messages));
}

// v1.4.1 (RAC-75 / ACP-R10-02): terminal/create output + exit code reporting.
TEST_CASE("AgentPanel terminal output tail is byte- and UTF-8-bounded",
          "[ui][agentpanel][terminal][v141]") {
    CHECK(AgentPanel::BoundTerminalOutput("short", 1024) == "short");
    CHECK(AgentPanel::BoundTerminalOutput("x", 0) == "x");  // 0 -> 256 KB default
    std::string text;
    for (int index = 0; index < 1000; ++index) text += "日志中";
    const std::string bounded = AgentPanel::BoundTerminalOutput(text, 100);
    CHECK(bounded.size() <= 100);
    CHECK_FALSE(bounded.empty());
    // The tail never starts on a UTF-8 continuation byte (no split CJK glyph).
    CHECK((static_cast<unsigned char>(bounded[0]) & 0xC0) != 0x80);
    CHECK(text.size() > bounded.size());
    CHECK(text.compare(text.size() - bounded.size(), bounded.size(), bounded) == 0);
}

TEST_CASE("AgentPanel host runTerminal reports output and exit code",
          "[ui][agentpanel][terminal][v141]") {
    npide::acp::AcpTerminalRequest request;
    request.command = "tool.exe";
    request.arguments = {"--version"};
    request.cwd = "C:/ws";
    request.outputByteLimit = 16;
    CHECK(request.output.empty());
    CHECK_FALSE(request.exited);
    CHECK(request.exitCode == 0);

    AgentPanelHost host;
    int calls = 0;
    host.runTerminal = [&calls](const std::string& command,
                                const std::vector<std::string>& arguments,
                                const std::string& cwd, std::string* output, int* exitCode,
                                std::string* error) {
        ++calls;
        if (command.empty() || output == nullptr || exitCode == nullptr) return false;
        *output = "out:" + cwd + ":" + std::to_string(arguments.size());
        *exitCode = 3;
        if (error != nullptr) error->clear();
        return true;
    };
    std::string output;
    int exitCode = 0;
    std::string error;
    REQUIRE(host.runTerminal(request.command, request.arguments, request.cwd, &output,
                             &exitCode, &error));
    CHECK(calls == 1);
    CHECK(output == "out:C:/ws:1");
    CHECK(exitCode == 3);
}
