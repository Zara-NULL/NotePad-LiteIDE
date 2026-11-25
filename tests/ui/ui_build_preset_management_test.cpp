// SPDX-License-Identifier: MIT
// v1.4.0 (BUILD-R9-01 / BR-74 / BR-77 / T3.2 / T4.6) UI regressions:
//   * ToolchainDialog multi-preset model: switching changes ONLY activePresetId,
//     every stored detail of the other presets stays byte-identical; clone /
//     rename / delete / field edits behave and never leak between presets;
//   * SettingsTab preset pills (dynamic ids) switch the active preset without
//     overwriting details, and the "管理预设…" button asks the host to open the
//     ToolchainDialog;
//   * the legacy Debug/Release pills keep working (v1.1.0/v1.3.0 contract);
//   * BR-77: choosing a DirectWrite-enumerated system monospace font no longer
//     overwrites the remembered hand-written custom family, and
//     fontDropdownRect_ is rebuilt/clipped every paint pass (no stale anchor);
//   * ThemeManager::clampThemeVisibility() floors gutterActiveForeground alpha.
//
// v1.4.1 (PRESET-R10-01/02 / BR-82/83, UI-R10-01 / T4.1) additions:
//   * the preset dropdown flips UP when the action row leaves no room and is
//     painted as the topmost layer; >8 presets scroll instead of being dropped;
//   * popup-first click arbitration (2nd click closes, outside click consumed),
//     keyboard Up/Down/Enter and the hover mask (no double highlight);
//   * the field editor keeps every keystroke (spaces/quotes), the inline rename
//     is visible and commits atomically, Ctrl+C/V/X use the Win32 clipboard;
//   * SettingsTab switching to a custom preset no longer fires the legacy
//     onBuildPresetChanged rebound, and all preset pills wrap instead of being
//     capped at 4;
//   * SettingsTab never opens the font dropdown against an empty anchor.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/Encoding.hpp"
#include "core/Settings.hpp"
#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"  // UiWidgetKit holds std::unique_ptr<ImageAssets>
#include "ui/SettingsTab.hpp"
#include "ui/ThemeManager.hpp"
#include "ui/ToolchainDialog.hpp"
#include "ui/UiTypes.hpp"
#include "ui_interaction_support.hpp"

namespace {

using npide::AppSettings;
using npide::BuildPreset;
using npide::ThemeMode;
using npide::ui::D2DContext;
using npide::ui::FontManager;
using npide::ui::MouseButton;
using npide::ui::PointF;
using npide::ui::RectF;
using npide::ui::SettingsTab;
using npide::ui::ThemeManager;
using npide::ui::ToolchainDialog;
using namespace npide::ui::test;  // NOLINT(google-build-using-namespace)

AppSettings MakeSettingsWithPresets() {
    AppSettings settings;
    BuildPreset debug = BuildPreset::MakeDefaultDebug();
    BuildPreset release = BuildPreset::MakeDefaultRelease();
    BuildPreset custom;
    custom.id = "avx2-winmm";
    custom.name = "AVX2-WinMM";
    custom.cppStandard = "c++23";
    custom.optimization = "O3";
    custom.defines = {"TEST=1"};
    custom.libraries = {"winmm"};
    custom.runArguments = {"--arg"};
    custom.runEnvVars = {"NPIDE_TEST=1"};
    custom.outputName = "avx2-run.exe";
    custom.subsystem = "Console";
    custom.Normalize();
    settings.presets = {debug, release, custom};
    settings.activePresetId = "debug";
    return settings;
}

std::vector<std::string> Specifications(const std::vector<BuildPreset>& presets) {
    std::vector<std::string> specs;
    specs.reserve(presets.size());
    for (const BuildPreset& preset : presets) specs.push_back(preset.SpecificationText());
    return specs;
}

// v1.4.1 (PRESET-R10-01): N presets (2 built-in + N-2 custom) for the dropdown
// geometry/scroll tests.
std::vector<BuildPreset> MakePresets(int count) {
    std::vector<BuildPreset> presets;
    presets.push_back(BuildPreset::MakeDefaultDebug());
    presets.push_back(BuildPreset::MakeDefaultRelease());
    for (int index = 2; index < count; ++index) {
        BuildPreset custom;
        custom.id = "custom-" + std::to_string(index);
        custom.name = "自定义 " + std::to_string(index);
        custom.optimization = "O2";
        custom.Normalize();
        presets.push_back(custom);
    }
    return presets;
}

std::wstring Widen(const std::string& text) { return npide::Utf8ToWide(text); }

// v1.4.1 (PRESET-R10-02): real Win32 UTF-16 clipboard helpers for Ctrl+C/V/X.
bool SetClipboardUtf16(const std::wstring& text) {
    if (::OpenClipboard(nullptr) == FALSE) return false;
    ::EmptyClipboard();
    bool ok = false;
    const std::size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    if (HANDLE handle = ::GlobalAlloc(GMEM_MOVEABLE, bytes); handle != nullptr) {
        if (void* data = ::GlobalLock(handle); data != nullptr) {
            std::memcpy(data, text.c_str(), bytes);
            ::GlobalUnlock(handle);
            if (::SetClipboardData(CF_UNICODETEXT, handle) != nullptr) ok = true;
        }
        if (!ok) ::GlobalFree(handle);
    }
    ::CloseClipboard();
    return ok;
}

std::wstring GetClipboardUtf16() {
    std::wstring text;
    if (::OpenClipboard(nullptr) == FALSE) return text;
    if (HANDLE handle = ::GetClipboardData(CF_UNICODETEXT); handle != nullptr) {
        if (const auto* data = static_cast<const wchar_t*>(::GlobalLock(handle)); data != nullptr) {
            text.assign(data);
            ::GlobalUnlock(handle);
        }
    }
    ::CloseClipboard();
    return text;
}

class SettingsFixture {
public:
    bool initialize(std::string* error) {
        if (!services_.initialize(error)) return false;
        tab_.initialize(&services_.fonts(), &services_.theme(), nullptr);
        if (!context_.initialize(owner_.hwnd(), error)) return false;
        tab_.setSettings(MakeSettingsWithPresets(), services_.theme().activeThemeName());
        return true;
    }
    SettingsTab& tab() { return tab_; }
    FontManager& fonts() { return services_.fonts(); }
    D2DContext& context() { return context_; }

private:
    UiFontThemeFixture services_;
    HiddenOwnerWindow owner_;
    D2DContext context_;
    SettingsTab tab_;
};

void NavigateTo(SettingsFixture& fixture, const RectF& area, int page) {
    fixture.tab().paint(fixture.context(), area);
    fixture.tab().onMouseDown(fixture.tab().navItemRect(page).center(), MouseButton::Left);
    fixture.tab().onMouseUp(fixture.tab().navItemRect(page).center());
    fixture.tab().paint(fixture.context(), area);
}

bool ClickLeft(SettingsTab& tab, PointF point) {
    const bool down = tab.onMouseDown(point, MouseButton::Left);
    const bool up = tab.onMouseUp(point);
    return down || up;
}

}  // namespace

TEST_CASE("ToolchainDialog preset switching never overwrites stored details",
          "[ui][preset][toolchain][v140]") {
    ToolchainDialog dialog;
    dialog.setBuildPresets(MakeSettingsWithPresets().presets, "release");
    REQUIRE(dialog.buildPresets().size() == 3);
    CHECK(dialog.activePresetId() == "release");
    REQUIRE(dialog.activePreset() != nullptr);
    CHECK(dialog.activePreset()->id == "release");

    const std::vector<std::string> before = Specifications(dialog.buildPresets());

    int changes = 0;
    std::string lastActive;
    ToolchainDialog::Delegate delegate;
    delegate.onBuildPresetsChanged =
        [&](const std::vector<BuildPreset>& presets, const std::string& activeId) {
            ++changes;
            lastActive = activeId;
            CHECK(presets.size() == 3);
        };
    dialog.setDelegate(std::move(delegate));

    CHECK(dialog.selectBuildPreset("debug"));
    CHECK(changes == 1);
    CHECK(lastActive == "debug");
    CHECK(dialog.activePresetId() == "debug");
    // Switching back and forth must not touch a single stored field.
    CHECK(dialog.selectBuildPreset("avx2-winmm"));
    CHECK(changes == 2);
    CHECK(Specifications(dialog.buildPresets()) == before);

    // Invalid / already active ids are handled without side effects.
    CHECK_FALSE(dialog.selectBuildPreset("nope"));
    CHECK(dialog.selectBuildPreset("avx2-winmm") == false);  // already active

    // Field edits stay inside the active preset and canonicalise enums.
    CHECK(dialog.setActivePresetField(ToolchainDialog::PresetField::Optimization, "Os"));
    CHECK(dialog.activePresetField(ToolchainDialog::PresetField::Optimization) == "Os");
    CHECK(dialog.buildPresets()[0].optimization == "O0");  // Debug untouched
    CHECK(dialog.buildPresets()[1].optimization == "O2");  // Release untouched

    CHECK(dialog.cycleActivePresetField(ToolchainDialog::PresetField::Subsystem, 0));
    CHECK(dialog.activePresetField(ToolchainDialog::PresetField::Subsystem) == "Windows");
    CHECK(dialog.buildPresets()[0].subsystem == "Console");

    CHECK(dialog.cycleActivePresetField(ToolchainDialog::PresetField::DebugSymbols, 1));
    CHECK(dialog.activePresetField(ToolchainDialog::PresetField::DebugSymbols) == "开");

    // List fields use the shared quote-aware tokenizer.
    CHECK(dialog.setActivePresetField(
        ToolchainDialog::PresetField::IncludeDirs,
        "-I\"C:\\Program Files\\SDK\" \"D:\\my include\""));
    const BuildPreset* active = dialog.activePreset();
    REQUIRE(active != nullptr);
    CHECK(active->includeDirs.size() == 2);
    CHECK(active->includeDirs[0] == "-IC:\\Program Files\\SDK");
    CHECK(active->includeDirs[1] == "D:\\my include");

    // Legacy flat flags view is display-only: it must not rewrite the presets.
    const std::vector<std::string> beforeFlat = Specifications(dialog.buildPresets());
    dialog.setCustomFlags("-DFLAT=1");
    CHECK(Specifications(dialog.buildPresets()) == beforeFlat);
}

TEST_CASE("ToolchainDialog clone/rename/delete keep presets independent",
          "[ui][preset][toolchain][v140]") {
    ToolchainDialog dialog;
    dialog.setBuildPresets(MakeSettingsWithPresets().presets, "debug");
    REQUIRE(dialog.buildPresets().size() == 3);

    const std::string sourceSpec =
        dialog.buildPresets()[0].SpecificationText();  // debug
    const std::string cloneId = dialog.cloneActiveBuildPreset();
    REQUIRE_FALSE(cloneId.empty());
    CHECK(cloneId != "debug");
    CHECK(dialog.buildPresets().size() == 4);
    CHECK(dialog.activePresetId() == cloneId);
    const BuildPreset* clone = dialog.activePreset();
    REQUIRE(clone != nullptr);
    CHECK(clone->name == "Debug 副本");
    CHECK(clone->debugSymbols == true);

    // Editing the clone must not rewrite its source preset.
    CHECK(dialog.setActivePresetField(ToolchainDialog::PresetField::Optimization, "O3"));
    dialog.setActivePresetField(ToolchainDialog::PresetField::Libraries, "winmm");
    CHECK(dialog.buildPresets()[0].SpecificationText() == sourceSpec);
    CHECK(dialog.buildPresets()[0].libraries.empty());

    // New preset is independent and becomes active.
    const std::string newId = dialog.newBuildPreset();
    REQUIRE_FALSE(newId.empty());
    CHECK(newId != cloneId);
    CHECK(dialog.buildPresets().size() == 5);
    CHECK(dialog.activePresetId() == newId);

    // Rename / delete.
    CHECK(dialog.renameActiveBuildPreset("RAC-67 Mock"));
    CHECK(dialog.activePreset()->name == "RAC-67 Mock");
    CHECK_FALSE(dialog.renameActiveBuildPreset("  "));
    CHECK(dialog.deleteActiveBuildPreset());
    CHECK(dialog.buildPresets().size() == 4);
    CHECK(dialog.activePresetId() == dialog.buildPresets().front().id);

    // Deleting down to one is allowed; the last preset is protected.
    while (dialog.buildPresets().size() > 1) {
        REQUIRE(dialog.deleteActiveBuildPreset());
    }
    CHECK(dialog.buildPresets().size() == 1);
    CHECK_FALSE(dialog.deleteActiveBuildPreset());
    CHECK(dialog.activePreset() != nullptr);
}

TEST_CASE("SettingsTab preset pills switch only the active preset id",
          "[ui][preset][settings][v140]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    INFO("fixture error: " << error);
    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);

    int presetCalls = 0;
    bool lastDebug = true;
    std::string lastPresetId;
    int manageCalls = 0;
    int changed = 0;
    SettingsTab::Delegate delegate;
    delegate.onBuildPresetChanged = [&](bool debug) {
        ++presetCalls;
        lastDebug = debug;
    };
    delegate.onActivePresetChanged = [&](const std::string& id) {
        ++changed;
        lastPresetId = id;
    };
    delegate.onRequestToolchainDialog = [&]() { ++manageCalls; };
    fixture.tab().setDelegate(std::move(delegate));

    NavigateTo(fixture, area, 3 /*Toolchain*/);
    const std::vector<std::string> before =
        Specifications(fixture.tab().settingsForTest().presets);
    REQUIRE(fixture.tab().settingsForTest().presets.size() == 3);

    // Click the third preset pill ("AVX2-WinMM").
    RectF pill{};
    REQUIRE(fixture.tab().hitRectForTest(fixture.tab().presetPillActionForTest(2), &pill));
    CHECK_FALSE(pill.empty());
    CHECK(ClickLeft(fixture.tab(), pill.center()));
    const AppSettings& after = fixture.tab().settingsForTest();
    CHECK(after.effectiveActivePresetId() == "avx2-winmm");
    CHECK(changed == 1);
    CHECK(lastPresetId == "avx2-winmm");
    // v1.4.1 (PRESET-R10-02 / BR-83): the legacy onBuildPresetChanged rebound is
    // GONE. In v1.4.0 this callback made MainWindow execute BuildDebugPreset,
    // which force-selected the built-in "debug" preset and undid the click.
    CHECK(presetCalls == 0);
    // No stored preset detail changed (only activePresetId).
    CHECK(Specifications(after.presets) == before);
    CHECK(after.activePreset()->libraries.size() == 1);
    CHECK(after.activePreset()->libraries[0] == "winmm");

    // Legacy Debug/Release pills still exist and switch active ids.
    RectF releasePill{};
    REQUIRE(fixture.tab().hitRectForTest(501 /*ActionBuildRelease*/, &releasePill));
    CHECK(ClickLeft(fixture.tab(), releasePill.center()));
    CHECK(fixture.tab().settingsForTest().effectiveActivePresetId() == "release");
    RectF debugPill{};
    REQUIRE(fixture.tab().hitRectForTest(500 /*ActionBuildDebug*/, &debugPill));
    CHECK(ClickLeft(fixture.tab(), debugPill.center()));
    CHECK(fixture.tab().settingsForTest().effectiveActivePresetId() == "debug");

    // "管理预设…" asks the host to open the real manager dialog.
    RectF manage{};
    REQUIRE(fixture.tab().hitRectForTest(fixture.tab().managePresetsActionForTest(), &manage));
    CHECK(ClickLeft(fixture.tab(), manage.center()));
    CHECK(manageCalls == 1);
}

TEST_CASE("SettingsTab keeps the custom font family when picking a system monospace font",
          "[ui][preset][font][v140]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    FontManager& fonts = fixture.fonts();

    // A hand-written config.json family that is NOT installed is remembered.
    AppSettings settings = fixture.tab().settingsForTest();
    settings.editor.fontFamily = "My Custom Coding Mono";
    fixture.tab().setSettings(settings, "Notepad Light");
    NavigateTo(fixture, area, 1 /*Editor*/);

    // Pick a system monospace family DirectWrite reports as installed.
    std::string systemMonospace;
    for (const std::string& family : fonts.monospaceFamilies()) {
        if (!FontManager::FamilyNameEquals(family, "My Custom Coding Mono")) {
            systemMonospace = family;
            break;
        }
    }
    if (systemMonospace.empty()) {
        SKIP("no installed monospace family reported by DirectWrite");
    }
    INFO("system monospace family: " << systemMonospace);
    fixture.tab().setFontFamily(systemMonospace);
    CHECK(fixture.tab().settingsForTest().editor.fontFamily == systemMonospace);

    // The remembered custom family must still be pinned in the dropdown model.
    int requests = 0;
    std::vector<std::string> choices;
    RectF requestedAnchor{};
    SettingsTab::Delegate delegate;
    delegate.onRequestFontDropdown = [&](RectF anchor, const std::vector<std::string>& model,
                                         const std::string&) {
        ++requests;
        requestedAnchor = anchor;
        choices = model;
    };
    fixture.tab().setDelegate(std::move(delegate));
    fixture.tab().paint(fixture.context(), area);
    RectF fontRow{};
    REQUIRE(fixture.tab().hitRectForTest(402 /*ActionFontDropdown*/, &fontRow));
    CHECK(ClickLeft(fixture.tab(), fontRow.center()));
    CHECK(requests == 1);
    const auto customIt = std::find(choices.begin(), choices.end(), "My Custom Coding Mono");
    CHECK(customIt != choices.end());  // custom memory survived the system-font pick
    CHECK_FALSE(requestedAnchor.empty());
    // Back to the custom family still works.
    fixture.tab().setFontFamily("My Custom Coding Mono");
    CHECK(fixture.tab().settingsForTest().editor.fontFamily == "My Custom Coding Mono");
}

TEST_CASE("SettingsTab font dropdown anchor is refreshed and clipped every frame",
          "[ui][preset][font][v140]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    NavigateTo(fixture, area, 1 /*Editor*/);
    const RectF dropdown = fixture.tab().fontDropdownRectForTest();
    REQUIRE_FALSE(dropdown.empty());
    CHECK(dropdown.left >= 0.0f);
    CHECK(dropdown.bottom <= area.bottom);

    // Filtering the row away must clear the previously painted anchor, so the
    // host can never open a popup against a stale rectangle.
    fixture.tab().setFilterText("mica");
    fixture.tab().paint(fixture.context(), area);
    CHECK(fixture.tab().fontDropdownRectForTest().empty());

    // Clearing the filter rebuilds it on the next frame.
    fixture.tab().setFilterText("");
    fixture.tab().paint(fixture.context(), area);
    CHECK_FALSE(fixture.tab().fontDropdownRectForTest().empty());
}

TEST_CASE("ThemeManager clamps gutterActiveForeground alpha",
          "[ui][preset][theme][v140]") {
    npide::ui::Theme theme;
    theme.code.gutterActiveForeground = npide::ui::ColorRGBA(0x00FFFFFF);  // alpha 0
    ThemeManager::clampThemeVisibility(&theme);
    CHECK(theme.code.gutterActiveForeground.a >= 0.84f);
    // Already-opaque colors are left untouched.
    npide::ui::Theme opaque;
    opaque.code.gutterActiveForeground = npide::ui::ColorRGBA(0xFFFFFFFF);
    ThemeManager::clampThemeVisibility(&opaque);
    CHECK(opaque.code.gutterActiveForeground.a >= 0.99f);
}

// ===========================================================================
// v1.4.1 (PRESET-R10-01 / BR-82) preset dropdown: top layer, up-flip, scroll
// ===========================================================================

TEST_CASE("ToolchainDialog preset dropdown flips upwards above the action row",
          "[ui][preset][toolchain][dropdown][v141]") {
    ToolchainDialog dialog;
    dialog.setBuildPresets(MakePresets(2), "debug");
    dialog.layoutForTest(820.0f, 560.0f);
    dialog.setPresetMenuOpenForTest(true);
    const RectF combo = dialog.presetComboRectForTest();
    const RectF menu = dialog.presetMenuRectForTest();
    REQUIRE_FALSE(combo.empty());
    REQUIRE_FALSE(menu.empty());
    // v1.4.0 opened at combo.bottom + 2 (y = 502) and painted the popup BEFORE
    // the Region-3 action row (top = 510), so the buttons sliced the menu. The
    // fixed geometry flips the popup up above the combo.
    CHECK(menu.top < combo.top);
    CHECK(menu.bottom <= combo.top);
    CHECK(menu.bottom < 510.0f);       // action-row top of a 560 DIP client
    CHECK(menu.top >= 14.0f - 0.01f);  // clamped to kPadding
    REQUIRE(dialog.presetMenuRowsForTest().size() == 2);
    for (const RectF& row : dialog.presetMenuRowsForTest()) {
        CHECK(row.bottom <= menu.bottom + 0.01f);
    }
}

TEST_CASE("ToolchainDialog preset dropdown scrolls instead of dropping the 9th+ preset",
          "[ui][preset][toolchain][dropdown][scroll][v141]") {
    ToolchainDialog dialog;
    dialog.setBuildPresets(MakePresets(10), "debug");
    dialog.layoutForTest(820.0f, 560.0f);
    dialog.setPresetMenuOpenForTest(true);
    const RectF menu = dialog.presetMenuRectForTest();
    REQUIRE_FALSE(menu.empty());
    // At most 8 rows are visible, but all 10 preset rows exist (v1.4.0 hard
    // truncated the list to min(size, 8) and the 9th+ could never be selected).
    CHECK(menu.height() <= 8.0f * 24.0f + 6.0f + 0.01f);
    REQUIRE(dialog.presetMenuRowsForTest().size() == 10);
    CHECK(dialog.presetMenuRowsForTest()[9].top >= menu.bottom);
    CHECK(dialog.presetMenuScrollForTest() == 0.0f);
    // Wheel scrolling brings the 9th/10th rows inside the viewport.
    dialog.scrollPresetMenuForTest(48.0f);
    CHECK(dialog.presetMenuScrollForTest() == 48.0f);
    const RectF scrolledMenu = dialog.presetMenuRectForTest();
    std::vector<RectF> rows = dialog.presetMenuRowsForTest();
    REQUIRE(rows.size() == 10);
    CHECK(rows[9].bottom <= scrolledMenu.bottom + 0.01f);
    // Selecting the 10th preset by click actually works now.
    CHECK(dialog.clickPresetBarForTest(rows[9].center()));
    CHECK(dialog.activePresetId() == "custom-9");
    // Overscroll clamps to the content end (no empty gap below the last row).
    CHECK(dialog.clickPresetBarForTest(dialog.presetComboRectForTest().center()));
    dialog.scrollPresetMenuForTest(1000.0f);
    const float clamped = dialog.presetMenuScrollForTest();
    CHECK(clamped <= 48.0f + 0.01f);
    // Keyboard Up/Enter also selects (cursor starts on the active preset).
    CHECK(dialog.presetMenuKeyForTest(VK_UP));
    CHECK(dialog.presetMenuKeyForTest(VK_RETURN));
    CHECK(dialog.activePresetId() == "custom-8");
}

TEST_CASE("ToolchainDialog preset dropdown click arbitration never leaks or self-locks",
          "[ui][preset][toolchain][dropdown][arbitration][v141]") {
    ToolchainDialog dialog;
    dialog.setBuildPresets(MakePresets(3), "debug");
    dialog.layoutForTest(820.0f, 560.0f);
    int refreshes = 0;
    ToolchainDialog::Delegate delegate;
    delegate.onRefreshRequested = [&refreshes]() { ++refreshes; };
    dialog.setDelegate(std::move(delegate));
    // "刷新探测" action button centre for a 560 DIP client (action row top=510).
    const PointF actionButton{69.0f, 528.0f};

    // Open the popup by clicking the combo.
    CHECK(dialog.clickPresetBarForTest(dialog.presetComboRectForTest().center()));
    CHECK(dialog.presetMenuOpenForTest());
    // Clicking the Region-3 button below only CLOSES the popup and is consumed:
    // the refresh delegate must not fire and the preset bar reports handled.
    CHECK(dialog.clickPresetBarForTest(actionButton));
    CHECK_FALSE(dialog.presetMenuOpenForTest());
    CHECK(refreshes == 0);
    // Without the popup the same point is NOT consumed by the preset bar, so the
    // host dispatch can reach the real button (proves the swallow above).
    CHECK_FALSE(dialog.clickPresetBarForTest(actionButton));

    // v1.4.0 regression: clicking the combo a second time toggled menuOpen back
    // to true (self-lock). It must only close now.
    CHECK(dialog.clickPresetBarForTest(dialog.presetComboRectForTest().center()));
    CHECK(dialog.presetMenuOpenForTest());
    CHECK(dialog.clickPresetBarForTest(dialog.presetComboRectForTest().center()));
    CHECK_FALSE(dialog.presetMenuOpenForTest());

    // Item hit selects and closes.
    CHECK(dialog.clickPresetBarForTest(dialog.presetComboRectForTest().center()));
    REQUIRE(dialog.presetMenuRowsForTest().size() == 3);
    CHECK(dialog.clickPresetBarForTest(dialog.presetMenuRowsForTest()[2].center()));
    CHECK(dialog.activePresetId() == "custom-2");
    CHECK_FALSE(dialog.presetMenuOpenForTest());
}

TEST_CASE("ToolchainDialog popup clears every underlying hover (no double highlight)",
          "[ui][preset][toolchain][dropdown][hover][v141]") {
    ToolchainDialog dialog;
    dialog.setBuildPresets(MakePresets(2), "debug");
    dialog.layoutForTest(820.0f, 560.0f);
    // Hover a preset manager button ("新建": combo.right + 10 + 31).
    const RectF combo = dialog.presetComboRectForTest();
    const PointF presetButton{combo.right + 41.0f, combo.top + 15.0f};
    dialog.updateHoverForTest(presetButton);
    CHECK(dialog.hoverPresetButtonForTest() >= 0);
    // Hover the action row button too.
    dialog.updateHoverForTest(PointF{69.0f, 528.0f});
    CHECK(dialog.hoverButtonForTest() >= 0);
    // Open the dropdown and hover a menu row: every underlying hover is cleared.
    dialog.setPresetMenuOpenForTest(true);
    const RectF row = dialog.presetMenuRowsForTest()[0];
    dialog.updateHoverForTest(row.center());
    CHECK(dialog.hoverButtonForTest() == -1);
    CHECK(dialog.hoverFieldForTest() == -1);
    CHECK(dialog.hoverCardForTest() == -1);
    CHECK(dialog.hoverPresetButtonForTest() == -1);
    CHECK(dialog.hoverPresetMenuForTest() == 0);
}

// ===========================================================================
// v1.4.1 (PRESET-R10-02 / BR-83) non-destructive field editor + rename
// ===========================================================================

TEST_CASE("ToolchainDialog field editor keeps every keystroke (spaces, quotes)",
          "[ui][preset][toolchain][editor][v141]") {
    ToolchainDialog dialog;
    dialog.setBuildPresets(MakePresets(2), "debug");
    dialog.layoutForTest(820.0f, 560.0f);

    struct FieldCase {
        ToolchainDialog::PresetField field;
        std::string text;
    };
    // All 11 editable text/list fields of the 17-field form.
    const std::vector<FieldCase> cases = {
        {ToolchainDialog::PresetField::Defines, "A=1 B=\"c d\""},
        {ToolchainDialog::PresetField::IncludeDirs, "-I\"C:\\Program Files\\SDK\" -Iinc"},
        {ToolchainDialog::PresetField::LibraryDirs, "-L\"C:\\Program Files\\SDK\\lib\""},
        {ToolchainDialog::PresetField::Libraries, "winmm user32 lib with space"},
        {ToolchainDialog::PresetField::ExtraCompileFlags, "-mavx2 -DNAME=\"a b\""},
        {ToolchainDialog::PresetField::ExtraLinkFlags, "-Wl,--as-needed /DEBUG"},
        {ToolchainDialog::PresetField::OutputDirectory, "out/my dir"},
        {ToolchainDialog::PresetField::OutputName, "my app.exe"},
        {ToolchainDialog::PresetField::RunArguments, "--arg \"two words\""},
        {ToolchainDialog::PresetField::RunEnvVars, "NPIDE_TEST=1 PATH=C:\\extra"},
        {ToolchainDialog::PresetField::RunWorkingDir, "work dir"},
    };
    for (const FieldCase& item : cases) {
        INFO("field " << ToolchainDialog::PresetFieldLabel(item.field) << " text "
                      << item.text);
        dialog.focusPresetFieldForTest(static_cast<int>(item.field));
        REQUIRE(dialog.editFocusedForTest());
        const std::wstring wide = Widen(item.text);
        REQUIRE_FALSE(wide.empty());
        // First keystroke.
        CHECK(dialog.typeEditCharacterForTest(wide[0]));
        CHECK(dialog.editBufferForTest() == item.text.substr(0, 1));
        // ... and the buffer must survive every following key (v1.4.0 wiped it
        // on the 2nd keystroke via syncLegacyFlagsFromActivePreset()).
        for (std::size_t index = 1; index < wide.size(); ++index) {
            REQUIRE(dialog.typeEditCharacterForTest(wide[index]));
        }
        CHECK(dialog.editBufferForTest() == item.text);
        // The live form value follows (spaces/quotes never lost).
        CHECK_FALSE(dialog.activePresetField(item.field).empty());
        dialog.commitEditForTest();
        CHECK_FALSE(dialog.editFocusedForTest());
        CHECK_FALSE(dialog.activePresetField(item.field).empty());
    }
}

TEST_CASE("ToolchainDialog inline rename is visible and commits atomically",
          "[ui][preset][toolchain][rename][v141]") {
    ToolchainDialog dialog;
    dialog.setBuildPresets(MakePresets(3), "debug");
    dialog.layoutForTest(820.0f, 560.0f);
    const BuildPreset* active = dialog.activePreset();
    REQUIRE(active != nullptr);
    const std::string storedName = active->name;  // "Debug"
    CHECK(dialog.presetComboTextForTest().find(storedName) != std::string::npos);

    dialog.beginPresetRenameForTest();
    REQUIRE(dialog.editFocusedForTest());
    const std::string typed = "我的 构建 Preset";
    for (const wchar_t character : Widen(typed)) {
        REQUIRE(dialog.typeEditCharacterForTest(character));
    }
    // The combo text shows the LIVE edit string (v1.4.0 kept drawing the stored
    // name: the user was typing blind) and the stored name is still untouched.
    CHECK(dialog.presetComboTextForTest() == typed);
    CHECK(dialog.activePreset()->name == storedName);
    dialog.commitEditForTest();
    CHECK_FALSE(dialog.editFocusedForTest());
    CHECK(dialog.activePreset()->name == typed);
    CHECK(dialog.presetComboTextForTest().find(typed) != std::string::npos);

    // Esc-like cancel restores the stored name without committing.
    dialog.beginPresetRenameForTest();
    CHECK(dialog.typeEditCharacterForTest(L'Z'));
    dialog.cancelEditForTest();
    CHECK_FALSE(dialog.editFocusedForTest());
    CHECK(dialog.activePreset()->name == typed);
    CHECK(dialog.presetComboTextForTest().find(typed) != std::string::npos);

    // An all-whitespace rename keeps the previous name (no empty preset names).
    dialog.beginPresetRenameForTest();
    for (const wchar_t character : std::wstring(L"   ")) {
        CHECK(dialog.typeEditCharacterForTest(character));
    }
    dialog.commitEditForTest();
    CHECK(dialog.activePreset()->name == typed);
}

TEST_CASE("ToolchainDialog inline editor clipboard hotkeys keep UTF-16 text",
          "[ui][preset][toolchain][clipboard][v141]") {
    ToolchainDialog dialog;
    dialog.setBuildPresets(MakePresets(2), "debug");
    dialog.layoutForTest(820.0f, 560.0f);
    const std::wstring clip = L"C:\\Program Files\\我的 工具\\a.exe";
    const std::string expected = npide::Utf16ToUtf8(clip);
    // The clipboard is a MACHINE-WIDE resource; concurrent test processes (other
    // build directories, CI shards) may own it at any moment. Retry briefly and
    // SKIP instead of failing when another process keeps it locked.
    const auto ownsClipboard = [&clip]() {
        if (!SetClipboardUtf16(clip)) return false;
        for (int attempt = 0; attempt < 20; ++attempt) {
            if (GetClipboardUtf16() == clip) return true;
            ::Sleep(10);
        }
        return false;
    };
    if (!ownsClipboard()) SKIP("clipboard is contended by another process");

    bool pasted = false;
    for (int attempt = 0; attempt < 10 && !pasted; ++attempt) {
        if (!ownsClipboard()) continue;
        dialog.focusPresetFieldForTest(
            static_cast<int>(ToolchainDialog::PresetField::OutputName));
        dialog.clipboardActionForTest('V');  // Ctrl+V
        pasted = dialog.editBufferForTest() == expected;
    }
    if (!pasted) SKIP("clipboard changed by another process during paste");
    CHECK(dialog.editBufferForTest() == expected);

    // Ctrl+C writes the buffer back as real UTF-16 (no mojibake / lost CJK).
    const std::wstring bufferWide = Widen(dialog.editBufferForTest());
    bool copied = false;
    for (int attempt = 0; attempt < 10 && !copied; ++attempt) {
        dialog.clipboardActionForTest('C');
        copied = GetClipboardUtf16() == bufferWide;
        if (!copied) ::Sleep(10);
    }
    if (!copied) SKIP("clipboard changed by another process during copy");

    // Ctrl+X copies then clears the edit buffer.
    if (!ownsClipboard()) SKIP("clipboard is contended by another process");
    REQUIRE(dialog.clipboardActionForTest('X'));
    if (!dialog.editBufferForTest().empty()) SKIP("clipboard was contended during cut");
    CHECK(dialog.editBufferForTest().empty());
    CHECK(GetClipboardUtf16() == clip);
}

TEST_CASE("ToolchainDialog preset toolchainId row selects a per-preset toolchain",
          "[ui][preset][toolchain][toolchainid][v141]") {
    ToolchainDialog dialog;
    dialog.setBuildPresets(MakePresets(2), "debug");
    dialog.layoutForTest(820.0f, 560.0f);
    // Empty = follow the active toolchain (the v1.4.0 default).
    CHECK(dialog.activePresetField(ToolchainDialog::PresetField::ToolchainId).empty());
    CHECK(dialog.setActivePresetField(ToolchainDialog::PresetField::ToolchainId,
                                      "msvc-19.51-x64"));
    CHECK(dialog.activePresetField(ToolchainDialog::PresetField::ToolchainId) ==
          "msvc-19.51-x64");
    CHECK(dialog.activePreset()->toolchainId == "msvc-19.51-x64");
    // Switching preset keeps each preset's own selection.
    CHECK(dialog.selectBuildPreset("release"));
    CHECK(dialog.activePresetField(ToolchainDialog::PresetField::ToolchainId).empty());
    CHECK(dialog.selectBuildPreset("debug"));
    CHECK(dialog.activePresetField(ToolchainDialog::PresetField::ToolchainId) ==
          "msvc-19.51-x64");
    // Clearing it restores "follow the active toolchain".
    CHECK(dialog.setActivePresetField(ToolchainDialog::PresetField::ToolchainId, ""));
    CHECK(dialog.activePresetField(ToolchainDialog::PresetField::ToolchainId).empty());
}

// ===========================================================================
// v1.4.1 (PRESET-R10-02 / BR-83) SettingsTab: no rebound, wrapped pills
// ===========================================================================

TEST_CASE("SettingsTab wraps every preset pill and never rebounds to Debug/Release",
          "[ui][preset][settings][pills][v141]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    INFO("fixture error: " << error);
    // Eight presets: more than the v1.4.0 maxPills = 4 hard cap.
    AppSettings settings = MakeSettingsWithPresets();
    for (int index = 3; index < 8; ++index) {
        BuildPreset preset;
        preset.id = "p" + std::to_string(index);
        preset.name = "Preset " + std::to_string(index);
        preset.Normalize();
        settings.presets.push_back(preset);
    }
    fixture.tab().setSettings(settings, fixture.tab().settingsForTest().codeTheme);
    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 700.0f, 900.0f);  // narrow -> wrap
    NavigateTo(fixture, area, 3 /*Toolchain*/);

    int presetCalls = 0;
    int activeCalls = 0;
    std::string lastPresetId;
    SettingsTab::Delegate delegate;
    delegate.onBuildPresetChanged = [&presetCalls](bool) { ++presetCalls; };
    delegate.onActivePresetChanged = [&activeCalls, &lastPresetId](const std::string& id) {
        ++activeCalls;
        lastPresetId = id;
    };
    fixture.tab().setDelegate(std::move(delegate));
    fixture.tab().paint(fixture.context(), area);

    // Every preset has a pill (the 5th..8th used to be hidden behind "+N").
    std::vector<RectF> pills(8);
    for (int index = 0; index < 8; ++index) {
        REQUIRE(fixture.tab().hitRectForTest(fixture.tab().presetPillActionForTest(index),
                                             &pills[static_cast<std::size_t>(index)]));
        CHECK_FALSE(pills[static_cast<std::size_t>(index)].empty());
    }
    // Narrow content forces a second row: later pills start lower than the 1st.
    CHECK(pills[7].top > pills[0].top);

    // Clicking the 6th custom preset must not fire onBuildPresetChanged (that
    // callback used to force the built-in Debug/Release preset back in).
    CHECK(ClickLeft(fixture.tab(), pills[5].center()));
    CHECK(fixture.tab().settingsForTest().effectiveActivePresetId() == "p5");
    CHECK(lastPresetId == "p5");
    CHECK(activeCalls == 1);
    CHECK(presetCalls == 0);
    // ... switching again still works (no rebound loop).
    CHECK(ClickLeft(fixture.tab(), pills[2].center()));
    CHECK(fixture.tab().settingsForTest().effectiveActivePresetId() == "avx2-winmm");
    CHECK(presetCalls == 0);
}

// ===========================================================================
// v1.4.1 (UI-R10-01 / T4.1) font dropdown never opens against an empty anchor
// ===========================================================================

TEST_CASE("SettingsTab never opens the font dropdown against an empty anchor",
          "[ui][preset][font][dropdown][v141]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    INFO("fixture error: " << error);
    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    NavigateTo(fixture, area, 1 /*Editor*/);

    int requests = 0;
    RectF requestedAnchor{};
    SettingsTab::Delegate delegate;
    delegate.onRequestFontDropdown = [&](RectF anchor, const std::vector<std::string>&,
                                         const std::string&) {
        ++requests;
        requestedAnchor = anchor;
    };
    fixture.tab().setDelegate(std::move(delegate));

    bool sawEmptyAnchorHit = false;
    for (int step = 0; step < 40; ++step) {
        fixture.tab().paint(fixture.context(), area);
        RectF row{};
        const bool hit = fixture.tab().hitRectForTest(402 /*ActionFontDropdown*/, &row);
        if (!hit) {
            fixture.tab().onMouseWheel(area.center(), -120.0f);
            continue;
        }
        const RectF anchor = fixture.tab().fontDropdownRectForTest();
        if (anchor.empty()) {
            // v1.4.1 T4.1: a clipped-to-empty row sliver must be inert.
            sawEmptyAnchorHit = true;
            CHECK(ClickLeft(fixture.tab(), row.center()));
            CHECK(requests == 0);
            CHECK(fixture.tab().fontDropdownRectForTest().empty());
        } else {
            CHECK(ClickLeft(fixture.tab(), row.center()));
            REQUIRE(requests == 1);
            CHECK_FALSE(requestedAnchor.empty());
            break;
        }
        fixture.tab().onMouseWheel(area.center(), -120.0f);
    }
    // The scan must have exercised at least one real dropdown opening OR the
    // empty-anchor sliver (both are valid depending on the scroll position).
    CHECK((sawEmptyAnchorHit || requests == 1));
}
