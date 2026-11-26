// SPDX-License-Identifier: MIT
// v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107 / RAC-99): UI-thread host adapter class
// declaration for the live-agent Named Pipe bridge.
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

namespace npide::ui {

class MainWindow;

class LiveAgentHostWiring final : public npide::acp::LiveAgentHost {
public:
    explicit LiveAgentHostWiring(MainWindow& window);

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

    MainWindow& window_;
};

}  // namespace npide::ui
