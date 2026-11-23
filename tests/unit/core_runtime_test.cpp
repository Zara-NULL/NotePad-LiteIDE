// SPDX-License-Identifier: MIT
// Unit tests for core/ThreadPool, core/Log and core/Settings.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "core/Log.hpp"
#include "core/Settings.hpp"
#include "core/ThreadPool.hpp"

using namespace npide;

namespace {

std::filesystem::path MakeTempDirectory(const char* prefix) {
    const auto make = [&prefix](const std::filesystem::path& root) -> std::filesystem::path {
        std::error_code error;
        std::filesystem::path directory = root / (std::string("npide-test-") + prefix);
        std::filesystem::remove_all(directory, error);
        error.clear();
        std::filesystem::create_directories(directory, error);
        if (error) {
            return {};
        }
        // Prove writability: sandboxed test runs may restrict some roots.
        std::ofstream probe(directory / "probe.tmp", std::ios::binary | std::ios::trunc);
        if (!probe.good()) {
            std::filesystem::remove_all(directory, error);
            return {};
        }
        probe.close();
        std::filesystem::remove(directory / "probe.tmp", error);
        error.clear();
        return directory;
    };
    std::error_code error;
    const std::filesystem::path current = std::filesystem::current_path(error);
    if (!error) {
        const std::filesystem::path local = make(current);
        if (!local.empty()) {
            return local;
        }
    }
    const std::filesystem::path fallback = std::filesystem::temp_directory_path(error);
    if (error) {
        return {};
    }
    return make(fallback);
}

void WaitUntil(const std::function<bool()>& predicate, int timeoutMs = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

class CapturingSink final : public ILogSink {
public:
    void write(LogLevel level, std::string_view module, std::string_view message) override {
        std::lock_guard<std::mutex> lock(mutex);
        entries.emplace_back(std::string(ToString(level)) + "|" + std::string(module) + "|" +
                             std::string(message));
        totalWrites.fetch_add(1);
    }
    void flush() override { flushCount.fetch_add(1); }

    std::mutex mutex;
    std::vector<std::string> entries;
    std::atomic<int> totalWrites{0};
    std::atomic<int> flushCount{0};
};

AppPaths MakeTestPaths(const std::filesystem::path& base) {
    AppPaths paths;
    paths.exeDir = base / L"exe";
    paths.baseDir = base / L"config";
    paths.localDir = base / L"local";
    paths.configFile = paths.baseDir / L"config.json";
    paths.trustFile = paths.baseDir / L"trust.json";
    paths.sessionDir = paths.localDir / L"session";
    paths.draftDir = paths.localDir / L"drafts";
    paths.cacheDir = paths.localDir / L"cache";
    paths.buildCacheDir = paths.cacheDir / L"build";
    paths.emptySandboxDir = paths.localDir / L"EmptySandbox";
    paths.toolchainCacheFile = paths.cacheDir / L"toolchain-cache.json";
    paths.themesDir = paths.exeDir / L"themes";
    return paths;
}

}  // namespace

TEST_CASE("ThreadPool runs posted work on multiple workers", "[core][threadpool]") {
    ThreadPool pool(4, "unit");
    CHECK(pool.threadCount() == 4);
    CHECK(pool.running());
    CHECK(pool.pendingCount() == 0);
    CHECK(ThreadPool::hardwareThreadCount() >= 1);

    std::atomic<int> counter{0};
    std::mutex idsMutex;
    std::vector<std::thread::id> threadIds;
    for (int index = 0; index < 500; ++index) {
        pool.post([&counter, &idsMutex, &threadIds]() {
            counter.fetch_add(1);
            std::lock_guard<std::mutex> lock(idsMutex);
            threadIds.push_back(std::this_thread::get_id());
        });
    }
    WaitUntil([&pool, &counter]() { return pool.pendingCount() == 0 && counter.load() == 500; });
    CHECK(counter.load() == 500);
    std::lock_guard<std::mutex> lock(idsMutex);
    CHECK_FALSE(threadIds.empty());

    std::future<int> future = pool.submit([]() { return 21 * 2; });
    CHECK(future.get() == 42);
    std::future<void> voidFuture = pool.submit([]() {});
    CHECK_NOTHROW(voidFuture.get());

    std::future<int> throwing = pool.submit([]() -> int {
        throw std::runtime_error("boom");
    });
    CHECK_THROWS_AS(throwing.get(), std::runtime_error);

    // A throwing fire-and-forget task must not take the pool down.
    pool.post([]() { throw std::runtime_error("ignored"); });
    CHECK(pool.submit([]() { return 7; }).get() == 7);
}

TEST_CASE("ThreadPool drains normal work before low priority work", "[core][threadpool]") {
    ThreadPool pool(1, "priority");
    std::mutex mutex;
    std::condition_variable condition;
    bool release = false;
    std::vector<int> order;
    std::atomic<int> completed{0};

    pool.post([&mutex, &condition, &release]() {
        std::unique_lock<std::mutex> lock(mutex);
        condition.wait(lock, [&release]() { return release; });
    });
    // FIFO of the low queue: low tasks are enqueued first.
    for (int index = 0; index < 2; ++index) {
        pool.post(
            [&mutex, &order, &completed, index]() {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    order.push_back(100 + index);
                }
                completed.fetch_add(1);
            },
            true);
    }
    for (int index = 0; index < 3; ++index) {
        pool.post([&mutex, &order, &completed, index]() {
            {
                std::lock_guard<std::mutex> lock(mutex);
                order.push_back(index);
            }
            completed.fetch_add(1);
        });
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    condition.notify_all();
    WaitUntil([&completed]() { return completed.load() == 5; });
    REQUIRE(completed.load() == 5);
    std::lock_guard<std::mutex> lock(mutex);
    REQUIRE(order.size() == 5);
    std::size_t firstLow = order.size();
    for (std::size_t index = 0; index < order.size(); ++index) {
        if (order[index] >= 100) {
            firstLow = index;
            break;
        }
    }
    for (std::size_t index = firstLow; index < order.size(); ++index) {
        CHECK(order[index] >= 100);
    }
}

TEST_CASE("ThreadPool shutdown drains or drops queued work", "[core][threadpool]") {
    {
        ThreadPool pool(2, "drain");
        std::atomic<int> counter{0};
        for (int index = 0; index < 100; ++index) {
            pool.post([&counter]() { counter.fetch_add(1); });
        }
        pool.shutdown(true);
        CHECK(counter.load() == 100);
        CHECK_FALSE(pool.running());
        CHECK(pool.pendingCount() == 0);
        pool.shutdown(true);  // idempotent
    }
    {
        ThreadPool pool(2, "drop");
        std::atomic<int> counter{0};
        for (int index = 0; index < 100; ++index) {
            pool.post([&counter]() { counter.fetch_add(1); });
        }
        pool.shutdown(false);
        CHECK(counter.load() <= 100);
        CHECK_FALSE(pool.running());
        CHECK(pool.pendingCount() == 0);
        pool.post([]() {});
        CHECK_FALSE(pool.running());
    }
    {
        ThreadPool pool(0, "zero");
        CHECK(pool.threadCount() == 1);
        CHECK(pool.submit([]() { return true; }).get());
    }
}

TEST_CASE("Log facade filters levels and formats messages", "[core][log]") {
    auto sink = std::make_unique<CapturingSink>();
    CapturingSink* raw = sink.get();
    Log::setSink(std::move(sink));
    Log::setLevel(LogLevel::Warn);
    CHECK(Log::level() == LogLevel::Warn);
    CHECK_FALSE(Log::enabled(LogLevel::Info));
    CHECK(Log::enabled(LogLevel::Error));
    CHECK_FALSE(Log::enabled(LogLevel::Off));

    Log::info("core", "filtered out");
    Log::warn("core", "visible warning");
    Log::error("core", "visible error");
    Log::writeF(LogLevel::Error, "fmt", "value=%d text=%s", 7, "x");
    Log::flush();
    CHECK(raw->totalWrites.load() == 3);
    CHECK(raw->flushCount.load() == 1);
    {
        std::lock_guard<std::mutex> lock(raw->mutex);
        REQUIRE(raw->entries.size() == 3);
        CHECK(raw->entries[0].find("visible warning") != std::string::npos);
        CHECK(raw->entries[1].find("visible error") != std::string::npos);
        CHECK(raw->entries[2].find("value=7 text=x") != std::string::npos);
    }

    Log::setLevel(LogLevel::Trace);
    CHECK(Log::enabled(LogLevel::Debug));
    Log::debug("core", "debugged");
    CHECK(raw->totalWrites.load() == 4);

    Log::setSink(nullptr);
    Log::setLevel(LogLevel::Info);
    Log::info("core", "no sink attached");
    CHECK(std::string(ToString(LogLevel::Error)) == "error");
}

TEST_CASE("Settings map to and from ConfigStore keys", "[core][settings]") {
    CHECK(std::string(ToString(ThemeMode::System)) == "system");
    CHECK(std::string(ToString(ThemeMode::Light)) == "light");
    CHECK(std::string(ToString(ThemeMode::Dark)) == "dark");
    CHECK(ThemeModeFromName("DARK") == ThemeMode::Dark);
    CHECK(ThemeModeFromName("light") == ThemeMode::Light);
    CHECK(ThemeModeFromName("auto") == ThemeMode::System);
    CHECK(ThemeModeFromName("bogus") == ThemeMode::System);

    const std::filesystem::path base = MakeTempDirectory("settings");
    REQUIRE_FALSE(base.empty());
    const AppPaths paths = MakeTestPaths(base);
    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));

    const AppSettings defaults = AppSettings::FromConfig(config);
    CHECK(defaults.theme == ThemeMode::System);
    CHECK(defaults.editor.fontFamily == "Cascadia Mono");
    CHECK(defaults.editor.fontSize == 12.0f);
    CHECK(defaults.editor.tabSize == 4);
    CHECK(defaults.editor.wordWrap == false);
    CHECK(defaults.restoreSession);
    CHECK(defaults.defaultEncoding == "UTF-8");
    CHECK(defaults.uiScalePercent == 100);
    CHECK_FALSE(config.dirty());  // reading defaults must not dirty the document

    AppSettings custom;
    custom.theme = ThemeMode::Dark;
    custom.codeTheme = "IDE Dark";
    custom.editor.fontFamily = "Consolas";
    custom.editor.fontSize = 14.5f;
    custom.editor.wordWrap = true;
    custom.editor.tabSize = 8;
    custom.editor.showLineNumbers = false;
    custom.editor.trimTrailingWhitespaceOnSave = true;
    custom.restoreSession = false;
    custom.showBreadcrumb = false;
    custom.enableLsp = false;
    custom.uiScalePercent = 150;
    custom.defaultEncoding = "UTF-16 LE";
    custom.defaultLineEnding = "CRLF";
    custom.recentFilesMax = 30;
    custom.SaveTo(config);
    CHECK(config.dirty());
    REQUIRE(config.save(&error));

    ConfigStore reloaded(paths);
    REQUIRE(reloaded.load(&error));
    const AppSettings loaded = AppSettings::FromConfig(reloaded);
    CHECK(loaded.theme == ThemeMode::Dark);
    CHECK(loaded.codeTheme == "IDE Dark");
    CHECK(loaded.editor.fontFamily == "Consolas");
    CHECK(loaded.editor.fontSize == Catch::Approx(14.5f));
    CHECK(loaded.editor.wordWrap);
    CHECK(loaded.editor.tabSize == 8);
    CHECK_FALSE(loaded.editor.showLineNumbers);
    CHECK(loaded.editor.trimTrailingWhitespaceOnSave);
    CHECK_FALSE(loaded.restoreSession);
    CHECK_FALSE(loaded.showBreadcrumb);
    CHECK_FALSE(loaded.enableLsp);
    CHECK(loaded.uiScalePercent == 150);
    CHECK(loaded.defaultEncoding == "UTF-16 LE");
    CHECK(loaded.defaultLineEnding == "CRLF");
    CHECK(loaded.recentFilesMax == 30);

    // Saving twice keeps the document clean when nothing changed.
    loaded.SaveTo(reloaded);
    CHECK_FALSE(reloaded.dirty());

    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}
