// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01): ACP client (mode A - the IDE drives an external
// coding agent such as Claude Code / Gemini CLI / Codex).
//
// The agent is launched exclusively through ProcessRunner (CreateProcessW, no
// shell, Job Object, handle whitelist, RED-05/RED-06) after a
// ToolchainTrustPolicy verdict (L1/L2, or an explicit L3 manual approval).
// Transport is the child's stdin/stdout NDJSON (zero network, RED-11).
//
// The lifecycle implements the ACP handshake:
//   initialize  -> negotiate fs/terminal capabilities
//   session/new -> lock the trusted workspace cwd
//   session/prompt / session/update (streamed back through a callback)
//
// Reverse requests from the agent are answered here:
//   * fs/read_text_file  -> host callback returns the editor's *unsaved* live
//                           buffer (PathSanitizer-limited to the workspace);
//   * fs/write_text_file -> host permission round-trip (red/green diff card,
//                           default deny); the host applies the change as one
//                           undo group;
//   * terminal/create    -> only inside the trusted workspace, host callback
//                           runs it through ProcessRunner.
//
// No UI dependency (NFR-09): the UI supplies callbacks. No logging to stdout.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "security/Limits.hpp"

namespace npide {
class ToolchainTrustPolicy;
}  // namespace npide

namespace npide::acp {

// Persisted/validated options needed to launch and handshake with an agent.
struct AcpClientOptions {
    std::string program;                 // absolute UTF-8 agent executable
    std::vector<std::string> arguments;  // forwarded CLI arguments
    std::string workingDirectory;        // trusted workspace root (session cwd)
    // Workspace root used to isolate every reverse fs/terminal request.
    // When empty the working directory is used.
    std::string workspaceRoot;
    // v1.4.2 (ACP-R11-01 / SR-27): the policy is now held by shared ownership so
    // a background connectThread can never observe a dangling
    // ToolchainTrustPolicy* after the MainWindow rebuilt/switched workspaces.
    // Required: classifies `program`. The client refuses to start without one.
    std::shared_ptr<const npide::ToolchainTrustPolicy> trustPolicy;
    // L3 escape hatch: the user explicitly picked this executable in the UI.
    bool manuallyApproved = false;
    // v1.4.1 (ACP-R10-02 / T2.3): quick-setting permission policy.
    //   "ask"      - reverse requests go through the host callbacks (default)
    //   "readOnly" - fs/write_text_file and terminal/create are refused here
    //   "allow"    - writes still require the host callback (no silent writes)
    std::string permissionMode = "ask";
    // v1.4.2 (ACP-R11-01 / BR-94): per-profile child environment overrides
    // ("KEY=VALUE" pairs) applied over the inherited parent block through
    // ProcessOptions::environment (no shell). AcpProfileSettings::SanitizeEnv()
    // is re-applied in start(); forbidden keys are dropped, never forwarded.
    std::vector<std::pair<std::string, std::string>> environment;
    // v1.4.2 (ACP-R11-02 / BR-99): session/update bound. 0 keeps the
    // security/Limits default; a positive value truncates the stream earlier.
    std::size_t maxSessionUpdates = 0;
    std::uint32_t initializeTimeoutMs = limits::kAcpInitializeTimeoutMs;
    std::uint32_t requestTimeoutMs = limits::kAcpRequestTimeoutMs;
    std::uint32_t promptTimeoutMs = limits::kAcpPromptTimeoutMs;
    std::uint32_t memoryLimitMb = limits::kAcpMemoryLimitMb;
};

// A pending fs/write_text_file approval. `oldContent` is the current
// disk/editor content so the UI can render a red/green diff without re-reading
// the file behind the client's back.
struct AcpWriteRequest {
    std::string path;
    std::string content;
    std::string oldContent;
    bool fileExists = false;
};

struct AcpPermissionDecision {
    bool approved = false;   // default deny
    bool undoGroup = true;   // the host applies the whole write as one undo step
    std::string error;       // shown to the user / forwarded to the agent
};

struct AcpTerminalRequest {
    std::string command;
    std::vector<std::string> arguments;
    std::string cwd;
    // v1.4.1 (ACP-R10-02 / T2.3): the client assigns a terminal id before the
    // host callback runs and records the bounded output ring buffer for
    // terminal/output, terminal/wait_for_exit and terminal/release.
    std::string terminalId;
    std::size_t outputByteLimit = 0;   // 0 -> client default
    // Filled by the trusted host runner (ProcessRunner, no shell). An empty
    // `output` is legal; `exited` may stay false when the host is asynchronous.
    std::string output;                // bounded stdout+stderr tail
    int exitCode = 0;
    bool exited = false;
    bool timedOut = false;
};

struct AcpClientCallbacks {
    // Must prefer the editor's unsaved live buffer over the on-disk file.
    std::function<std::optional<std::string>(const std::string& path, std::string* error)>
        readTextFile;
    // Blocks until the user accepted/rejected the change; default deny when
    // unset. The host applies an approved edit as a single undo group.
    std::function<AcpPermissionDecision(const AcpWriteRequest& request)>
        requestWritePermission;
    // Runs the command through ProcessRunner (no shell) inside the workspace.
    // v1.4.1 (T2.3): non-const request so the host can report the captured
    // bounded output / exit status back to the client for terminal/output and
    // terminal/wait_for_exit. Existing `const AcpTerminalRequest&` lambdas keep
    // compiling (a non-const lvalue binds to a const reference).
    std::function<bool(AcpTerminalRequest& request, std::string* error)>
        createTerminal;
    // Optional hard kill for a live terminal created above (terminal/kill).
    std::function<bool(const std::string& terminalId)> killTerminal;
    // session/request_permission from the agent (tool-call approval). The host
    // returns the JSON outcome; unset -> "cancelled".
    std::function<nlohmann::json(const nlohmann::json& request)> handlePermissionRequest;
    // session/update notification (agent/thought message chunk, tool call...).
    std::function<void(const nlohmann::json& update)> onSessionUpdate;
    // Malformed frame / unexpected response. Never forwarded to stdout.
    std::function<void(const std::string& error)> onProtocolError;
    std::function<void(int exitCode, bool cancelled)> onExit;
};

struct AcpCapabilities {
    bool fsRead = false;
    bool fsWrite = false;
    bool terminal = false;
};

class AcpClient {
public:
    AcpClient();
    ~AcpClient();

    AcpClient(const AcpClient&) = delete;
    AcpClient& operator=(const AcpClient&) = delete;

    // Validates the executable (absolute path + trust verdict) and spawns it
    // through ProcessRunner. Returns false with a sanitized reason on refusal.
    bool start(const AcpClientOptions& options, std::string* error);

    // Terminates the agent (Job Object) and joins the transport threads. Safe to
    // call repeatedly / from the destructor.
    void stop();

    bool running() const;
    bool ready() const;  // initialize + session/new both succeeded
    std::string sessionId() const;
    AcpCapabilities capabilities() const;

    // Callbacks may be installed before or after start(); the current set is
    // read for every reverse request.
    void setCallbacks(AcpClientCallbacks callbacks);

    // ACP lifecycle. Each blocks up to the matching timeout.
    bool initialize(std::string* error);
    bool newSession(std::string* error);
    bool prompt(std::string_view text, std::string* error);
    bool cancelPrompt(std::string* error);

    // Sanitized protocol errors observed so far (diagnostics/tests).
    std::vector<std::string> recentProtocolErrors() const;

    // v1.4.2 (ACP-R11-01 / SR-27): bounded, sanitized tail (<= 2 KiB) of the
    // agent's stderr plus the final child exit code. Both are captured even when
    // the process dies before replying, so the UI can show the real cause
    // (e.g. "Error: EPERM: ... cordis.yml") instead of a generic message.
    std::string recentStderr() const;
    std::optional<int> lastExitCode() const;

    // v1.4.2 (ACP-R11-02 / BR-99): the session/new result is retained verbatim
    // so a future model/thinking-level switcher can read agentInfo (name/version)
    // and configOptions (model menu) without re-issuing session/new.
    // Empty string when session/new did not return that field.
    std::string agentInfoJson() const;
    std::string configOptionsJson() const;

    // v1.4.1 (ACP-R10-03 / T2.4): abnormal exits observed inside the
    // kAcpCrashCircuitWindowMs window. start() refuses a new launch once
    // kAcpCrashCircuitThreshold is reached until the window drains.
    std::size_t crashCount() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace npide::acp
