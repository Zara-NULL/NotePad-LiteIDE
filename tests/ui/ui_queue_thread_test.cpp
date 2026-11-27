// SPDX-License-Identifier: MIT
// v1.4.5 十四次审查 T1.2 regression (LIVE-R14-02 / SR-36 / RAC-109):
//
// The v1.4.4 queueUiTask() fallback executed the producer's UI callback INLINE on
// the calling worker thread once the pending queue reached 4096 entries. The
// v1.4.5 contract asserted here is much stronger:
//   * >= 4 producer threads inject >= 5000 callbacks concurrently while the UI
//     thread drains - every single callback runs, exactly once;
//   * every callback observes ::GetCurrentThreadId() == the UI thread id;
//   * the critical queue never drops/evicts and never runs a callback inline on a
//     producer thread (the saturated path used to be the dangerous one);
//   * a UI-thread caller runs synchronously instead of queueing;
//   * the coalescable low-priority channel collapses a saturated refresh storm to
//     its newest callback while the critical queue loses nothing.
//
// The live-agent bridge host tasks travel through exactly the same entry point
// (LiveAgentHostWiring::postTask() -> MainWindow::queueUiTask()), so half of the
// producers below inject through that public host path - no Named Pipe is needed
// to prove the UI-thread ownership contract.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "app/CommandLine.hpp"
#include "catch_amalgamated.hpp"
#include "ui/LiveAgentHostWiring.hpp"
#include "ui/MainWindow.hpp"

namespace {

using npide::app::CommandLineOptions;
using npide::ui::LiveAgentHostWiring;
using npide::ui::MainWindow;

constexpr std::size_t kProducerThreads = 4;
// 4 * 1300 = 5200 > the >= 5000 RAC-109 floor and > the 4096 coalescable limit.
constexpr std::size_t kTasksPerProducer = 1300;

}  // namespace

TEST_CASE("RAC-109: cross-thread queueUiTask runs 5200 callbacks on the UI thread",
          "[ui][queue][thread][v145]") {
    CommandLineOptions options;
    MainWindow window(nullptr, options, nullptr);
    // The test's main thread constructed the window, so it IS the UI thread.
    const DWORD uiThread = window.UiThreadIdForTest();
    REQUIRE(uiThread == ::GetCurrentThreadId());

    // Half the producers use MainWindow's hook directly, half use the real
    // live-agent host submission path (LiveAgentHostWiring::postTask).
    LiveAgentHostWiring host(window);

    std::atomic<std::size_t> submitted{0};
    std::atomic<std::size_t> executed{0};
    std::atomic<std::size_t> offThreadExecutions{0};
    std::atomic<std::size_t> producersRunning{kProducerThreads};

    std::vector<std::thread> producers;
    producers.reserve(kProducerThreads);
    for (std::size_t producer = 0; producer < kProducerThreads; ++producer) {
        const bool viaLiveAgentHost = (producer % 2) == 1;
        producers.emplace_back([&, viaLiveAgentHost]() {
            for (std::size_t index = 0; index < kTasksPerProducer; ++index) {
                const auto callback = [&]() {
                    if (::GetCurrentThreadId() != uiThread) {
                        offThreadExecutions.fetch_add(1, std::memory_order_relaxed);
                    }
                    executed.fetch_add(1, std::memory_order_relaxed);
                };
                if (viaLiveAgentHost) {
                    host.postTask(callback);
                } else {
                    window.QueueUiTaskForTest(callback);
                }
                submitted.fetch_add(1, std::memory_order_relaxed);
            }
            producersRunning.fetch_sub(1, std::memory_order_relaxed);
        });
    }

    // Drain on the UI thread while the producers are still submitting; a bounded
    // wait keeps a regression from hanging CI forever.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (producersRunning.load(std::memory_order_relaxed) > 0) {
        window.FlushUiTasksForTest();
        if (std::chrono::steady_clock::now() > deadline) break;
        std::this_thread::yield();
    }
    for (auto& producer : producers) producer.join();
    // Final drain of everything that was still queued when the producers finished.
    window.FlushUiTasksForTest();

    const std::size_t submittedCount = submitted.load();
    const std::size_t executedCount = executed.load();
    INFO("submitted=" << submittedCount << " executed=" << executedCount
                      << " offThread=" << offThreadExecutions.load()
                      << " stillPending=" << window.PendingUiTaskCountForTest());
    WARN("RAC-109 evidence: submitted=" << submittedCount << " executed=" << executedCount
                                        << " offThreadExecutions="
                                        << offThreadExecutions.load() << " uiThreadId="
                                        << static_cast<unsigned long>(uiThread));
    REQUIRE(submittedCount == kProducerThreads * kTasksPerProducer);
    // 0 loss: every one of the >5000 callbacks ran exactly once.
    REQUIRE(executedCount == submittedCount);
    // 100 % UI-thread execution: the deleted v1.4.4 inline fallback would have
    // produced thousands of off-thread executions at this saturation level.
    REQUIRE(offThreadExecutions.load() == 0);
    REQUIRE(window.PendingUiTaskCountForTest() == 0);

    // UI-thread callers execute synchronously and leave nothing queued.
    std::size_t synchronousRuns = 0;
    window.QueueUiTaskForTest([&synchronousRuns]() { ++synchronousRuns; });
    CHECK(synchronousRuns == 1);
    CHECK(window.PendingUiTaskCountForTest() == 0);
}

TEST_CASE("RAC-109: saturated coalescable channel merges refreshes, critical never lost",
          "[ui][queue][thread][v145][coalescable]") {
    CommandLineOptions options;
    MainWindow window(nullptr, options, nullptr);
    const DWORD uiThread = window.UiThreadIdForTest();
    REQUIRE(uiThread == ::GetCurrentThreadId());

    // Saturate the critical queue (> 4096) from worker threads and do NOT drain
    // yet, so the coalescable submissions below hit the saturated path.
    constexpr std::size_t kCriticalTasks = 5000;
    std::size_t criticalRan = 0;
    {
        std::vector<std::thread> producers;
        producers.reserve(kProducerThreads);
        for (std::size_t producer = 0; producer < kProducerThreads; ++producer) {
            producers.emplace_back([&]() {
                for (std::size_t index = 0; index < kCriticalTasks / kProducerThreads; ++index) {
                    window.QueueUiTaskForTest([&criticalRan]() { ++criticalRan; });
                }
            });
        }
        for (auto& producer : producers) producer.join();
    }
    INFO("pending after saturation=" << window.PendingUiTaskCountForTest());
    REQUIRE(window.PendingUiTaskCountForTest() == kCriticalTasks);

    // A refresh storm of 1000 coalescable submissions must collapse to the newest
    // one (single pending slot) and must not grow the critical queue further.
    std::size_t lastRefreshIndex = static_cast<std::size_t>(-1);
    std::size_t refreshRuns = 0;
    std::thread refresher([&]() {
        for (std::size_t index = 0; index < 1000; ++index) {
            window.QueueUiTaskCoalescableForTest([&lastRefreshIndex, &refreshRuns, index]() {
                lastRefreshIndex = index;
                ++refreshRuns;
            });
        }
    });
    refresher.join();
    INFO("pending after refresh storm=" << window.PendingUiTaskCountForTest());
    REQUIRE(refreshRuns == 0);  // nothing ran on the producer thread
    REQUIRE(window.PendingUiTaskCountForTest() == kCriticalTasks + 1);

    window.FlushUiTasksForTest();
    INFO("criticalRan=" << criticalRan << " refreshRuns=" << refreshRuns
                        << " lastRefreshIndex=" << lastRefreshIndex);
    WARN("RAC-109 coalescable evidence: criticalRan=" << criticalRan
                                                      << " refreshRuns=" << refreshRuns
                                                      << " lastRefreshIndex=" << lastRefreshIndex
                                                      << " (1000 refreshes collapsed to 1)");
    // The critical channel lost nothing at/above the soft limit.
    REQUIRE(criticalRan == kCriticalTasks);
    // The coalescable channel kept exactly the newest refresh.
    REQUIRE(refreshRuns == 1);
    REQUIRE(lastRefreshIndex == 999);
    REQUIRE(window.PendingUiTaskCountForTest() == 0);
}
