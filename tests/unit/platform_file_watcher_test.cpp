// SPDX-License-Identifier: MIT
// Unit tests for platform/FileWatcher: directory / file filtering, debounced
// event delivery through the ThreadPool and safe shutdown.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/StringUtil.hpp"
#include "core/ThreadPool.hpp"
#include "platform/FileWatcher.hpp"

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

void AppendFile(const std::filesystem::path& path, std::string_view text) {
    std::ofstream stream(path, std::ios::binary | std::ios::app);
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
    stream.flush();
}

class EventCollector {
public:
    void Add(const FileWatcher::Event& event) {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back(event);
    }

    std::vector<FileWatcher::Event> Snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return events_;
    }

    bool WaitFor(const std::function<bool(const std::vector<FileWatcher::Event>&)>& predicate,
                 int timeoutMs = 4000) const {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            if (predicate(Snapshot())) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return predicate(Snapshot());
    }

private:
    mutable std::mutex mutex_;
    std::vector<FileWatcher::Event> events_;
};

bool ContainsPath(const std::vector<FileWatcher::Event>& events, std::string_view fileName) {
    for (const FileWatcher::Event& event : events) {
        if (str::EndsWithI(event.path, fileName)) {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST_CASE("Directory watcher reports create, modify and delete", "[platform][watcher]") {
    const std::filesystem::path base = MakeTempDirectory("watch");
    REQUIRE_FALSE(base.empty());
    ThreadPool pool(4, "watch");
    FileWatcher watcher(pool);
    EventCollector collector;
    REQUIRE(watcher.watchDirectory(base,
                                   [&collector](const FileWatcher::Event& event) {
                                       collector.Add(event);
                                   }));
    CHECK(watcher.active());
    CHECK(watcher.watchCount() == 1);

    const std::filesystem::path file = base / L"alpha.txt";
    {
        std::ofstream stream(file, std::ios::binary | std::ios::trunc);
        stream << "first";
    }
    CHECK(collector.WaitFor([&](const std::vector<FileWatcher::Event>& events) {
        return ContainsPath(events, "alpha.txt");
    }));
    const std::vector<FileWatcher::Event> afterCreate = collector.Snapshot();
    const std::size_t createdCount = afterCreate.size();
    CHECK(createdCount >= 1);

    AppendFile(file, " more data");
    CHECK(collector.WaitFor([&](const std::vector<FileWatcher::Event>& events) {
        return events.size() > createdCount && ContainsPath(events, "alpha.txt");
    }));
    const bool sawModified = [&afterCreate](const std::vector<FileWatcher::Event>& events) {
        for (std::size_t index = afterCreate.size(); index < events.size(); ++index) {
            if (events[index].kind == FileWatcher::EventKind::Modified) {
                return true;
            }
        }
        return false;
    }(collector.Snapshot());
    CHECK(sawModified);

    std::error_code removeError;
    std::filesystem::remove(file, removeError);
    CHECK(collector.WaitFor([&](const std::vector<FileWatcher::Event>& events) {
        for (const FileWatcher::Event& event : events) {
            if (str::EndsWithI(event.path, "alpha.txt") &&
                event.kind == FileWatcher::EventKind::Deleted) {
                return true;
            }
        }
        return false;
    }));

    watcher.unwatchAll();
    CHECK_FALSE(watcher.active());
    CHECK(watcher.watchCount() == 0);
    std::filesystem::remove_all(base, removeError);
}

TEST_CASE("Recursive directory watcher reports nested files", "[platform][watcher]") {
    const std::filesystem::path base = MakeTempDirectory("watchrec");
    REQUIRE_FALSE(base.empty());
    const std::filesystem::path nested = base / L"sub";
    std::error_code error;
    std::filesystem::create_directories(nested, error);
    REQUIRE_FALSE(error);

    ThreadPool pool(4, "watchrec");
    FileWatcher watcher(pool);
    EventCollector collector;
    REQUIRE(watcher.watchDirectory(base,
                                   [&collector](const FileWatcher::Event& event) {
                                       collector.Add(event);
                                   },
                                   true));
    const std::filesystem::path file = nested / L"beta.txt";
    {
        std::ofstream stream(file, std::ios::binary | std::ios::trunc);
        stream << "nested";
    }
    CHECK(collector.WaitFor([&](const std::vector<FileWatcher::Event>& events) {
        return ContainsPath(events, "beta.txt");
    }));
    watcher.unwatchAll();
    std::filesystem::remove_all(base, error);
}

TEST_CASE("watchFile only reports the watched file", "[platform][watcher]") {
    const std::filesystem::path base = MakeTempDirectory("watchfile");
    REQUIRE_FALSE(base.empty());
    ThreadPool pool(4, "watchfile");
    FileWatcher watcher(pool);
    EventCollector collector;

    const std::filesystem::path watched = base / L"watched.cpp";
    {
        std::ofstream stream(watched, std::ios::binary | std::ios::trunc);
        stream << "int main() {}";
    }
    REQUIRE(watcher.watchFile(watched,
                              [&collector](const FileWatcher::Event& event) {
                                  collector.Add(event);
                              }));

    // A sibling file must not be reported.
    const std::filesystem::path sibling = base / L"sibling.cpp";
    {
        std::ofstream stream(sibling, std::ios::binary | std::ios::trunc);
        stream << "int x = 0;";
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    for (const FileWatcher::Event& event : collector.Snapshot()) {
        CHECK_FALSE(str::EndsWithI(event.path, "sibling.cpp"));
    }

    AppendFile(watched, "// edit");
    CHECK(collector.WaitFor([&](const std::vector<FileWatcher::Event>& events) {
        return ContainsPath(events, "watched.cpp");
    }));

    watcher.unwatchAll();
    std::error_code error;
    std::filesystem::remove_all(base, error);
}

TEST_CASE("FileWatcher rejects a missing parent directory", "[platform][watcher]") {
    ThreadPool pool(2, "watchbad");
    FileWatcher watcher(pool);
    std::error_code error;
    std::filesystem::path missing =
        std::filesystem::temp_directory_path(error) / L"npide-missing-watch-dir";
    std::filesystem::remove_all(missing, error);
    CHECK_FALSE(watcher.watchDirectory(missing, [](const FileWatcher::Event&) {}));
    CHECK_FALSE(watcher.watchFile(missing / L"x.txt", [](const FileWatcher::Event&) {}));
    CHECK_FALSE(watcher.active());
    CHECK(watcher.watchCount() == 0);
}

TEST_CASE("unwatchFile stops one file watch and keeps the others alive",
          "[platform][watcher][unwatch]") {
    const std::filesystem::path base = MakeTempDirectory("unwatch");
    REQUIRE_FALSE(base.empty());
    const std::filesystem::path first = base / L"first.txt";
    const std::filesystem::path second = base / L"second.txt";
    {
        std::ofstream stream(first, std::ios::binary | std::ios::trunc);
        stream << "one";
    }
    {
        std::ofstream stream(second, std::ios::binary | std::ios::trunc);
        stream << "two";
    }

    ThreadPool pool(4, "unwatch");
    FileWatcher watcher(pool);
    EventCollector firstEvents;
    EventCollector secondEvents;
    REQUIRE(watcher.watchFile(first, [&firstEvents](const FileWatcher::Event& event) {
        firstEvents.Add(event);
    }));
    REQUIRE(watcher.watchFile(second, [&secondEvents](const FileWatcher::Event& event) {
        secondEvents.Add(event);
    }));
    CHECK(watcher.watchCount() == 2);

    AppendFile(first, " first-change");
    REQUIRE(firstEvents.WaitFor([](const std::vector<FileWatcher::Event>& events) {
        return !events.empty();
    }));
    AppendFile(second, " second-change");
    REQUIRE(secondEvents.WaitFor([](const std::vector<FileWatcher::Event>& events) {
        return !events.empty();
    }));

    // Unregistered paths are a safe no-op.
    CHECK_FALSE(watcher.unwatchFile(base / L"never-watched.txt"));
    CHECK_FALSE(watcher.unwatchFile(std::filesystem::path{}));
    CHECK(watcher.watchCount() == 2);

    REQUIRE(watcher.unwatchFile(first));
    CHECK(watcher.watchCount() == 1);
    CHECK_FALSE(watcher.unwatchFile(first));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const std::size_t firstCount = firstEvents.Snapshot().size();
    AppendFile(first, " after-unwatch");
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    CHECK(firstEvents.Snapshot().size() == firstCount);

    // The remaining watch still delivers events.
    const std::size_t secondCount = secondEvents.Snapshot().size();
    AppendFile(second, " still-watched");
    REQUIRE(secondEvents.WaitFor([secondCount](const std::vector<FileWatcher::Event>& events) {
        return events.size() > secondCount;
    }));

    REQUIRE(watcher.unwatchFile(second));
    CHECK(watcher.watchCount() == 0);
    CHECK_FALSE(watcher.active());
    watcher.unwatchAll();
    watcher.unwatchAll();  // idempotent after everything has been unregistered
    CHECK_FALSE(watcher.active());

    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}
