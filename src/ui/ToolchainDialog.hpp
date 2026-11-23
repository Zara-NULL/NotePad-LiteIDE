// SPDX-License-Identifier: MIT
// Toolchain manager dialog (FR-28 / W5.6): lists detected toolchains with
// version / architecture / trust badge, refresh probe, activate a toolchain,
// browse-add a manual L3 path (explicit high-risk confirmation) and apply
// Debug / Release compiler flag presets.
#pragma once

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "toolchain/ToolchainTypes.hpp"

namespace npide::ui {

class ToolchainDialog {
public:
    struct Delegate {
        std::function<void(const std::string& toolchainId)> onSelectToolchain;
        std::function<void()> onRefreshRequested;
        std::function<void(const std::filesystem::path& executable)> onManualAddRequested;
        std::function<void(bool debugPreset, const std::string& flags)> onPresetApplied;
        std::function<void()> onClosed;
    };

    ToolchainDialog() = default;
    ~ToolchainDialog();
    ToolchainDialog(const ToolchainDialog&) = delete;
    ToolchainDialog& operator=(const ToolchainDialog&) = delete;

    bool initialize(HINSTANCE instance);
    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void show(HWND parent, std::shared_ptr<const ToolchainSnapshot> snapshot,
              const std::string& activeToolchainId);
    void updateSnapshot(std::shared_ptr<const ToolchainSnapshot> snapshot);
    void setRefreshing(bool refreshing);
    void close();
    bool visible() const;

    const std::string& selectedToolchainId() const { return selectedId_; }
    std::string customFlags() const;

    static constexpr wchar_t kWindowClass[] = L"NoteIDE.ToolchainDialog";

private:
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT handleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    void createControls();
    void populateList();
    void layoutControls();
    void applyPreset(bool debugPreset);
    void browseManualToolchain();

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND parent_ = nullptr;
    HWND list_ = nullptr;
    HWND titleLabel_ = nullptr;
    HWND statusLabel_ = nullptr;
    HWND flagsEdit_ = nullptr;
    std::shared_ptr<const ToolchainSnapshot> snapshot_;
    std::string activeId_;
    std::string selectedId_;
    bool refreshing_ = false;
    Delegate delegate_;
};

}  // namespace npide::ui
