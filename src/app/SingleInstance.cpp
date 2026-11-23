// SPDX-License-Identifier: MIT
// Single instance mutex + named pipe forwarding (NP-09).
#include "app/SingleInstance.hpp"

#include <string>
#include <vector>

#include "core/Encoding.hpp"

namespace npide::app {
namespace {

constexpr DWORD kPipeBufferSize = 64 * 1024;
constexpr wchar_t kPipePrefix[] = L"\\\\.\\pipe\\";

struct PipeContext {
    HANDLE stopEvent = nullptr;
    std::wstring pipeName;
    void (*callback)(const std::vector<std::string>&) = nullptr;
};

DWORD WINAPI PipeServerThread(LPVOID parameter) {
    auto* context = static_cast<PipeContext*>(parameter);
    if (context == nullptr) return 0;
    std::vector<char> buffer(kPipeBufferSize);
    while (::WaitForSingleObject(context->stopEvent, 0) == WAIT_TIMEOUT) {
        const std::wstring fullName = std::wstring(kPipePrefix) + context->pipeName;
        HANDLE pipe = ::CreateNamedPipeW(
            fullName.c_str(), PIPE_ACCESS_INBOUND, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE |
                                                    PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, kPipeBufferSize, kPipeBufferSize, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            ::Sleep(200);
            continue;
        }
        // Wait for either a client connection or the stop event.
        OVERLAPPED overlapped{};
        overlapped.hEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        const BOOL connected =
            ::ConnectNamedPipe(pipe, overlapped.hEvent != nullptr ? &overlapped : nullptr) != 0;
        const DWORD connectError = connected ? ERROR_SUCCESS : ::GetLastError();
        if (!connected && connectError == ERROR_IO_PENDING && overlapped.hEvent != nullptr) {
            HANDLE waits[2] = {overlapped.hEvent, context->stopEvent};
            const DWORD wait = ::WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            if (wait == WAIT_OBJECT_0 + 1) {
                ::CancelIo(pipe);
                ::CloseHandle(pipe);
                if (overlapped.hEvent != nullptr) ::CloseHandle(overlapped.hEvent);
                break;
            }
            DWORD transferred = 0;
            if (::GetOverlappedResult(pipe, &overlapped, &transferred, FALSE) == FALSE) {
                ::CloseHandle(pipe);
                if (overlapped.hEvent != nullptr) ::CloseHandle(overlapped.hEvent);
                continue;
            }
        }
        if (overlapped.hEvent != nullptr) ::CloseHandle(overlapped.hEvent);

        std::string payload;
        DWORD read = 0;
        if (::ReadFile(pipe, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) &&
            read > 0) {
            payload.assign(buffer.data(), read);
        }
        ::FlushFileBuffers(pipe);
        ::DisconnectNamedPipe(pipe);
        ::CloseHandle(pipe);
        if (payload.empty()) continue;
        std::vector<std::string> paths;
        std::string current;
        for (const char ch : payload) {
            if (ch == '\n') {
                if (!current.empty()) {
                    paths.push_back(current);
                    current.clear();
                }
            } else if (ch != '\r') {
                current.push_back(ch);
            }
        }
        if (!current.empty()) paths.push_back(current);
        if (!paths.empty() && context->callback != nullptr) context->callback(paths);
    }
    return 0;
}

PipeContext* g_pipeContext = nullptr;

}  // namespace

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
    HANDLE pipe = ::CreateFileW(fullName.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0,
                                nullptr);
    if (pipe == INVALID_HANDLE_VALUE || pipe == nullptr) return false;
    std::string payload;
    for (const auto& path : utf8Paths) {
        payload += path;
        payload.push_back('\n');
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
    stopEvent_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stopEvent_ == nullptr) return false;
    auto* context = new PipeContext();
    context->stopEvent = stopEvent_;
    context->pipeName = pipeName;
    context->callback = callback;
    g_pipeContext = context;
    pipeThread_ = ::CreateThread(nullptr, 0, &PipeServerThread, context, 0, nullptr);
    if (pipeThread_ == nullptr) {
        delete context;
        g_pipeContext = nullptr;
        ::CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
        return false;
    }
    return true;
}

void SingleInstance::stopServer() {
    if (stopEvent_ != nullptr) ::SetEvent(stopEvent_);
    if (pipeThread_ != nullptr) {
        ::WaitForSingleObject(pipeThread_, 2000);
        ::CloseHandle(pipeThread_);
        pipeThread_ = nullptr;
    }
    if (stopEvent_ != nullptr) {
        ::CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    if (g_pipeContext != nullptr) {
        delete g_pipeContext;
        g_pipeContext = nullptr;
    }
}

bool SingleInstance::isPrimary() const { return primary_; }

}  // namespace npide::app
