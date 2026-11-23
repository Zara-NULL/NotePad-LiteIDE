// SPDX-License-Identifier: MIT
// Hardened single instance mutex + asynchronous named pipe forwarding.
#include "app/SingleInstance.hpp"

#include <sddl.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/Encoding.hpp"

#pragma comment(lib, "advapi32.lib")

namespace npide::app {

// Shared between the SingleInstance object and the pipe worker thread. The
// worker keeps its own shared_ptr so the context can never be freed while the
// thread is still executing (fixes the previous g_pipeContext UAF).
struct PipeContext {
    HANDLE stopEvent = nullptr;
    std::wstring pipeName;
    void (*callback)(const std::vector<std::string>&) = nullptr;
    std::atomic<HANDLE> activePipe{nullptr};
    // VULN-NEW-01: serialises publishing/releasing the active pipe handle with
    // the main thread's CancelIoEx so a handle can never be cancelled after it
    // was closed (and potentially reused by the OS).
    std::mutex pipeMutex;
};

namespace {

constexpr DWORD kPipeBufferSize = 64 * 1024;
constexpr wchar_t kPipePrefix[] = L"\\\\.\\pipe\\";
constexpr wchar_t kUserOnlySddl[] = L"D:(A;;GA;;;OW)";

struct ThreadStart {
    std::shared_ptr<PipeContext> context;
};

PSECURITY_DESCRIPTOR CreateOwnerOnlySecurityDescriptor() {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(
            kUserOnlySddl, SDDL_REVISION_1, &descriptor, nullptr) == FALSE) {
        return nullptr;
    }
    return descriptor;
}

void ClosePipeHandles(HANDLE* pipe, HANDLE* event);

// Caller must NOT already hold context->pipeMutex (helpers lock internally).
void PublishActivePipe(PipeContext* context, HANDLE pipe) {
    if (context == nullptr) return;
    std::lock_guard<std::mutex> lock(context->pipeMutex);
    context->activePipe.store(pipe);
}

void ReleaseActivePipe(PipeContext* context, HANDLE* pipe, HANDLE* event) {
    if (context == nullptr) {
        if (pipe != nullptr && event != nullptr) ClosePipeHandles(pipe, event);
        return;
    }
    std::lock_guard<std::mutex> lock(context->pipeMutex);
    context->activePipe.store(nullptr);
    if (pipe != nullptr && event != nullptr) ClosePipeHandles(pipe, event);
}

void ClosePipeHandles(HANDLE* pipe, HANDLE* event) {
    if (*event != nullptr) {
        ::CloseHandle(*event);
        *event = nullptr;
    }
    if (*pipe != nullptr && *pipe != INVALID_HANDLE_VALUE) {
        ::CloseHandle(*pipe);
        *pipe = nullptr;
    }
}

// Waits for an overlapped operation while also watching the stop event.
// Returns 1 = completed, 0 = stop requested, -1 = error.
int WaitOverlappedOrStop(HANDLE pipe, OVERLAPPED* overlapped, HANDLE stopEvent,
                         DWORD* transferredBytes) {
    if (transferredBytes != nullptr) *transferredBytes = 0;
    HANDLE waits[2] = {overlapped->hEvent, stopEvent};
    const DWORD wait = ::WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (wait == WAIT_OBJECT_0 + 1) {
        ::CancelIoEx(pipe, overlapped);
        return 0;
    }
    if (wait != WAIT_OBJECT_0) return -1;
    DWORD transferred = 0;
    if (::GetOverlappedResult(pipe, overlapped, &transferred, FALSE) == FALSE) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_OPERATION_ABORTED) return 0;
        return -1;
    }
    if (transferredBytes != nullptr) *transferredBytes = transferred;
    return 1;
}

std::vector<std::string> ParsePathPayload(const std::string& payload) {
    std::vector<std::string> paths;
    std::string current;
    for (const char ch : payload) {
        if (ch == '\n') {
            if (!current.empty()) {
                if (paths.size() < SingleInstance::kMaxForwardedPaths) paths.push_back(current);
                current.clear();
            }
        } else if (ch != '\r') {
            current.push_back(ch);
        }
    }
    if (!current.empty() && paths.size() < SingleInstance::kMaxForwardedPaths) {
        paths.push_back(current);
    }
    return paths;
}

DWORD WINAPI PipeServerThread(LPVOID parameter) {
    std::unique_ptr<ThreadStart> start(static_cast<ThreadStart*>(parameter));
    if (!start || !start->context) return 0;
    const std::shared_ptr<PipeContext> context = start->context;
    const std::wstring fullName = std::wstring(kPipePrefix) + context->pipeName;
    PSECURITY_DESCRIPTOR descriptor = CreateOwnerOnlySecurityDescriptor();
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = FALSE;
    attributes.lpSecurityDescriptor = descriptor;
    std::vector<char> buffer(kPipeBufferSize);
    bool stopping = false;
    while (!stopping) {
        if (::WaitForSingleObject(context->stopEvent, 0) == WAIT_OBJECT_0) break;
        HANDLE pipe = ::CreateNamedPipeW(
            fullName.c_str(),
            PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
            kPipeBufferSize, kPipeBufferSize, 0,
            descriptor != nullptr ? &attributes : nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            ::Sleep(100);
            continue;
        }
        PublishActivePipe(context.get(), pipe);
        HANDLE event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (event == nullptr) {
            ReleaseActivePipe(context.get(), &pipe, &event);
            ::Sleep(50);
            continue;
        }
        OVERLAPPED overlapped{};
        overlapped.hEvent = event;
        const BOOL connected = ::ConnectNamedPipe(pipe, &overlapped);
        DWORD connectError = connected ? ERROR_SUCCESS : ::GetLastError();
        if (!connected && connectError == ERROR_IO_PENDING) {
            const int result =
                WaitOverlappedOrStop(pipe, &overlapped, context->stopEvent, nullptr);
            if (result == 0) {
                stopping = true;
                ReleaseActivePipe(context.get(), &pipe, &event);
                break;
            }
            if (result < 0) {
                ReleaseActivePipe(context.get(), &pipe, &event);
                continue;
            }
        } else if (!connected && connectError != ERROR_PIPE_CONNECTED) {
            ReleaseActivePipe(context.get(), &pipe, &event);
            continue;
        }
        if (::WaitForSingleObject(context->stopEvent, 0) == WAIT_OBJECT_0) {
            ::DisconnectNamedPipe(pipe);
            ReleaseActivePipe(context.get(), &pipe, &event);
            break;
        }
        // Asynchronous read of the forwarded payload.
        ::ResetEvent(event);
        DWORD bytesRead = 0;
        const BOOL readOk = ::ReadFile(pipe, buffer.data(), static_cast<DWORD>(buffer.size()),
                                       &bytesRead, &overlapped);
        DWORD readError = readOk ? ERROR_SUCCESS : ::GetLastError();
        if (readOk) {
            // Completed synchronously.
        } else if (readError == ERROR_IO_PENDING) {
            const int result =
                WaitOverlappedOrStop(pipe, &overlapped, context->stopEvent, &bytesRead);
            if (result == 0) {
                stopping = true;
                ReleaseActivePipe(context.get(), &pipe, &event);
                break;
            }
            if (result < 0) {
                ReleaseActivePipe(context.get(), &pipe, &event);
                continue;
            }
        } else {
            ReleaseActivePipe(context.get(), &pipe, &event);
            continue;
        }
        ::FlushFileBuffers(pipe);
        ::DisconnectNamedPipe(pipe);
        ReleaseActivePipe(context.get(), &pipe, &event);
        if (bytesRead == 0 || bytesRead > buffer.size()) continue;
        const std::string payload(buffer.data(), bytesRead);
        const std::vector<std::string> paths = ParsePathPayload(payload);
        if (paths.empty()) continue;
        if (context->callback != nullptr) context->callback(paths);
    }
    {
        std::lock_guard<std::mutex> lock(context->pipeMutex);
        context->activePipe.store(nullptr);
    }
    if (descriptor != nullptr) ::LocalFree(descriptor);
    return 0;
}

}  // namespace

SingleInstance::SingleInstance() = default;

SingleInstance::~SingleInstance() {
    stopServer();
    if (mutex_ != nullptr) {
        ::CloseHandle(mutex_);
        mutex_ = nullptr;
    }
}

bool SingleInstance::acquire(const std::wstring& mutexName) {
    if (mutex_ != nullptr) return primary_;
    mutex_ = ::CreateMutexW(nullptr, TRUE, mutexName.c_str());
    if (mutex_ == nullptr) return false;
    const DWORD error = ::GetLastError();
    if (error == ERROR_ALREADY_EXISTS) {
        ::CloseHandle(mutex_);
        mutex_ = nullptr;
        primary_ = false;
        return false;
    }
    primary_ = true;
    return true;
}

bool SingleInstance::forwardToRunningInstance(const std::vector<std::string>& utf8Paths,
                                              const std::wstring& pipeName) {
    const std::wstring fullName = std::wstring(kPipePrefix) + pipeName;
    // The primary instance's worker may still be creating its first pipe
    // instance when a second process forwards immediately; retry briefly.
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 25; ++attempt) {
        pipe = ::CreateFileW(fullName.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0,
                             nullptr);
        if (pipe != INVALID_HANDLE_VALUE && pipe != nullptr) break;
        ::Sleep(20);
    }
    if (pipe == INVALID_HANDLE_VALUE || pipe == nullptr) return false;
    std::string payload;
    std::size_t count = 0;
    for (const auto& path : utf8Paths) {
        if (count >= kMaxForwardedPaths) break;
        payload += path;
        payload.push_back('\n');
        ++count;
    }
    if (payload.empty()) payload = "\n";
    DWORD written = 0;
    const BOOL ok = ::WriteFile(pipe, payload.data(), static_cast<DWORD>(payload.size()), &written,
                                nullptr);
    ::FlushFileBuffers(pipe);
    ::CloseHandle(pipe);
    return ok != FALSE;
}

bool SingleInstance::startServer(const std::wstring& pipeName,
                                 void (*callback)(const std::vector<std::string>&)) {
    if (pipeThread_ != nullptr) return true;
    if (stopEvent_ == nullptr) {
        stopEvent_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (stopEvent_ == nullptr) return false;
    } else {
        ::ResetEvent(stopEvent_);
    }
    auto context = std::make_shared<PipeContext>();
    context->stopEvent = stopEvent_;
    context->pipeName = pipeName;
    context->callback = callback;
    context_ = context;
    auto* threadStart = new ThreadStart{context};
    pipeThread_ = ::CreateThread(nullptr, 0, &PipeServerThread, threadStart, 0, nullptr);
    if (pipeThread_ == nullptr) {
        delete threadStart;
        context_.reset();
        ::CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
        return false;
    }
    return true;
}

std::uint64_t SingleInstance::stopServer() {
    LARGE_INTEGER frequency{};
    LARGE_INTEGER start{};
    ::QueryPerformanceFrequency(&frequency);
    ::QueryPerformanceCounter(&start);
    if (stopEvent_ != nullptr) ::SetEvent(stopEvent_);
    if (context_) {
        // VULN-NEW-01: CancelIoEx is only issued while holding the same mutex
        // the worker uses to clear/close the handle. CancelIoEx is asynchronous
        // and never blocks, so holding the lock here is deadlock-free.
        std::lock_guard<std::mutex> pipeLock(context_->pipeMutex);
        HANDLE active = context_->activePipe.load();
        if (active != nullptr && active != INVALID_HANDLE_VALUE) {
            ::CancelIoEx(active, nullptr);
        }
    }
    if (pipeThread_ != nullptr) {
        // The worker observes the stop event / cancelled I/O within a few ms;
        // wait briefly to guarantee it has released its shared_ptr before we
        // drop our own reference.
        ::WaitForSingleObject(pipeThread_, 1000);
        ::CloseHandle(pipeThread_);
        pipeThread_ = nullptr;
    }
    if (stopEvent_ != nullptr) {
        ::CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    context_.reset();
    LARGE_INTEGER end{};
    ::QueryPerformanceCounter(&end);
    if (frequency.QuadPart <= 0) return 0;
    return static_cast<std::uint64_t>((end.QuadPart - start.QuadPart) * 1000 /
                                      frequency.QuadPart);
}

bool SingleInstance::isPrimary() const { return primary_; }

}  // namespace npide::app
