// SPDX-License-Identifier: MIT
// v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107 / RAC-99): external-Agent live-GUI
// bridge - a hardened, owner-only Windows Named Pipe server for the *running*
// NotePad-LiteIDE desktop instance.
//
// Design (47/48/49/50 十二次审查, §6 of CR-NPIDE-011):
//   * transport: Windows overlapped Named Pipe `\\.\pipe\NotePadLiteIDE-Agent-v1-<pid>`,
//     FILE_FLAG_OVERLAPPED + FILE_FLAG_FIRST_PIPE_INSTANCE (v1.4.4: a squatted
//     name fails Start() closed), PIPE_REJECT_REMOTE_CLIENTS, protected DACL
//     `D:P(A;;GA;;;OW)` (current user / object owner only, no inherited ACE).
//     No TCP, HTTP, WebSocket or WinHTTP import exists anywhere in this module
//     (RED-11 zero network DLLs).
//   * wire: NDJSON JSON-RPC 2.0, one compact UTF-8 object per line, 4 MiB hard
//     frame cap (security/Limits.hpp kAcpMaxLineBytes). An over-limit line is
//     answered with -32002 and discarded up to the next newline.
//   * auth: a 256-bit CSPRNG session token (BCryptGenRandom, system bcrypt.dll
//     only) generated per bridge start. Every business method requires a
//     successful `initialize` first; a wrong/missing token and an
//     un-initialized session are both rejected with -32001.
//   * discovery: an atomically written manifest (`tmp + MoveFileExW`, owner-only
//     DACL) in `<userdata>/run/live-agent-<pid>.json` plus the latest pointer
//     `live-agent.json`, holding pid / pipeName / token / workspaceRoot /
//     protocolVersion / capabilities / startedAt. Removed on Stop; stale files
//     of dead PIDs are cleaned up on Start.
//   * execution: every buffer operation is marshalled to the GUI thread through
//     LiveAgentHost::postTask() and awaited with a promise/future bounded by
//     30 s, so it works while the main window is minimised, hidden or in the
//     background. The bridge never calls SetForegroundWindow.
//   * default OFF: the host process only constructs and Start()s this class when
//     `settings.acp.externalAgentApi` is true (fail-closed).
//
// The module is UI-free (NFR-09): it only depends on core/security/acp and the
// LiveAgentHost callback contract, never on ui/MainWindow.hpp.
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "acp/LiveAgentHost.hpp"

namespace npide::acp {

// ---------------------------------------------------------------- constants

// Version advertised in the manifest and returned by initialize.
inline constexpr int kLiveAgentProtocolVersion = 1;
// Generated token: 256 random bits rendered as 64 lower-case hex characters.
inline constexpr std::size_t kLiveAgentTokenBytes = 32;
inline constexpr std::size_t kLiveAgentTokenHexChars = kLiveAgentTokenBytes * 2;
// Hard cap on simultaneously served connections (overlapped instances).
inline constexpr std::size_t kLiveAgentMaxConnections = 8;
// v1.4.4 (LIVE-R13-09 / SR-35 / RAC-104): the inbound NDJSON request-frame cap
// and the outbound response cap are two distinct, independently testable
// constants (both 4 MiB today). A response above the cap is replaced by a
// -32002 error frame that MUST keep the originating request id (never `null`).
inline constexpr std::size_t kLiveAgentMaxRequestFrameBytes = 4u * 1024u * 1024u;
inline constexpr std::size_t kLiveAgentMaxResponseBytes = 4u * 1024u * 1024u;
// Highest JSON-RPC application error used by this bridge (-32010, "revision
// conflict"); the -32000..-32099 range is implementation-defined.
inline constexpr int kLiveAgentRevisionConflict = -32010;

// ---------------------------------------------------------------- manifest

// Parsed form of run/live-agent-<pid>.json (also accepted from live-agent.json).
struct LiveAgentManifest {
    std::uint32_t pid = 0;
    std::string pipeName;     // UTF-8 full name: \\\\.\\pipe\\NotePadLiteIDE-Agent-v1-<pid>
    std::string token;        // 64 lower-case hex chars (256-bit CSPRNG)
    std::string workspaceRoot;  // canonical UTF-8 workspace root
    int protocolVersion = kLiveAgentProtocolVersion;
    std::vector<std::string> capabilities;
    std::string startedAt;    // ISO-8601 UTC, e.g. 2026-11-26T14:03:00Z
};

// Light-weight public snapshot used by the Settings page ("查看实时连接信息").
// The full token is NEVER exposed here - only its first 8 characters.
struct LiveAgentConnectionStatus {
    bool running = false;
    std::uint32_t pid = 0;
    std::string pipeName;
    std::string tokenPrefix;
    std::string workspaceRoot;
    std::string startedAt;
};

struct LiveAgentBridgeOptions {
    // Required: directory that holds the manifests, normally
    // `<AppPaths.baseDir>/run`. Created with an owner-only DACL on Start.
    std::filesystem::path manifestDirectory;
    // Optional overrides (tests use them; the GUI leaves both empty).
    std::string pipeName;      // default: \\.\pipe\NotePadLiteIDE-Agent-v1-<pid>
    std::string workspaceRoot; // default: host->workspaceRoot()
    // Wire `activateWindow:true` is honoured only when the host policy allows
    // focus stealing; the spec default is "never take the foreground".
    bool allowActivateWindow = false;
    std::size_t maxConnections = kLiveAgentMaxConnections;
    // v1.4.4 (LIVE-R13-04 / SR-33 / RAC-102): how long one GUI-marshalled host
    // task may run before the bridge abandons it and answers "unavailable".
    // Production default is limits::kAcpRequestTimeoutMs (30 s); tests inject a
    // short value to exercise the timeout/late-task path quickly.
    std::uint32_t requestTimeoutMs = 30'000;
};

// ---------------------------------------------------------------- bridge

class LiveAgentBridge {
public:
    LiveAgentBridge(LiveAgentHost& host, LiveAgentBridgeOptions options);
    ~LiveAgentBridge();

    LiveAgentBridge(const LiveAgentBridge&) = delete;
    LiveAgentBridge& operator=(const LiveAgentBridge&) = delete;

    // Starts the overlapped pipe server, writes both manifests and publishes
    // the connection status. Idempotent (true when already running).
    // Fails closed: no workspace root, an unusable manifest directory, a blocked
    // workspace location or a CSPRNG failure all leave the bridge stopped.
    bool Start(std::string* error);

    // Stops accepting, cancels pending overlapped I/O, joins the workers, then
    // removes the manifests (and the latest pointer only when it points at us).
    // Safe to call twice or without Start().
    void Stop();

    bool IsRunning() const;
    // Full UTF-8 pipe path (empty when stopped).
    std::string PipeName() const;
    // Full session token (only the owning process may see it; never logged).
    std::string SessionToken() const;
    // First `chars` characters of the token (Settings page / tests).
    std::string SessionTokenPrefix(std::size_t chars = 8) const;

    const LiveAgentBridgeOptions& options() const;

    // ---- static status registry (SettingsTab reads this, no host wiring) ---
    // Returns the most recently started still-running bridge in this process.
    static std::optional<LiveAgentConnectionStatus> CurrentStatus();

    // ---- pure helpers (unit-testable without a pipe) ----------------------
    // 256-bit CSPRNG token (BCryptGenRandom with the system preferred RNG).
    // Returns an empty string + `error` on failure.
    static std::string GenerateSessionToken(std::string* error = nullptr);
    // ISO-8601 UTC timestamp used for manifest.startedAt.
    static std::string UtcNowIso8601();
    static Json ManifestToJson(const LiveAgentManifest& manifest);
    static std::optional<LiveAgentManifest> ManifestFromJson(const Json& json,
                                                             std::string* error);
    // Atomic, owner-only file replacement (same-directory tmp + MoveFileExW).
    static bool WriteManifestAtomically(const std::filesystem::path& target,
                                        const Json& json, std::string* error);
    // Reads and parses one manifest file (used by --acp-attach).
    static std::optional<LiveAgentManifest> ReadManifestFile(
        const std::filesystem::path& path, std::string* error);
    // Removes live-agent-*.json files whose pid is no longer alive (including a
    // dead live-agent.json). Returns the number of removed files.
    static std::size_t CleanupDeadManifests(const std::filesystem::path& directory);
    static bool IsProcessAlive(std::uint32_t pid);
    // 0-based inclusive line slice (startLine/endLine < 0 mean "first"/"last").
    static std::string SliceLines(std::string_view text, std::int64_t startLine,
                                  std::int64_t endLine);
    // True when a host error means "the wire revision is stale" -> -32010.
    static bool IsRevisionConflictError(std::string_view error);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace npide::acp
