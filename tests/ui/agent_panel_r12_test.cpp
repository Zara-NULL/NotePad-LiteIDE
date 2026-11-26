// SPDX-License-Identifier: MIT
// v1.4.3 (AGENT-R12-01 / AGENT-R12-02 / SR-30 / BR-105 / RAC-93 / RAC-96):
// window-free regression tests for the twelfth-audit AgentPanel fixes.
//
//   * AGENT-R12-01 / RAC-93: a stale selected profile can never leak its env
//     into another executable. Every programField rewrite (typing / paste /
//     IME commit / browse / drop-down switch) clears the selection, and
//     Launch() re-validates the (index, program) pair with path::EqualI before
//     inheriting choices[selectedProfile].env; only an exact (program,
//     argumentsText) saved-profile match may then contribute env.
//   * AGENT-R12-02 / RAC-96: FailLaunch never repeats the exit code / stderr
//     first cause that AcpClient already embedded in the error, and the first
//     click on an unfocused long path maps the caret at scroll 0.
//
// No HWND / D2D device is created: the panel is driven through its public
// evidence accessors and the layout paint() would install.
#include <cmath>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "acp/AcpClient.hpp"
#include "catch_amalgamated.hpp"
#include "core/Settings.hpp"
#include "ui/AgentPanel.hpp"

using namespace npide::ui;

namespace {

constexpr char kProgramA[] = "C:/agents/agent-a.exe";
constexpr char kProgramB[] = "C:/agents/agent-b.exe";
constexpr char kArgumentsA[] = "--acp";

std::size_t CountOccurrences(std::string_view text, std::string_view needle) {
    if (needle.empty()) return 0;
    std::size_t count = 0;
    std::size_t position = 0;
    while ((position = text.find(needle, position)) != std::string_view::npos) {
        ++count;
        position += needle.size();
    }
    return count;
}

npide::AcpSettings MakeEnvSettings(const std::string& program = kProgramA) {
    npide::AcpSettings settings;
    npide::AcpProfileSettings profileA;
    profileA.id = "saved-a";
    profileA.name = "Electron Agent A";
    profileA.program = program;
    profileA.arguments = {kArgumentsA};
    profileA.env = {"ELECTRON_RUN_AS_NODE=1", "AGENT_A_TOKEN=secret"};
    profileA.permissionMode = "ask";
    settings.savedProfiles.push_back(profileA);
    settings.activeProfileId = profileA.id;
    return settings;
}

std::size_t CountEnvironmentKey(
    const std::vector<std::pair<std::string, std::string>>& environment,
    std::string_view key) {
    std::size_t count = 0;
    for (const std::pair<std::string, std::string>& entry : environment) {
        if (entry.first == key) ++count;
    }
    return count;
}

// Full panel harness: real AgentPanel + real (headless) host callbacks. The
// panel is declared LAST so it is destroyed before the callbacks it may call.
struct PanelHarness {
    AgentPanelHost host;
    npide::AcpSettings settings;
    std::vector<npide::acp::AcpClientOptions> launches;
    std::string pickedExecutable;
    std::vector<npide::acp::AcpAgentProfile> discovered;
    AgentPanel panel{nullptr};

    explicit PanelHarness(std::string programA = kProgramA)
        : settings(MakeEnvSettings(programA)) {
        host.loadAcpSettings = [this]() { return settings; };
        host.saveAcpSettings = [this](const npide::AcpSettings& updated) { settings = updated; };
        host.discoverProfiles = [this]() { return discovered; };
        host.workspaceRoot = []() { return std::string("C:/r12-workspace"); };
        host.trustPolicy = []() { return std::shared_ptr<const npide::ToolchainTrustPolicy>(); };
        host.pickExecutable = [this]() { return pickedExecutable; };
        host.launchOptionsObserver = [this](const npide::acp::AcpClientOptions& options) {
            launches.push_back(options);
        };
        panel.bindHost(host, nullptr);
        panel.show();
    }

    AgentPanelLayout InstallLayout() {
        const RectF bounds = RectF::FromXYWH(0.0f, 32.0f, 1280.0f, 800.0f);
        panel.installLayoutForTest(bounds, /*connected=*/false);
        return AgentPanel::ComputeLayout(bounds, /*connected=*/false,
                                         /*quickSettingsExpanded=*/false);
    }

    static bool Click(AgentPanel* target, const RectF& rect) {
        return target->onMouseDown(rect.center(), MouseButton::Left);
    }
};

}  // namespace

// ---------------------------------------------------------------- RAC-93 pure

TEST_CASE("stale selectedProfile env is never inherited by another program",
          "[ui][agentpanel][r12][env][v143]") {
    const npide::AcpSettings settings = MakeEnvSettings();
    const std::vector<AgentProfileChoice> choices =
        AgentPanel::BuildProfileChoices(settings, {});
    REQUIRE(choices.size() == 1);
    REQUIRE(choices[0].saved);
    REQUIRE(choices[0].env.size() == 2);

    SECTION("live index + matching program inherits the profile env") {
        const AgentLaunchEnvironment resolved =
            AgentPanel::ResolveLaunchEnvironment(0, choices, kProgramA, kArgumentsA,
                                                 settings.savedProfiles);
        CHECK(resolved.matchedProfile == 0);
        REQUIRE(resolved.variables.size() == 2);
        CHECK(CountEnvironmentKey(resolved.variables, "ELECTRON_RUN_AS_NODE") == 1);
        CHECK(CountEnvironmentKey(resolved.variables, "AGENT_A_TOKEN") == 1);
    }

    SECTION("matching is case-insensitive like the rest of path handling") {
        const AgentLaunchEnvironment resolved =
            AgentPanel::ResolveLaunchEnvironment(0, choices, "c:/AGENTS/AGENT-A.EXE",
                                                 kArgumentsA, settings.savedProfiles);
        CHECK(resolved.matchedProfile == 0);
        CHECK(resolved.variables.size() == 2);
    }

    SECTION("stale index after the path changed to B leaks zero A variables") {
        const AgentLaunchEnvironment resolved =
            AgentPanel::ResolveLaunchEnvironment(0, choices, kProgramB, kArgumentsA,
                                                 settings.savedProfiles);
        CHECK(resolved.matchedProfile == -1);
        CHECK(resolved.variables.empty());
        CHECK(CountEnvironmentKey(resolved.variables, "ELECTRON_RUN_AS_NODE") == 0);
        CHECK(CountEnvironmentKey(resolved.variables, "AGENT_A_TOKEN") == 0);
    }

    SECTION("out-of-range index is dropped but the exact saved match still injects") {
        const AgentLaunchEnvironment resolved =
            AgentPanel::ResolveLaunchEnvironment(42, choices, kProgramA, kArgumentsA,
                                                 settings.savedProfiles);
        CHECK(resolved.matchedProfile == -1);
        CHECK(resolved.variables.size() == 2);  // exact (program, arguments) match
    }

    SECTION("no selection still injects on an exact program + arguments match") {
        const AgentLaunchEnvironment resolved =
            AgentPanel::ResolveLaunchEnvironment(-1, choices, kProgramA, kArgumentsA,
                                                 settings.savedProfiles);
        CHECK(resolved.matchedProfile == -1);
        CHECK(resolved.variables.size() == 2);
    }

    SECTION("a matching program with different arguments is NOT an exact match") {
        const AgentLaunchEnvironment resolved =
            AgentPanel::ResolveLaunchEnvironment(-1, choices, kProgramA, "--other",
                                                 settings.savedProfiles);
        CHECK(resolved.matchedProfile == -1);
        CHECK(resolved.variables.empty());
    }

    SECTION("name / id alone never match") {
        // A saved preset carrying profile A's id/name but a DIFFERENT program is
        // not an exact launch match; the fallback must stay inert (SR-30 forbids
        // name/id-only matching).
        npide::AcpSettings renamed = settings;
        renamed.savedProfiles[0].program = "C:/elsewhere/agent-z.exe";
        const AgentLaunchEnvironment resolved =
            AgentPanel::ResolveLaunchEnvironment(-1, choices, kProgramA, kArgumentsA,
                                                 renamed.savedProfiles);
        CHECK(resolved.matchedProfile == -1);
        CHECK(resolved.variables.empty());
    }
}

// ------------------------------------------------------- RAC-93 end-to-end

TEST_CASE("browse to another executable drops the old profile env at launch",
          "[ui][agentpanel][r12][env][v143]") {
    PanelHarness harness;
    REQUIRE(harness.panel.selectedProfileIndexForTest() == 0);
    CHECK(harness.panel.programTextUtf8() == kProgramA);
    const AgentPanelLayout layout = harness.InstallLayout();

    harness.pickedExecutable = kProgramB;
    CHECK(PanelHarness::Click(&harness.panel, layout.browse));
    CHECK(harness.panel.programTextUtf8() == kProgramB);
    // AGENT-R12-01: the browse path rewrites programField -> immediate reset.
    CHECK(harness.panel.selectedProfileIndexForTest() == -1);

    CHECK(PanelHarness::Click(&harness.panel, layout.launch));
    REQUIRE(harness.launches.size() == 1);
    const npide::acp::AcpClientOptions& options = harness.launches[0];
    CHECK(options.program == kProgramB);
    // RAC-93: zero variables of old Profile A reach AcpClientOptions::environment.
    CHECK(options.environment.empty());
    CHECK(CountEnvironmentKey(options.environment, "ELECTRON_RUN_AS_NODE") == 0);
    CHECK(CountEnvironmentKey(options.environment, "AGENT_A_TOKEN") == 0);
    // Launch() also clears the (now stale) selection for the rest of the flow.
    CHECK(harness.panel.selectedProfileIndexForTest() == -1);
}

TEST_CASE("an exact saved launch-command match still injects its env",
          "[ui][agentpanel][r12][env][v143]") {
    PanelHarness harness;
    REQUIRE(harness.panel.selectedProfileIndexForTest() == 0);
    const AgentPanelLayout layout = harness.InstallLayout();

    // Editing the field clears the selected profile; the saved preset must still
    // be found by the exact (program, argumentsText) fallback (case-insensitive
    // program, exactly like path::EqualI).
    harness.panel.setProgramTextForTest(L"c:/AGENTS/agent-a.exe");
    CHECK(harness.panel.selectedProfileIndexForTest() == -1);

    CHECK(PanelHarness::Click(&harness.panel, layout.launch));
    REQUIRE(harness.launches.size() == 1);
    const npide::acp::AcpClientOptions& options = harness.launches[0];
    CHECK(options.program == "c:/AGENTS/agent-a.exe");
    REQUIRE(options.environment.size() == 2);
    CHECK(CountEnvironmentKey(options.environment, "ELECTRON_RUN_AS_NODE") == 1);
    CHECK(CountEnvironmentKey(options.environment, "AGENT_A_TOKEN") == 1);
}

TEST_CASE("Launch re-validates a stale index restored by profile discovery",
          "[ui][agentpanel][r12][env][v143]") {
    PanelHarness harness;
    REQUIRE(harness.panel.selectedProfileIndexForTest() == 0);
    const AgentPanelLayout layout = harness.InstallLayout();

    harness.panel.setProgramTextForTest(L"C:/agents/agent-b.exe");
    CHECK(harness.panel.selectedProfileIndexForTest() == -1);
    // The probe/refresh path rebuilds `choices` and re-selects the persisted
    // activeProfileId WITHOUT rewriting programField -> stale index + program B.
    CHECK(PanelHarness::Click(&harness.panel, layout.refresh));
    CHECK(harness.panel.selectedProfileIndexForTest() == 0);  // stale selection is back
    CHECK(harness.panel.programTextUtf8() == kProgramB);

    CHECK(PanelHarness::Click(&harness.panel, layout.launch));
    REQUIRE(harness.launches.size() == 1);
    // The double-factor check drops it: program A != launched program B.
    CHECK(harness.launches[0].environment.empty());
    CHECK(harness.panel.selectedProfileIndexForTest() == -1);
}

TEST_CASE("every executable-path edit invalidates the selected profile",
          "[ui][agentpanel][r12][env][v143]") {
    const auto focusProgramField = [](AgentPanel* panel) {
        panel->setFocused(true);
        return panel->onKeyDown(VK_TAB);  // prompt -> executable field
    };

    SECTION("typing a character") {
        PanelHarness harness;
        focusProgramField(&harness.panel);
        harness.panel.onChar(L'X');
        CHECK(harness.panel.selectedProfileIndexForTest() == -1);
        CHECK(harness.panel.programTextUtf8() == std::string(kProgramA) + "X");
    }

    SECTION("IME commit") {
        PanelHarness harness;
        focusProgramField(&harness.panel);
        CHECK(harness.panel.onImeComposition(L"Z", /*commit=*/true));
        CHECK(harness.panel.selectedProfileIndexForTest() == -1);
        CHECK(harness.panel.programTextUtf8().find('Z') != std::string::npos);
    }

    SECTION("Ctrl+V paste path") {
        PanelHarness harness;
        focusProgramField(&harness.panel);
        CHECK(harness.panel.pasteFocusedFieldForTest(L"_pasted"));
        CHECK(harness.panel.selectedProfileIndexForTest() == -1);
        CHECK(harness.panel.programTextUtf8().find("_pasted") != std::string::npos);
    }

    SECTION("browse picker") {
        PanelHarness harness;
        const AgentPanelLayout layout = harness.InstallLayout();
        harness.pickedExecutable = kProgramB;
        CHECK(PanelHarness::Click(&harness.panel, layout.browse));
        CHECK(harness.panel.selectedProfileIndexForTest() == -1);
    }

    SECTION("backspace edit") {
        PanelHarness harness;
        focusProgramField(&harness.panel);
        CHECK(harness.panel.onKeyDown(VK_BACK));
        CHECK(harness.panel.selectedProfileIndexForTest() == -1);
    }
}

TEST_CASE("a discovered local-path drop-down row never keeps a profile selection",
          "[ui][agentpanel][r12][env][v143]") {
    PanelHarness harness;
    npide::acp::AcpAgentProfile local;
    local.id = "disc-local";
    local.name = "Local Agent";
    local.program = kProgramB;
    local.trustLevel = "L3";
    local.source = "Zed";
    harness.discovered.push_back(local);
    // Re-probe so the discovered row is merged into the drop-down choices.
    const AgentPanelLayout layout = harness.InstallLayout();
    CHECK(PanelHarness::Click(&harness.panel, layout.refresh));
    // Row 0 = saved Profile A, row 1 = discovered local path.
    CHECK(harness.panel.selectProfileForTest(0));
    CHECK(harness.panel.selectedProfileIndexForTest() == 0);
    CHECK(harness.panel.programTextUtf8() == kProgramA);

    CHECK(harness.panel.selectProfileForTest(1));
    CHECK(harness.panel.programTextUtf8() == kProgramB);
    // Switching the drop-down to a local path clears the previous selection.
    CHECK(harness.panel.selectedProfileIndexForTest() == -1);
}

// ---------------------------------------------------------------- RAC-96

TEST_CASE("FailLaunch diagnosis never repeats the exit code or stderr cause",
          "[ui][agentpanel][r12][failure][v143]") {
    // Shape AcpClient::Impl::ExitDiagnostics() already appends to `error`.
    const std::string acpError =
        "initialize failed (exit code 3); stderr: EPERM: access denied";
    CHECK(AgentPanel::FailureTextHasExitCode(acpError));
    CHECK(AgentPanel::FailureTextHasStderrCause(acpError));

    const std::string diagnosis =
        AgentPanel::ComposeFailureDiagnosis(acpError, 3, "EPERM: access denied\nsecond line");
    CHECK(diagnosis == acpError);  // nothing appended twice
    CHECK(CountOccurrences(diagnosis, "exit code 3") == 1);
    CHECK(CountOccurrences(diagnosis, "stderr") == 1);
    CHECK(CountOccurrences(diagnosis, "EPERM") == 1);

    const std::string status = AgentPanel::ComposeFailureStatus("启动失败", acpError, 3);
    CHECK(CountOccurrences(status, "exit code 3") == 1);
    CHECK(CountOccurrences(status, "stderr") == 1);
    CHECK(CountOccurrences(status, "退出码") == 0);

    // The old-style error without embedded diagnostics gets each marker once.
    const std::string plain = "agent exited before replying";
    CHECK_FALSE(AgentPanel::FailureTextHasExitCode(plain));
    CHECK_FALSE(AgentPanel::FailureTextHasStderrCause(plain));
    const std::string enriched = AgentPanel::ComposeFailureDiagnosis(plain, 7, "boom\r\nnext");
    CHECK(CountOccurrences(enriched, "退出码 7") == 1);
    CHECK(CountOccurrences(enriched, "stderr 首因: boom") == 1);
    const std::string plainStatus = AgentPanel::ComposeFailureStatus("启动失败", plain, 7);
    CHECK(CountOccurrences(plainStatus, "退出码 7") == 1);
}

TEST_CASE("first click on an unfocused long path lands at scroll 0",
          "[ui][agentpanel][r12][caret][v143]") {
    const std::wstring text(60, L'a');
    const auto measure = [](std::wstring_view prefix) {
        return 8.0f * static_cast<float>(prefix.size());
    };
    const float areaWidth = 120.0f;
    const float caretXAtEnd = measure(text);  // painted caret at the end -> scrolled
    REQUIRE(AgentPanel::FieldScrollOffset(caretXAtEnd, areaWidth) > 0.0f);

    // Click 3 characters from the left edge. While unfocused the field is painted
    // at scroll 0, so the caret must land exactly under the pointer (<= 1 px).
    const float clickOffsetInArea = 24.0f;
    const float firstScroll = AgentPanel::ClickCaretScroll(false, caretXAtEnd, areaWidth);
    CHECK(firstScroll == 0.0f);
    const std::size_t firstIndex = AgentPanel::CaretIndexForRunX(
        text, clickOffsetInArea + firstScroll, measure);
    CHECK(firstIndex == 3);
    CHECK(std::abs(measure(text.substr(0, firstIndex)) - clickOffsetInArea) <= 1.0f);

    // A click on an ALREADY focused field keeps the scroll-corrected mapping that
    // matches the painted (scrolled) text run.
    const float focusedScroll = AgentPanel::ClickCaretScroll(true, caretXAtEnd, areaWidth);
    CHECK(focusedScroll == AgentPanel::FieldScrollOffset(caretXAtEnd, areaWidth));
    const std::size_t focusedIndex = AgentPanel::CaretIndexForRunX(
        text, clickOffsetInArea + focusedScroll, measure);
    CHECK(focusedIndex != firstIndex);  // the old code behaved like this on click #1
}

TEST_CASE("onMouseDown captures the pre-click focus state for PlaceCaret",
          "[ui][agentpanel][r12][caret][v143]") {
    // A long executable path draws a scrolled focused field but an unscrolled
    // unfocused one; the captured flag decides which caret mapping is used.
    PanelHarness harness(std::string("C:/agents/") + std::string(300, 'x') + "/agent-a.exe");
    const AgentPanelLayout layout = harness.InstallLayout();
    CHECK_FALSE(harness.panel.focused());

    // First click: the panel/field were NOT focused before this click.
    CHECK(PanelHarness::Click(&harness.panel, layout.program));
    CHECK(harness.panel.focused());
    CHECK_FALSE(harness.panel.lastCaretClickWasFocusedForTest());

    // Second click on the same field: it was focused before the click.
    CHECK(PanelHarness::Click(&harness.panel, layout.program));
    CHECK(harness.panel.lastCaretClickWasFocusedForTest());

    // A different field is still "not focused" even though the panel is focused.
    CHECK(PanelHarness::Click(&harness.panel, layout.args));
    CHECK_FALSE(harness.panel.lastCaretClickWasFocusedForTest());
}
