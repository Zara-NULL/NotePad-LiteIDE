// SPDX-License-Identifier: MIT
// Virtualized workspace file tree (FR-06 / W2.4 / v1.1.0 GUI-PNL-02): lazy
// directory expansion, flat row list rendering (10,000+ entries stay smooth),
// hierarchical indent guides, accent selection bar, muted VCS/build folders,
// header micro-buttons (collapse-all / locate-current / refresh) and a node
// context-menu callback delegated to the host window.
#pragma once

#include <windows.h>

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "ui/UiTypes.hpp"

namespace npide::ui {

class D2DContext;
class FontManager;
class ThemeManager;
class ImageAssets;

class FileTreePanel {
public:
    struct Delegate {
        std::function<void(const std::filesystem::path&)> onOpenFile;
        std::function<void(const std::filesystem::path&)> onOpenFolder;
        std::function<void()> onRefreshRequested;
        std::function<void()> onCloseRequested;
        // v1.1.0 additions (appended; the existing 4-lambda aggregate
        // initialiser in MainWindow keeps compiling):
        // 右键菜单：宿主窗口用 ThemedPopupMenu 弹出 打开/复制路径/在资源管理器
        // 中显示/刷新，PointF 为客户端 DIP 坐标。
        std::function<void(const std::filesystem::path& path, PointF clientPoint)> onContextMenu;
        // 标题栏"定位当前文件"微按钮：宿主窗口 reveal 活动文档路径。
        std::function<void()> onLocateCurrentRequested;
    };

    void initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);
    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void setBounds(const RectF& bounds) { bounds_ = bounds; }
    const RectF& bounds() const { return bounds_; }
    void setVisible(bool visible) { visible_ = visible; }
    bool visible() const { return visible_; }
    float preferredWidth() const { return 250.0f; }

    void setRoot(const std::filesystem::path& root);
    const std::filesystem::path& root() const { return root_; }
    void clear();
    void refresh();
    void reveal(const std::filesystem::path& file);
    // Collapses every expanded directory except the root (header 全部折叠).
    void collapseAll();
    const std::filesystem::path& selectedPath() const { return selected_; }

    void paint(D2DContext& context);
    bool onMouseMove(PointF point);
    bool onMouseDown(PointF point, MouseButton button);
    bool onMouseWheel(PointF point, float delta);
    bool contains(PointF point) const { return visible_ && bounds_.contains(point); }
    std::wstring tooltipForHovered() const;

private:
    struct Node {
        std::filesystem::path path;
        std::string name;
        bool directory = false;
        bool expanded = false;
        bool loaded = false;
        bool muted = false;  // VCS metadata / build outputs: drawn dimmed
        int depth = 0;
        std::vector<std::size_t> children;
    };

    void loadChildren(std::size_t index);
    void rebuildRows();
    void expandNode(std::size_t index);
    void collapseNode(std::size_t index);
    int rowAtY(float y) const;
    float rowHeight() const;
    RectF headerRect() const;
    RectF headerButtonRect(int slot) const;
    RectF refreshRect() const { return headerButtonRect(0); }
    void paintHeaderButton(D2DContext& context, int slot, D2D1_COLOR_F color);
    void ensureSelectedVisible();

    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    Delegate delegate_;
    RectF bounds_;
    bool visible_ = false;
    std::filesystem::path root_;
    std::vector<Node> nodes_;
    std::vector<std::size_t> rows_;
    float scrollY_ = 0.0f;
    int hoverRow_ = -1;
    int hoverButton_ = -1;
    std::filesystem::path selected_;
    std::size_t entryCount_ = 0;
    bool refreshing_ = false;
};

}  // namespace npide::ui
