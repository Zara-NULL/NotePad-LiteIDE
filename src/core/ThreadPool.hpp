// SPDX-License-Identifier: MIT
// Small fixed-size thread pool used by workspace indexing, searching,
// probing and background LSP work (UI-06: all heavy work stays off the UI).
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "core/Types.hpp"

namespace npide {

class ThreadPool {
public:
    explicit ThreadPool(Size threadCount, std::string name = "npide");
    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // Fire-and-forget task. Low priority tasks are drained after normal ones.
    void post(std::function<void()> task, bool lowPriority = false);

    template <typename F>
    auto submit(F&& fn) -> std::future<std::invoke_result_t<F>> {
        using Result = std::invoke_result_t<F>;
        // packaged_task already captures exceptions into the shared state, so
        // no try/catch is needed here (keeps /GL codegen warning free).
        auto task = std::make_shared<std::packaged_task<Result()>>(std::forward<F>(fn));
        std::future<Result> future = task->get_future();
        post([task]() { (*task)(); });
        return future;
    }

    Size threadCount() const noexcept;
    Size pendingCount() const noexcept;
    bool running() const noexcept;
    static Size hardwareThreadCount();

    // Stops accepting new work. Drains queued work when `drain` is true.
    void shutdown(bool drain = true);

private:
    struct State;
    std::shared_ptr<State> state_;
};

}  // namespace npide
