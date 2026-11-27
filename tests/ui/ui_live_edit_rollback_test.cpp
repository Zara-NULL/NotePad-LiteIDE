// SPDX-License-Identifier: MIT
// v1.4.5 十四次审查 T2.2 regression (LIVE-R14-04 / BR-113 / RAC-110-④):
//
// editor/applyEdits() / fs/write_text_file auto-open a file that is not visible
// in a tab yet. If that auto-opened tab then fails the expectedRevision check, the
// request must not leave a stray tab behind - otherwise a stale agent turn keeps
// creating empty "已自动打开" tabs. Only the tab opened BY THIS request and still
// unmodified may be rolled back; a tab the user already typed into must survive.
//
// The test drives the production LiveAgentHostWiring against a real temp workspace
// and a headless MainWindow (no HWND, no Named Pipe - the host methods themselves
// are the object under test). The workspace is marked trusted through the public
// SetWorkspaceRootForTest() hook and the host's cached root/trust snapshot.
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "acp/LiveAgentHost.hpp"
#include "app/CommandLine.hpp"
#include "catch_amalgamated.hpp"
#include "core/PathUtil.hpp"
#include "security/ToolchainTrustPolicy.hpp"
#include "../unit/sec_test_support.hpp"
#include "ui/LiveAgentHostWiring.hpp"
#include "ui/MainWindow.hpp"

namespace {

using npide::app::CommandLineOptions;
using npide::test::TempDirectory;
using npide::ui::LiveAgentHostWiring;
using npide::ui::MainWindow;

void WriteTextFile(const std::filesystem::path& file, const std::string& text) {
    std::ofstream out(file, std::ios::out | std::ios::trunc | std::ios::binary);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.flush();
}

// Replaces the whole first line ("alpha") with `replacement`.
npide::acp::LiveAgentEdit ReplaceFirstLine(const std::string& replacement) {
    npide::acp::LiveAgentEdit edit;
    edit.startLine = 0;
    edit.startColumn = 0;
    edit.endLine = 0;
    edit.endColumn = 5;  // "alpha"
    edit.newText = replacement;
    return edit;
}

}  // namespace

TEST_CASE("RAC-110-4: revision conflict rolls back the tab it auto-opened",
          "[ui][focus][bridge][v145][applyEdits]") {
    TempDirectory workspace;
    REQUIRE(workspace.valid());
    const std::filesystem::path root = workspace.path();
    const std::filesystem::path fileA = root / "a.txt";
    const std::filesystem::path fileB = root / "b.txt";
    WriteTextFile(fileA, "alpha\n");
    WriteTextFile(fileB, "alpha\n");
    const std::string rootUtf8 = npide::path::PathToUtf8(root);
    const std::string fileAUtf8 = npide::path::PathToUtf8(fileA);
    const std::string fileBUtf8 = npide::path::PathToUtf8(fileB);

    npide::ui::UiServices services;
    // The live channel is non-interactive: it may write only when the user has
    // turned the per-write confirmation off (security gate stays enabled).
    services.settings.acp.externalAgentApi = true;
    services.settings.acp.permissionMode = "ask";
    services.settings.acp.confirmWrite = false;

    CommandLineOptions options;
    MainWindow window(nullptr, options, &services);
    window.SetWorkspaceRootForTest(rootUtf8);
    REQUIRE(window.TabCountForTest() == 0);

    LiveAgentHostWiring host(window);
    host.cacheWorkspaceSnapshot(
        rootUtf8, std::make_shared<const npide::ToolchainTrustPolicy>(
                      npide::ToolchainTrustPolicy::buildContextForDiscovery({rootUtf8})));

    std::string error;
    npide::acp::LiveAgentApplyResult result;

    // --- 1) baseline: not-open file + expectedRevision=-1 auto-opens + applies.
    REQUIRE(host.applyEdits(fileAUtf8, {ReplaceFirstLine("beta")}, -1, &result, &error));
    CHECK(error.empty());
    CHECK(window.TabCountForTest() == 1);
    CHECK(window.IsPathOpenForTest(fileAUtf8));
    CHECK(result.newRevision >= 0);
    WARN("RAC-110-4 case1 evidence: auto-open+apply OK, tabs="
         << window.TabCountForTest() << " revision=" << result.newRevision);

    // --- 2) conflict on a not-open file: auto-opened tab is silently rolled back.
    const std::size_t tabsBeforeConflict = window.TabCountForTest();
    error.clear();
    CHECK_FALSE(host.applyEdits(fileBUtf8, {ReplaceFirstLine("gamma")}, 999, &result, &error));
    INFO("conflict error = " << error);
    CHECK(error.find(npide::acp::kRevisionConflictPrefix) != std::string::npos);
    CHECK(window.TabCountForTest() == tabsBeforeConflict);
    CHECK_FALSE(window.IsPathOpenForTest(fileBUtf8));
    WARN("RAC-110-4 case2 evidence: error=\"" << error << "\" tabsBefore="
                                              << tabsBeforeConflict << " tabsAfter="
                                              << window.TabCountForTest()
                                              << " auto-opened tab rolled back");

    // --- 3) conflict on an already-open, user-modified tab keeps the tab.
    error.clear();
    REQUIRE(host.applyEdits(fileAUtf8, {ReplaceFirstLine("delta")}, -1, &result, &error));
    CHECK(window.TabModifiedForTest(0));
    const std::size_t tabsBeforeModifiedConflict = window.TabCountForTest();
    error.clear();
    CHECK_FALSE(host.applyEdits(fileAUtf8, {ReplaceFirstLine("epsilon")}, 999, &result, &error));
    INFO("modified-tab conflict error = " << error);
    CHECK(error.find(npide::acp::kRevisionConflictPrefix) != std::string::npos);
    CHECK(window.TabCountForTest() == tabsBeforeModifiedConflict);
    CHECK(window.IsPathOpenForTest(fileAUtf8));
    CHECK(window.TabModifiedForTest(0));
    WARN("RAC-110-4 case3 evidence: modified tab kept on conflict, tabs="
         << window.TabCountForTest() << " modified=" << window.TabModifiedForTest(0)
         << " error=\"" << error << "\"");
}
