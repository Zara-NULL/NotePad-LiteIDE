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
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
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
    CHECK(presetCalls == 1);
    CHECK_FALSE(lastDebug);  // the custom preset has no debug symbols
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
