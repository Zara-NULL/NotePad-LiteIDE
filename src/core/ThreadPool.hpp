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
        auto promise = std::make_shared<std::promise<Result>>();
        std::future<Result> future = promise->get_future();
        post([promise, fn = std::forward<F>(fn)]() mutable {
            try {
                if constexpr (std::is_void_v<Result>) {
                    fn();
                    promise->set_value();
                } else {
                    promise->set_value(fn());
                }
            } catch (...) {
                try {
                    promise->set_exception(std::current_exception());
                } catch (...) {
                }
            }
        });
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
