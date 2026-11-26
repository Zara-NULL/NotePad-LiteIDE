// SPDX-License-Identifier: MIT
// v1.4.2 (AGENT-R11-01 / BR-93 / RAC-84 + AGENT-R11-02 / BR-95 / RAC-86):
// window-free regression tests for the DirectWrite measuring fix and the
// AgentPanel model refinements.
//
// The real bug (user screenshot 1) was that FontManager::measureHeight() and
// D2DContext::measureText() built an IDWriteTextLayout from a NO_WRAP text
// format and never called layout->SetWordWrapping(WRAP), so every wrapped agent
// bubble reported a single line height and the second line was clipped into the
// next system label. These tests exercise the real DirectWrite path (no fake)
// plus the pure panel helpers that back the dropdown/scroll/crash-circuit fixes.
#include <windows.h>

#include <dwrite.h>
#include <wrl/client.h>

#include <chrono>
#include <filesystem>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "core/Settings.hpp"
#include "security/ToolchainTrustPolicy.hpp"
#include "ui/AgentPanel.hpp"
#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"

using namespace npide::ui;

namespace {

std::wstring LongAbsolutePath() {
    // One long, space-free token: only an emergency word break can split it.
    return L"D:\\DSh_workspace\\NotePad-LiteIDE-1.4.1-acp-backup\\dsh-acp-launcher.exe";
}

std::string ExeDirectoryUtf8() {
    wchar_t buffer[MAX_PATH * 2]{};
    ::GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    return npide::path::PathToUtf8(
        std::filesystem::path(std::wstring(buffer)).parent_path());
}

}  // namespace

// ---------------------------------------------------------------------------
// T0.1 / BR-93: wrapped measurement must report the real multi-line height.
// ---------------------------------------------------------------------------

TEST_CASE("FontManager measureHeight honours wrap for long unbroken paths",
          "[ui][agentpanel][textmeasure][v142]") {
    ::Microsoft::WRL::ComPtr<IDWriteFactory> dwrite;
    REQUIRE(SUCCEEDED(::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
                                            __uuidof(IDWriteFactory),
                                            reinterpret_cast<IUnknown**>(
                                                dwrite.GetAddressOf()))));
    FontManager fonts;
    npide::EditorSettings settings;
    REQUIRE(fonts.initialize(dwrite.Get(), settings, 1.0f));
    IDWriteTextFormat* format = fonts.ui();
    REQUIRE(format != nullptr);
    // Sanity: the cached format is created NO_WRAP (the root cause of the bug).
    CHECK(format->GetWordWrapping() == DWRITE_WORD_WRAPPING_NO_WRAP);

    constexpr float kWrapWidth = 120.0f;
    const std::wstring shortText = L"ok";
    const std::wstring longPath = LongAbsolutePath();
    const float shortNoWrap = fonts.measureHeight(shortText, format, kWrapWidth, false);
    const float longNoWrap = fonts.measureHeight(longPath, format, kWrapWidth, false);
    const float longWrap = fonts.measureHeight(longPath, format, kWrapWidth, true);
    REQUIRE(shortNoWrap > 0.0f);
    // Without BR-93 the layout inherited NO_WRAP: long path == one line.
    CHECK(longNoWrap >= shortNoWrap * 0.99f);
    CHECK(longNoWrap <= shortNoWrap * 1.01f);
    // With WRAP the space-free path must emergency-break onto >= 2 lines.
    CHECK(longWrap >= longNoWrap * 1.9f);

    // A real multi-paragraph reply also reports every line.
    const std::wstring reply = L"第一段内容较长需要折行显示\n第二段说明\n第三段收尾";
    const float replyWrap = fonts.measureHeight(reply, format, kWrapWidth, true);
    CHECK(replyWrap >= longNoWrap * 2.9f);
}

TEST_CASE("D2DContext measureText applies the same wrap mode as drawText",
          "[ui][agentpanel][textmeasure][v142]") {
    D2DContext context;
    std::string error;
    // No HWND: only the DWrite factory is needed for measureText(); the target
    // creation failure is expected and irrelevant here.
    (void)context.initialize(nullptr, &error);
    REQUIRE(context.dwriteFactory() != nullptr);

    ::Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
    REQUIRE(SUCCEEDED(context.dwriteFactory()->CreateTextFormat(
        L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, 13.5f, L"zh-CN", format.GetAddressOf())));
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);  // mirrors FontManager

    const std::wstring longPath = LongAbsolutePath();
    constexpr float kWrapWidth = 120.0f;
    const TextMeasure noWrap = context.measureText(longPath, format.Get(), kWrapWidth, false);
    const TextMeasure wrapped = context.measureText(longPath, format.Get(), kWrapWidth, true);
    REQUIRE(noWrap.height > 0.0f);
    CHECK(noWrap.lineCount == 1);
    CHECK(wrapped.lineCount >= 2);
    CHECK(wrapped.height >= noWrap.height * 1.9f);
}

TEST_CASE("AgentPanel bubble height composes measured text plus 4 DIP bottom padding",
          "[ui][agentpanel][textmeasure][v142]") {
    // Role label (16) + 6 DIP gap + text + 4 DIP bottom padding.
    CHECK(AgentPanel::ComposeMessageHeight(40.0f) == 66.0f);
    // An empty/failed layout still reserves one line.
    CHECK(AgentPanel::ComposeMessageHeight(0.0f) == 16.0f + 6.0f + 18.0f + 4.0f);
    // The bubbble is always strictly taller than the text itself.
    CHECK(AgentPanel::ComposeMessageHeight(100.0f) > 100.0f);
}

// ---------------------------------------------------------------------------
// T0.3 / BR-95: dropdown columns, scroll-corrected caret, crash circuit, L3.
// ---------------------------------------------------------------------------

TEST_CASE("AgentPanel profile rows have non-overlapping name/badge/source columns",
          "[ui][agentpanel][profilecolumns][v142]") {
    const RectF row = RectF::FromXYWH(10.0f, 20.0f, 260.0f, 22.0f);
    const AgentProfileRowColumns columns = AgentPanel::ProfileRowColumns(row);
    REQUIRE_FALSE(columns.name.empty());
    REQUIRE_FALSE(columns.badge.empty());
    REQUIRE_FALSE(columns.source.empty());
    // Exactly 30 DIP badge slot (RAC-86).
    CHECK(columns.badge.width() == Catch::Approx(30.0f));
    CHECK(columns.badge.height() == Catch::Approx(16.0f));
    // Strict left-to-right order: no overlap in either direction.
    CHECK(columns.name.right < columns.badge.left);
    CHECK(columns.badge.right < columns.source.left);
    CHECK(columns.source.right <= row.right);
    CHECK(columns.name.left >= row.left);
    CHECK(columns.badge.left >= row.left);
    CHECK(columns.badge.right <= row.right);
}

TEST_CASE("AgentPanel PlaceCaret maths adds back the horizontal scroll offset",
          "[ui][agentpanel][caret][v142]") {
    CHECK(AgentPanel::FieldScrollOffset(50.0f, 80.0f) == 0.0f);
    CHECK(AgentPanel::FieldScrollOffset(200.0f, 80.0f) == Catch::Approx(122.0f));

    ::Microsoft::WRL::ComPtr<IDWriteFactory> dwrite;
    REQUIRE(SUCCEEDED(::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
                                            __uuidof(IDWriteFactory),
                                            reinterpret_cast<IUnknown**>(
                                                dwrite.GetAddressOf()))));
    FontManager fonts;
    npide::EditorSettings settings;
    REQUIRE(fonts.initialize(dwrite.Get(), settings, 1.0f));
    IDWriteTextFormat* format = fonts.uiSmall();
    REQUIRE(format != nullptr);

    const std::wstring path = LongAbsolutePath();
    const auto measurePrefix = [&fonts, format](std::wstring_view prefix) {
        return fonts.measureWidth(prefix, format);
    };
    const std::size_t caret = 20;  // deep inside the long path
    REQUIRE(path.size() > caret);
    const float caretX = measurePrefix(std::wstring_view(path).substr(0, caret));
    constexpr float kAreaLeft = 100.0f;
    constexpr float kAreaWidth = 60.0f;
    const float scroll = AgentPanel::FieldScrollOffset(caretX, kAreaWidth);
    REQUIRE(scroll > 0.0f);

    // Click exactly on the painted caret for UTF-16 index 20.
    const float clickX = kAreaLeft + caretX - scroll;
    const float scrolledTarget = clickX - kAreaLeft + scroll;
    CHECK(AgentPanel::CaretIndexForRunX(path, scrolledTarget, measurePrefix) == caret);
    // Regression proof: without adding the scroll back the click lands far left.
    const float naiveTarget = clickX - kAreaLeft;
    CHECK(AgentPanel::CaretIndexForRunX(path, naiveTarget, measurePrefix) != caret);
}

TEST_CASE("AgentPanel saved preset badge is classified for real (no hard-coded L2)",
          "[ui][agentpanel][trustbadge][v142]") {
    npide::AcpSettings settings;
    npide::AcpProfileSettings saved;
    saved.id = "saved-1";
    saved.name = "My Agent";
    saved.program = npide::path::Join(ExeDirectoryUtf8(), "npide_test_ui.exe");
    settings.savedProfiles.push_back(saved);

    // No policy: conservative L3 fallback (never pretend L2).
    const std::vector<AgentProfileChoice> noPolicy =
        AgentPanel::BuildProfileChoices(settings, {}, nullptr);
    REQUIRE(noPolicy.size() == 1);
    CHECK(noPolicy[0].trustLevel == "L3");
    CHECK(noPolicy[0].source == "已保存预设");

    // Real policy: the badge equals the policy's own verdict for that path.
    npide::ToolchainTrustContext context;
    context.programFilesRoots.push_back(
        npide::path::PathFromUtf8(ExeDirectoryUtf8()));
    npide::ToolchainTrustPolicy policy(context);
    const npide::TrustVerdict verdict =
        policy.classify(npide::path::PathFromUtf8(saved.program));
    const std::vector<AgentProfileChoice> classified =
        AgentPanel::BuildProfileChoices(settings, {}, &policy);
    REQUIRE(classified.size() == 1);
    CHECK(classified[0].trustLevel == npide::ToString(verdict.level));
    CHECK(classified[0].trustLevel != "L3");  // trusted test-binary directory
}

TEST_CASE("AgentPanel crash circuit trips after 3 abnormal exits and can reset",
          "[ui][agentpanel][crashcircuit][v142]") {
    AgentCrashCircuit circuit;
    CHECK(circuit.threshold() == 3);
    const std::string program = "C:/agents/agent.exe";
    CHECK_FALSE(circuit.ShouldBlock(program));
    circuit.Record(program);
    circuit.Record(program);
    CHECK_FALSE(circuit.ShouldBlock(program));
    circuit.Record(program);
    CHECK(circuit.ShouldBlock(program));
    CHECK(circuit.CrashCount(program) == 3);
    // Another program is unaffected (the circuit is keyed per program).
    CHECK_FALSE(circuit.ShouldBlock("C:/agents/other.exe"));
    // Manual reset clears the cooldown.
    circuit.Reset(program);
    CHECK_FALSE(circuit.ShouldBlock(program));
    circuit.Record(program);
    circuit.Record(program);
    circuit.Record(program);
    CHECK(circuit.ShouldBlock(program));
    circuit.ResetAll();
    CHECK_FALSE(circuit.ShouldBlock(program));

    // The sliding window drains old crashes (window == 1 ms here).
    AgentCrashCircuit shortWindow(3, 1);
    shortWindow.Record(program);
    shortWindow.Record(program);
    shortWindow.Record(program);
    CHECK(shortWindow.ShouldBlock(program));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK_FALSE(shortWindow.ShouldBlock(program));
}

// v1.4.2 (RAC-84 / RAC-85): the `--agent-demo-messages` evidence switch injects
// exactly the two screenshot cases, and their heights prove the layout fix.
TEST_CASE("AgentPanel capture demo messages are multi-line and carry exit diagnostics",
          "[ui][agentpanel][capture][v142]") {
    ::Microsoft::WRL::ComPtr<IDWriteFactory> dwrite;
    REQUIRE(SUCCEEDED(::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
                                            __uuidof(IDWriteFactory),
                                            reinterpret_cast<IUnknown**>(
                                                dwrite.GetAddressOf()))));
    FontManager fonts;
    npide::EditorSettings settings;
    REQUIRE(fonts.initialize(dwrite.Get(), settings, 1.0f));

    AgentPanel panel(nullptr);
    AgentPanelHost host;
    host.workspaceRoot = []() { return std::string("C:\\workspace"); };
    host.invalidate = []() {};
    panel.bindHost(host, &fonts);
    panel.showCaptureDemoMessages();
    REQUIRE(panel.visible());

    const std::vector<AgentMessageModel> messages = panel.conversationMessages();
    REQUIRE(messages.size() == 2);
    REQUIRE(messages[0].role == AgentMessageRole::System);
    CHECK(messages[0].text.find("启动 Agent: D:\\DSh workspace\\NotePad-LiteIDE-1.4.1-acp-backup\\"
                                "dsh-acp-launcher.exe") != std::string::npos);
    REQUIRE(messages[1].role == AgentMessageRole::System);
    CHECK(messages[1].text.find("code 1") != std::string::npos);
    CHECK(messages[1].text.find("EPERM") != std::string::npos);
    CHECK(messages[1].text.find("cordis.yml") != std::string::npos);

    // RAC-84: measured at the real bubble width a long launch path is >= 2 lines,
    // so its composed bubble height exceeds one line by a wide margin.
    constexpr float kBubbleWidth = 200.0f;
    const float singleLine =
        fonts.measureHeight(L"X", fonts.ui(), kBubbleWidth, false);
    const float wrapped = fonts.measureHeight(npide::Utf8ToWide(messages[0].text),
                                              fonts.ui(), kBubbleWidth, true);
    REQUIRE(singleLine > 0.0f);
    CHECK(wrapped >= singleLine * 1.9f);
    const float bubble = AgentPanel::ComposeMessageHeight(wrapped);
    CHECK(bubble > singleLine * 2.5f);
}
