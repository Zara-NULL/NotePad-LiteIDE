// SPDX-License-Identifier: MIT
// v1.4.5 十四次审查 T2.1 regression (LIVE-R14-03 / BR-112 / RAC-110-①②):
//
//   1. RAC-110-① (focus): closeTab()/newDocument() gained a `focusWindow`
//      parameter. The live-bridge (quiet) close path must rebuild the mandatory
//      blank buffer WITHOUT calling ::SetFocus(hwnd_), while the interactive GUI
//      path keeps the historical "focus the editor" behaviour. The test counts
//      focusEditor() calls through the production paths - no real HWND is needed
//      because the counter lives in the shared helper.
//   2. RAC-110-② (project bridge): a single-file launch only discovers its real
//      project root inside scanProjectForFile(); the v1.4.4 startup sequence
//      started the live-agent bridge first and never rebound it. The regression
//      builds a real temp project (CMakeLists.txt) and asserts scanProjectForFile()
//      triggers exactly one restartLiveAgentBridgeForWorkspace() call when the
//      opt-in acp.externalAgentApi switch is on, and none when it is off.
//      The real Named Pipe/worker start is suppressed through the minimal public
//      observability hook set by MainWindow.hpp so the decision + call path is
//      still the production one (see SetBridgeStartSuppressedForTest).
#include <filesystem>
#include <fstream>
#include <string>

#include "app/CommandLine.hpp"
#include "catch_amalgamated.hpp"
#include "core/PathUtil.hpp"
#include "../unit/sec_test_support.hpp"
#include "ui/MainWindow.hpp"

namespace {

using npide::app::CommandLineOptions;
using npide::test::TempDirectory;
using npide::ui::MainWindow;

void WriteTextFile(const std::filesystem::path& file, const std::string& text) {
    std::ofstream out(file, std::ios::out | std::ios::trunc | std::ios::binary);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.flush();
}

}  // namespace

TEST_CASE("RAC-110-1: closing the last tab quietly never steals focus",
          "[ui][focus][bridge][v145]") {
    CommandLineOptions options;
    MainWindow window(nullptr, options, nullptr);
    window.ResetFocusCallCountForTest();

    // Interactive newDocument() keeps the documented default (focusWindow=true).
    REQUIRE(window.NewDocumentForTest());
    CHECK(window.TabCountForTest() == 1);
    CHECK(window.FocusCallCountForTest() == 1);

    // Live-bridge close of the LAST tab: the mandatory blank replacement buffer is
    // rebuilt with focusWindow=false, so focusEditor() must not run at all.
    window.ResetFocusCallCountForTest();
    REQUIRE(window.CloseLastTabQuietlyForTest());
    CHECK(window.TabCountForTest() == 1);  // blank replacement tab exists
    CHECK(window.ActiveTabIndexForTest() == 0);
    CHECK_FALSE(window.TabModifiedForTest(0));
    INFO("focus calls after quiet last-tab close = " << window.FocusCallCountForTest());
    CHECK(window.FocusCallCountForTest() == 0);

    // Interactive GUI close of the last tab (default focusWindow=true) still
    // focuses - this pins the default so a future regression on either side fails.
    window.ResetFocusCallCountForTest();
    REQUIRE(window.CloseLastTabForTest());
    CHECK(window.TabCountForTest() == 1);
    CHECK(window.FocusCallCountForTest() == 1);
    WARN("RAC-110-1 evidence: quiet last-tab close focusEditor calls=0, "
         "next GUI last-tab close focusEditor calls="
             << window.FocusCallCountForTest() << ", tabs=" << window.TabCountForTest());
}

TEST_CASE("RAC-110-2: single-file scan auto-binds the live-agent bridge",
          "[ui][focus][bridge][v145]") {
    TempDirectory project;
    REQUIRE(project.valid());
    const std::filesystem::path root = project.path();
    WriteTextFile(root / "CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\n");
    const std::filesystem::path source = root / "main.cpp";
    WriteTextFile(source, "int main() { return 0; }\n");
    const std::string sourceUtf8 = npide::path::PathToUtf8(source);
    const std::string rootUtf8 = npide::path::PathToUtf8(root);

    // Opt-in enables the auto-rebind on a discovered project root.
    npide::ui::UiServices services;
    services.settings.acp.externalAgentApi = true;
    CommandLineOptions options;
    MainWindow window(nullptr, options, &services);
    window.SetBridgeStartSuppressedForTest(true);
    window.ResetBridgeRestartCountForTest();

    window.ScanProjectForFileForTest(sourceUtf8);
    CHECK(window.WorkspaceRootForTest() == rootUtf8);
    CHECK(npide::path::EqualI(window.WorkspaceRootForTest(), rootUtf8));
    INFO("bridge restart count = " << window.BridgeRestartCountForTest());
    CHECK(window.BridgeRestartCountForTest() == 1);
    WARN("RAC-110-2 evidence: detected root=" << window.WorkspaceRootForTest()
                                              << " restartLiveAgentBridgeForWorkspace calls="
                                              << window.BridgeRestartCountForTest());

    // Opt-in disabled: the project root is still recognised, but the live-agent
    // interface must stay fail-closed (no pipe, no rebind attempt).
    npide::ui::UiServices disabledServices;
    disabledServices.settings.acp.externalAgentApi = false;
    MainWindow disabledWindow(nullptr, options, &disabledServices);
    disabledWindow.SetBridgeStartSuppressedForTest(true);
    disabledWindow.ResetBridgeRestartCountForTest();
    disabledWindow.ScanProjectForFileForTest(sourceUtf8);
    CHECK(npide::path::EqualI(disabledWindow.WorkspaceRootForTest(), rootUtf8));
    CHECK(disabledWindow.BridgeRestartCountForTest() == 0);
}
