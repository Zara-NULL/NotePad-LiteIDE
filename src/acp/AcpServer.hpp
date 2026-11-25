// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01): ACP server (mode B - the IDE is driven headlessly
// by an external agent through `--acp-server`).
//
// The server speaks the same NDJSON JSON-RPC 2.0 transport, but on the *IDE's*
// stdin/stdout. It never creates a window, never shows a MessageBox and never
// writes a log line to stdout (stdout is the protocol channel). Every file,
// diagnostic, symbol, build and terminal request is forced through
// ResolveWorkspacePath() + the WorkspaceTrust gate.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace npide::acp {

using Json = nlohmann::json;

struct AcpServerOptions {
    std::string workspaceDirectory;   // trusted workspace root (PathSanitizer root)
    bool workspaceTrusted = false;    // WorkspaceTrust verdict for the root
    bool allowBuild = false;          // TrustCapabilities::allowBuild
    bool allowTerminal = false;       // TrustCapabilities::allowAutoRun / terminal
    // Injected trusted capabilities. App wires BuildManager / ProcessRunner; the
    // server itself never guesses how to run user code.
    std::function<Json(const Json& params, std::string* error)> buildRunner;
    std::function<Json(const Json& params, std::string* error)> terminalRunner;
    // Upper bound for workspace/index scans triggered by symbols requests.
    std::uint32_t symbolIndexTimeoutMs = 15'000;
};

class AcpServer {
public:
    explicit AcpServer(AcpServerOptions options);
    ~AcpServer();

    AcpServer(const AcpServer&) = delete;
    AcpServer& operator=(const AcpServer&) = delete;

    const AcpServerOptions& options() const;

    // Handles one parsed JSON-RPC message. For requests `response` receives the
    // reply object; for notifications it receives an empty object. Protocol
    // errors are encoded as JSON-RPC errors, so `false` means "internal
    // failure" only (e.g. an unexpected exception).
    bool handleMessage(const Json& message, Json* response, std::string* error);

    // Parses one NDJSON line and dispatches it; returns the encoded reply frame
    // (empty string when no reply is due) or a parse-error frame.
    std::string handleLine(std::string_view line, std::string* error);

    // ---- test / diagnostics helpers ------------------------------------
    // Resolves an agent-supplied path with the same rules the handlers use.
    bool ResolvePath(std::string_view requested, std::filesystem::path* resolved,
                     std::string* error) const;
    bool workspaceTrusted() const;
    std::string workspaceRelativePath(const std::filesystem::path& path) const;
    // Number of initialized sessions (session/new).
    std::size_t sessionCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Blocking NDJSON stdio loop for `--acp-server`: binary stdin/stdout, EOF ends
// the loop cleanly. Returns the process exit code (0 on clean EOF).
int runAcpServer(const AcpServerOptions& options);

// Same loop over generic streams: used by unit tests without process plumbing.
int runAcpServerLoop(const AcpServerOptions& options, std::istream& input,
                     std::ostream& output);

}  // namespace npide::acp
