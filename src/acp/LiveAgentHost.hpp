// SPDX-License-Identifier: MIT
// v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107 / RAC-99): live-GUI host callback
// contract for the external-Agent Named Pipe bridge (LiveAgentBridge).
//
// Why a host contract instead of direct MainWindow access:
//   * src/acp is a non-UI module (NFR-09 / BoundaryCheck.cmake): it must not
//     include ui/MainWindow.hpp or touch Direct2D/TextDocument directly;
//   * the bridge only owns the transport (overlapped Named Pipe + NDJSON
//     JSON-RPC 2.0 + token auth + manifest); every buffer/undo/save operation
//     is executed by the GUI host on the UI thread;
//   * tests/unit/acp_live_bridge_test.cpp drives the bridge with a FakeHost, so
//     the transport and the security gate are 100% testable without a window.
//
// Threading contract (the bridge enforces both halves):
//   1. workspaceRoot() / trustPolicy() may be called from the bridge's own
//      worker thread (Start() snapshots them once). The host must make these
//      two getters thread-safe (a std::shared_ptr copy is returned by value).
//   2. postTask(task) hands `task` to the GUI message queue (PostMessageW wake
//      up; this works while the main window is minimised, hidden or in the
//      background). The task MUST run on the UI thread that owns the documents.
//      The bridge waits for it for at most limits::kAcpRequestTimeoutMs (30s)
//      and answers the agent with an "unavailable" error if the GUI never runs
//      it (shutdown / blocked message loop) - it never blocks the UI thread.
//   3. All of readFile/openFile/applyEdits/saveFile/closeFile/statusJson/
//      showStatusHint are ONLY ever called from inside such a posted task, i.e.
//      on the UI thread. Implementations may therefore touch the live
//      TextDocument/EditorViewport/tab state without an extra lock.
//
// Security notes:
//   * paths are resolved by the bridge through npide::acp::ResolveWorkspacePath
//     (workspace escape / junction escape / .ssh / .gnupg / .aws / .env /
//     reserved device names such as CON are rejected before the host sees them);
//   * the host is expected to re-check its own WorkspaceTrust verdict for the
//     workspace root (a host may refuse operations for an untrusted root);
//   * nothing in this contract performs network I/O. RED-11 stays intact.
#pragma once

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace npide {
class ToolchainTrustPolicy;  // security/ToolchainTrustPolicy.hpp (fwd decl only)
}  // namespace npide

namespace npide::acp {

using Json = nlohmann::json;

// ---------------------------------------------------------------- edit model

// Magic end marker: "to the end of the document". Used by fs/write_text_file,
// which is translated into a whole-document replacement edit so the change goes
// through the same single-step Ctrl+Z undo transaction as editor/applyEdits.
inline constexpr std::int64_t kLiveAgentEndOfDocument =
    std::numeric_limits<std::int64_t>::max();

// One text edit in 0-based line/column coordinates (columns are UTF-16 code
// units, matching the editor caret model). The host applies edits in the given
// order inside ONE TextDocument undo transaction so a single Ctrl+Z reverts the
// whole batch.
struct LiveAgentEdit {
    std::int64_t startLine = 0;
    std::int64_t startColumn = 0;
    std::int64_t endLine = 0;
    std::int64_t endColumn = 0;
    std::string newText;
};

struct LiveAgentApplyResult {
    std::int64_t newRevision = 0;  // document revision after the batch
    bool dirty = false;            // buffer differs from the file on disk
};

// ---------------------------------------------------------------- error kinds
//
// applyEdits() may reject a batch because the caller's wire revision is stale.
// The bridge maps the host error to the documented JSON-RPC application error
// (-32010) instead of a generic -32603, so an agent can re-read and retry.
// The host signals it by prefixing `error` with kRevisionConflictPrefix.
inline constexpr std::string_view kRevisionConflictPrefix = "revision conflict";
// closeFile() refuses a dirty buffer unless `force` is set. The bridge maps the
// host error to -32000 (permission denied) and keeps the tab open.
inline constexpr std::string_view kDirtyBufferError = "dirty buffer";
// saveFile()/openFile() refuse a workspace the user has not trusted.
inline constexpr std::string_view kUntrustedWorkspaceError = "workspace is not trusted";

// ---------------------------------------------------------------- host contract

class LiveAgentHost {
public:
    LiveAgentHost() = default;
    virtual ~LiveAgentHost() = default;

    LiveAgentHost(const LiveAgentHost&) = delete;
    LiveAgentHost& operator=(const LiveAgentHost&) = delete;

    // ---- marshalling ------------------------------------------------------
    // Queues `task` on the GUI thread (PostMessageW based; never
    // SetForegroundWindow). May be called from the bridge worker thread.
    virtual void postTask(std::function<void()> task) = 0;

    // ---- workspace / policy ----------------------------------------------
    // Canonical UTF-8 root of the trusted workspace currently open in the GUI.
    // Empty means "no workspace": Start() fails closed (no pipe, no manifest).
    virtual std::string workspaceRoot() const = 0;

    // Shared-ownership trust policy snapshot (v1.4.1 ACP-R11-01 pattern: the
    // GUI passes the same immutable shared_ptr to background threads). The
    // bridge uses it only to refuse a workspace on a blocked/removable/UNC
    // root; nullptr is tolerated (FakeHost in unit tests returns nullptr).
    virtual std::shared_ptr<const ToolchainTrustPolicy> trustPolicy() const = 0;

    // ---- live buffer operations (UI thread only) --------------------------
    // Reads the *live* buffer when `path` is open in a tab (including unsaved
    // dirty content) and falls back to a bounded disk read otherwise.
    // `revision` receives the current document revision (0 for a disk-only
    // read). Returns nullopt + `error` on failure.
    virtual std::optional<std::pair<std::string, std::int64_t>> readFile(
        const std::string& path, std::string* error) = 0;

    // Opens `path` in the main window (reusing an existing tab when present).
    // focusTab/activateWindow default to false on the wire; the host must not
    // steal the foreground unless activateWindow is true AND its own policy
    // allows it (the bridge already gates that flag).
    virtual bool openFile(const std::string& path, bool focusTab, bool activateWindow,
                          std::int64_t* revision, std::string* error) = 0;

    // Applies `edits` atomically as ONE undo transaction (a single Ctrl+Z
    // reverts every hunk of the batch).
    //   expectedRevision >= 0 : the host MUST reject a mismatch with an error
    //                           prefixed by kRevisionConflictPrefix and must not
    //                           touch the buffer;
    //   expectedRevision <  0 : explicit force/overwrite (no revision check).
    // When `path` is not open in a tab yet, the host opens/loads it first so
    // fs/write_text_file (a whole-document replacement edit) also works on files
    // that are not currently visible. An endLine of kLiveAgentEndOfDocument
    // means "to the end of the document".
    // The host refreshes syntax/LSP state and repaints afterwards, and returns
    // the new revision + dirty flag.
    virtual bool applyEdits(const std::string& path, const std::vector<LiveAgentEdit>& edits,
                            std::int64_t expectedRevision, LiveAgentApplyResult* result,
                            std::string* error) = 0;

    // Saves the live buffer atomically to disk (dirty -> false).
    virtual bool saveFile(const std::string& path, std::string* error) = 0;

    // Closes the tab. A dirty buffer must be refused unless `force` is true
    // (error prefixed with kDirtyBufferError).
    virtual bool closeFile(const std::string& path, bool force, std::string* error) = 0;

    // Result payload of the `ide/status` method: pid, foreground, minimized,
    // workspaceRoot, openTabs[] ({uri,path,revision,dirty,languageId}) and the
    // active tab. The bridge returns this object verbatim (JSON is the ACP
    // native type and the host already owns all of these facts).
    virtual Json statusJson() = 0;

    // Light-weight status-bar hint ("外部 Agent 已编辑 <file>"); must never
    // steal focus or open a modal dialog.
    virtual void showStatusHint(const std::string& text) = 0;
};

}  // namespace npide::acp
