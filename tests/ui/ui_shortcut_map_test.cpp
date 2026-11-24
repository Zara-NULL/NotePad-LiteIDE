// SPDX-License-Identifier: MIT
// v1.3.0 (BR-59 / RAC-54 / UX-R8-03): configurable shortcut system.
//
// Covers the CommandController rebinding layer (stable command IDs, canonical
// chord parse/format round-trips, conflict detection, OS reserved chords,
// override import/export, default restore) and the pure ShortcutMapDialog model
// (ANSI-104 keycap table, modifier/keycap filters, chord recorder state machine,
// conflict decision). The GDI/D2D dialog window itself is not instantiated here:
// every testable unit is a pure function/structure.
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "catch_amalgamated.hpp"
#include "ui/CommandController.hpp"
#include "ui/ShortcutMapDialog.hpp"

using namespace npide::ui;

namespace {

KeyChord Chord(UINT key, bool ctrl = false, bool shift = false, bool alt = false) {
    KeyChord chord;
    chord.virtualKey = key;
    chord.ctrl = ctrl;
    chord.shift = shift;
    chord.alt = alt;
    return chord;
}

constexpr const char* kArrowLeft = "\xE2\x86\x90";   // U+2190
constexpr const char* kArrowRight = "\xE2\x86\x92";  // U+2192
constexpr const char* kArrowUp = "\xE2\x86\x91";     // U+2191
constexpr const char* kArrowDown = "\xE2\x86\x93";   // U+2193

std::string ArrowChord(const char* modifierPrefix, const char* arrow) {
    return std::string(modifierPrefix) + arrow;
}

struct BindingSnapshot {
    Command command = Command::None;
    KeyChord chord;
    bool operator==(const BindingSnapshot& other) const {
        return command == other.command && chord == other.chord;
    }
};

std::vector<BindingSnapshot> Snapshot(const CommandController& controller) {
    std::vector<BindingSnapshot> result;
    for (const ShortcutEntry& entry : controller.shortcuts()) {
        result.push_back(BindingSnapshot{entry.command, entry.chord});
    }
    return result;
}

bool ContainsBinding(const CommandController& controller, Command command, const KeyChord& chord) {
    for (const ShortcutEntry& entry : controller.shortcuts()) {
        if (entry.command == command && entry.chord == chord) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("every Command enumerator has a stable round-tripping id",
          "[ui][shortcuts][commandid][v130]") {
    CHECK(CommandController::CommandId(Command::None).empty());
    CHECK(CommandController::CommandFromId("") == Command::None);
    CHECK(CommandController::CommandFromId("does.not.exist") == Command::None);

    const auto last = static_cast<std::uint16_t>(Command::KeyboardShortcuts);
    std::vector<std::string> ids;
    ids.reserve(last);
    for (std::uint16_t value = 1; value <= last; ++value) {
        const Command command = static_cast<Command>(value);
        const std::string id = CommandController::CommandId(command);
        INFO("command value " << value);
        REQUIRE_FALSE(id.empty());
        // Ids are dotted lower-case tokens ("area.snake_case").
        CHECK(id.find('.') != std::string::npos);
        CHECK(std::all_of(id.begin(), id.end(), [](char ch) {
            return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_';
        }));
        CHECK(CommandController::CommandFromId(id) == command);
        ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end());
    const auto uniqueEnd = std::unique(ids.begin(), ids.end());
    CHECK(std::distance(ids.begin(), uniqueEnd) == static_cast<std::ptrdiff_t>(ids.size()));
}

TEST_CASE("command ids cover the lead-preset navigation commands and aliases",
          "[ui][shortcuts][commandid][v130]") {
    CHECK(CommandController::CommandId(Command::PeekDefinition) ==
          "navigation.peek_definition");
    CHECK(CommandController::CommandId(Command::NavigateBack) == "navigation.back");
    CHECK(CommandController::CommandId(Command::NavigateForward) == "navigation.forward");
    CHECK(CommandController::CommandId(Command::ToggleWordWrap) ==
          "editor.toggle_word_wrap");
    // Documented example from 32-八次审查-修改意见 §1.4 ("editor.toggle_word_wrap":
    // "Alt+Z") is exactly the canonical id / default chord pair.
    CHECK(CommandController::FormatChord(
              CommandController::ParseChord("Alt+Z").value_or(KeyChord{})) == "Alt+Z");

    // Historical aliases are accepted but never written back.
    CHECK(CommandController::CommandFromId("view.toggle_word_wrap") ==
          Command::ToggleWordWrap);
    CHECK(CommandController::CommandFromId("navigation.peek") ==
          Command::PeekDefinition);
    CHECK(CommandController::CommandFromId("help.shortcuts") ==
          Command::KeyboardShortcuts);
    CHECK(CommandController::CommandFromId("unknown.command") == Command::None);
}

TEST_CASE("chords format to canonical text and parse back round-trip stable",
          "[ui][shortcuts][chord][v130]") {
    // Plain function key.
    CHECK(CommandController::FormatChord(Chord(VK_F12)) == "F12");
    // Punctuation key.
    CHECK(CommandController::FormatChord(Chord(VK_OEM_PERIOD, true)) == "Ctrl+.");
    // Unicode arrows used by the navigation history commands.
    CHECK(CommandController::FormatChord(Chord(VK_LEFT, false, false, true)) ==
          ArrowChord("Alt+", kArrowLeft));
    CHECK(CommandController::FormatChord(Chord(VK_RIGHT, false, false, true)) ==
          ArrowChord("Alt+", kArrowRight));
    // Canonical modifier order is always Ctrl, Shift, Alt.
    CHECK(CommandController::FormatChord(Chord(VK_F12, true, true, true)) ==
          "Ctrl+Shift+Alt+F12");
    CHECK(CommandController::FormatChord(Chord('A', true, false, true)) == "Ctrl+Alt+A");
    CHECK(CommandController::FormatChord(Chord(VK_OEM_PLUS, true)) == "Ctrl+=");
    CHECK(CommandController::FormatChord(KeyChord{}).empty());

    // Parse accepts any order / case / spacing and normalises on output.
    const auto normalized = CommandController::ParseChord("  alt + shift + ctrl + f12  ");
    REQUIRE(normalized.has_value());
    CHECK(*normalized == Chord(VK_F12, true, true, true));
    CHECK(CommandController::FormatChord(*normalized) == "Ctrl+Shift+Alt+F12");

    const auto arrow = CommandController::ParseChord(ArrowChord("alt+", kArrowLeft));
    REQUIRE(arrow.has_value());
    CHECK(*arrow == Chord(VK_LEFT, false, false, true));
    CHECK(CommandController::FormatChord(*arrow) == ArrowChord("Alt+", kArrowLeft));

    // Common aliases and the row of arrow names.
    CHECK(CommandController::ParseChord("Escape") == std::optional<KeyChord>(Chord(VK_ESCAPE)));
    CHECK(CommandController::ParseChord("Left") ==
          std::optional<KeyChord>(Chord(VK_LEFT)));
    CHECK(CommandController::ParseChord("PageUp") ==
          std::optional<KeyChord>(Chord(VK_PRIOR)));
    CHECK(CommandController::ParseChord("del") == std::optional<KeyChord>(Chord(VK_DELETE)));
    // "Ctrl++" (legacy Zoom-in label) is the plus key with Ctrl.
    CHECK(CommandController::ParseChord("Ctrl++") ==
          std::optional<KeyChord>(Chord(VK_OEM_PLUS, true)));
    CHECK(CommandController::ParseChord("ctrl+plus") ==
          std::optional<KeyChord>(Chord(VK_OEM_PLUS, true)));

    // Invalid input never produces a chord.
    CHECK_FALSE(CommandController::ParseChord("").has_value());
    CHECK_FALSE(CommandController::ParseChord("   ").has_value());
    CHECK_FALSE(CommandController::ParseChord("Ctrl").has_value());
    CHECK_FALSE(CommandController::ParseChord("Shift+Alt").has_value());
    CHECK_FALSE(CommandController::ParseChord("Ctrl+NotAKey").has_value());
    CHECK_FALSE(CommandController::ParseChord("Ctrl+A+B").has_value());

    // Every built-in default survives FormatChord -> ParseChord unchanged.
    for (const ShortcutEntry& entry : CommandController::defaultShortcuts()) {
        const auto parsed = CommandController::ParseChord(CommandController::FormatChord(
            entry.chord));
        INFO("command=" << static_cast<int>(entry.command));
        REQUIRE(parsed.has_value());
        CHECK(*parsed == entry.chord);
    }
    // Arrow chords are stable across two round-trips.
    const KeyChord up = Chord(VK_UP, false, false, true);
    CHECK(CommandController::ParseChord(CommandController::FormatChord(up)) ==
          std::optional<KeyChord>(up));
    (void)kArrowUp;
    (void)kArrowDown;
}

TEST_CASE("OS reserved chords are recognised and rejected by setShortcut",
          "[ui][shortcuts][reserved][v130]") {
    CHECK(CommandController::IsReservedChord(Chord(VK_F4, false, false, true)));
    CHECK(CommandController::IsReservedChord(Chord(VK_SPACE, false, false, true)));
    CHECK(CommandController::IsReservedChord(Chord(VK_TAB, false, false, true)));
    CHECK(CommandController::IsReservedChord(Chord(VK_ESCAPE, false, false, true)));
    CHECK(CommandController::IsReservedChord(Chord(VK_F10)));
    CHECK(CommandController::IsReservedChord(Chord(VK_DELETE, true, false, true)));
    CHECK(CommandController::IsReservedChord(Chord(VK_ESCAPE, true, true, false)));
    CHECK(CommandController::IsReservedChord(Chord(VK_LWIN)));
    CHECK(CommandController::IsReservedChord(Chord(VK_RWIN)));
    // Business accelerators stay allowed.
    CHECK_FALSE(CommandController::IsReservedChord(Chord('Z', false, false, true)));
    CHECK_FALSE(CommandController::IsReservedChord(Chord(VK_UP, false, false, true)));
    CHECK_FALSE(CommandController::IsReservedChord(Chord(VK_F12, false, false, true)));
    CHECK_FALSE(CommandController::IsReservedChord(Chord(VK_F4)));  // plain F4 is app-owned
    CHECK_FALSE(CommandController::IsReservedChord(Chord(VK_F4, true)));  // Ctrl+F4 app-owned

    CommandController controller;
    controller.installDefaultShortcuts();
    const std::vector<BindingSnapshot> before = Snapshot(controller);
    CHECK_FALSE(controller.setShortcut(Command::ToggleWordWrap, Chord(VK_F4, false, false, true)));
    CHECK_FALSE(controller.setShortcut(Command::ToggleWordWrap, Chord(VK_F10)));
    CHECK(Snapshot(controller) == before);
    // The default table itself must never contain a reserved chord.
    for (const ShortcutEntry& entry : controller.shortcuts()) {
        INFO("command=" << static_cast<int>(entry.command));
        CHECK_FALSE(CommandController::IsReservedChord(entry.chord));
    }
}

TEST_CASE("conflict detection excludes the command being rebound",
          "[ui][shortcuts][conflict][v130]") {
    CommandController controller;
    controller.installDefaultShortcuts();

    const KeyChord altZ = Chord('Z', false, false, true);
    CHECK(controller.findConflict(altZ) == Command::ToggleWordWrap);
    CHECK(controller.findConflict(altZ, Command::ToggleWordWrap) == Command::None);
    CHECK(controller.findConflict(Chord(VK_F12)) == Command::GoToDefinition);
    CHECK(controller.findConflict(Chord('Q', true, true), Command::None) == Command::None);

    // Rebinding onto an occupied chord fails and leaves the table untouched.
    const std::vector<BindingSnapshot> before = Snapshot(controller);
    CHECK_FALSE(controller.setShortcut(Command::ToggleSidebar, altZ));
    CHECK(Snapshot(controller) == before);
    CHECK(controller.lookupShortcut(altZ) == Command::ToggleWordWrap);

    // After freeing the chord the rebind succeeds (the interactive Replace flow
    // performed by ShortcutMapDialog / CommitRecordedChord).
    CHECK(controller.removeShortcut(Command::ToggleWordWrap));
    CHECK(controller.lookupShortcut(altZ) == Command::None);
    CHECK(controller.setShortcut(Command::ToggleSidebar, altZ));
    CHECK(controller.lookupShortcut(altZ) == Command::ToggleSidebar);
    CHECK_FALSE(controller.removeShortcut(Command::ToggleWordWrap));  // already gone
}

TEST_CASE("setShortcut replaces the binding and refreshes the accelerator text",
          "[ui][shortcuts][rebind][v130]") {
    CommandController controller;
    controller.installDefaultShortcuts();
    CHECK(controller.shortcutText(Command::ToggleWordWrap) == L"Alt+Z");

    CHECK(controller.setShortcut(Command::ToggleWordWrap, Chord('W', true, false, true)));
    CHECK(controller.shortcutText(Command::ToggleWordWrap) == L"Ctrl+Alt+W");
    CHECK(controller.lookupShortcut(Chord('W', true, false, true)) ==
          Command::ToggleWordWrap);
    CHECK(controller.lookupShortcut(Chord('Z', false, false, true)) == Command::None);

    // Multi-chord defaults collapse to the new single chord.
    CHECK(controller.setShortcut(Command::Redo, Chord('R', true, true)));
    CHECK(controller.shortcutText(Command::Redo) == L"Ctrl+Shift+R");
    CHECK_FALSE(ContainsBinding(controller, Command::Redo, Chord('Y', true)));
    CHECK_FALSE(ContainsBinding(controller, Command::Redo, Chord('Z', true, true)));

    // removeShortcut drops every entry of the command.
    CHECK(controller.removeShortcut(Command::Redo));
    CHECK(controller.shortcutText(Command::Redo).empty());
}

TEST_CASE("restoreDefaultShortcuts reinstalls the exact built-in table",
          "[ui][shortcuts][reset][v130]") {
    CommandController controller;
    controller.installDefaultShortcuts();
    controller.setShortcut(Command::ToggleWordWrap, Chord('W', true, false, true));
    controller.removeShortcut(Command::Save);
    controller.setShortcut(Command::DeleteLine, Chord(VK_DELETE, false, true));

    controller.restoreDefaultShortcuts();
    const std::vector<ShortcutEntry> defaults = CommandController::defaultShortcuts();
    CHECK(controller.shortcuts().size() == defaults.size());
    for (const ShortcutEntry& entry : defaults) {
        CHECK(controller.lookupShortcut(entry.chord) == entry.command);
    }
    CHECK(controller.lookupShortcut(Chord('Z', false, false, true)) ==
          Command::ToggleWordWrap);
    CHECK(controller.lookupShortcut(Chord(VK_DELETE, false, true)) == Command::None);
}

TEST_CASE("installOverrides applies persisted map and exportOverrides is its inverse",
          "[ui][shortcuts][overrides][v130]") {
    std::unordered_map<std::string, std::string> overrides = {
        {"editor.toggle_word_wrap", "Alt+W"},
        {"editor.redo", "Ctrl+Shift+Z"},
        {"editor.zoom_out", ""},  // explicit unbind
    };
    CommandController controller;
    controller.installDefaultShortcuts();
    controller.installOverrides(overrides);

    CHECK(controller.lookupShortcut(Chord('W', false, false, true)) ==
          Command::ToggleWordWrap);
    CHECK(controller.lookupShortcut(Chord('Z', false, false, true)) == Command::None);
    CHECK(controller.shortcutText(Command::ZoomOut).empty());
    CHECK(controller.lookupShortcut(Chord(VK_OEM_MINUS, true)) == Command::None);
    CHECK(controller.lookupShortcut(Chord(VK_OEM_MINUS, true, true)) == Command::None);
    // Untouched commands keep their defaults.
    CHECK(controller.lookupShortcut(Chord('S', true)) == Command::Save);

    const std::unordered_map<std::string, std::string> exported =
        controller.exportOverrides();
    CHECK(exported == overrides);

    // The exported map replays deterministically into a fresh controller
    // (config.json -> restart -> same table).
    CommandController replay;
    replay.installDefaultShortcuts();
    replay.installOverrides(exported);
    CHECK(Snapshot(replay) == Snapshot(controller));
    CHECK(replay.exportOverrides() == exported);
}

TEST_CASE("installOverrides ignores unknown ids, malformed chords and reserved chords",
          "[ui][shortcuts][overrides][v130]") {
    CommandController controller;
    controller.installDefaultShortcuts();
    const std::vector<BindingSnapshot> before = Snapshot(controller);

    controller.installOverrides({
        {"does.not.exist", "Ctrl+Q"},
        {"editor.toggle_word_wrap", "NotAKey"},
        {"editor.undo", "Alt+F4"},
        {"editor.redo", "Alt+Tab"},
    });
    CHECK(Snapshot(controller) == before);
    CHECK(controller.exportOverrides().empty());

    // Aliases are accepted on read and canonicalised on write.
    controller.installOverrides({{"view.toggle_word_wrap", "Alt+W"}});
    CHECK(controller.lookupShortcut(Chord('W', false, false, true)) ==
          Command::ToggleWordWrap);
    const auto exported = controller.exportOverrides();
    REQUIRE(exported.size() == 1);
    CHECK(exported.at("editor.toggle_word_wrap") == "Alt+W");
}

TEST_CASE("default shortcut table keeps the lead-preset navigation commands",
          "[ui][shortcuts][defaults][v130]") {
    CommandController controller;
    controller.installDefaultShortcuts();
    CHECK(controller.lookupShortcut(Chord(VK_F12, false, false, true)) ==
          Command::PeekDefinition);
    CHECK(controller.lookupShortcut(Chord(VK_LEFT, false, false, true)) ==
          Command::NavigateBack);
    CHECK(controller.lookupShortcut(Chord(VK_RIGHT, false, false, true)) ==
          Command::NavigateForward);
    // v1.2.0 accelerator semantics must not regress.
    CHECK(controller.lookupShortcut(Chord(VK_UP, false, false, true)) ==
          Command::MoveLineUp);
    CHECK(controller.lookupShortcut(Chord(VK_DOWN, false, false, true)) ==
          Command::MoveLineDown);
    CHECK(controller.lookupShortcut(Chord('Z', false, false, true)) ==
          Command::ToggleWordWrap);
    CHECK(controller.lookupShortcut(Chord(VK_F12)) == Command::GoToDefinition);
    CHECK(controller.lookupShortcut(Chord(VK_F12, false, true)) ==
          Command::FindReferences);
    CHECK(controller.lookupShortcut(Chord(VK_F4, false, false, true)) == Command::None);
    CHECK(controller.lookupShortcut(Chord(VK_TAB, false, false, true)) == Command::None);
    // allShortcuts() is sorted by command id and contains only mapped commands.
    const std::vector<ShortcutEntry> all = controller.allShortcuts();
    REQUIRE(all.size() == controller.shortcuts().size());
    for (std::size_t i = 1; i < all.size(); ++i) {
        CHECK(static_cast<std::uint16_t>(all[i - 1].command) <=
              static_cast<std::uint16_t>(all[i].command));
        CHECK_FALSE(CommandController::CommandId(all[i].command).empty());
    }
}

// ---------------------------------------------------------------------------
// ShortcutMapDialog pure model
// ---------------------------------------------------------------------------

TEST_CASE("ANSI-104 keycap table covers the main block, function row and cluster",
          "[ui][shortcuts][keycap][v130]") {
    const std::vector<KeycapDef>& keycaps = Ansi104Keycaps();
    REQUIRE_FALSE(keycaps.empty());
    CHECK(keycaps.size() >= 80);
    CHECK(Ansi104Keycaps().size() == keycaps.size());  // stable table

    std::array<int, 12> functionCounts{};
    int leftArrows = 0;
    int reservedVkSeen = 0;
    for (const KeycapDef& def : keycaps) {
        INFO("vk=" << def.virtualKey);
        CHECK(def.virtualKey != 0);
        CHECK_FALSE(def.label.empty());
        CHECK(def.row >= 0);
        CHECK(def.row < kShortcutKeyRows);
        CHECK(def.x >= 0.0f);
        CHECK(def.width > 0.0f);
        if (def.virtualKey >= VK_F1 && def.virtualKey <= VK_F12) {
            ++functionCounts[def.virtualKey - VK_F1];
        }
        if (def.virtualKey == VK_LEFT || def.virtualKey == VK_RIGHT ||
            def.virtualKey == VK_UP || def.virtualKey == VK_DOWN) {
            ++leftArrows;
        }
        if (def.virtualKey == VK_F4 || def.virtualKey == VK_F10 || def.virtualKey == VK_TAB) {
            ++reservedVkSeen;
        }
    }
    for (std::size_t i = 0; i < functionCounts.size(); ++i) {
        INFO("F" << (i + 1));
        CHECK(functionCounts[i] == 1);
    }
    CHECK(leftArrows == 4);
    CHECK(reservedVkSeen == 3);
    // Letter keys are present exactly once and are clickable.
    int letterKeys = 0;
    for (const KeycapDef& def : keycaps) {
        if (def.virtualKey >= 'A' && def.virtualKey <= 'Z') {
            ++letterKeys;
            CHECK(def.interactive);
        }
    }
    CHECK(letterKeys == 26);
}

TEST_CASE("modifier filter classifies chords as documented",
          "[ui][shortcuts][filter][v130]") {
    CHECK(ChordMatchesModifierFilter(Chord('A'), ModifierFilter::Any));
    CHECK(ChordMatchesModifierFilter(Chord('A'), ModifierFilter::None));
    CHECK_FALSE(ChordMatchesModifierFilter(Chord('A'), ModifierFilter::Ctrl));
    CHECK_FALSE(ChordMatchesModifierFilter(Chord('A'), ModifierFilter::Combo));

    CHECK(ChordMatchesModifierFilter(Chord('A', true), ModifierFilter::Ctrl));
    CHECK_FALSE(ChordMatchesModifierFilter(Chord('A', true), ModifierFilter::None));
    CHECK_FALSE(ChordMatchesModifierFilter(Chord('A', true), ModifierFilter::Combo));

    CHECK(ChordMatchesModifierFilter(Chord('A', false, true), ModifierFilter::Shift));
    CHECK(ChordMatchesModifierFilter(Chord('A', false, false, true), ModifierFilter::Alt));
    CHECK_FALSE(ChordMatchesModifierFilter(Chord('A', false, false, true),
                                           ModifierFilter::Shift));

    CHECK(ChordMatchesModifierFilter(Chord('A', true, true), ModifierFilter::Combo));
    CHECK(ChordMatchesModifierFilter(Chord('A', true, false, true), ModifierFilter::Combo));
    CHECK(ChordMatchesModifierFilter(Chord('A', true, true, true), ModifierFilter::Combo));

    CHECK(std::wstring(ModifierFilterLabel(ModifierFilter::Any)) == L"全部");
    CHECK(std::wstring(ModifierFilterLabel(ModifierFilter::None)) == L"无修饰");
    CHECK(std::wstring(ModifierFilterLabel(ModifierFilter::Combo)) == L"组合");
}

TEST_CASE("command rows build from the live controller and filter by query/key",
          "[ui][shortcuts][rows][v130]") {
    CommandController controller;
    controller.installDefaultShortcuts();
    const std::vector<ShortcutRow> rows = BuildShortcutRows(controller);
    // One row per rebindable command (the enum is contiguous and fully mapped).
    CHECK(rows.size() == static_cast<std::size_t>(Command::KeyboardShortcuts));

    // Every row has an id/name and bound rows have canonical chord text.
    for (const ShortcutRow& row : rows) {
        INFO("id=" << row.commandId);
        CHECK_FALSE(row.commandId.empty());
        CHECK_FALSE(row.name.empty());
        if (row.bound) {
            CHECK_FALSE(row.chordText.empty());
            CHECK(row.chord.virtualKey != 0);
            CHECK(CommandController::FormatChord(row.chord) == row.chordText);
        } else {
            CHECK(row.chordText.empty());
        }
    }

    auto findRow = [&rows](Command command) -> const ShortcutRow& {
        for (const ShortcutRow& row : rows) {
            if (row.command == command) return row;
        }
        static const ShortcutRow none;
        return none;
    };
    CHECK(findRow(Command::ToggleWordWrap).bound);
    CHECK(findRow(Command::ToggleWordWrap).chordText == "Alt+Z");
    CHECK_FALSE(findRow(Command::DeleteLine).bound);

    // Query by name / command id / chord text.
    const std::vector<ShortcutRow> byId =
        FilterShortcutRows(rows, "toggle_word_wrap", ModifierFilter::Any, 0);
    REQUIRE(byId.size() == 1);
    CHECK(byId[0].command == Command::ToggleWordWrap);

    const std::vector<ShortcutRow> byChord =
        FilterShortcutRows(rows, "Ctrl+.", ModifierFilter::Any, 0);
    REQUIRE(byChord.size() == 1);
    CHECK(byChord[0].command == Command::QuickFix);

    const std::vector<ShortcutRow> byCaseInsensitiveId =
        FilterShortcutRows(rows, "QUICK_FIX", ModifierFilter::Any, 0);
    REQUIRE(byCaseInsensitiveId.size() == 1);
    CHECK(byCaseInsensitiveId[0].command == Command::QuickFix);

    const std::vector<ShortcutRow> byName =
        FilterShortcutRows(rows, "自动换行", ModifierFilter::Any, 0);
    REQUIRE(byName.size() == 1);
    CHECK(byName[0].command == Command::ToggleWordWrap);

    // Clicked keycap filter: every returned row is really bound to that key.
    const std::vector<ShortcutRow> f12 =
        FilterShortcutRows(rows, "", ModifierFilter::Any, VK_F12);
    REQUIRE(f12.size() == 3);
    for (const ShortcutRow& row : f12) {
        CHECK(row.bound);
        CHECK(row.chord.virtualKey == VK_F12);
    }
    // Modifier filter narrows the same key to nothing.
    CHECK(FilterShortcutRows(rows, "", ModifierFilter::Ctrl, VK_F12).empty());
    // Alt modifier filter (no keycap) only lists Alt chords.
    const std::vector<ShortcutRow> altRows =
        FilterShortcutRows(rows, "", ModifierFilter::Alt, 0);
    CHECK_FALSE(altRows.empty());
    for (const ShortcutRow& row : altRows) {
        CHECK(row.bound);
        CHECK(row.chord.alt);
        CHECK_FALSE(row.chord.ctrl);
        CHECK_FALSE(row.chord.shift);
    }
    // No filter lists unbound commands too.
    CHECK(FilterShortcutRows(rows, "", ModifierFilter::Any, 0).size() == rows.size());
}

TEST_CASE("keycap visual state reports bound commands and reserved locks",
          "[ui][shortcuts][keycap][v130]") {
    CommandController controller;
    controller.installDefaultShortcuts();

    const KeycapVisualState z = DescribeKeycap(controller, 'Z', ModifierFilter::Any, false);
    CHECK(z.boundCount == 3);  // Ctrl+Z / Ctrl+Shift+Z / Alt+Z
    CHECK_FALSE(z.systemReserved);
    CHECK_FALSE(z.microLabel.empty());

    const KeycapVisualState zAlt = DescribeKeycap(controller, 'Z', ModifierFilter::Alt, false);
    CHECK(zAlt.boundCount == 1);

    const KeycapVisualState f12 = DescribeKeycap(controller, VK_F12, ModifierFilter::Any, false);
    CHECK(f12.boundCount == 3);  // F12 / Shift+F12 / Alt+F12
    CHECK_FALSE(f12.systemReserved);

    // System reserved keycaps are flagged so the dialog can draw the padlock.
    const KeycapVisualState f4 = DescribeKeycap(controller, VK_F4, ModifierFilter::Any, false);
    CHECK(f4.systemReserved);
    CHECK(f4.boundCount == 0);
    CHECK(DescribeKeycap(controller, VK_F4, ModifierFilter::Alt, false).systemReserved);
    CHECK_FALSE(DescribeKeycap(controller, VK_F4, ModifierFilter::None, false).systemReserved);
    CHECK(DescribeKeycap(controller, VK_F10, ModifierFilter::None, false).systemReserved);
    CHECK(DescribeKeycap(controller, VK_TAB, ModifierFilter::Any, false).systemReserved);

    const KeycapVisualState selected =
        DescribeKeycap(controller, 'Z', ModifierFilter::Any, true);
    CHECK(selected.selected);
}

TEST_CASE("chord recorder state machine: start, record, reject reserved, unbind, cancel",
          "[ui][shortcuts][recorder][v130]") {
    // Start.
    ChordRecorder recorder;
    CHECK_FALSE(recorder.active());
    const RecorderResult started = recorder.begin(Command::ToggleWordWrap);
    CHECK(started.event == RecorderEvent::Started);
    CHECK(started.target == Command::ToggleWordWrap);
    CHECK(recorder.active());
    CHECK(recorder.target() == Command::ToggleWordWrap);

    // Modifier-only presses do not finish the recording.
    CHECK(recorder.keyDown(VK_CONTROL, true, false, false).event == RecorderEvent::None);
    CHECK(recorder.keyDown(VK_SHIFT, true, true, false).event == RecorderEvent::None);
    CHECK(recorder.active());

    // OS reserved chords are rejected but recording continues.
    const RecorderResult reserved = recorder.keyDown(VK_F4, false, false, true);
    CHECK(reserved.event == RecorderEvent::ReservedRejected);
    CHECK(reserved.message.find("系统保留") != std::string::npos);
    CHECK(recorder.active());
    CHECK(recorder.keyDown(VK_TAB, false, false, true).event ==
          RecorderEvent::ReservedRejected);
    CHECK(recorder.active());

    // A usable chord completes the recording.
    const RecorderResult applied = recorder.keyDown('W', false, false, true);
    CHECK(applied.event == RecorderEvent::Applied);
    CHECK(applied.target == Command::ToggleWordWrap);
    CHECK(applied.chord == Chord('W', false, false, true));
    CHECK_FALSE(recorder.active());

    // Backspace unbinds the recorded command.
    REQUIRE(recorder.begin(Command::Save).event == RecorderEvent::Started);
    const RecorderResult unbound = recorder.backspace();
    CHECK(unbound.event == RecorderEvent::Unbound);
    CHECK(unbound.target == Command::Save);
    CHECK_FALSE(recorder.active());

    // Esc cancels without touching the table.
    REQUIRE(recorder.begin(Command::Save).event == RecorderEvent::Started);
    const RecorderResult escapePress = recorder.keyDown(VK_ESCAPE, false, false, false);
    CHECK(escapePress.event == RecorderEvent::Cancelled);
    CHECK_FALSE(recorder.active());

    // begin(None) is a safe no-op, and events on an idle recorder do nothing.
    ChordRecorder idle;
    CHECK(idle.begin(Command::None).event == RecorderEvent::Cancelled);
    CHECK_FALSE(idle.active());
    CHECK(idle.keyDown('A', false, false, false).event == RecorderEvent::None);
    CHECK(idle.cancel().event == RecorderEvent::None);
}

TEST_CASE("conflict decision: replace unbinds the old owner, keep leaves it intact",
          "[ui][shortcuts][conflict][v130]") {
    CommandController controller;
    controller.installDefaultShortcuts();
    const KeyChord altZ = Chord('Z', false, false, true);

    // Keeping the original binding is a no-op and reports the conflict.
    Command conflict = Command::None;
    CHECK_FALSE(CommitRecordedChord(controller, Command::ToggleSidebar, altZ,
                                    ConflictChoice::Keep, &conflict));
    CHECK(conflict == Command::ToggleWordWrap);
    CHECK(controller.lookupShortcut(altZ) == Command::ToggleWordWrap);
    // "Keep" leaves the untouched default binding of the target in place.
    CHECK(controller.shortcutText(Command::ToggleSidebar) == L"Ctrl+B");

    // Replacing moves the chord to the new command.
    CHECK(CommitRecordedChord(controller, Command::ToggleSidebar, altZ,
                              ConflictChoice::Replace, &conflict));
    CHECK(conflict == Command::ToggleWordWrap);
    CHECK(controller.lookupShortcut(altZ) == Command::ToggleSidebar);
    CHECK(controller.shortcutText(Command::ToggleWordWrap).empty());
    CHECK(controller.shortcutText(Command::ToggleSidebar) == L"Alt+Z");

    // A free chord applies without any conflict; reserved chords never apply.
    conflict = Command::ToggleWordWrap;
    const KeyChord freeChord = Chord(VK_F9, true);
    CHECK(controller.findConflict(freeChord) == Command::None);
    CHECK(CommitRecordedChord(controller, Command::ToggleWordWrap, freeChord,
                              ConflictChoice::Keep, &conflict));
    CHECK(conflict == Command::None);
    CHECK(controller.lookupShortcut(freeChord) == Command::ToggleWordWrap);
    CHECK_FALSE(CommitRecordedChord(controller, Command::Save, Chord(VK_F4, false, false, true),
                                    ConflictChoice::Replace, &conflict));
    CHECK(controller.shortcutText(Command::Save) == L"Ctrl+S");
}
