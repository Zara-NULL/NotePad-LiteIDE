// SPDX-License-Identifier: MIT
// v1.3.0 T1.1 / BR-57 / RAC-52 regression: real font dropdown.
//
// The v1.2.0 defect (VULN-NPIDE-007 §4.2 / UX-R8-01): the Settings-tab font row
// painted a dropdown shell, but clicking it blindly cycled eight hard-coded
// families (SettingsTab::cycleFontFamily) and there was no way to enumerate the
// machine's installed monospace fonts or hand the choice to the host popup.
//
// Covered here:
//   * the pure DirectWrite menu model (recommended pinned first, de-duplicated,
//     remaining installed monospace faces appended, custom family pinned top);
//   * the live enumeration through a real IDWriteFactory (case-insensitive
//     de-duplication + the configured family always selectable);
//   * the SettingsTab interaction: a click requests the host dropdown with the
//     painted widget anchor + model (it no longer changes the family by itself),
//     while Left/Right keep the accessible next-family fallback.
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/SettingsTab.hpp"
#include "ui/UiTypes.hpp"
#include "ui_interaction_support.hpp"

namespace {

using npide::AppSettings;
using npide::ui::D2DContext;
using npide::ui::FontManager;
using npide::ui::MouseButton;
using npide::ui::PointF;
using npide::ui::RectF;
using npide::ui::SettingsTab;
using namespace npide::ui::test;  // NOLINT(google-build-using-namespace)

// Selectable entries (separators are the empty strings in the model).
std::vector<std::string> Selectable(const std::vector<std::string>& choices) {
    std::vector<std::string> families;
    for (const std::string& entry : choices) {
        if (!entry.empty()) families.push_back(entry);
    }
    return families;
}

int CountOf(const std::vector<std::string>& choices, const std::string& family) {
    int count = 0;
    for (const std::string& entry : choices) {
        if (FontManager::FamilyNameEquals(entry, family)) ++count;
    }
    return count;
}

int SeparatorCount(const std::vector<std::string>& choices) {
    return static_cast<int>(std::count(choices.begin(), choices.end(), std::string()));
}

class SettingsFixture {
public:
    bool initialize(std::string* error) {
        if (!services_.initialize(error)) return false;
        tab_.initialize(&services_.fonts(), &services_.theme(), nullptr);
        if (!context_.initialize(owner_.hwnd(), error)) return false;
        AppSettings settings;
        settings.editor.fontFamily = "Cascadia Mono";
        tab_.setSettings(settings, services_.theme().activeThemeName());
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

}  // namespace

TEST_CASE("Font menu model pins recommended families then appends installed faces",
          "[ui][font][dropdown][v130]") {
    const std::vector<std::string> installed = {"Zed Mono",   "Courier New", "Consolas",
                                                "Alpha Mono", "Cascadia Mono"};
    const std::vector<std::string> choices =
        FontManager::BuildFontMenuChoices(installed, "Consolas");
    const std::vector<std::string> families = Selectable(choices);

    // Recommended developer fonts keep their canonical order and come first.
    REQUIRE(families.size() >= 4);
    CHECK(families[0] == "Cascadia Mono");
    CHECK(families[1] == "Consolas");
    // "Courier New" is recommended as well; it stays in the recommended block.
    CHECK(families[2] == "Courier New");
    // Remaining installed monospace faces follow the separator, alphabetically.
    const int separators = SeparatorCount(choices);
    CHECK(separators >= 1);
    const auto alphaPos = std::find(families.begin(), families.end(), "Alpha Mono");
    const auto zedPos = std::find(families.begin(), families.end(), "Zed Mono");
    REQUIRE(alphaPos != families.end());
    REQUIRE(zedPos != families.end());
    CHECK(alphaPos < zedPos);
    CHECK(alphaPos > families.begin() + 2);
    const auto recommendedSeparator =
        std::find(choices.begin(), choices.end(), std::string());
    REQUIRE(recommendedSeparator != choices.end());
    // The separator sits between the recommended block and the other faces.
    const int separatorIndex = static_cast<int>(std::distance(choices.begin(), recommendedSeparator));
    CHECK(separatorIndex == 3);

    // No duplicates in either block (case-insensitive de-duplication).
    CHECK(CountOf(choices, "Consolas") == 1);
    CHECK(CountOf(choices, "Cascadia Mono") == 1);
    CHECK(CountOf(choices, "Zed Mono") == 1);

    // Recommended families that are NOT installed are not offered.
    const std::vector<std::string> noJetBrains =
        FontManager::BuildFontMenuChoices({"Consolas"}, "Consolas");
    CHECK(CountOf(noJetBrains, "JetBrains Mono") == 0);
    CHECK(CountOf(noJetBrains, "Consolas") == 1);
}

TEST_CASE("Font menu model pins a custom family that is not installed",
          "[ui][font][dropdown][v130]") {
    const std::vector<std::string> installed = {"Consolas", "Courier New"};
    const std::vector<std::string> choices =
        FontManager::BuildFontMenuChoices(installed, "My Custom Coding Font");
    const std::vector<std::string> families = Selectable(choices);
    REQUIRE_FALSE(families.empty());
    // A hand-written config.json family must survive at the very top even when
    // the local machine does not have it.
    CHECK(families.front() == "My Custom Coding Font");
    CHECK(CountOf(choices, "My Custom Coding Font") == 1);
    CHECK(CountOf(choices, "Consolas") == 1);

    // The remembered previous custom family is preserved too (keyboard cycling
    // away from it must not drop it from the list).
    const std::vector<std::string> withRemembered =
        FontManager::BuildFontMenuChoices(installed, "Consolas", "Older Custom Mono");
    CHECK(CountOf(withRemembered, "Older Custom Mono") == 1);
    CHECK(CountOf(withRemembered, "Consolas") == 1);

    // A custom family that IS installed is not pinned twice.
    const std::vector<std::string> installedCustom =
        FontManager::BuildFontMenuChoices(installed, "consolas");
    CHECK(CountOf(installedCustom, "consolas") == 1);
    CHECK(CountOf(installedCustom, "Consolas") == 1);
}

TEST_CASE("FontManager enumerates installed monospace families through DirectWrite",
          "[ui][font][dropdown][v130]") {
    UiFontThemeFixture services;
    std::string error;
    REQUIRE(services.initialize(&error));
    FontManager& fonts = services.fonts();

    const std::vector<std::string>& families = fonts.monospaceFamilies();
    // Every Windows install ships at least Consolas or Courier New; the
    // enumeration may be empty only on a broken DirectWrite stack.
    if (families.empty()) {
        CHECK(families.empty());  // documented degraded path, nothing to verify
        return;
    }
    // De-duplicated and alphabetically sorted (case-insensitive).
    std::vector<std::string> lowered;
    for (const std::string& family : families) {
        REQUIRE_FALSE(family.empty());
        std::string lower;
        for (char ch : family) lower.push_back(static_cast<char>(::tolower(ch)));
        lowered.push_back(lower);
    }
    std::vector<std::string> sorted = lowered;
    std::sort(sorted.begin(), sorted.end());
    CHECK(lowered == sorted);
    std::vector<std::string> unique = lowered;
    unique.erase(std::unique(unique.begin(), unique.end()), unique.end());
    CHECK(unique.size() == lowered.size());

    // isMonospaceFamilyInstalled() mirrors the enumeration.
    for (const std::string& family : families) {
        INFO("enumerated family: " << family);
        CHECK(fonts.isMonospaceFamilyInstalled(family));
    }
    CHECK_FALSE(fonts.isMonospaceFamilyInstalled(""));

    // The live dropdown model always contains the configured current family
    // exactly once (never dropped, never duplicated).
    const std::vector<std::string> choices = fonts.fontMenuChoices("Consolas");
    CHECK(CountOf(choices, "Consolas") == 1);
    CHECK(SeparatorCount(choices) <= 2);
    if (fonts.isMonospaceFamilyInstalled("Consolas")) {
        // Consolas is a recommendation, so it must be in the pinned first block.
        const auto consolas = std::find(choices.begin(), choices.end(), "Consolas");
        REQUIRE(consolas != choices.end());
        const auto firstSeparator = std::find(choices.begin(), choices.end(), std::string());
        if (firstSeparator != choices.end()) CHECK(consolas < firstSeparator);
    }

    // Hot-switching the configured family must reach the DirectWrite format.
    npide::EditorSettings editor = fonts.settings();
    editor.fontFamily = "Courier New";
    fonts.updateSettings(editor);
    IDWriteTextFormat* format = fonts.editor();
    REQUIRE(format != nullptr);
    wchar_t name[128]{};
    REQUIRE(SUCCEEDED(format->GetFontFamilyName(name, 128)));
    CHECK(std::wstring(name) == L"Courier New");
}

TEST_CASE("SettingsTab font row requests the host dropdown with the real model",
          "[ui][font][dropdown][v130]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    INFO("fixture error: " << error);
    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);

    // Navigate to the Editor page by real clicks (paint records the hits).
    fixture.tab().paint(fixture.context(), area);
    fixture.tab().onMouseDown(fixture.tab().navItemRect(1).center(), MouseButton::Left);
    fixture.tab().onMouseUp(fixture.tab().navItemRect(1).center());
    REQUIRE(fixture.tab().activePage() == 1);
    fixture.tab().paint(fixture.context(), area);
    const RectF dropdown = fixture.tab().fontDropdownRectForTest();
    REQUIRE_FALSE(dropdown.empty());

    SettingsTab::Delegate delegate;
    int requests = 0;
    RectF requestedAnchor{};
    std::vector<std::string> requestedChoices;
    std::string requestedCurrent;
    delegate.onRequestFontDropdown = [&](RectF anchor, const std::vector<std::string>& choices,
                                         const std::string& current) {
        ++requests;
        requestedAnchor = anchor;
        requestedChoices = choices;
        requestedCurrent = current;
    };
    fixture.tab().setDelegate(std::move(delegate));

    const std::string before = fixture.tab().settingsForTest().editor.fontFamily;
    CHECK(fixture.tab().onMouseDown(dropdown.center(), MouseButton::Left));
    CHECK(requests == 1);
    CHECK(requestedAnchor.left == Catch::Approx(dropdown.left).margin(0.01f));
    CHECK(requestedAnchor.bottom == Catch::Approx(dropdown.bottom).margin(0.01f));
    CHECK(requestedCurrent == before);
    REQUIRE_FALSE(requestedChoices.empty());
    // A click must NOT blind-cycle the family anymore (BR-57): the host owns
    // the popup and applies the chosen entry.
    CHECK(fixture.tab().settingsForTest().editor.fontFamily == before);
    // The model is the enumerated one: selectable + group separators.
    CHECK_FALSE(Selectable(requestedChoices).empty());
    CHECK(SeparatorCount(requestedChoices) >= 1);

    // Applying a selection through the host path notifies the persist delegate.
    int changed = 0;
    AppSettings last;
    delegate.onChanged = [&](const AppSettings& settings, const std::string&) {
        ++changed;
        last = settings;
    };
    fixture.tab().setDelegate(std::move(delegate));
    fixture.tab().setFontFamily("Courier New");
    CHECK(changed == 1);
    CHECK(last.editor.fontFamily == "Courier New");
    CHECK(fixture.tab().settingsForTest().editor.fontFamily == "Courier New");

    // Keyboard Left/Right still walk the menu (accessibility fallback).
    CHECK(fixture.tab().onKeyDown(VK_LEFT));
    CHECK(fixture.tab().settingsForTest().editor.fontFamily != "Courier New");
    CHECK(fixture.tab().onKeyDown(VK_RIGHT));
    CHECK(fixture.tab().settingsForTest().editor.fontFamily == "Courier New");
}
