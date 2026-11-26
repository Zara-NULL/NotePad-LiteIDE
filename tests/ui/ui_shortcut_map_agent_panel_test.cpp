// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01 / RAC-68): pure model of the ACP permission card.
//
// The AgentPanel overlay itself is not instantiated here (no HWND/D2D device);
// the security-relevant decisions are pure functions: the red/green diff model
// shown by the fs/write_text_file approval card, its bounded size and the
// default-reject focus required by SB-D01 / RED-10 / USV-10.
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "ui/AgentPanel.hpp"

using namespace npide::ui;

TEST_CASE("ACP permission diff preview marks removed lines red and added lines green",
          "[ui][agentpanel][permission][v140]") {
    const std::string oldText = "line1\nline2\nline3\nline4\n";
    const std::string newText = "line1\nline2-changed\nline3\nline4\n";
    const std::vector<AgentDiffLine> diff = AgentPanel::BuildDiffPreview(oldText, newText);
    REQUIRE_FALSE(diff.empty());

    bool removedLine2 = false;
    bool addedLine2Changed = false;
    for (const AgentDiffLine& line : diff) {
        if (line.kind == AgentDiffLine::Kind::Removed) {
            CHECK(line.text == "line2");
            removedLine2 = true;
        } else if (line.kind == AgentDiffLine::Kind::Added) {
            CHECK(line.text == "line2-changed");
            addedLine2Changed = true;
        } else {
            // Context lines are unchanged lines only.
            CHECK(line.text.find("changed") == std::string::npos);
        }
    }
    CHECK(removedLine2);
    CHECK(addedLine2Changed);

    // Identical content never produces a fake modification.
    const std::vector<AgentDiffLine> same =
        AgentPanel::BuildDiffPreview("alpha\nbeta\n", "alpha\nbeta\n");
    REQUIRE_FALSE(same.empty());
    for (const AgentDiffLine& line : same) CHECK(line.kind == AgentDiffLine::Kind::Context);

    // Creating a new file (empty old content) is all additions.
    const std::vector<AgentDiffLine> created =
        AgentPanel::BuildDiffPreview("", "x\ny\n");
    int added = 0;
    int removed = 0;
    for (const AgentDiffLine& line : created) {
        if (line.kind == AgentDiffLine::Kind::Added) ++added;
        if (line.kind == AgentDiffLine::Kind::Removed) ++removed;
    }
    CHECK(added == 2);
    CHECK(removed == 0);

    // Emptying a file is all removals.
    const std::vector<AgentDiffLine> emptied = AgentPanel::BuildDiffPreview("x\ny\n", "");
    added = 0;
    removed = 0;
    for (const AgentDiffLine& line : emptied) {
        if (line.kind == AgentDiffLine::Kind::Added) ++added;
        if (line.kind == AgentDiffLine::Kind::Removed) ++removed;
    }
    CHECK(removed == 2);
    CHECK(added == 0);
}

TEST_CASE("ACP permission diff preview is bounded for large rewrites",
          "[ui][agentpanel][permission][v140]") {
    std::string oldText;
    std::string newText;
    for (int index = 0; index < 200; ++index) {
        oldText += "old line " + std::to_string(index) + "\n";
        newText += "new line " + std::to_string(index) + "\n";
    }
    const std::vector<AgentDiffLine> diff =
        AgentPanel::BuildDiffPreview(oldText, newText, /*maxLines=*/12);
    // The card never tries to paint an unbounded diff (DoS / layout bound).
    CHECK(diff.size() <= 12);
    CHECK_FALSE(diff.empty());
    // Only removed/added kinds: no context lines here (nothing in common).
    for (const AgentDiffLine& line : diff) CHECK(line.kind != AgentDiffLine::Kind::Context);
}

TEST_CASE("ACP permission request defaults its focus to cancel",
          "[ui][agentpanel][permission][v140]") {
    // RED-10 / SB-D01 / USV-10: an unreviewed fs/write_text_file must never be
    // applied by a stray Enter; the default focused button is "取消".
    CHECK_FALSE(AgentPanel::DefaultPermissionFocusAccepts());
}

// v1.4.1 (AGENT-R10-01 / BR-87 / RAC-77): the quick-settings model that backs
// the Profile drop-down / preset persistence / hide-without-disconnect policy.
TEST_CASE("ACP quick settings drop-down merges presets without duplicates",
          "[ui][agentpanel][quicksettings][v141]") {
    npide::AcpSettings settings;
    npide::AcpProfileSettings preset;
    preset.id = "saved-1";
    preset.name = "Claude";
    preset.program = "C:/agents/claude.cmd";
    preset.arguments = {"--acp"};
    preset.permissionMode = "readOnly";
    settings.savedProfiles.push_back(preset);
    settings.savedProfiles.push_back(preset);  // malformed duplicate is collapsed
    settings.savedProfiles.push_back(npide::AcpProfileSettings{});  // empty program skipped

    const std::vector<AgentProfileChoice> choices =
        AgentPanel::BuildProfileChoices(settings, {});
    REQUIRE(choices.size() == 1);
    CHECK(choices[0].saved);
    CHECK(choices[0].name == "Claude");
    // v1.4.2 (BR-95): a saved program is classified for real; without a trust
    // policy the badge is the conservative "L3" fallback (never a fake "L2").
    CHECK(choices[0].trustLevel == "L3");
    CHECK(choices[0].argumentsText == "--acp");
}

TEST_CASE("ACP hidden dock keeps the live session (Esc / Ctrl+Shift+A)",
          "[ui][agentpanel][quicksettings][v141]") {
    // BR-87: only disconnect / profile switch / destruction stop the agent.
    CHECK_FALSE(AgentPanel::EventEndsSession(AgentPanel::SessionEvent::Hide));
    CHECK_FALSE(AgentPanel::EventEndsSession(AgentPanel::SessionEvent::Show));
    CHECK(AgentPanel::EventEndsSession(AgentPanel::SessionEvent::Disconnect));
    CHECK(AgentPanel::EventEndsSession(AgentPanel::SessionEvent::SwitchProfile));
    // Permission modes persisted in config.json "acp" stay valid ids.
    CHECK(AgentPanel::PermissionModeId(AgentPermissionMode::Ask) == "ask");
    CHECK(AgentPanel::PermissionModeId(AgentPermissionMode::ReadOnly) == "readOnly");
}
