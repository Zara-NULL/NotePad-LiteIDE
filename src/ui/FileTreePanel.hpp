// SPDX-License-Identifier: MIT
// Virtualized workspace file tree (FR-06 / W2.4): lazy directory expansion,
// flat row list rendering (10,000+ entries stay smooth), click to open.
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
    RectF refreshRect() const;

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
    std::filesystem::path selected_;
    std::size_t entryCount_ = 0;
    bool refreshing_ = false;
};

}  // namespace npide::ui
