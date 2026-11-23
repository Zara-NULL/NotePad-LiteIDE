// SPDX-License-Identifier: MIT
// Single-instance IPC: a second launch forwards file targets to the running
// instance through a named pipe (NP-09).
#pragma once

#include <windows.h>

#include <string>
#include <vector>

namespace npide::app {

class SingleInstance {
public:
    SingleInstance() = default;
    ~SingleInstance();

    // Returns true when this process is the first instance.
    bool acquire(const std::wstring& mutexName);
    // Forwards UTF-8 paths to the running instance (returns false on failure).
    bool forwardToRunningInstance(const std::vector<std::string>& utf8Paths,
                                  const std::wstring& pipeName);
    // Message loop side: starts the pipe server, invokes callback on new paths.
    bool startServer(const std::wstring& pipeName,
                     void (*callback)(const std::vector<std::string>&));
    void stopServer();

    bool isPrimary() const;

private:
    HANDLE mutex_ = nullptr;
    HANDLE pipeThread_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    bool primary_ = false;
};

}  // namespace npide::app
