// SPDX-License-Identifier: MIT
// ReadDirectoryChangesW based watcher (FR-05 / NP-07 / W2.5).
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include "core/ThreadPool.hpp"

namespace npide {

class FileWatcher {
public:
    enum class EventKind : std::uint8_t { Modified, Created, Deleted, Renamed };

    struct Event {
        std::string path;      // UTF-8 absolute path
        EventKind kind = EventKind::Modified;
    };

    using Callback = std::function<void(const Event&)>;

    explicit FileWatcher(ThreadPool& pool);
    ~FileWatcher();

    FileWatcher(const FileWatcher&) = delete;
    FileWatcher& operator=(const FileWatcher&) = delete;

    // Watches the parent directory of `file` and reports only that file.
    bool watchFile(const std::filesystem::path& file, Callback callback);
    // Watches a directory (non-recursive by default to stay light).
    bool watchDirectory(const std::filesystem::path& directory, Callback callback,
                        bool recursive = false);

    // Stops the single-file watch registered for `file` (UI-R4-03 / BR-22).
    // Thread safe; unregistered paths are a safe no-op returning false. Other
    // watches (including ones for other files in the same directory) stay
    // registered and their threads/handles are joined before returning.
    bool unwatchFile(const std::filesystem::path& file);

    void unwatchAll();
    bool active() const;
    std::size_t watchCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace npide
