// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - fixed size worker pool with normal / low priority queues
// (UI-06: all heavy work stays off the UI thread).
#include "core/ThreadPool.hpp"

#include <algorithm>
#include <cstddef>
#include <deque>
#include <exception>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace npide {

struct ThreadPool::State {
    State(Size count, std::string poolName)
        : threadCount(count), name(std::move(poolName)) {}

    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::function<void()>> normalTasks;
    std::deque<std::function<void()>> lowTasks;
    std::vector<std::thread> threads;
    std::atomic<bool> stopping{false};
    std::atomic<Size> pending{0};
    Size threadCount = 1;
    std::string name;
    bool shutdownRequested = false;
};

ThreadPool::ThreadPool(Size threadCount, std::string name) {
    if (threadCount == 0) {
        threadCount = 1;
    }
    state_ = std::make_shared<State>(threadCount, std::move(name));
    const std::shared_ptr<State> state = state_;
    state->threads.reserve(threadCount);
    for (Size index = 0; index < threadCount; ++index) {
        state->threads.emplace_back([state]() {
            for (;;) {
                std::function<void()> task;
                {
                    std::unique_lock<std::mutex> lock(state->mutex);
                    state->cv.wait(lock, [&state]() {
                        return state->stopping.load(std::memory_order_acquire) ||
                               !state->normalTasks.empty() || !state->lowTasks.empty();
                    });
                    if (state->normalTasks.empty() && state->lowTasks.empty()) {
                        return;  // stopping and fully drained
                    }
                    if (!state->normalTasks.empty()) {
                        task = std::move(state->normalTasks.front());
                        state->normalTasks.pop_front();
                    } else {
                        task = std::move(state->lowTasks.front());
                        state->lowTasks.pop_front();
                    }
                    state->pending.fetch_sub(1, std::memory_order_relaxed);
                }
                // A task must never take the worker down (exception isolation).
                try {
                    task();
                } catch (...) {
                }
            }
        });
    }
}

ThreadPool::~ThreadPool() {
    shutdown(true);
}

void ThreadPool::post(std::function<void()> task, bool lowPriority) {
    if (!task || !state_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->stopping.load(std::memory_order_acquire)) {
            return;
        }
        if (lowPriority) {
            state_->lowTasks.push_back(std::move(task));
        } else {
            state_->normalTasks.push_back(std::move(task));
        }
        state_->pending.fetch_add(1, std::memory_order_relaxed);
    }
    state_->cv.notify_one();
}

Size ThreadPool::threadCount() const noexcept {
    return state_ != nullptr ? state_->threadCount : 0;
}

Size ThreadPool::pendingCount() const noexcept {
    return state_ != nullptr ? state_->pending.load(std::memory_order_relaxed) : 0;
}

bool ThreadPool::running() const noexcept {
    return state_ != nullptr && !state_->stopping.load(std::memory_order_acquire);
}

Size ThreadPool::hardwareThreadCount() {
    const unsigned int reported = std::thread::hardware_concurrency();
    return reported == 0 ? static_cast<Size>(2) : static_cast<Size>(reported);
}

void ThreadPool::shutdown(bool drain) {
    if (!state_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (!state_->shutdownRequested) {
            state_->shutdownRequested = true;
            state_->stopping.store(true, std::memory_order_release);
            if (!drain) {
                const Size dropped = state_->normalTasks.size() + state_->lowTasks.size();
                state_->normalTasks.clear();
                state_->lowTasks.clear();
                state_->pending.fetch_sub(dropped, std::memory_order_relaxed);
            }
        }
    }
    state_->cv.notify_all();
    for (std::thread& worker : state_->threads) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}

}  // namespace npide
