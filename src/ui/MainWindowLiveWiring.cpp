// SPDX-License-Identifier: MIT
// v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107 / RAC-99): MainWindow side of the
// live-agent interface.
//
// This file is the only place that knows about both the GUI (tabs, documents,
// viewport) and the non-UI Named Pipe bridge (src/acp/LiveAgentBridge):
//   * the bridge owns transport/security (owner-only DACL, 256-bit token,
//     NDJSON JSON-RPC, initialize gate, manifest). It calls back into
//     LiveAgentHost for every document operation;
//   * every callback runs inside a task posted by the bridge through
//     postTask(), i.e. on the UI thread that owns tabs_/TextDocument, so the
//     live buffer is read/written without extra locks and the work still
//     completes while the main window is minimised or in the background;
//   * a whole external batch lands in ONE undo group, so a single Ctrl+Z
//     reverts the external Agent's turn (human-in-the-loop safety net);
//   * edits carry an expectedRevision: a stale Agent gets a revision-conflict
//     error instead of silently overwriting the user's newer typing.
#include "ui/MainWindow.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "acp/LiveAgentBridge.hpp"
#include "acp/LiveAgentHost.hpp"
#include "core/PathUtil.hpp"
#include "core/Types.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/DocumentAnalyzer.hpp"
#include "security/ToolchainTrustPolicy.hpp"
#include "ui/LiveAgentHostWiring.hpp"

namespace npide::ui {

namespace {

constexpr std::size_t kLiveAgentReadLimitBytes = 16u * 1024u * 1024u;

std::uint32_t DecodeUtf8CodePoint(std::string_view text, std::size_t* index) {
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

// Converts a 0-based UTF-16 column into a byte column inside one document line.
npide::Size Utf16ColumnToByteColumn(const npide::PieceTable& buffer, npide::Size line,
                                    std::int64_t column) {
    if (column <= 0) {
        return 0;
    }
    const npide::Size start = buffer.lineStart(line);
    const npide::Size end = buffer.lineEnd(line);
    const std::string lineText = buffer.textRange(start, end - start);
    npide::Size byte = 0;
    std::int64_t units = 0;
    while (byte < lineText.size() && units < column) {
        std::size_t cursor = byte;
        const std::uint32_t codePoint = DecodeUtf8CodePoint(lineText, &cursor);
        byte += cursor;
        units += codePoint > 0xFFFFu ? 2 : 1;
    }
    return byte;
}

npide::Position LiveAgentPosition(const npide::PieceTable& buffer, std::int64_t line,
                                  std::int64_t column) {
    const npide::Size clampedLine =
        line <= 0 ? 0 : std::min(static_cast<npide::Size>(line), buffer.lineCount() - 1);
    return npide::Position{clampedLine, Utf16ColumnToByteColumn(buffer, clampedLine, column)};
}

}  // namespace

LiveAgentHostWiring::LiveAgentHostWiring(MainWindow& window) : window_(window) {}

void LiveAgentHostWiring::postTask(std::function<void()> task) {
    window_.queueUiTask(std::move(task));
}

std::string LiveAgentHostWiring::workspaceRoot() const {
    if (window_.workspaceRoot_.empty()) {
        return {};
    }
    return npide::path::PathToUtf8(window_.workspaceRoot_);
}

std::shared_ptr<const npide::ToolchainTrustPolicy> LiveAgentHostWiring::trustPolicy() const {
    return window_.acpTrustPolicy_;
}

std::optional<std::pair<std::string, std::int64_t>> LiveAgentHostWiring::readFile(
    const std::string& path, std::string* error) {
    if (const int index = window_.findTabForPath(ToPath(path)); index >= 0) {
        const MainWindow::TabState& tab = window_.tabs_[static_cast<std::size_t>(index)];
        if (tab.document) {
            return std::make_pair(tab.document->buffer().text(),
                                  static_cast<std::int64_t>(tab.document->revision()));
        }
    }
    std::ifstream input(ToPath(path), std::ios::binary);
    if (!input.is_open()) {
        if (error != nullptr) *error = "file cannot be read";
        return std::nullopt;
    }
    std::string bytes((std::istreambuf_iterator<char>(input)),
                      std::istreambuf_iterator<char>());
    if (bytes.size() > kLiveAgentReadLimitBytes) {
        if (error != nullptr) *error = "file exceeds the 16 MiB live-agent read limit";
        return std::nullopt;
    }
    return std::make_pair(std::move(bytes), std::int64_t{0});
}

bool LiveAgentHostWiring::openFile(const std::string& path, bool focusTab, bool activateWindow,
                                   std::int64_t* revision, std::string* error) {
    const int existing = window_.findTabForPath(ToPath(path));
    if (existing < 0) {
        if (!std::filesystem::exists(ToPath(path))) {
            if (error != nullptr) *error = "file does not exist";
            return false;
        }
        window_.openFile(ToPath(path), std::nullopt, MainWindow::FileOpenSource::Internal);
    }
    const int index = window_.findTabForPath(ToPath(path));
    if (index < 0) {
        if (error != nullptr) *error = "file could not be opened";
        return false;
    }
    if (focusTab && !activateWindow) {
        // Focus inside our own window only: never SetForegroundWindow.
        window_.activateTab(index);
    }
    const MainWindow::TabState& tab = window_.tabs_[static_cast<std::size_t>(index)];
    if (revision != nullptr && tab.document) {
        *revision = static_cast<std::int64_t>(tab.document->revision());
    }
    return true;
}

bool LiveAgentHostWiring::applyEdits(const std::string& path,
                                     const std::vector<npide::acp::LiveAgentEdit>& edits,
                                     std::int64_t expectedRevision,
                                     npide::acp::LiveAgentApplyResult* result,
                                     std::string* error) {
    const int index = window_.findTabForPath(ToPath(path));
    if (index < 0) {
        if (error != nullptr) *error = "file is not open in the editor";
        return false;
    }
    MainWindow::TabState& tab = window_.tabs_[static_cast<std::size_t>(index)];
    if (!tab.document) {
        if (error != nullptr) *error = "file is not open in the editor";
        return false;
    }
    if (tab.document->readOnly() || tab.readOnlyLarge) {
        if (error != nullptr) *error = "document is read-only";
        return false;
    }
    const auto currentRevision = static_cast<std::int64_t>(tab.document->revision());
    if (expectedRevision >= 0 && expectedRevision != currentRevision) {
        if (error != nullptr) {
            *error = "revision conflict: expected " + std::to_string(expectedRevision) +
                     ", current " + std::to_string(currentRevision);
        }
        return false;
    }
    std::vector<npide::TextEdit> converted;
    converted.reserve(edits.size());
    const npide::PieceTable& buffer = tab.document->buffer();
    for (const npide::acp::LiveAgentEdit& edit : edits) {
        const npide::Position start =
            LiveAgentPosition(buffer, edit.startLine, edit.startColumn);
        const npide::Position end = LiveAgentPosition(buffer, edit.endLine, edit.endColumn);
        npide::Size startOffset = buffer.offsetAt(start);
        npide::Size endOffset = buffer.offsetAt(end);
        if (endOffset < startOffset) {
            if (error != nullptr) *error = "edit end precedes edit start";
            return false;
        }
        npide::TextEdit convertedEdit;
        convertedEdit.offset = startOffset;
        convertedEdit.length = endOffset - startOffset;
        convertedEdit.text = edit.newText;
        converted.push_back(std::move(convertedEdit));
    }
    std::sort(converted.begin(), converted.end(),
              [](const npide::TextEdit& lhs, const npide::TextEdit& rhs) {
                  return lhs.offset < rhs.offset;
              });
    for (std::size_t i = 1; i < converted.size(); ++i) {
        if (converted[i].offset < converted[i - 1].offset + converted[i - 1].length) {
            if (error != nullptr) *error = "overlapping edits are not allowed";
            return false;
        }
    }
    tab.document->beginUndoGroup();
    tab.document->applyEdits(converted, true);
    tab.document->endUndoGroup();
    tab.document->notifyStateChanged();
    if (tab.analyzer) {
        tab.analyzer->notifyFullReload();
    }
    window_.editor_.invalidateLayout();
    if (result != nullptr) {
        result->newRevision = static_cast<std::int64_t>(tab.document->revision());
        result->dirty = tab.document->modified();
    }
    const std::string fileName = npide::path::PathToUtf8(tab.document->path().filename());
    window_.setTransientMessage("外部 Agent 已编辑 " + fileName + "（可 Ctrl+Z 单步撤销）");
    window_.relayoutAndPaint();
    return true;
}

bool LiveAgentHostWiring::saveFile(const std::string& path, std::string* error) {
    const int index = window_.findTabForPath(ToPath(path));
    if (index < 0) {
        if (error != nullptr) *error = "file is not open in the editor";
        return false;
    }
    if (!window_.saveTab(index)) {
        if (error != nullptr) *error = "save failed";
        return false;
    }
    return true;
}

bool LiveAgentHostWiring::closeFile(const std::string& path, bool force, std::string* error) {
    const int index = window_.findTabForPath(ToPath(path));
    if (index < 0) {
        if (error != nullptr) *error = "file is not open in the editor";
        return false;
    }
    if (!window_.closeTab(index, force)) {
        if (error != nullptr) *error = "document is dirty and force is not set";
        return false;
    }
    return true;
}

npide::acp::Json LiveAgentHostWiring::statusJson() {
    using Json = npide::acp::Json;
    Json status = Json::object();
    status["pid"] = static_cast<std::int64_t>(::GetCurrentProcessId());
    status["foreground"] = window_.hwnd_ != nullptr && ::GetForegroundWindow() == window_.hwnd_;
    status["minimized"] = window_.hwnd_ != nullptr && ::IsIconic(window_.hwnd_) != 0;
    status["workspaceRoot"] = workspaceRoot();
    Json tabs = Json::array();
    for (const MainWindow::TabState& tab : window_.tabs_) {
        if (!tab.document || tab.document->isUntitled()) {
            continue;
        }
        tabs.push_back(npide::path::PathToUtf8(tab.document->path()));
    }
    status["openTabs"] = std::move(tabs);
    if (window_.activeTab_ >= 0 &&
        static_cast<std::size_t>(window_.activeTab_) < window_.tabs_.size()) {
        const MainWindow::TabState& active =
            window_.tabs_[static_cast<std::size_t>(window_.activeTab_)];
        if (active.document && !active.document->isUntitled()) {
            status["activeTab"] = npide::path::PathToUtf8(active.document->path());
        }
    }
    return status;
}

void LiveAgentHostWiring::showStatusHint(const std::string& text) {
    window_.setTransientMessage(text);
}

std::filesystem::path LiveAgentHostWiring::ToPath(const std::string& path) {
    return std::filesystem::path(npide::path::PathFromUtf8(path));
}

// ---------------------------------------------------------------------------
// Lifecycle.
// ---------------------------------------------------------------------------
void MainWindow::startLiveAgentBridge() {
    if (liveAgentBridge_ != nullptr && liveAgentBridge_->IsRunning()) {
        return;
    }
    if (services_ == nullptr || !services_->settings.acp.externalAgentApi) {
        return;  // fail-closed default: no listener, no manifest.
    }
    if (workspaceRoot_.empty()) {
        setTransientMessage("外部 Agent 接口未启动：请先打开文件夹");
        return;
    }
    liveAgentHost_ = std::make_unique<LiveAgentHostWiring>(*this);
    npide::acp::LiveAgentBridgeOptions options;
    options.manifestDirectory = services_->paths.baseDir / "run";
    options.workspaceRoot = npide::path::PathToUtf8(workspaceRoot_);
    liveAgentBridge_ =
        std::make_unique<npide::acp::LiveAgentBridge>(*liveAgentHost_, std::move(options));
    std::string error;
    if (!liveAgentBridge_->Start(&error)) {
        liveAgentBridge_.reset();
        liveAgentHost_.reset();
        setTransientMessage("外部 Agent 接口启动失败：" + error);
        return;
    }
    setTransientMessage("外部 Agent 接口已开启（仅本机当前用户可连接）");
}

void MainWindow::stopLiveAgentBridge() {
    if (liveAgentBridge_ != nullptr) {
        liveAgentBridge_->Stop();
        liveAgentBridge_.reset();
    }
    liveAgentHost_.reset();
}

bool MainWindow::liveAgentBridgeRunning() const {
    return liveAgentBridge_ != nullptr && liveAgentBridge_->IsRunning();
}

}  // namespace npide::ui
