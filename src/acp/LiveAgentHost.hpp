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

#include <algorithm>
#include <cstddef>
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

#include "core/PieceTable.hpp"
#include "core/Types.hpp"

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

// v1.4.4 (LIVE-R13-05 / SR-34 / RAC-103): the live channel is non-interactive,
// so `acp.permissionMode == "readOnly"` - and `"ask"` while `acp.confirmWrite`
// still asks for the write permission card - must refuse every write. The
// message deliberately starts with kUntrustedWorkspaceError so the bridge maps it
// to -32000 (permission denied) with its existing prefix rule, never a modal.
inline constexpr std::string_view kWritePermissionDeniedError =
    "workspace is not trusted for writing";

// v1.4.4 (LIVE-R13-09 / SR-35 / RAC-104): the host refuses to hand the bridge a
// response payload above the 4 MiB NDJSON frame cap, so the bridge can answer
// -32002 while keeping the originating request id. The wording matches the
// bridge's own frame-limit message.
inline constexpr std::string_view kPayloadTooLargeError =
    "response exceeds the 4 MiB NDJSON frame limit";
// Absolute ceiling for one live-agent read: a bigger file is rejected from its
// file_size() metadata BEFORE any byte is read into memory (DoS guard).
inline constexpr std::size_t kLiveAgentMaxReadFileBytes = 16u * 1024u * 1024u;
// A successful read result must still fit one 4 MiB NDJSON frame.
inline constexpr std::size_t kLiveAgentMaxInlineReadBytes = 4u * 1024u * 1024u;

// ---------------------------------------------------------------- pure helpers
//
// The helpers below are inline so the GUI host (src/ui/MainWindowLiveWiring.cpp)
// and tests/unit/acp_live_host_test.cpp exercise the exact same code: there is no
// second "reference" implementation that could silently drift from it.
//
// v1.4.4 LIVE-R13-03: this used to live in MainWindowLiveWiring.cpp with a
// `byte += cursor` bug that made every column >= 2 land at a doubled byte offset.

// Decodes one UTF-8 code point starting at *index and advances *index to the
// NEW ABSOLUTE byte offset of the next code point (never a relative length).
// Malformed bytes decode as U+FFFD and consume exactly one byte.
inline std::uint32_t DecodeUtf8CodePoint(std::string_view text, std::size_t* index) {
    const auto byte = static_cast<unsigned char>(text[*index]);
    if (byte < 0x80u) {
        ++(*index);
        return byte;
    }
    std::uint32_t codePoint = 0;
    std::size_t extra = 0;
    if ((byte & 0xE0u) == 0xC0u) {
        codePoint = byte & 0x1Fu;
        extra = 1;
    } else if ((byte & 0xF0u) == 0xE0u) {
        codePoint = byte & 0x0Fu;
        extra = 2;
    } else if ((byte & 0xF8u) == 0xF0u) {
        codePoint = byte & 0x07u;
        extra = 3;
    } else {
        ++(*index);
        return 0xFFFDu;
    }
    if (*index + extra >= text.size()) {
        *index = text.size();
        return 0xFFFDu;
    }
    for (std::size_t unit = 1; unit <= extra; ++unit) {
        const auto continuation = static_cast<unsigned char>(text[*index + unit]);
        if ((continuation & 0xC0u) != 0x80u) {
            *index += unit;
            return 0xFFFDu;
        }
        codePoint = (codePoint << 6u) | (continuation & 0x3Fu);
    }
    *index += extra + 1;
    return codePoint;
}

// 0-based UTF-16 column -> UTF-8 byte column inside one line.
// ASCII = 1 unit / 1 byte, BMP CJK = 1 unit / 3 bytes, emoji = 2 surrogate units
// / 4 bytes. A column past the end of the line clamps to lineText.size().
inline Size Utf16ColumnToByteColumn(std::string_view lineText, std::int64_t column) {
    if (column <= 0) return 0;
    Size byte = 0;
    std::int64_t units = 0;
    while (byte < lineText.size() && units < column) {
        std::size_t cursor = byte;  // DecodeUtf8CodePoint works with byte offsets
        const std::uint32_t codePoint = DecodeUtf8CodePoint(lineText, &cursor);
        byte = cursor;  // cursor is the new ABSOLUTE offset (LIVE-R13-03 fix)
        units += codePoint > 0xFFFFu ? 2 : 1;
    }
    return byte;
}

// Wire (line, UTF-16 column) -> document Position. kLiveAgentEndOfDocument maps
// to the very end of the buffer (offset == buffer.length()) instead of line 0 of
// the last line, so fs/write_text_file replaces the old last line as well
// (LIVE-R13-03). Negative line clamps to line 0; too-large lines clamp to the
// last line.
inline Position LiveAgentPosition(const PieceTable& buffer, std::int64_t line,
                                  std::int64_t column) {
    if (line == kLiveAgentEndOfDocument) {
        return buffer.positionAt(buffer.length());
    }
    const Size lineCount = buffer.lineCount();
    if (lineCount == 0) return Position{};
    const Size clampedLine =
        line <= 0 ? 0 : std::min(static_cast<Size>(line), lineCount - 1);
    const Size start = buffer.lineStart(clampedLine);
    const Size end = buffer.lineEnd(clampedLine);
    const std::string lineText = buffer.textRange(start, end - start);
    return Position{clampedLine, Utf16ColumnToByteColumn(lineText, column)};
}

// One entry of `ide/status` -> openTabs[] (LIVE-R13-02 / BR-109): the wire
// contract is an object array with exactly these five keys.
struct OpenTabInfo {
    std::string uri;         // "file:///C:/ws/src/main.cpp"
    std::string path;        // "C:\ws\src\main.cpp" (UTF-8)
    std::int64_t revision = 0;
    bool dirty = false;
    std::string languageId;  // "cpp" / "lua" / "markdown" ...
};

inline Json MakeOpenTabJson(const OpenTabInfo& tab) {
    return Json{{"uri", tab.uri},
                {"path", tab.path},
                {"revision", tab.revision},
                {"dirty", tab.dirty},
                {"languageId", tab.languageId}};
}

inline Json BuildOpenTabsJson(const std::vector<OpenTabInfo>& tabs) {
    Json array = Json::array();
    for (const OpenTabInfo& tab : tabs) array.push_back(MakeOpenTabJson(tab));
    return array;
}

// `activeTab` must be explicitly present on the wire: null when the active tab is
// an untitled/absent document (LIVE-R13-02).
inline Json BuildActiveTabJson(bool hasActivePathTab, std::string_view path) {
    if (!hasActivePathTab) return Json(nullptr);
    return Json(std::string(path));
}

// v1.4.4 (LIVE-R13-05 / SR-34 / BR-110): non-interactive write-permission
// decision shared by applyEdits()/saveFile()/fs-write in the GUI host.
enum class LiveAgentWriteAccess : std::uint8_t {
    Allowed = 0,
    UntrustedWorkspace,   // user never trusted the workspace root
    ReadOnlyMode,         // acp.permissionMode == "readOnly"
    NeedsConfirmation,    // "ask" + confirmWrite: no interactive card on this channel
};

inline LiveAgentWriteAccess EvaluateLiveAgentWriteAccess(bool workspaceTrusted,
                                                         std::string_view permissionMode,
                                                         bool confirmWrite) {
    if (!workspaceTrusted) return LiveAgentWriteAccess::UntrustedWorkspace;
    if (permissionMode == "readOnly") return LiveAgentWriteAccess::ReadOnlyMode;
    // "ask" needs the interactive write-permission card. This channel is
    // non-interactive (no UI thread affordance for an agent request), so it is
    // treated as read-only unless the user explicitly turned the per-write
    // confirmation off (acp.confirmWrite=false => writes pre-approved).
    if (confirmWrite) return LiveAgentWriteAccess::NeedsConfirmation;
    return LiveAgentWriteAccess::Allowed;
}

// Structured (never modal) error text for a refused write. Every message starts
// with kUntrustedWorkspaceError so the bridge answers -32000.
inline std::string LiveAgentWriteAccessError(LiveAgentWriteAccess access) {
    switch (access) {
        case LiveAgentWriteAccess::UntrustedWorkspace:
            return std::string(kUntrustedWorkspaceError) +
                   ": the workspace root is untrusted; trust the folder first";
        case LiveAgentWriteAccess::ReadOnlyMode:
            return std::string(kWritePermissionDeniedError) +
                   ": acp.permissionMode is readOnly";
        case LiveAgentWriteAccess::NeedsConfirmation:
            return std::string(kWritePermissionDeniedError) +
                   ": acp.permissionMode is ask and acp.confirmWrite is enabled "
                   "(the live channel cannot show the permission card)";
        case LiveAgentWriteAccess::Allowed:
            break;
    }
    return {};
}

// True when a file/dirty-buffer of `bytes` must be rejected from its size
// metadata alone (LIVE-R13-09 DoS guard: never read a 200 MB file to discover it
// is too big).
inline bool LiveAgentReadSizeExceedsPrecheck(std::uint64_t bytes) {
    return bytes > kLiveAgentMaxReadFileBytes;
}

// True when the read result would not fit a 4 MiB NDJSON frame.
inline bool LiveAgentReadSizeExceedsFrame(std::uint64_t bytes) {
    return bytes > kLiveAgentMaxInlineReadBytes;
}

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
    // v1.4.4 (LIVE-R13-09 / SR-35 / RAC-104): a file above 16 MiB is rejected
    // from std::filesystem::file_size() metadata before any byte is read, and a
    // payload above 4 MiB (kLiveAgentMaxInlineReadBytes) is rejected with
    // kPayloadTooLargeError so the bridge can answer -32002 with the request id.
    virtual std::optional<std::pair<std::string, std::int64_t>> readFile(
        const std::string& path, std::string* error) = 0;

    // Opens `path` in the main window (reusing an existing tab when present).
    // v1.4.4 (LIVE-R13-01 / BR-108): a path that does not exist yet is bound to a
    // brand-new empty document when it is inside the trusted workspace (never
    // written to disk until saveFile), so external agents can create files.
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
    // that are not currently visible. v1.4.4 (LIVE-R13-01 / BR-108): a path that
    // does not exist is created as a brand-new empty in-workspace document.
    // An endLine of kLiveAgentEndOfDocument means "to the end of the document".
    // The host refreshes syntax/LSP state and repaints afterwards, and returns
    // the new revision + dirty flag.
    virtual bool applyEdits(const std::string& path, const std::vector<LiveAgentEdit>& edits,
                            std::int64_t expectedRevision, LiveAgentApplyResult* result,
                            std::string* error) = 0;

    // Saves the live buffer atomically to disk (dirty -> false).
    // v1.4.4 (LIVE-R13-01 / BR-108): for a path that is not open yet the host
    // loads it first and then saves it (explicit load->save behaviour); missing
    // parent directories inside the trusted workspace are created recursively.
    // Every write is gated by EvaluateLiveAgentWriteAccess() (never a modal).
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
