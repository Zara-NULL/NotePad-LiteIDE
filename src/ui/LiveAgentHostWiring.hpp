// SPDX-License-Identifier: MIT
// v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107 / RAC-99): UI-thread host adapter class
// declaration for the live-agent Named Pipe bridge.
// v1.4.4 (LIVE-R13-01/02/03/05/06/09): trust-gated, non-modal, non-focus-stealing
// host contract (see the implementation notes in MainWindowLiveWiring.cpp).
//
// The full definition lives here (not only in the .cpp) so that MainWindow.cpp can
// instantiate/destroy the std::unique_ptr<LiveAgentHostWiring> member without
// requiring the complete type in MainWindow.hpp. The implementation is in
// MainWindowLiveWiring.cpp.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "acp/LiveAgentHost.hpp"

namespace npide {
class ToolchainTrustPolicy;
}  // namespace npide

namespace npide::ui {

class MainWindow;

class LiveAgentHostWiring final : public npide::acp::LiveAgentHost {
public:
    explicit LiveAgentHostWiring(MainWindow& window);

    // v1.4.4 (LIVE-R13-08): the bridge's Start() reads workspaceRoot() and
    // trustPolicy() from its worker thread, so the UI thread snapshots them once
    // here (same pattern as the ACP trustPolicy). Caching also guarantees
    // trustPolicy() is never nullptr, which used to disable the blocked-root
    // blacklist when the Agent panel had not been opened yet (LIVE-R13-05).
    void cacheWorkspaceSnapshot(std::string workspaceRootUtf8,
                                std::shared_ptr<const npide::ToolchainTrustPolicy> trustPolicy);

    void postTask(std::function<void()> task) override;
    std::string workspaceRoot() const override;
    std::shared_ptr<const npide::ToolchainTrustPolicy> trustPolicy() const override;
    std::optional<std::pair<std::string, std::int64_t>> readFile(const std::string& path,
                                                                 std::string* error) override;
    bool openFile(const std::string& path, bool focusTab, bool activateWindow,
                  std::int64_t* revision, std::string* error) override;
    bool applyEdits(const std::string& path,
                    const std::vector<npide::acp::LiveAgentEdit>& edits,
                    std::int64_t expectedRevision, npide::acp::LiveAgentApplyResult* result,
                    std::string* error) override;
    bool saveFile(const std::string& path, std::string* error) override;
    bool closeFile(const std::string& path, bool force, std::string* error) override;
    npide::acp::Json statusJson() override;
    void showStatusHint(const std::string& text) override;

private:
    static std::filesystem::path ToPath(const std::string& path);
    // v1.4.4 (LIVE-R13-05): false for an untrusted workspace root.
    bool workspaceTrusted() const;
    // v1.4.4 (LIVE-R13-05): readOnly / "ask without confirmWrite" gate shared by
    // applyEdits(), saveFile() and fs/write_text_file.
    npide::acp::LiveAgentWriteAccess writeAccess() const;
    // Fills `*error` and returns false when the current settings forbid writes.
    bool ensureWriteAllowed(std::string* error) const;
    // Requires a trusted workspace, filling `*error` with kUntrustedWorkspaceError.
    bool ensureTrustedWorkspace(std::string* error) const;

    MainWindow& window_;
    std::string cachedWorkspaceRootUtf8_;
    std::shared_ptr<const npide::ToolchainTrustPolicy> cachedTrustPolicy_;
};

}  // namespace npide::ui
