// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - ReadDirectoryChangesW based file watcher with 150 ms
// debounce and ThreadPool callback delivery (FR-05 / NP-07 / W2.5).
#include "platform/FileWatcher.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"

namespace npide {

namespace {

constexpr DWORD kDebounceMilliseconds = 150;
constexpr DWORD kChangeBufferBytes = 64 * 1024;

class ScopedHandle {
public:
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~ScopedHandle() { reset(); }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    HANDLE get() const noexcept { return handle_; }
    bool valid() const noexcept { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }
    void reset() noexcept {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
        }
        handle_ = INVALID_HANDLE_VALUE;
    }
    void reset(HANDLE handle) noexcept {
        reset();
        handle_ = handle;
    }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

bool EqualsIgnoreCaseAscii(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        const char a = str::ToLowerAscii(left[index]);
        const char b = str::ToLowerAscii(right[index]);
        if (a != b) {
            return false;
        }
    }
    return true;
}

std::string FileNameOf(std::string_view path) {
    const std::size_t slash = path.find_last_of("\\/");
    return slash == std::string_view::npos ? std::string(path) : std::string(path.substr(slash + 1));
}

struct WatchState {
    ScopedHandle directory;
    ScopedHandle changeEvent;
    ScopedHandle stopEvent;
    ScopedHandle readyEvent;
    std::thread thread;
    std::string directoryPath;
    std::string fileFilter;  // empty -> report every entry in the directory
    std::string watchedFile; // absolute UTF-8 path registered by watchFile()
    bool recursive = false;
    bool fileOnly = false;
    FileWatcher::Callback callback;

    ~WatchState() {
        if (stopEvent.valid()) {
            ::SetEvent(stopEvent.get());
        }
        if (thread.joinable()) {
            thread.join();
        }
        // Handles close via ScopedHandle destructors.
    }
};

using WatchPtr = std::unique_ptr<WatchState>;

FileWatcher::EventKind MapAction(DWORD action) {
    switch (action) {
        case FILE_ACTION_ADDED:
            return FileWatcher::EventKind::Created;
        case FILE_ACTION_REMOVED:
            return FileWatcher::EventKind::Deleted;
        case FILE_ACTION_RENAMED_OLD_NAME:
            return FileWatcher::EventKind::Deleted;
        case FILE_ACTION_RENAMED_NEW_NAME:
            return FileWatcher::EventKind::Renamed;
        case FILE_ACTION_MODIFIED:
        default:
            return FileWatcher::EventKind::Modified;
    }
}

void FlushPending(ThreadPool& pool,
                  std::map<std::string, FileWatcher::EventKind>& pending,
                  const FileWatcher::Callback& callback) {
    for (const auto& entry : pending) {
        const FileWatcher::Event event{entry.first, entry.second};
        FileWatcher::Callback copy = callback;
        pool.post([copy = std::move(copy), event]() {
            if (copy) {
                copy(event);
            }
        });
    }
    pending.clear();
}

void RunWatchLoop(WatchState* state, ThreadPool* pool) {
    std::vector<char> buffer(kChangeBufferBytes);
    OVERLAPPED overlapped{};
    overlapped.hEvent = state->changeEvent.get();
    std::map<std::string, FileWatcher::EventKind> pending;
    bool readPending = false;

    const auto issueRead = [&]() -> bool {
        ::ResetEvent(state->changeEvent.get());
        DWORD returned = 0;
        const BOOL ok = ::ReadDirectoryChangesW(
            state->directory.get(), buffer.data(), static_cast<DWORD>(buffer.size()),
            state->recursive ? TRUE : FALSE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE |
                FILE_NOTIFY_CHANGE_CREATION,
            &returned, &overlapped, nullptr);
        readPending = ok != FALSE;
        return ok != FALSE;
    };

    if (!issueRead()) {
        return;
    }
    // Signal the caller that the directory handle is armed before it starts
    // creating / modifying files (otherwise the first change can be missed).
    if (state->readyEvent.valid()) {
        ::SetEvent(state->readyEvent.get());
    }
    for (;;) {
        HANDLE handles[2] = {state->changeEvent.get(), state->stopEvent.get()};
        const DWORD timeout = pending.empty() ? INFINITE : kDebounceMilliseconds;
        const DWORD wait = ::WaitForMultipleObjects(2, handles, FALSE, timeout);
        if (wait == WAIT_OBJECT_0 + 1) {
            break;
        }
        if (wait == WAIT_TIMEOUT) {
            FlushPending(*pool, pending, state->callback);
            continue;
        }
        if (wait != WAIT_OBJECT_0) {
            if (::GetLastError() == ERROR_OPERATION_ABORTED) {
                break;
            }
            break;
        }
        DWORD transferred = 0;
        const BOOL got = ::GetOverlappedResult(state->directory.get(), &overlapped, &transferred,
                                               FALSE);
        readPending = false;
        if (got == FALSE) {
            const DWORD readError = ::GetLastError();
            if (readError == ERROR_OPERATION_ABORTED) {
                break;
            }
            if (readError != ERROR_NOTIFY_ENUM_DIR) {
                break;
            }
            // Buffer overflow: coalesced changes were lost. Keep watching; the
            // next change produces a fresh batch.
        } else {
            DWORD offset = 0;
            while (offset + 3 * sizeof(DWORD) <= transferred) {
                const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(
                    buffer.data() + offset);
                if (offset + 3 * sizeof(DWORD) + info->FileNameLength > transferred ||
                    (info->FileNameLength % sizeof(wchar_t)) != 0) {
                    break;
                }
                const std::wstring wideName(info->FileName,
                                            info->FileNameLength / sizeof(wchar_t));
                std::string relative = WideToUtf8(wideName);
                for (char& value : relative) {
                    if (value == '/') {
                        value = '\\';
                    }
                }
                const std::string fullPath = state->directoryPath + "\\" + relative;
                bool report = true;
                if (state->fileOnly) {
                    report = EqualsIgnoreCaseAscii(FileNameOf(relative), state->fileFilter);
                }
                if (report && !relative.empty()) {
                    pending[fullPath] = MapAction(info->Action);
                }
                if (info->NextEntryOffset == 0) {
                    break;
                }
                offset += info->NextEntryOffset;
                if (offset >= transferred) {
                    break;
                }
            }
        }
        if (!issueRead()) {
            break;
        }
    }
    if (readPending) {
        ::CancelIo(state->directory.get());
        // Let the cancelled overlapped operation reach completion before the
        // event handle is closed with the state object.
        ::WaitForSingleObject(state->changeEvent.get(), 1000);
    }
}

}  // namespace

struct FileWatcher::Impl {
    explicit Impl(ThreadPool& poolReference) : pool(&poolReference) {}

    ThreadPool* pool = nullptr;
    std::mutex mutex;
    std::vector<WatchPtr> watches;

    bool StartWatch(WatchPtr watch) {
        HANDLE event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (event == nullptr) {
            return false;
        }
        watch->changeEvent.reset(event);
        HANDLE stop = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (stop == nullptr) {
            return false;
        }
        watch->stopEvent.reset(stop);
        HANDLE ready = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (ready == nullptr) {
            return false;
        }
        watch->readyEvent.reset(ready);
        WatchState* raw = watch.get();
        ThreadPool* poolPointer = pool;
        try {
            raw->thread = std::thread([raw, poolPointer]() { RunWatchLoop(raw, poolPointer); });
        } catch (const std::exception&) {
            return false;
        }
        if (::WaitForSingleObject(raw->readyEvent.get(), 3000) != WAIT_OBJECT_0) {
            // The watch loop failed to arm the ReadDirectoryChangesW request.
            ::SetEvent(raw->stopEvent.get());
            if (raw->thread.joinable()) {
                raw->thread.join();
            }
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex);
        watches.push_back(std::move(watch));
        return true;
    }

    bool UnwatchFile(const std::filesystem::path& file) {
        std::error_code absoluteError;
        std::filesystem::path absoluteFile = std::filesystem::absolute(file, absoluteError);
        if (absoluteError) {
            absoluteFile = file;
        }
        const std::string target = path::PathToUtf8(absoluteFile);
        std::vector<WatchPtr> removed;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto iterator = watches.begin(); iterator != watches.end();) {
                const bool matches = (*iterator)->fileOnly && !(*iterator)->watchedFile.empty() &&
                                     path::IsSamePath((*iterator)->watchedFile, target);
                if (matches) {
                    removed.push_back(std::move(*iterator));
                    iterator = watches.erase(iterator);
                } else {
                    ++iterator;
                }
            }
        }
        // Destroying a WatchState signals its stop event and joins the thread
        // outside the lock: no handle leak and no self-deadlock.
        return !removed.empty();
    }
};

FileWatcher::FileWatcher(ThreadPool& pool) : impl_(std::make_unique<Impl>(pool)) {}

FileWatcher::~FileWatcher() {
    unwatchAll();
}

bool FileWatcher::watchFile(const std::filesystem::path& file, Callback callback) {
    if (!callback || file.empty()) {
        return false;
    }
    std::error_code absoluteError;
    std::filesystem::path absoluteFile = std::filesystem::absolute(file, absoluteError);
    if (absoluteError) {
        absoluteFile = file;
    }
    std::filesystem::path parent = absoluteFile.parent_path();
    if (parent.empty()) {
        parent = std::filesystem::current_path();
    }
    std::error_code directoryError;
    if (!std::filesystem::is_directory(parent, directoryError) || directoryError) {
        return false;
    }
    auto watch = std::make_unique<WatchState>();
    watch->directoryPath = WideToUtf8(parent.native());
    watch->fileFilter = WideToUtf8(absoluteFile.filename().native());
    watch->watchedFile = path::PathToUtf8(absoluteFile);
    watch->fileOnly = true;
    watch->callback = std::move(callback);
    watch->directory.reset(::CreateFileW(parent.c_str(), FILE_LIST_DIRECTORY,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                         nullptr, OPEN_EXISTING,
                                         FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
                                         nullptr));
    if (!watch->directory.valid()) {
        return false;
    }
    return impl_->StartWatch(std::move(watch));
}

bool FileWatcher::watchDirectory(const std::filesystem::path& directory, Callback callback,
                                 bool recursive) {
    if (!callback || directory.empty()) {
        return false;
    }
    std::error_code directoryError;
    if (!std::filesystem::is_directory(directory, directoryError) || directoryError) {
        return false;
    }
    auto watch = std::make_unique<WatchState>();
    watch->directoryPath = WideToUtf8(directory.native());
    watch->recursive = recursive;
    watch->fileOnly = false;
    watch->callback = std::move(callback);
    watch->directory.reset(::CreateFileW(directory.c_str(), FILE_LIST_DIRECTORY,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                         nullptr, OPEN_EXISTING,
                                         FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
                                         nullptr));
    if (!watch->directory.valid()) {
        return false;
    }
    return impl_->StartWatch(std::move(watch));
}

bool FileWatcher::unwatchFile(const std::filesystem::path& file) {
    if (impl_ == nullptr || file.empty()) {
        return false;
    }
    return impl_->UnwatchFile(file);
}
void FileWatcher::unwatchAll() {
    if (impl_ == nullptr) {
        return;
    }
    std::vector<WatchPtr> local;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        local.swap(impl_->watches);
    }
    // WatchState destructors signal stop and join their threads.
    local.clear();
}

bool FileWatcher::active() const {
    return watchCount() > 0;
}

std::size_t FileWatcher::watchCount() const {
    if (impl_ == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->watches.size();
}

}  // namespace npide
