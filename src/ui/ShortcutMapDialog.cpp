// SPDX-License-Identifier: MIT
// v1.3.0 (BR-59 / UX-R8-03): interactive keyboard-shortcut map.
//
// Layout of this translation unit:
//   1. pure model (ANSI-104 keycaps, filtering, chord recorder state machine,
//      conflict decision) - no HWND / D2D dependency, unit tested directly;
//   2. self-drawn WS_POPUP dialog (own HWND + Direct2D render target, nested
//      message loop) that renders the keyboard picture + command table.
#include "ui/ShortcutMapDialog.hpp"

#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "core/Encoding.hpp"
#include "core/StringUtil.hpp"
#include "ui/D2DContext.hpp"
#include "ui/DpiGeometry.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/MainWindow.hpp"
#include "ui/ThemeManager.hpp"
#include "ui/UiTypes.hpp"

#pragma comment(lib, "dwmapi.lib")

namespace npide::ui {
namespace {

constexpr wchar_t kDialogClass[] = L"NoteIDE.ShortcutMap";
constexpr float kDialogWidth = 1000.0f;
constexpr float kDialogHeight = 720.0f;
constexpr float kPadding = 20.0f;
constexpr float kTitleHeight = 28.0f;
constexpr float kFilterHeight = 30.0f;
constexpr float kFilterGap = 8.0f;
constexpr float kKeyboardHeight = 232.0f;
constexpr float kSearchHeight = 32.0f;
constexpr float kListHeaderHeight = 28.0f;
constexpr float kListRowHeight = 26.0f;
constexpr float kFooterButtonHeight = 34.0f;
constexpr float kConflictHeight = 48.0f;
constexpr float kButtonGap = 8.0f;
// 18.5 keyboard units = main block (15) + gap + edit/navigation cluster.
constexpr float kKeyboardUnits = 18.5f;

// ---------------------------------------------------------------------------
// 1. pure model
// ---------------------------------------------------------------------------

KeycapDef Key(UINT virtualKey, std::wstring label, int row, float x, float width,
              bool interactive = true, std::wstring secondary = {}) {
    KeycapDef def;
    def.virtualKey = virtualKey;
    def.label = std::move(label);
    def.secondaryLabel = std::move(secondary);
    def.row = row;
    def.x = x;
    def.width = width;
    def.interactive = interactive;
    return def;
}

std::once_flag g_keycapOnce;
std::vector<KeycapDef> g_keycaps;

void BuildKeycapTable() {
    std::vector<KeycapDef>& k = g_keycaps;
    // ---- function row (row 0) --------------------------------------------
    k.push_back(Key(VK_ESCAPE, L"Esc", 0, 0.0f, 1.0f));
    for (int i = 0; i < 12; ++i) {
        k.push_back(Key(static_cast<UINT>(VK_F1 + i), L"F" + std::to_wstring(i + 1), 0,
                        static_cast<float>(2 + i), 1.0f));
    }
    // ---- main block (rows 1..5) ------------------------------------------
    // Row 1: ` 1 2 3 4 5 6 7 8 9 0 - = Backspace
    k.push_back(Key(VK_OEM_3, L"`", 1, 0.0f, 1.0f));
    // v1.4.0 (UI-R9-01 / BR-75): the digit row really is "1234567890". The old
    // `L'1' + i` loop produced L':' (0x3A) for the tenth keycap, so the "0"
    // keycap was bound to a virtual key that never matches the physical key
    // (VK '0' = 0x30) and Ctrl+0 could never light up on the picture.
    static constexpr wchar_t kDigitRow[] = L"1234567890";
    for (int i = 0; i < 10; ++i) {
        const wchar_t digit = kDigitRow[i];
        k.push_back(Key(static_cast<UINT>(digit), std::wstring(1, digit), 1,
                        static_cast<float>(1 + i), 1.0f));
    }
    k.push_back(Key(VK_OEM_MINUS, L"-", 1, 11.0f, 1.0f));
    k.push_back(Key(VK_OEM_PLUS, L"=", 1, 12.0f, 1.0f));
    k.push_back(Key(VK_BACK, L"Backspace", 1, 13.0f, 2.0f));
    // Row 2: Tab, Q..P, bracket pair, backslash.
    k.push_back(Key(VK_TAB, L"Tab", 2, 0.0f, 1.5f));
    const wchar_t* lettersTop = L"QWERTYUIOP";
    for (int i = 0; i < 10; ++i) {
        k.push_back(Key(static_cast<UINT>(lettersTop[i]), std::wstring(1, lettersTop[i]), 2,
                        1.5f + static_cast<float>(i), 1.0f));
    }
    k.push_back(Key(VK_OEM_4, L"[", 2, 11.5f, 1.0f));
    k.push_back(Key(VK_OEM_6, L"]", 2, 12.5f, 1.0f));
    k.push_back(Key(VK_OEM_5, L"\\", 2, 13.5f, 1.5f));
    // Row 3: Caps A..L ; ' Enter
    k.push_back(Key(VK_CAPITAL, L"Caps", 3, 0.0f, 1.75f));
    const wchar_t* lettersHome = L"ASDFGHJKL";
    for (int i = 0; i < 9; ++i) {
        k.push_back(Key(static_cast<UINT>(lettersHome[i]), std::wstring(1, lettersHome[i]), 3,
                        1.75f + static_cast<float>(i), 1.0f));
    }
    k.push_back(Key(VK_OEM_1, L";", 3, 10.75f, 1.0f));
    k.push_back(Key(VK_OEM_7, L"'", 3, 11.75f, 1.0f));
    k.push_back(Key(VK_RETURN, L"Enter", 3, 12.75f, 2.25f));
    // Row 4: LShift Z..M , . / RShift
    k.push_back(Key(VK_LSHIFT, L"Shift", 4, 0.0f, 2.25f, false));
    const wchar_t* lettersBottom = L"ZXCVBNM";
    for (int i = 0; i < 7; ++i) {
        k.push_back(Key(static_cast<UINT>(lettersBottom[i]), std::wstring(1, lettersBottom[i]), 4,
                        2.25f + static_cast<float>(i), 1.0f));
    }
    k.push_back(Key(VK_OEM_COMMA, L",", 4, 9.25f, 1.0f));
    k.push_back(Key(VK_OEM_PERIOD, L".", 4, 10.25f, 1.0f));
    k.push_back(Key(VK_OEM_2, L"/", 4, 11.25f, 1.5f));
    k.push_back(Key(VK_RSHIFT, L"Shift", 4, 12.75f, 2.25f, false));
    // Row 5: LCtrl LWin LAlt Space RAlt RWin Menu RCtrl
    k.push_back(Key(VK_LCONTROL, L"Ctrl", 5, 0.0f, 1.25f, false));
    k.push_back(Key(VK_LWIN, L"Win", 5, 1.25f, 1.25f, false));
    k.push_back(Key(VK_LMENU, L"Alt", 5, 2.5f, 1.25f, false));
    k.push_back(Key(VK_SPACE, L"Space", 5, 3.75f, 6.25f));
    k.push_back(Key(VK_RMENU, L"Alt", 5, 10.0f, 1.25f, false));
    k.push_back(Key(VK_RWIN, L"Win", 5, 11.25f, 1.25f, false));
    k.push_back(Key(VK_APPS, L"Menu", 5, 12.5f, 1.25f));
    k.push_back(Key(VK_RCONTROL, L"Ctrl", 5, 13.75f, 1.25f, false));
    // ---- edit / navigation cluster ---------------------------------------
    k.push_back(Key(VK_INSERT, L"Insert", 2, 15.5f, 1.0f));
    k.push_back(Key(VK_HOME, L"Home", 2, 16.5f, 1.0f));
    k.push_back(Key(VK_PRIOR, L"PgUp", 2, 17.5f, 1.0f));
    k.push_back(Key(VK_DELETE, L"Delete", 3, 15.5f, 1.0f));
    k.push_back(Key(VK_END, L"End", 3, 16.5f, 1.0f));
    k.push_back(Key(VK_NEXT, L"PgDn", 3, 17.5f, 1.0f));
    k.push_back(Key(VK_UP, L"\u2191", 4, 16.5f, 1.0f));
    k.push_back(Key(VK_LEFT, L"\u2190", 5, 15.5f, 1.0f));
    k.push_back(Key(VK_DOWN, L"\u2193", 5, 16.5f, 1.0f));
    k.push_back(Key(VK_RIGHT, L"\u2192", 5, 17.5f, 1.0f));
}

const KeyChord kReservedChords[] = {
    {VK_F4, false, false, true},      // Alt+F4  close window
    {VK_SPACE, false, false, true},   // Alt+Space system menu
    {VK_TAB, false, false, true},     // Alt+Tab  task switcher
    {VK_ESCAPE, false, false, true},  // Alt+Esc  window cycle
    {VK_SNAPSHOT, false, false, true},// Alt+PrintScreen
    {VK_F10, false, false, false},    // F10 menu bar
    {VK_DELETE, true, false, true},   // Ctrl+Alt+Delete (SAS)
    {VK_ESCAPE, true, true, false},   // Ctrl+Shift+Esc task manager
    {VK_LWIN, false, false, false},   // Win keys
    {VK_RWIN, false, false, false},
};

bool IsReservedVirtualKey(UINT virtualKey, ModifierFilter filter) {
    for (const KeyChord& reserved : kReservedChords) {
        if (reserved.virtualKey != virtualKey) continue;
        if (filter == ModifierFilter::Any) return true;
        if (ChordMatchesModifierFilter(reserved, filter)) return true;
    }
    return false;
}

}  // namespace

const std::vector<KeycapDef>& Ansi104Keycaps() {
    std::call_once(g_keycapOnce, BuildKeycapTable);
    return g_keycaps;
}

const wchar_t* ModifierFilterLabel(ModifierFilter filter) {
    switch (filter) {
        case ModifierFilter::Any: return L"全部";
        case ModifierFilter::None: return L"无修饰";
        case ModifierFilter::Ctrl: return L"Ctrl";
        case ModifierFilter::Shift: return L"Shift";
        case ModifierFilter::Alt: return L"Alt";
        case ModifierFilter::Combo: return L"组合";
    }
    return L"全部";
}

bool ChordMatchesModifierFilter(const KeyChord& chord, ModifierFilter filter) {
    switch (filter) {
        case ModifierFilter::Any:
            return true;
        case ModifierFilter::None:
            return !chord.ctrl && !chord.shift && !chord.alt;
        case ModifierFilter::Ctrl:
            return chord.ctrl && !chord.shift && !chord.alt;
        case ModifierFilter::Shift:
            return !chord.ctrl && chord.shift && !chord.alt;
        case ModifierFilter::Alt:
            return !chord.ctrl && !chord.shift && chord.alt;
        case ModifierFilter::Combo: {
            const int count = (chord.ctrl ? 1 : 0) + (chord.shift ? 1 : 0) + (chord.alt ? 1 : 0);
            return count >= 2;
        }
    }
    return true;
}

namespace {

KeycapVisualState DescribeKeycapWithEntries(const std::vector<ShortcutEntry>& entries,
                                            UINT virtualKey, ModifierFilter filter,
                                            bool selected) {
    KeycapVisualState state;
    state.selected = selected;
    state.systemReserved = IsReservedVirtualKey(virtualKey, filter);
    for (const ShortcutEntry& entry : entries) {
        if (entry.chord.virtualKey != virtualKey) continue;
        if (filter != ModifierFilter::Any && !ChordMatchesModifierFilter(entry.chord, filter)) {
            continue;
        }
        if (state.microLabel.empty()) {
            state.microLabel = WideToUtf8(CommandController::DisplayName(entry.command));
            if (state.microLabel.empty()) {
                state.microLabel = CommandController::CommandId(entry.command);
            }
        }
        ++state.boundCount;
    }
    return state;
}

}  // namespace

KeycapVisualState DescribeKeycap(const CommandController& commands, UINT virtualKey,
                                 ModifierFilter filter, bool selected) {
    return DescribeKeycapWithEntries(commands.allShortcuts(), virtualKey, filter, selected);
}

std::vector<ShortcutRow> BuildShortcutRows(const CommandController& commands) {
    std::vector<ShortcutRow> rows;
    const auto last = static_cast<std::uint16_t>(Command::KeyboardShortcuts);
    rows.reserve(static_cast<std::size_t>(last) + 1);
    const std::vector<ShortcutEntry> entries = commands.allShortcuts();
    for (std::uint16_t value = 1; value <= last; ++value) {
        const Command command = static_cast<Command>(value);
        const std::string id = CommandController::CommandId(command);
        if (id.empty()) continue;  // defensive: enum value without a stable ID
        ShortcutRow row;
        row.command = command;
        row.commandId = id;
        row.name = WideToUtf8(CommandController::DisplayName(command));
        if (row.name.empty()) row.name = id;
        for (const ShortcutEntry& entry : entries) {
            if (entry.command != command) continue;
            row.bound = true;
            row.chord = entry.chord;
            row.chordText = CommandController::FormatChord(entry.chord);
            break;
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

bool ShortcutQueryMatches(const ShortcutRow& row, std::string_view query) {
    const std::string trimmed = str::ToLowerAscii(str::TrimCopy(query));
    if (trimmed.empty()) return true;
    return str::ContainsI(row.name, trimmed) || str::ContainsI(row.chordText, trimmed) ||
           str::ContainsI(row.commandId, trimmed);
}

std::vector<ShortcutRow> FilterShortcutRows(const std::vector<ShortcutRow>& rows,
                                            std::string_view query, ModifierFilter filter,
                                            UINT keyFilter) {
    std::vector<ShortcutRow> filtered;
    filtered.reserve(rows.size());
    for (const ShortcutRow& row : rows) {
        if (!ShortcutQueryMatches(row, query)) continue;
        if (keyFilter != 0) {
            // A clicked keycap selects "commands bound to that key", optionally
            // narrowed further by the modifier filter.
            if (!row.bound || row.chord.virtualKey != keyFilter) continue;
            if (!ChordMatchesModifierFilter(row.chord, filter)) continue;
        } else if (filter != ModifierFilter::Any) {
            if (!row.bound || !ChordMatchesModifierFilter(row.chord, filter)) continue;
        }
        filtered.push_back(row);
    }
    return filtered;
}

// ---- chord recorder -------------------------------------------------------

RecorderResult ChordRecorder::begin(Command target) {
    RecorderResult result;
    result.target = target;
    if (target == Command::None) {
        active_ = false;
        target_ = Command::None;
        result.event = RecorderEvent::Cancelled;
        return result;
    }
    active_ = true;
    target_ = target;
    result.event = RecorderEvent::Started;
    return result;
}

RecorderResult ChordRecorder::cancel() {
    RecorderResult result;
    result.target = target_;
    if (!active_) return result;
    active_ = false;
    target_ = Command::None;
    result.event = RecorderEvent::Cancelled;
    return result;
}

RecorderResult ChordRecorder::escape() {
    RecorderResult result = cancel();
    if (result.event == RecorderEvent::None) result.event = RecorderEvent::Cancelled;
    return result;
}

RecorderResult ChordRecorder::backspace() {
    RecorderResult result;
    result.target = target_;
    if (!active_) return result;
    active_ = false;
    result.event = RecorderEvent::Unbound;
    target_ = Command::None;
    return result;
}

RecorderResult ChordRecorder::keyDown(UINT virtualKey, bool ctrl, bool shift, bool alt) {
    RecorderResult result;
    result.target = target_;
    if (!active_) return result;
    switch (virtualKey) {
        // Modifier keys alone never complete a chord; keep recording.
        case VK_SHIFT:
        case VK_LSHIFT:
        case VK_RSHIFT:
        case VK_CONTROL:
        case VK_LCONTROL:
        case VK_RCONTROL:
        case VK_MENU:
        case VK_LMENU:
        case VK_RMENU:
        case VK_LWIN:
        case VK_RWIN:
        case VK_CAPITAL:
        case VK_NUMLOCK:
        case VK_SCROLL:
            result.event = RecorderEvent::None;
            return result;
        default:
            break;
    }
    const bool noModifiers = !ctrl && !shift && !alt;
    if (virtualKey == VK_ESCAPE && noModifiers) {
        return escape();
    }
    if (virtualKey == VK_BACK && noModifiers) {
        return backspace();
    }
    if (virtualKey == 0) {
        result.event = RecorderEvent::None;
        return result;
    }
    KeyChord chord;
    chord.virtualKey = virtualKey;
    chord.ctrl = ctrl;
    chord.shift = shift;
    chord.alt = alt;
    if (CommandController::IsReservedChord(chord)) {
        result.event = RecorderEvent::ReservedRejected;
        result.message = "该组合键由 Windows 系统保留（" +
                         CommandController::FormatChord(chord) + "），无法绑定";
        return result;  // still recording: let the user press another chord
    }
    active_ = false;
    target_ = Command::None;
    result.event = RecorderEvent::Applied;
    result.chord = chord;
    return result;
}

// v1.4.0 (UI-R9-01 / BR-75): conflict banner keyboard direction == visual
// direction. The banner paints "保留原绑定" on the LEFT and the primary
// "替换原绑定并生效" on the RIGHT, so the arrow keys must follow that order
// (the v1.3.0 mapping was mirrored).
ConflictChoice ConflictChoiceForKey(UINT virtualKey, ConflictChoice current) {
    if (virtualKey == VK_LEFT) return ConflictChoice::Keep;
    if (virtualKey == VK_RIGHT) return ConflictChoice::Replace;
    return current;
}

bool CommitRecordedChord(CommandController& commands, Command target, const KeyChord& chord,
                         ConflictChoice choice, Command* conflictOut) {
    if (conflictOut != nullptr) *conflictOut = Command::None;
    if (target == Command::None || chord.virtualKey == 0) return false;
    if (CommandController::IsReservedChord(chord)) return false;
    const Command conflict = commands.findConflict(chord, target);
    if (conflictOut != nullptr) *conflictOut = conflict;
    if (conflict != Command::None && choice == ConflictChoice::Keep) return false;
    if (conflict != Command::None) commands.removeShortcut(conflict);
    return commands.setShortcut(target, chord);
}

// ---------------------------------------------------------------------------
// 2. the dialog
// ---------------------------------------------------------------------------
namespace {

struct KeycapLayout {
    const KeycapDef* def = nullptr;
    RectF rect;
};

struct DialogState {
    ShortcutMapDialog* dialog = nullptr;
    CommandController* commands = nullptr;
    HWND hwnd = nullptr;
    HWND owner = nullptr;
    D2DContext d2d;
    FontManager* fonts = nullptr;
    ThemeManager* theme = nullptr;
    UINT dpi = 96;
    float scale = 1.0f;
    float width = kDialogWidth;
    float height = kDialogHeight;
    bool running = true;
    bool changed = false;

    // ---- interaction state ------------------------------------------------
    std::string search;
    bool searchFocused = true;
    ModifierFilter filter = ModifierFilter::Any;
    UINT keyFilter = 0;
    ChordRecorder recorder;
    int selectedRow = -1;
    float listScroll = 0.0f;
    bool conflictActive = false;
    Command conflictTarget = Command::None;
    Command conflictOwner = Command::None;
    KeyChord conflictChord{};
    ConflictChoice conflictChoice = ConflictChoice::Keep;
    std::string statusMessage;
    bool showCloseHover = false;

    // ---- data -------------------------------------------------------------
    std::vector<ShortcutRow> rows;
    std::vector<ShortcutRow> filtered;
    // Per-frame keycap cache: keycaps in Ansi104Keycaps() order.
    std::vector<KeycapVisualState> keycapStates;

    // ---- geometry (DIP, window local) ------------------------------------
    RectF cardRect{};
    RectF titleRect{};
    RectF closeRect{};
    RectF filterRowRect{};
    std::vector<RectF> filterRects;
    RectF keyboardPanelRect{};
    std::vector<KeycapLayout> keycaps;
    RectF searchRect{};
    RectF listHeaderRect{};
    RectF listBodyRect{};
    RectF conflictRect{};
    RectF conflictReplaceRect{};
    RectF conflictKeepRect{};
    RectF footerRect{};
    RectF restoreRect{};
    RectF closeButtonRect{};

    // ---- hover / hit test ids --------------------------------------------
    // 0 none, 1 close X, 2 filter, 3 keycap, 4 search, 5 row, 6 restore,
    // 7 close button, 8 conflict replace, 9 conflict keep.
    int hoverKind = 0;
    int hoverIndex = -1;
};

std::wstring Widen(std::string_view text) { return Utf8ToWide(text); }

std::string Utf8Ellipsis(std::string_view text, std::size_t maxCodePoints) {
    if (Utf8CodePointCount(text) <= maxCodePoints) return std::string(text);
    std::size_t offset = 0;
    for (std::size_t i = 0; i < maxCodePoints; ++i) {
        offset = Utf8NextCodePoint(text, offset);
    }
    return std::string(text.substr(0, offset)) + "…";
}

void RefreshRows(DialogState& state) {
    if (state.commands == nullptr) return;
    state.rows = BuildShortcutRows(*state.commands);
    state.filtered = FilterShortcutRows(state.rows, state.search, state.filter, state.keyFilter);
    // Cache the keycap binding state once per interaction instead of on every
    // paint (allShortcuts() builds a sorted copy).
    const std::vector<ShortcutEntry> entries = state.commands->allShortcuts();
    const std::vector<KeycapDef>& keycaps = Ansi104Keycaps();
    state.keycapStates.clear();
    state.keycapStates.reserve(keycaps.size());
    for (const KeycapDef& def : keycaps) {
        state.keycapStates.push_back(DescribeKeycapWithEntries(
            entries, def.virtualKey, state.filter, state.keyFilter == def.virtualKey));
    }
    if (state.filtered.empty()) {
        state.selectedRow = -1;
    } else if (state.selectedRow < 0 ||
               state.selectedRow >= static_cast<int>(state.filtered.size())) {
        state.selectedRow = 0;
    }
    state.listScroll = 0.0f;
}

float ListContentHeight(const DialogState& state) {
    return static_cast<float>(state.filtered.size()) * kListRowHeight;
}

void ClampListScroll(DialogState& state) {
    const float maxScroll =
        std::max(0.0f, ListContentHeight(state) - state.listBodyRect.height());
    state.listScroll = std::clamp(state.listScroll, 0.0f, maxScroll);
}

void LayoutDialog(DialogState& state) {
    const float w = state.width;
    const float h = state.height;
    state.cardRect = RectF::FromXYWH(0.0f, 0.0f, w, h);
    state.titleRect = RectF::FromXYWH(kPadding, kPadding - 2.0f, w - kPadding * 2.0f - 40.0f,
                                      kTitleHeight);
    state.closeRect = RectF::FromXYWH(w - kPadding - 28.0f, kPadding - 4.0f, 28.0f, 28.0f);

    const float filterTop = kPadding + kTitleHeight + 6.0f;
    state.filterRowRect = RectF::FromXYWH(kPadding, filterTop, w - kPadding * 2.0f, kFilterHeight);
    state.filterRects.clear();
    const float filterWidth = 84.0f;
    float filterX = kPadding;
    for (int i = 0; i < 6; ++i) {
        state.filterRects.push_back(
            RectF::FromXYWH(filterX, filterTop, filterWidth, kFilterHeight));
        filterX += filterWidth + kFilterGap;
    }

    const float keyboardTop = filterTop + kFilterHeight + 14.0f;
    state.keyboardPanelRect =
        RectF::FromXYWH(kPadding, keyboardTop, w - kPadding * 2.0f, kKeyboardHeight);
    // Keycap geometry: unit size fits the panel content width.
    const float panelInnerWidth = state.keyboardPanelRect.width() - 24.0f;
    const float unit = std::min(kShortcutKeyUnit, panelInnerWidth / kKeyboardUnits);
    const float panelInnerLeft = state.keyboardPanelRect.left + 12.0f;
    const float panelInnerTop = state.keyboardPanelRect.top + 8.0f;
    state.keycaps.clear();
    for (const KeycapDef& def : Ansi104Keycaps()) {
        const float left = panelInnerLeft + def.x * unit + kShortcutKeyGap * 0.5f;
        const float top = panelInnerTop +
                          static_cast<float>(def.row) * (kShortcutKeyRowHeight + kShortcutKeyGap);
        const float right = panelInnerLeft + (def.x + def.width) * unit -
                            kShortcutKeyGap * 0.5f;
        const float bottom = top + kShortcutKeyRowHeight;
        state.keycaps.push_back(KeycapLayout{&def, RectF::FromLTRB(left, top, right, bottom)});
    }

    const float searchTop = state.keyboardPanelRect.bottom + 14.0f;
    state.searchRect = RectF::FromXYWH(kPadding, searchTop, w - kPadding * 2.0f, kSearchHeight);
    const float listTop = state.searchRect.bottom + 10.0f;
    state.footerRect =
        RectF::FromXYWH(kPadding, h - kPadding - kFooterButtonHeight, w - kPadding * 2.0f,
                        kFooterButtonHeight);
    const float footerTop = state.footerRect.top;
    if (state.conflictActive) {
        state.conflictRect = RectF::FromXYWH(kPadding, footerTop - 10.0f - kConflictHeight,
                                            w - kPadding * 2.0f, kConflictHeight);
        // Two buttons at the right side of the banner.
        const float replaceWidth = 176.0f;
        const float keepWidth = 128.0f;
        state.conflictReplaceRect =
            RectF::FromXYWH(state.conflictRect.right - kPadding - replaceWidth,
                            state.conflictRect.top + 8.0f, replaceWidth, 32.0f);
        state.conflictKeepRect = RectF::FromXYWH(
            state.conflictReplaceRect.left - kButtonGap - keepWidth,
            state.conflictRect.top + 8.0f, keepWidth, 32.0f);
        state.listHeaderRect = RectF::FromXYWH(kPadding, listTop, w - kPadding * 2.0f,
                                               kListHeaderHeight);
        state.listBodyRect = RectF::FromXYWH(
            kPadding, listTop + kListHeaderHeight, w - kPadding * 2.0f,
            state.conflictRect.top - 8.0f - (listTop + kListHeaderHeight));
    } else {
        state.conflictRect = RectF{};
        state.conflictReplaceRect = RectF{};
        state.conflictKeepRect = RectF{};
        state.listHeaderRect = RectF::FromXYWH(kPadding, listTop, w - kPadding * 2.0f,
                                               kListHeaderHeight);
        state.listBodyRect = RectF::FromXYWH(kPadding, listTop + kListHeaderHeight,
                                            w - kPadding * 2.0f,
                                            footerTop - 10.0f - (listTop + kListHeaderHeight));
    }
    state.restoreRect = RectF::FromXYWH(kPadding, footerTop, 148.0f, kFooterButtonHeight);
    state.closeButtonRect = RectF::FromXYWH(w - kPadding - 128.0f, footerTop, 128.0f,
                                            kFooterButtonHeight);
    ClampListScroll(state);
}

// ---- small painting helpers ----------------------------------------------

void DrawKeycap(D2DContext& ctx, const DialogState& state, const Theme& theme,
                const KeycapLayout& layout, int keycapIndex) {
    const KeycapDef& def = *layout.def;
    const bool selected = state.keyFilter != 0 && state.keyFilter == def.virtualKey;
    KeycapVisualState visual;
    if (keycapIndex >= 0 && keycapIndex < static_cast<int>(state.keycapStates.size())) {
        visual = state.keycapStates[static_cast<std::size_t>(keycapIndex)];
    }
    visual.selected = selected;
    const bool hovered =
        state.hoverKind == 3 && state.hoverIndex == keycapIndex && def.interactive;
    D2D1_COLOR_F background = theme.controlBackground;
    D2D1_COLOR_F border = theme.controlBorder;
    if (def.interactive && visual.boundCount > 0) {
        background = WithAlpha(theme.accent, 0.16f);
        border = WithAlpha(theme.accent, 0.55f);
    }
    if (hovered) background = WithAlpha(theme.accent, 0.24f);
    if (selected) {
        background = WithAlpha(theme.accent, 0.32f);
        border = theme.focusRing;
    }
    ctx.fillRoundedRect(layout.rect, 4.0f, background);
    ctx.strokeRoundedRect(layout.rect, 4.0f, border, selected ? 1.8f : 1.0f);
    // Main legend (top-left aligned when a micro label is present).
    const RectF labelRect = visual.microLabel.empty()
                                ? layout.rect
                                : RectF::FromLTRB(layout.rect.left + 3.0f, layout.rect.top + 1.0f,
                                                  layout.rect.right - 3.0f,
                                                  layout.rect.top + layout.rect.height() * 0.62f);
    ctx.drawText(def.label, state.fonts->uiSmall(), labelRect, theme.popupForeground,
                 state.fonts->measureWidth(def.label, state.fonts->uiSmall()) >
                         labelRect.width() - 4.0f
                     ? DWRITE_TEXT_ALIGNMENT_LEADING
                     : DWRITE_TEXT_ALIGNMENT_CENTER,
                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    if (!visual.microLabel.empty()) {
        const RectF microRect =
            RectF::FromLTRB(layout.rect.left + 4.0f, layout.rect.bottom - 14.0f,
                            layout.rect.right - 4.0f, layout.rect.bottom - 2.0f);
        ctx.drawTextEllipsis(Utf8Ellipsis(visual.microLabel, 8), state.fonts->uiSmall(),
                             microRect, WithAlpha(theme.accent, 0.95f),
                             DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    if (visual.systemReserved) {
        // Padlock: small rounded body + shackle at the top-right corner.
        const float right = layout.rect.right - 4.0f;
        const float top = layout.rect.top + 4.0f;
        const RectF body = RectF::FromXYWH(right - 8.0f, top + 3.0f, 8.0f, 6.0f);
        ctx.fillRoundedRect(body, 1.0f, WithAlpha(theme.warning, 0.9f));
        ctx.strokeCircle({right - 4.0f, top + 3.0f}, 2.6f, WithAlpha(theme.warning, 0.9f), 1.2f);
    }
}

void DrawFilterPills(D2DContext& ctx, const DialogState& state, const Theme& theme) {
    for (int i = 0; i < static_cast<int>(state.filterRects.size()); ++i) {
        const ModifierFilter filter = static_cast<ModifierFilter>(i);
        const RectF& rect = state.filterRects[static_cast<std::size_t>(i)];
        const bool selected = state.filter == filter;
        const bool hovered = state.hoverKind == 2 && state.hoverIndex == i;
        ctx.fillRoundedRect(rect, 15.0f,
                            selected ? theme.accent
                                     : (hovered ? theme.controlHoverBackground
                                                : theme.controlBackground));
        ctx.strokeRoundedRect(rect, 15.0f, selected ? theme.accent : theme.controlBorder, 1.0f);
        ctx.drawText(ModifierFilterLabel(filter), state.fonts->uiSmall(), rect,
                     selected ? theme.accentForeground : theme.popupForeground,
                     DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
    }
}

void DrawButton(D2DContext& ctx, const DialogState& state, const Theme& theme,
                const RectF& rect, std::wstring_view label, bool primary, bool hovered,
                bool focused = false) {
    // v1.4.0 (UI-R9-01 / BR-75): the conflict banner's keyboard choice is drawn
    // as a real focus ring, so left/right arrows are visibly in sync with the
    // button layout (left = keep, right = replace).
    if (focused) {
        ctx.strokeRoundedRect(rect.inset(-1.5f), 7.0f, theme.focusRing, 2.0f);
    }
    if (primary) {
        ctx.fillRoundedRect(rect, 5.0f, hovered ? theme.accentHover : theme.accent);
        ctx.drawText(label, state.fonts->ui(), rect, theme.accentForeground,
                     DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
        return;
    }
    ctx.fillRoundedRect(rect, 5.0f, hovered ? theme.controlHoverBackground
                                            : theme.controlBackground);
    ctx.strokeRoundedRect(rect, 5.0f, theme.controlBorder, 1.0f);
    ctx.drawText(label, state.fonts->ui(), rect, theme.popupForeground,
                 DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
}

void PaintDialog(DialogState& state) {
    if (!state.d2d.valid() || state.fonts == nullptr || state.theme == nullptr) return;
    const Theme& theme = state.theme->theme();
    D2DContext& ctx = state.d2d;
    if (!ctx.beginDraw()) return;
    ctx.clear(theme.surfaceOverlay);

    // Card surface + hairline border (self-contained popup window).
    ctx.fillRoundedRect(state.cardRect, 12.0f, theme.surfaceOverlay);
    ctx.strokeRoundedRect(state.cardRect.inset(0.5f), 12.0f, theme.popupBorder, 1.0f);

    // ---- title / close -----------------------------------------------------
    ctx.drawText(L"键盘快捷方式 — 交互式快捷键映射", state.fonts->uiBold(), state.titleRect,
                 theme.popupForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    const int boundCount = [&state]() {
        int count = 0;
        for (const ShortcutRow& row : state.rows) {
            if (row.bound) ++count;
        }
        return count;
    }();
    if (state.hoverKind == 1) {
        ctx.fillRoundedRect(state.closeRect, 5.0f, theme.closeButtonHover);
    }
    ctx.drawText(L"×", state.fonts->uiBold(), state.closeRect,
                 state.hoverKind == 1 ? theme.closeButtonForegroundHover : theme.popupForeground,
                 DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    const RectF summaryRect =
        RectF::FromXYWH(state.titleRect.right - 220.0f, state.titleRect.top, 210.0f,
                        state.titleRect.height());
    ctx.drawText(std::to_wstring(boundCount) + L" / " + std::to_wstring(state.rows.size()) +
                     L" 条命令已绑定",
                 state.fonts->uiSmall(), summaryRect, theme.popupMutedForeground,
                 DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);

    DrawFilterPills(ctx, state, theme);

    // ---- keyboard picture --------------------------------------------------
    ctx.fillRoundedRect(state.keyboardPanelRect, 8.0f, theme.surfaceRaised);
    ctx.strokeRoundedRect(state.keyboardPanelRect, 8.0f, theme.panelBorder, 1.0f);
    for (int i = 0; i < static_cast<int>(state.keycaps.size()); ++i) {
        DrawKeycap(ctx, state, theme, state.keycaps[static_cast<std::size_t>(i)], i);
    }

    // ---- search box --------------------------------------------------------
    const bool searchFocused = state.searchFocused && !state.recorder.active();
    ctx.fillRoundedRect(state.searchRect, 6.0f, theme.controlBackground);
    ctx.strokeRoundedRect(state.searchRect, 6.0f,
                          searchFocused ? theme.focusRing : theme.controlBorder,
                          searchFocused ? 1.6f : 1.0f);
    const float searchTextLeft = state.searchRect.left + 10.0f;
    const RectF searchTextRect = RectF::FromLTRB(
        searchTextLeft, state.searchRect.top, state.searchRect.right - 10.0f,
        state.searchRect.bottom);
    if (state.search.empty()) {
        ctx.drawText(L"按命令名 / 命令 ID / 按键搜索…", state.fonts->uiSmall(), searchTextRect,
                     theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    } else {
        ctx.drawText(state.search, state.fonts->ui(), searchTextRect, theme.popupForeground,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
    }
    if (searchFocused) {
        const float caretX =
            searchTextLeft + state.fonts->measureWidth(state.search, state.fonts->ui());
        ctx.drawLine({caretX, state.searchRect.top + 7.0f},
                     {caretX, state.searchRect.bottom - 7.0f}, theme.code.caret, 1.4f);
    }

    // ---- list header -------------------------------------------------------
    std::wstring hint;
    if (state.recorder.active()) {
        hint = L"请按下新的组合键…（Backspace 解除绑定，Esc 取消）";
    } else if (state.conflictActive) {
        hint = L"按键冲突：请选择替换原绑定或保留原绑定";
    } else if (!state.statusMessage.empty()) {
        hint = Widen(state.statusMessage);
    } else {
        hint = L"双击命令行录制新按键 · 单击键帽筛选 · Delete 解除绑定 · Esc 关闭";
    }
    ctx.drawText(L"命令与当前快捷键（" + std::to_wstring(state.filtered.size()) + L"）",
                 state.fonts->uiSmall(), state.listHeaderRect, theme.popupForeground,
                 DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    const RectF hintRect = RectF::FromLTRB(state.listHeaderRect.left + 220.0f,
                                           state.listHeaderRect.top,
                                           state.listHeaderRect.right,
                                           state.listHeaderRect.bottom);
    ctx.drawTextEllipsis(hint, state.fonts->uiSmall(), hintRect,
                         state.conflictActive ? theme.error : theme.popupMutedForeground,
                         DWRITE_TEXT_ALIGNMENT_TRAILING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    // ---- command list ------------------------------------------------------
    ctx.fillRoundedRect(RectF::FromLTRB(state.listBodyRect.left - 2.0f,
                                        state.listBodyRect.top - 2.0f,
                                        state.listBodyRect.right + 2.0f,
                                        state.listBodyRect.bottom + 2.0f),
                        6.0f, theme.surfaceRaised);
    ctx.strokeRoundedRect(RectF::FromLTRB(state.listBodyRect.left - 2.0f,
                                          state.listBodyRect.top - 2.0f,
                                          state.listBodyRect.right + 2.0f,
                                          state.listBodyRect.bottom + 2.0f),
                          6.0f, theme.panelBorder,
                          1.0f);
    ctx.pushClip(state.listBodyRect);
    for (int i = 0; i < static_cast<int>(state.filtered.size()); ++i) {
        const float rowTop =
            state.listBodyRect.top + static_cast<float>(i) * kListRowHeight - state.listScroll;
        if (rowTop + kListRowHeight < state.listBodyRect.top ||
            rowTop > state.listBodyRect.bottom) {
            continue;
        }
        const RectF rowRect = RectF::FromXYWH(state.listBodyRect.left + 2.0f, rowTop,
                                              state.listBodyRect.width() - 4.0f,
                                              kListRowHeight);
        const ShortcutRow& row = state.filtered[static_cast<std::size_t>(i)];
        const bool selected = state.selectedRow == i;
        const bool hovered = state.hoverKind == 5 && state.hoverIndex == i;
        const bool recordingTarget =
            state.recorder.active() && state.recorder.target() == row.command;
        const bool conflictOwner = state.conflictActive && state.conflictOwner == row.command;
        if (recordingTarget) {
            ctx.fillRoundedRect(rowRect, 3.0f, WithAlpha(theme.focusRing, 0.22f));
        } else if (conflictOwner) {
            ctx.fillRoundedRect(rowRect, 3.0f, WithAlpha(theme.error, 0.18f));
        } else if (selected) {
            ctx.fillRoundedRect(rowRect, 3.0f, theme.popupSelectionBackground);
        } else if (hovered) {
            ctx.fillRoundedRect(rowRect, 3.0f, WithAlpha(theme.controlHoverBackground, 0.7f));
        }
        const RectF nameRect = RectF::FromLTRB(rowRect.left + 10.0f, rowRect.top,
                                               rowRect.right - 160.0f, rowRect.bottom);
        const RectF chordRect = RectF::FromLTRB(rowRect.right - 156.0f, rowRect.top,
                                                rowRect.right - 10.0f, rowRect.bottom);
        ctx.drawTextEllipsis(row.name, state.fonts->ui(), nameRect,
                             row.bound ? theme.popupForeground : theme.popupMutedForeground,
                             DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (recordingTarget) {
            ctx.drawText(L"录制中…", state.fonts->uiSmall(), chordRect, theme.focusRing,
                         DWRITE_TEXT_ALIGNMENT_TRAILING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        } else if (row.bound) {
            ctx.drawText(row.chordText, state.fonts->mono(12.0f), chordRect,
                         conflictOwner ? theme.error : theme.accent,
                         DWRITE_TEXT_ALIGNMENT_TRAILING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        } else {
            ctx.drawText(L"未绑定", state.fonts->uiSmall(), chordRect, theme.popupMutedForeground,
                         DWRITE_TEXT_ALIGNMENT_TRAILING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        }
    }
    ctx.popClip();

    // ---- conflict banner ---------------------------------------------------
    if (state.conflictActive) {
        ctx.fillRoundedRect(state.conflictRect, 6.0f, WithAlpha(theme.warning, 0.12f));
        ctx.strokeRoundedRect(state.conflictRect, 6.0f, WithAlpha(theme.warning, 0.65f), 1.0f);
        const std::wstring chord = Widen(CommandController::FormatChord(state.conflictChord));
        const std::wstring owner =
            state.conflictOwner == Command::None
                ? std::wstring()
                : std::wstring(CommandController::DisplayName(state.conflictOwner));
        const std::wstring target = state.conflictTarget == Command::None
                                        ? std::wstring()
                                        : std::wstring(CommandController::DisplayName(
                                              state.conflictTarget));
        const std::wstring text = L"冲突：" + chord + L" 已被「" + owner + L"」使用，是否改绑给「" +
                                  target + L"」？";
        const RectF textRect = RectF::FromLTRB(
            state.conflictRect.left + 12.0f, state.conflictRect.top, state.conflictKeepRect.left - 8.0f,
            state.conflictRect.bottom);
        ctx.drawTextEllipsis(text, state.fonts->uiSmall(), textRect, theme.popupForeground,
                             DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DrawButton(ctx, state, theme, state.conflictReplaceRect, L"替换原绑定并生效", true,
                   state.hoverKind == 8,
                   state.conflictChoice == ConflictChoice::Replace);
        DrawButton(ctx, state, theme, state.conflictKeepRect, L"保留原绑定", false,
                   state.hoverKind == 9,
                   state.conflictChoice == ConflictChoice::Keep);
    }

    // ---- footer ------------------------------------------------------------
    DrawButton(ctx, state, theme, state.restoreRect, L"恢复默认", false, state.hoverKind == 6);
    DrawButton(ctx, state, theme, state.closeButtonRect, L"完成", true, state.hoverKind == 7);

    if (!state.d2d.endDraw()) {
        ::InvalidateRect(state.hwnd, nullptr, FALSE);
    }
}

// ---- actions --------------------------------------------------------------

void Invalidate(DialogState& state) {
    if (state.hwnd != nullptr) ::InvalidateRect(state.hwnd, nullptr, FALSE);
}

void BeginRecording(DialogState& state, Command command) {
    if (state.commands == nullptr || state.conflictActive) return;
    const RecorderResult result = state.recorder.begin(command);
    if (result.event == RecorderEvent::Started) {
        state.statusMessage = "正在录制「" +
                              std::string(WideToUtf8(CommandController::DisplayName(command))) +
                              "」的新快捷键";
    }
    Invalidate(state);
}

void ApplyChord(DialogState& state, Command target, const KeyChord& chord) {
    if (state.commands == nullptr) return;
    const Command conflict = state.commands->findConflict(chord, target);
    if (conflict != Command::None) {
        state.conflictActive = true;
        state.conflictTarget = target;
        state.conflictOwner = conflict;
        state.conflictChord = chord;
        state.conflictChoice = ConflictChoice::Keep;
        state.selectedRow = -1;
        state.statusMessage.clear();
        state.hoverKind = 0;
        state.hoverIndex = -1;
        LayoutDialog(state);  // reserve the conflict banner below the list
        Invalidate(state);
        return;
    }
    if (!state.commands->setShortcut(target, chord)) {
        state.statusMessage = "无法绑定该组合键";
        Invalidate(state);
        return;
    }
    state.changed = true;
    state.statusMessage = std::string(WideToUtf8(CommandController::DisplayName(target))) +
                          " → " + CommandController::FormatChord(chord);
    RefreshRows(state);
    Invalidate(state);
}

void ResolveConflict(DialogState& state, ConflictChoice choice) {
    if (!state.conflictActive || state.commands == nullptr) return;
    Command previousOwner = Command::None;
    const bool applied = CommitRecordedChord(*state.commands, state.conflictTarget,
                                             state.conflictChord, choice, &previousOwner);
    if (applied) {
        state.changed = true;
        state.statusMessage = std::string(WideToUtf8(CommandController::DisplayName(
                                  state.conflictTarget))) +
                              " → " + CommandController::FormatChord(state.conflictChord);
    } else {
        state.statusMessage = "已保留原绑定";
    }
    state.conflictActive = false;
    state.conflictTarget = Command::None;
    state.conflictOwner = Command::None;
    state.conflictChord = KeyChord{};
    state.hoverKind = 0;
    state.hoverIndex = -1;
    LayoutDialog(state);
    RefreshRows(state);
    Invalidate(state);
}

void UnbindSelected(DialogState& state) {
    if (state.commands == nullptr || state.selectedRow < 0 ||
        state.selectedRow >= static_cast<int>(state.filtered.size())) {
        return;
    }
    const Command command = state.filtered[static_cast<std::size_t>(state.selectedRow)].command;
    if (state.commands->removeShortcut(command)) {
        state.changed = true;
        state.statusMessage =
            std::string(WideToUtf8(CommandController::DisplayName(command))) + " 已解除绑定";
        RefreshRows(state);
        Invalidate(state);
    }
}

void RestoreDefaults(DialogState& state) {
    if (state.commands == nullptr) return;
    state.commands->restoreDefaultShortcuts();
    state.changed = true;
    state.conflictActive = false;
    state.hoverKind = 0;
    state.hoverIndex = -1;
    state.keyFilter = 0;
    state.search.clear();
    state.filter = ModifierFilter::Any;
    state.statusMessage = "已恢复全部默认快捷键";
    LayoutDialog(state);
    RefreshRows(state);
    Invalidate(state);
}

void FinishDialog(DialogState& state, bool changed) {
    state.changed = changed || state.changed;
    state.running = false;
    if (state.hwnd != nullptr) {
        ::EnableWindow(state.owner, TRUE);
        ::DestroyWindow(state.hwnd);
    }
}

// ---- hit testing ----------------------------------------------------------

int RowIndexAt(const DialogState& state, PointF point) {
    if (!state.listBodyRect.contains(point)) return -1;
    const float relative = point.y - state.listBodyRect.top + state.listScroll;
    if (relative < 0.0f) return -1;
    const int index = static_cast<int>(relative / kListRowHeight);
    if (index < 0 || index >= static_cast<int>(state.filtered.size())) return -1;
    return index;
}

void UpdateHover(DialogState& state, PointF point) {
    int kind = 0;
    int index = -1;
    if (state.closeRect.contains(point)) {
        kind = 1;
    } else if (state.conflictActive && state.conflictReplaceRect.contains(point)) {
        kind = 8;
    } else if (state.conflictActive && state.conflictKeepRect.contains(point)) {
        kind = 9;
    } else if (state.restoreRect.contains(point)) {
        kind = 6;
    } else if (state.closeButtonRect.contains(point)) {
        kind = 7;
    } else if (state.filterRowRect.contains(point)) {
        for (int i = 0; i < static_cast<int>(state.filterRects.size()); ++i) {
            if (state.filterRects[static_cast<std::size_t>(i)].contains(point)) {
                kind = 2;
                index = i;
                break;
            }
        }
    } else if (state.keyboardPanelRect.contains(point)) {
        for (int i = 0; i < static_cast<int>(state.keycaps.size()); ++i) {
            if (state.keycaps[static_cast<std::size_t>(i)].rect.contains(point)) {
                kind = state.keycaps[static_cast<std::size_t>(i)].def->interactive ? 3 : 0;
                index = i;
                break;
            }
        }
    } else if (state.searchRect.contains(point)) {
        kind = 4;
    } else if (state.listBodyRect.contains(point)) {
        const int row = RowIndexAt(state, point);
        if (row >= 0) {
            kind = 5;
            index = row;
        }
    }
    if (kind != state.hoverKind || index != state.hoverIndex) {
        state.hoverKind = kind;
        state.hoverIndex = index;
        Invalidate(state);
    }
    // v1.4.0 (UI-R9-01 / BR-75): hovering a conflict choice moves the focus ring
    // to it so the mouse and the arrow keys always agree.
    if (state.conflictActive) {
        if (kind == 8) state.conflictChoice = ConflictChoice::Replace;
        if (kind == 9) state.conflictChoice = ConflictChoice::Keep;
    }
}

void HandleClick(DialogState& state, PointF point, bool doubleClick) {
    // v1.4.0 (UI-R9-01 / BR-75): any mouse interaction first ends an armed
    // recorder. "恢复默认" and starting a filter (pill/keycap/search) must never
    // leave the dialog stuck in "录制中…" while the table is replaced/filtered.
    if (state.recorder.active()) {
        state.recorder.cancel();
        state.statusMessage = "已取消录制";
    }
    if (state.closeRect.contains(point)) {
        FinishDialog(state, state.changed);
        return;
    }
    if (state.conflictActive) {
        if (state.conflictReplaceRect.contains(point)) {
            ResolveConflict(state, ConflictChoice::Replace);
            return;
        }
        if (state.conflictKeepRect.contains(point)) {
            ResolveConflict(state, ConflictChoice::Keep);
            return;
        }
    }
    if (state.restoreRect.contains(point)) {
        RestoreDefaults(state);
        return;
    }
    if (state.closeButtonRect.contains(point)) {
        FinishDialog(state, state.changed);
        return;
    }
    if (state.filterRowRect.contains(point)) {
        for (int i = 0; i < static_cast<int>(state.filterRects.size()); ++i) {
            if (state.filterRects[static_cast<std::size_t>(i)].contains(point)) {
                state.filter = static_cast<ModifierFilter>(i);
                state.searchFocused = false;
                state.selectedRow = -1;
                state.statusMessage.clear();
                RefreshRows(state);
                Invalidate(state);
                return;
            }
        }
        return;
    }
    if (state.keyboardPanelRect.contains(point)) {
        for (const KeycapLayout& layout : state.keycaps) {
            if (!layout.rect.contains(point) || !layout.def->interactive) continue;
            // Clicking the selected keycap again clears the key filter.
            if (state.keyFilter == layout.def->virtualKey) {
                state.keyFilter = 0;
            } else {
                state.keyFilter = layout.def->virtualKey;
            }
            state.searchFocused = false;
            state.selectedRow = -1;
            state.statusMessage.clear();
            RefreshRows(state);
            Invalidate(state);
            return;
        }
        return;
    }
    if (state.searchRect.contains(point)) {
        state.searchFocused = true;
        Invalidate(state);
        return;
    }
    if (state.listBodyRect.contains(point)) {
        const int row = RowIndexAt(state, point);
        if (row >= 0) {
            state.searchFocused = false;
            state.selectedRow = row;
            if (doubleClick) {
                BeginRecording(state, state.filtered[static_cast<std::size_t>(row)].command);
            }
            Invalidate(state);
            return;
        }
    }
    // Clicking empty space moves the keyboard focus away from the search box.
    state.searchFocused = false;
    Invalidate(state);
}

bool HandleDialogKeyDown(DialogState& state, UINT virtualKey, bool ctrl, bool shift, bool alt) {
    if (state.recorder.active()) {
        const RecorderResult result = state.recorder.keyDown(virtualKey, ctrl, shift, alt);
        switch (result.event) {
            case RecorderEvent::Applied:
                ApplyChord(state, result.target, result.chord);
                break;
            case RecorderEvent::Unbound:
                if (state.commands != nullptr &&
                    state.commands->removeShortcut(result.target)) {
                    state.changed = true;
                    state.statusMessage =
                        std::string(WideToUtf8(CommandController::DisplayName(result.target))) +
                        " 已解除绑定";
                    RefreshRows(state);
                }
                Invalidate(state);
                break;
            case RecorderEvent::Cancelled:
                state.statusMessage = "已取消录制";
                Invalidate(state);
                break;
            case RecorderEvent::ReservedRejected:
                state.statusMessage = result.message;
                Invalidate(state);
                break;
            case RecorderEvent::Started:
            case RecorderEvent::None:
            default:
                break;
        }
        return true;  // consume every key while recording
    }
    if (state.conflictActive) {
        if (virtualKey == VK_ESCAPE) {
            ResolveConflict(state, ConflictChoice::Keep);
            return true;
        }
        if (virtualKey == VK_LEFT || virtualKey == VK_RIGHT) {
            state.conflictChoice =
                ConflictChoiceForKey(virtualKey, state.conflictChoice);
            Invalidate(state);
            return true;
        }
        if (virtualKey == VK_TAB) {
            state.conflictChoice = state.conflictChoice == ConflictChoice::Replace
                                      ? ConflictChoice::Keep
                                      : ConflictChoice::Replace;
            Invalidate(state);
            return true;
        }
        if (virtualKey == VK_RETURN) {
            ResolveConflict(state, state.conflictChoice);
            return true;
        }
        return true;
    }
    if (virtualKey == VK_ESCAPE) {
        if (!state.search.empty() || state.keyFilter != 0 ||
            state.filter != ModifierFilter::Any) {
            state.search.clear();
            state.keyFilter = 0;
            state.filter = ModifierFilter::Any;
            RefreshRows(state);
            Invalidate(state);
            return true;
        }
        FinishDialog(state, state.changed);
        return true;
    }
    if (state.searchFocused) {
        if (virtualKey == VK_BACK) {
            if (!state.search.empty()) {
                state.search = state.search.substr(
                    0, Utf8PrevCodePoint(state.search, state.search.size()));
                RefreshRows(state);
                Invalidate(state);
            }
            return true;
        }
        if (virtualKey == VK_DELETE) {
            if (!state.search.empty()) {
                state.search.clear();
                RefreshRows(state);
                Invalidate(state);
            }
            return true;
        }
    }
    const int rowCount = static_cast<int>(state.filtered.size());
    if (virtualKey == VK_UP && rowCount > 0) {
        state.selectedRow = std::clamp(state.selectedRow < 0 ? 0 : state.selectedRow - 1, 0,
                                       rowCount - 1);
        // Keep the selection inside the visible list.
        const float rowTop = static_cast<float>(state.selectedRow) * kListRowHeight;
        if (rowTop < state.listScroll) state.listScroll = rowTop;
        if (rowTop + kListRowHeight > state.listScroll + state.listBodyRect.height()) {
            state.listScroll = rowTop + kListRowHeight - state.listBodyRect.height();
        }
        ClampListScroll(state);
        Invalidate(state);
        return true;
    }
    if (virtualKey == VK_DOWN && rowCount > 0) {
        state.selectedRow = std::clamp(state.selectedRow + 1, 0, rowCount - 1);
        const float rowTop = static_cast<float>(state.selectedRow) * kListRowHeight;
        if (rowTop < state.listScroll) state.listScroll = rowTop;
        if (rowTop + kListRowHeight > state.listScroll + state.listBodyRect.height()) {
            state.listScroll = rowTop + kListRowHeight - state.listBodyRect.height();
        }
        ClampListScroll(state);
        Invalidate(state);
        return true;
    }
    if (virtualKey == VK_PRIOR || virtualKey == VK_NEXT) {
        state.listScroll += virtualKey == VK_PRIOR ? -10.0f * kListRowHeight
                                                   : 10.0f * kListRowHeight;
        ClampListScroll(state);
        Invalidate(state);
        return true;
    }
    if (virtualKey == VK_RETURN && state.selectedRow >= 0 && state.selectedRow < rowCount) {
        BeginRecording(state, state.filtered[static_cast<std::size_t>(state.selectedRow)].command);
        return true;
    }
    if (virtualKey == VK_DELETE) {
        UnbindSelected(state);
        return true;
    }
    return false;
}

LRESULT CALLBACK DialogProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<DialogState*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (message) {
        case WM_NCCREATE: {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            state = static_cast<DialogState*>(create->lpCreateParams);
            if (state != nullptr) {
                state->hwnd = hwnd;
                ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
            }
            return TRUE;
        }
        case WM_CREATE: {
            if (state == nullptr) break;
            std::string error;
            state->d2d.initialize(hwnd, &error);
            state->dpi = ::GetDpiForWindow(hwnd);
            if (state->dpi == 0) state->dpi = 96;
            state->scale = static_cast<float>(state->dpi) / 96.0f;
            state->width = kDialogWidth;
            state->height = kDialogHeight;
            RefreshRows(*state);
            LayoutDialog(*state);
            return 0;
        }
        case WM_SIZE: {
            if (state != nullptr) {
                if (state->d2d.valid()) {
                    state->d2d.onSize(static_cast<UINT>(LOWORD(lParam)),
                                      static_cast<UINT>(HIWORD(lParam)));
                }
                state->width = static_cast<float>(LOWORD(lParam)) / state->scale;
                state->height = static_cast<float>(HIWORD(lParam)) / state->scale;
                LayoutDialog(*state);
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_DPICHANGED: {
            if (state != nullptr) {
                const DpiChangedArgs args = ResolveDpiChanged(hwnd, wParam, lParam);
                state->dpi = static_cast<UINT>(args.dpi + 0.5f);
                state->scale = args.dpi / 96.0f;
                if (state->d2d.valid()) {
                    state->d2d.onDpiChanged(args.dpi, args.width, args.height);
                }
                state->width = static_cast<float>(args.width) / state->scale;
                state->height = static_cast<float>(args.height) / state->scale;
                LayoutDialog(*state);
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            ::BeginPaint(hwnd, &paint);
            if (state != nullptr) PaintDialog(*state);
            ::EndPaint(hwnd, &paint);
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (state == nullptr) break;
            const PointF point{static_cast<float>(GET_X_LPARAM(lParam)) / state->scale,
                               static_cast<float>(GET_Y_LPARAM(lParam)) / state->scale};
            UpdateHover(*state, point);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            if (state == nullptr) break;
            ::SetFocus(hwnd);
            ::SetCapture(hwnd);
            HandleClick(*state,
                        PointF{static_cast<float>(GET_X_LPARAM(lParam)) / state->scale,
                               static_cast<float>(GET_Y_LPARAM(lParam)) / state->scale},
                        false);
            return 0;
        }
        case WM_LBUTTONUP:
            ::ReleaseCapture();
            return 0;
        case WM_LBUTTONDBLCLK: {
            if (state == nullptr) break;
            HandleClick(*state,
                        PointF{static_cast<float>(GET_X_LPARAM(lParam)) / state->scale,
                               static_cast<float>(GET_Y_LPARAM(lParam)) / state->scale},
                        true);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            if (state == nullptr) break;
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            state->listScroll -=
                static_cast<float>(delta) / static_cast<float>(WHEEL_DELTA) * 3.0f * kListRowHeight;
            ClampListScroll(*state);
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            if (state == nullptr) break;
            const UINT virtualKey = static_cast<UINT>(wParam);
            const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
            if (HandleDialogKeyDown(*state, virtualKey, ctrl, shift, alt)) return 0;
            // System keys left to DefWindowProc while not recording (Alt+F4
            // closes the map, Alt+Space etc. stay with the shell).
            break;
        }
        case WM_SYSCHAR:
            return 0;  // never beep for recorded Alt chords
        case WM_CHAR: {
            if (state == nullptr) break;
            const wchar_t character = static_cast<wchar_t>(wParam);
            if (character < 0x20 || character == 0x7F || state->recorder.active()) return 0;
            if (!state->searchFocused) return 0;
            std::string utf8;
            AppendUtf8(utf8, static_cast<char32_t>(character));
            state->search += utf8;
            RefreshRows(*state);
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_CLOSE:
            if (state != nullptr) FinishDialog(*state, state->changed);
            return 0;
        case WM_DESTROY:
            if (state != nullptr) state->running = false;
            return 0;
        default:
            break;
    }
    return ::DefWindowProcW(hwnd, message, wParam, lParam);
}

void RegisterDialogClass() {
    static bool registered = false;
    if (registered) return;
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_DROPSHADOW | CS_DBLCLKS;
    windowClass.lpfnWndProc = &DialogProc;
    windowClass.hInstance = ::GetModuleHandleW(nullptr);
    windowClass.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = kDialogClass;
    if (::RegisterClassExW(&windowClass) == 0 &&
        ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return;
    }
    registered = true;
}

// Centre the dialog on the owner window's monitor work area.
POINT CenterOnOwner(HWND owner, int widthPx, int heightPx) {
    RECT ownerRect{};
    if (owner != nullptr) ::GetWindowRect(owner, &ownerRect);
    POINT center{static_cast<LONG>((ownerRect.left + ownerRect.right) / 2),
                 static_cast<LONG>((ownerRect.top + ownerRect.bottom) / 2)};
    const HMONITOR monitor = ::MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (monitor != nullptr && ::GetMonitorInfoW(monitor, &info) != FALSE) {
        center.x = (info.rcWork.left + info.rcWork.right) / 2;
        center.y = (info.rcWork.top + info.rcWork.bottom) / 2;
    }
    POINT topLeft{center.x - widthPx / 2, center.y - heightPx / 2};
    if (monitor != nullptr && ::GetMonitorInfoW(monitor, &info) != FALSE) {
        topLeft.x = std::max<LONG>(info.rcWork.left + 4,
                                   std::min<LONG>(topLeft.x, info.rcWork.right - widthPx - 4));
        topLeft.y = std::max<LONG>(info.rcWork.top + 4,
                                   std::min<LONG>(topLeft.y, info.rcWork.bottom - heightPx - 4));
    }
    return topLeft;
}

}  // namespace

// ---------------------------------------------------------------- dialog API

ShortcutMapDialog::ShortcutMapDialog(MainWindow* owner) : owner_(owner) {}

ShortcutMapDialog::~ShortcutMapDialog() = default;

void ShortcutMapDialog::setVisuals(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

void ShortcutMapDialog::setCommands(CommandController* commands) { commands_ = commands; }

void ShortcutMapDialog::hide() {
    if (!visible_ || hwnd_ == nullptr) return;
    ::PostMessageW(hwnd_, WM_CLOSE, 0, 0);
}

void ShortcutMapDialog::requestRefresh() {
    if (!visible_ || hwnd_ == nullptr) return;
    refreshRequested_.store(true);
    // Wake the modal GetMessageW loop so it can rebuild the table before the
    // next paint (WM_APP is ignored by DefWindowProc if it races a close).
    ::PostMessageW(hwnd_, WM_APP + 1, 0, 0);
}

void ShortcutMapDialog::show() {
    if (visible_ || owner_ == nullptr || commands_ == nullptr) return;
    HWND ownerWindow = owner_->hwnd();
    if (ownerWindow == nullptr || !::IsWindow(ownerWindow)) return;
    RegisterDialogClass();
    bindingsChanged_ = false;
    refreshRequested_.store(false);

    DialogState state;
    state.dialog = this;
    state.commands = commands_;
    state.fonts = fonts_;
    state.theme = theme_;
    state.owner = ownerWindow;
    state.dpi = ::GetDpiForWindow(ownerWindow);
    if (state.dpi == 0) state.dpi = 96;
    state.scale = static_cast<float>(state.dpi) / 96.0f;
    state.width = kDialogWidth;
    state.height = kDialogHeight;
    state.searchFocused = true;
    RefreshRows(state);
    LayoutDialog(state);

    const int widthPx = static_cast<int>(std::lround(kDialogWidth * state.scale));
    const int heightPx = static_cast<int>(std::lround(kDialogHeight * state.scale));
    // Keep the dialog inside the monitor work area (the 1000x720 DIP layout can
    // exceed a small high-DPI screen); WM_SIZE reflows it to the real client.
    const HMONITOR monitor = ::MonitorFromWindow(ownerWindow, MONITOR_DEFAULTTONEAREST);
    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    int wantedWidth = widthPx;
    int wantedHeight = heightPx;
    if (monitor != nullptr && ::GetMonitorInfoW(monitor, &monitorInfo) != FALSE) {
        const int availableWidth =
            std::max<int>(360, (monitorInfo.rcWork.right - monitorInfo.rcWork.left) - 32);
        const int availableHeight =
            std::max<int>(320, (monitorInfo.rcWork.bottom - monitorInfo.rcWork.top) - 32);
        wantedWidth = std::min(wantedWidth, availableWidth);
        wantedHeight = std::min(wantedHeight, availableHeight);
    }
    const POINT origin = CenterOnOwner(ownerWindow, wantedWidth, wantedHeight);
    HWND window = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kDialogClass,
                                    L"NotePad-LiteIDE — 键盘快捷方式", WS_POPUP, origin.x,
                                    origin.y, wantedWidth, wantedHeight, ownerWindow, nullptr,
                                    ::GetModuleHandleW(nullptr), &state);
    if (window == nullptr) return;
    const int cornerPreference = 2;  // DWMWCP_ROUND (best effort)
    ::DwmSetWindowAttribute(window, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &cornerPreference,
                            sizeof(cornerPreference));
    ::EnableWindow(ownerWindow, FALSE);
    ::ShowWindow(window, SW_SHOW);
    // Force the first WM_PAINT synchronously before the modal loop starts so an
    // external screenshot tool that polls for this window class always finds a
    // fully rendered Direct2D frame (no keyboard/mouse input required).
    ::UpdateWindow(window);
    ::SetForegroundWindow(window);
    ::SetFocus(window);
    visible_ = true;
    hwnd_ = window;

    MSG message{};
    while (state.running && ::IsWindow(window)) {
        const BOOL result = ::GetMessageW(&message, nullptr, 0, 0);
        if (result <= 0) break;
        ::TranslateMessage(&message);
        ::DispatchMessageW(&message);
        // v1.4.0 (UI-R9-01 / BR-75): a config hot reload re-applied keybinding
        // overrides on the shared CommandController; rebuild the rows/keycaps so
        // the open map never shows stale chords.
        if (refreshRequested_.exchange(false) && state.running && ::IsWindow(window)) {
            RefreshRows(state);
            LayoutDialog(state);
            ::InvalidateRect(window, nullptr, FALSE);
        }
    }
    if (::IsWindow(window)) ::DestroyWindow(window);
    hwnd_ = nullptr;
    visible_ = false;
    ::EnableWindow(ownerWindow, TRUE);
    ::SetActiveWindow(ownerWindow);
    bindingsChanged_ = state.changed;
}

}  // namespace npide::ui
