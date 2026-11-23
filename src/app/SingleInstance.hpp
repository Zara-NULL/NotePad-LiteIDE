// SPDX-License-Identifier: MIT
// Single-instance IPC: a second launch forwards file targets to the running
// instance through a hardened named pipe (NP-09 / VULN-01 / SR-01).
//
// Security notes:
//  * the pipe is created asynchronously (FILE_FLAG_OVERLAPPED) so shutdown can
//    cancel pending I/O instead of blocking for seconds;
//  * the pipe DACL only grants access to the object owner (current user SID via
//    SDDL "D:(A;;GA;;;OW)"), preventing other local users from injecting paths;
//  * the worker context is shared-owned (std::shared_ptr) so it can never be
//    freed while the pipe thread is still running.
#pragma once

#include <windows.h>

#include <memory>
#include <string>
#include <vector>

namespace npide::app {

struct PipeContext;

class SingleInstance {
public:
    SingleInstance();
    ~SingleInstance();

    SingleInstance(const SingleInstance&) = delete;
    SingleInstance& operator=(const SingleInstance&) = delete;

    // Returns true when this process is the first instance.
    bool acquire(const std::wstring& mutexName);
    // Forwards UTF-8 paths to the running instance (returns false on failure).
    bool forwardToRunningInstance(const std::vector<std::string>& utf8Paths,
                                  const std::wstring& pipeName);
    // Message loop side: starts the pipe server, invokes callback on new paths.
    bool startServer(const std::wstring& pipeName,
                     void (*callback)(const std::vector<std::string>&));
    // Sets the stop event, cancels pending pipe I/O and joins the worker.
    // Returns the measured shutdown duration in milliseconds.
    std::uint64_t stopServer();

    bool isPrimary() const;

    // Hard cap applied to forwarded path lists (defence in depth).
    static constexpr std::size_t kMaxForwardedPaths = 64;

private:
    HANDLE mutex_ = nullptr;
    HANDLE pipeThread_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    std::shared_ptr<PipeContext> context_;
    bool primary_ = false;
};

}  // namespace npide::app
