// SPDX-License-Identifier: MIT
// v1.3.0 (BR-59 / UX-R8-03): interactive keyboard-shortcut map.
//
// The dialog replaces the old static "36-line ModalCard" help card with a
// self-drawn ANSI-104 keyboard picture that can filter commands by key, record
// a new chord, flag conflicts and persist the overrides through core/Settings.
//
// Contract used by MainWindow (src/ui/MainWindowShortcutWiring.cpp):
//   * constructed once with the owning MainWindow,
//   * show() runs a modal, self-contained message loop and returns when the
//     user closes the dialog,
//   * hide() closes it programmatically (Esc / close button / owner shutdown),
//   * bindingsChanged() reports whether the command table was modified (the
//     caller then persists + refreshes the menu bar).
// The implementation owns its HWND + Direct2D render target; it must not
// require any hook inside MainWindow::paint().
//
// The keyboard layout table, the filtering rules, the chord recorder state
// machine and the conflict decision are pure functions/structures with no
// HWND/D2D dependency, so the behaviour is unit-testable without a GUI.
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "ui/CommandController.hpp"

namespace npide::ui {

class MainWindow;
class FontManager;
class ThemeManager;
class ImageAssets;

// ---------------------------------------------------------------- pure model

// One keycap of the ANSI-104 picture. `x`/`width` are expressed in keyboard
// units (1 unit = one standard letter key); `row` 0 is the function row and
// rows 1..5 are the main block / edit-navigation cluster.
struct KeycapDef {
    UINT virtualKey = 0;
    std::wstring label;           // main legend, e.g. L"F12", L"A", L"\u2190"
    std::wstring secondaryLabel;  // optional second legend (e.g. L"Esc")
    int row = 0;
    float x = 0.0f;
    float width = 1.0f;
    bool interactive = true;  // false for pure modifier/control keys
};

// Standard ANSI-101/104 layout used by the dialog (main block, F1-F12 and the
// edit/navigation cluster). Stable order: function row, letter block, cluster.
const std::vector<KeycapDef>& Ansi104Keycaps();

// Keyboard geometry, in DIPs.
constexpr float kShortcutKeyUnit = 44.0f;
constexpr float kShortcutKeyGap = 4.0f;
constexpr float kShortcutKeyRowHeight = 34.0f;
constexpr int kShortcutKeyRows = 6;

// Modifier filter shown above the keyboard picture.
enum class ModifierFilter : std::uint8_t {
    Any = 0,   // no filter (all commands / all chords)
    None = 1,  // no modifier held
    Ctrl = 2,  // Ctrl only
    Shift = 3, // Shift only
    Alt = 4,   // Alt only
    Combo = 5, // at least two of Ctrl/Shift/Alt
};

const wchar_t* ModifierFilterLabel(ModifierFilter filter);
// True when `chord` belongs to the modifier class selected by `filter`.
bool ChordMatchesModifierFilter(const KeyChord& chord, ModifierFilter filter);

// Rendering state of one keycap: how many commands are bound to that key,
// whether the key hosts an OS reserved chord and the micro label of the first
// bound command (UTF-8, may be empty).
struct KeycapVisualState {
    int boundCount = 0;
    bool systemReserved = false;
    std::string microLabel;
    bool selected = false;
};

KeycapVisualState DescribeKeycap(const CommandController& commands, UINT virtualKey,
                                 ModifierFilter filter, bool selected);

// One row of the command table.
struct ShortcutRow {
    Command command = Command::None;
    std::string commandId;
    std::string name;       // UTF-8 display name
    std::string chordText;  // UTF-8 canonical chord, empty when unbound
    KeyChord chord{};
    bool bound = false;
};

// Every command that can be rebound (all commands above Command::None), one row
// per command in enum order.
std::vector<ShortcutRow> BuildShortcutRows(const CommandController& commands);

// True when `query` matches the command name or the chord text (ASCII case
// insensitive, surrounding whitespace ignored).
bool ShortcutQueryMatches(const ShortcutRow& row, std::string_view query);

// Applies the search query + the modifier filter + the clicked keycap filter
// (keyFilter 0 = no key selected). Unbound commands only show up when no chord
// constraint is active.
std::vector<ShortcutRow> FilterShortcutRows(const std::vector<ShortcutRow>& rows,
                                            std::string_view query,
                                            ModifierFilter filter, UINT keyFilter);

// ---- chord recording state machine ---------------------------------------
enum class RecorderEvent : std::uint8_t {
    None = 0,        // no state change (e.g. modifier-only key pressed)
    Started,         // recorder armed for `target`
    Applied,         // a usable chord was captured
    Unbound,         // Backspace: remove the binding of `target`
    Cancelled,       // Esc: recording aborted, table untouched
    ReservedRejected // OS reserved chord refused, still recording
};

struct RecorderResult {
    RecorderEvent event = RecorderEvent::None;
    Command target = Command::None;
    KeyChord chord{};
    std::string message;  // UTF-8 user hint (reserved key explanation)
};

// Pure recording state machine: begin() arms it, keyDown() reports what the
// user pressed, backspace()/escape() terminate it. It never touches the
// command table itself; the dialog routes the result through
// CommitRecordedChord().
class ChordRecorder {
public:
    RecorderResult begin(Command target);
    RecorderResult cancel();
    bool active() const { return active_; }
    Command target() const { return target_; }
    // `virtualKey` is the WM_KEYDOWN key; modifiers come from GetKeyState in
    // the UI and are passed in so the state machine stays pure.
    RecorderResult keyDown(UINT virtualKey, bool ctrl, bool shift, bool alt);
    RecorderResult backspace();
    RecorderResult escape();

private:
    bool active_ = false;
    Command target_ = Command::None;
};

// Conflict decision for a freshly recorded chord.
enum class ConflictChoice : std::uint8_t {
    Replace = 0, // unbind the previous owner and apply the new chord
    Keep = 1,    // keep the previous owner, drop the new chord
};

// v1.4.0 (UI-R9-01 / BR-75): keyboard navigation of the conflict banner must
// match the visual button order. VK_LEFT selects the LEFT button ("保留原绑定",
// Keep) and VK_RIGHT the primary RIGHT button ("替换原绑定并生效", Replace);
// every other key leaves `current` untouched. Pure function, unit tested.
ConflictChoice ConflictChoiceForKey(UINT virtualKey, ConflictChoice current);

// Applies `chord` to `target`. When another command owns the chord:
//   * Keep    -> the table is left untouched and false is returned,
//   * Replace -> the previous owner is unbound, target is rebound.
// `conflictOut` (optional) receives the previous owner before the decision
// (Command::None when there was no conflict).
bool CommitRecordedChord(CommandController& commands, Command target, const KeyChord& chord,
                         ConflictChoice choice, Command* conflictOut = nullptr);

// ---------------------------------------------------------------- the dialog

class ShortcutMapDialog {
public:
    explicit ShortcutMapDialog(MainWindow* owner);
    ~ShortcutMapDialog();

    ShortcutMapDialog(const ShortcutMapDialog&) = delete;
    ShortcutMapDialog& operator=(const ShortcutMapDialog&) = delete;

    // Host singletons (MainWindow owns them for the whole dialog lifetime; the
    // pointers are re-read on every show(), the pointees are never replaced).
    void setVisuals(FontManager* fonts, ThemeManager* theme, ImageAssets* icons = nullptr);
    // The live command table (MainWindow::commands_). Must outlive the dialog.
    void setCommands(CommandController* commands);

    // Shows the dialog and pumps messages until it is closed.
    void show();
    // Closes the dialog from outside (no-op when not visible).
    void hide();
    bool visible() const { return visible_; }
    // v1.4.0 (UI-R9-01 / BR-75): a config hot reload re-applies the keybinding
    // overrides through the shared CommandController; the open map must rebuild
    // its rows/keycaps from that live table. Safe to call when hidden (no-op).
    void requestRefresh();
    // True when the user changed at least one binding during the last show().
    bool bindingsChanged() const { return bindingsChanged_; }
    void clearBindingsChanged() { bindingsChanged_ = false; }

private:
    MainWindow* owner_ = nullptr;
    CommandController* commands_ = nullptr;
    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    HWND hwnd_ = nullptr;
    bool visible_ = false;
    bool bindingsChanged_ = false;
    // Set by requestRefresh() from the owner after a config hot reload; the
    // modal loop rebuilds the rows from the live CommandController.
    std::atomic<bool> refreshRequested_{false};
};

}  // namespace npide::ui
