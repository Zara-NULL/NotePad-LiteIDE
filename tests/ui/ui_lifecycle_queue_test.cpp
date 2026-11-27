// SPDX-License-Identifier: MIT
// v1.4.4 十三次审查 T2.1 regression (LIVE-R13-08 / LIVE-R13-12 / SR-35 /
// RAC-104 / RAC-105) plus the v1.4.5 LIVE-R14-02 / SR-36 rework:
//
//   1. MainWindow::queueUiTask() must never silently drop a task. v1.4.3 erased
//      the oldest entry once the pending queue exceeded 512, which dropped
//      live-agent host tasks and stalled the JSON-RPC request for the full 30 s
//      timeout. Every task must still run past 512 and across the 4096 soft limit.
//   2. v1.4.5 removed the v1.4.4 "run the task inline on the producer thread"
//      fallback (LIVE-R14-02): the critical queue is uncapped and UI callbacks
//      only ever run on the UI thread (see ui_queue_thread_test.cpp for the
//      concurrent cross-thread proof). The 4096 budget now belongs to the
//      coalescable low-priority refresh channel only.
//   3. The live-agent "外部 Agent 已编辑 …（可 Ctrl+Z 单步撤销）" status hint must
//      not be cleared by the save/close status refresh (updateStatusBar()) or by
//      the ordinary 4 s transient that immediately follows applyEdits().
//
// All cases run through the production MainWindow paths (public test hooks) and
// need no HWND: the window is constructed but never shown / messaged.
#include <cstdint>
#include <string>

#include "app/CommandLine.hpp"
#include "catch_amalgamated.hpp"
#include "ui/MainWindow.hpp"

namespace {

using npide::app::CommandLineOptions;
using npide::ui::MainWindow;

}  // namespace

TEST_CASE("LIVE-R13-12: queueUiTask never evicts pending tasks",
          "[ui][lifecycle][queue][v144]") {
    CommandLineOptions options;
    MainWindow window(nullptr, options, nullptr);

    // Sanity: the production path really executes what it admits.
    CHECK(window.UiTaskQueueSelfTest(1) == 1);
    // v1.4.3 regression point: 513 tasks used to leave the queue at 512 +
    // erase the oldest, so exactly one task was silently lost.
    CHECK(window.UiTaskQueueSelfTest(513) == 513);
    // Well past the old 512 hard-coded limit.
    CHECK(window.UiTaskQueueSelfTest(600) == 600);
    // Exact soft limit: 4096 queued, none dropped, all drained.
    CHECK(window.UiTaskQueueSelfTest(MainWindow::kCoalescableQueueSoftLimit) ==
          MainWindow::kCoalescableQueueSoftLimit);
    // Two full soft limits: the critical queue has NO cap. Called on the UI
    // thread, queueUiTask() executes each task synchronously (never inline on a
    // worker thread - that v1.4.4 fallback was deleted by LIVE-R14-02).
    CHECK(window.UiTaskQueueSelfTest(MainWindow::kCoalescableQueueSoftLimit * 2) ==
          MainWindow::kCoalescableQueueSoftLimit * 2);
    // Nothing may stay stuck in the queue after the self-test drained it.
    CHECK(window.PendingUiTaskCountForTest() == 0);
}

TEST_CASE("LIVE-R14-02: uncapped critical queue + coalescable limit policy",
          "[ui][lifecycle][queue][v145]") {
    // The coalescable low-priority channel's soft limit must sit far above the old
    // 512 threshold so ordinary bursty refreshes (LSP status, external change
    // polling) normally queue in order; only a saturated refresh storm collapses.
    CHECK(MainWindow::kCoalescableQueueSoftLimit >= 1024);
    CHECK(MainWindow::kCoalescableQueueSoftLimit == 4096);
}

TEST_CASE("LIVE-R13-12: agent hint 8 s lifetime policy", "[ui][lifecycle][hint][v144]") {
    CHECK(MainWindow::kAgentStatusHintLifetimeMs == 8000);

    // Inactive before any hint and after the slot is released (tick 0).
    CHECK_FALSE(MainWindow::AgentStatusHintActive(0, 0));
    CHECK_FALSE(MainWindow::AgentStatusHintActive(0, 12345));

    // Active for the whole 8 s window, inactive exactly at expiry.
    CHECK(MainWindow::AgentStatusHintActive(8000, 1));
    CHECK(MainWindow::AgentStatusHintActive(8000, 7999));
    CHECK_FALSE(MainWindow::AgentStatusHintActive(8000, 8000));
    CHECK_FALSE(MainWindow::AgentStatusHintActive(8000, 8001));

    // While active, ordinary transients may not override the hint; once the
    // window closes they may again.
    CHECK_FALSE(MainWindow::TransientMessageMayOverride(8000, 1));
    CHECK_FALSE(MainWindow::TransientMessageMayOverride(8000, 7999));
    CHECK(MainWindow::TransientMessageMayOverride(8000, 8000));
    CHECK(MainWindow::TransientMessageMayOverride(0, 0));
}

TEST_CASE("LIVE-R13-12: updateStatusBar/save cannot clear the agent hint",
          "[ui][lifecycle][hint][v144]") {
    CommandLineOptions options;
    MainWindow window(nullptr, options, nullptr);

    const std::string hint = "外部 Agent 已编辑 a.cpp（可 Ctrl+Z 单步撤销）";
    CHECK(window.AgentHintSurvivesStatusUpdateForTest(hint));
    // A second agent edit replaces the hint (it is not append-only) and keeps
    // owning the status line until its own 8 s window expires.
    const std::string second = "外部 Agent 已编辑 b.cpp（可 Ctrl+Z 单步撤销）";
    CHECK(window.AgentHintSurvivesStatusUpdateForTest(second));
}
