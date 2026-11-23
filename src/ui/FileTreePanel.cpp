// SPDX-License-Identifier: MIT
// Workspace file tree implementation.
#include "ui/FileTreePanel.hpp"

#include <algorithm>
#include <cctype>
#include <system_error>

#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kHeaderHeight = 30.0f;
constexpr float kRowHeight = 22.0f;
constexpr float kIndentStep = 14.0f;
constexpr Size kMaxEntriesPerDirectory = 5000;

bool IsCodeExtension(const std::filesystem::path& path) {
    const LanguageId language = LanguageFromPath(npide::path::PathToUtf8(path));
    return language != LanguageId::PlainText;
}

bool CompareEntries(const std::filesystem::directory_entry& a,
                    const std::filesystem::directory_entry& b) {
    std::error_code ec;
    const bool aDir = a.is_directory(ec);
    ec.clear();
    const bool bDir = b.is_directory(ec);
    if (aDir != bDir) return aDir;
    std::string aName = npide::path::PathToUtf8(a.path().filename());
    std::string bName = npide::path::PathToUtf8(b.path().filename());
    std::transform(aName.begin(), aName.end(), aName.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    std::transform(bName.begin(), bName.end(), bName.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return aName < bName;
}

}  // namespace

void FileTreePanel::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

float FileTreePanel::rowHeight() const {
    return fonts_ != nullptr ? std::max(kRowHeight, fonts_->uiLineHeight() + 4.0f) : kRowHeight;
}

RectF FileTreePanel::headerRect() const {
    return RectF::FromXYWH(bounds_.left, bounds_.top, bounds_.width(), kHeaderHeight);
}

RectF FileTreePanel::refreshRect() const {
    const RectF header = headerRect();
    const float size = 18.0f;
    return RectF::FromXYWH(header.right - size - 8.0f, header.top + (header.height() - size) * 0.5f,
                           size, size);
}

void FileTreePanel::clear() {
    nodes_.clear();
    rows_.clear();
    selected_.clear();
    scrollY_ = 0.0f;
    hoverRow_ = -1;
    entryCount_ = 0;
    root_.clear();
}

void FileTreePanel::setRoot(const std::filesystem::path& root) {
    clear();
    root_ = root;
    refresh();
}

void FileTreePanel::refresh() {
    if (root_.empty()) return;
    std::error_code ec;
    if (!std::filesystem::exists(root_, ec)) {
        clear();
        return;
    }
    Node rootNode;
    rootNode.path = root_;
    rootNode.name = npide::path::PathToUtf8(root_.filename());
    if (rootNode.name.empty()) rootNode.name = npide::path::PathToUtf8(root_);
    rootNode.directory = true;
    rootNode.depth = 0;
    nodes_.push_back(std::move(rootNode));
    loadChildren(0);
    if (!nodes_.empty() && !nodes_[0].expanded) {
        nodes_[0].expanded = true;
    }
    rebuildRows();
}

void FileTreePanel::loadChildren(std::size_t index) {
    if (index >= nodes_.size()) return;
    if (!nodes_[index].directory || nodes_[index].loaded) return;
    // Copy what we need before growing nodes_ (push_back can reallocate and
    // would invalidate a Node& reference held across the loop).
    const std::filesystem::path directory = nodes_[index].path;
    const int depth = nodes_[index].depth;
    nodes_[index].loaded = true;
    std::error_code ec;
    std::vector<std::filesystem::directory_entry> entries;
    std::filesystem::directory_iterator iterator(directory, ec);
    if (ec) return;
    for (const auto& entry : iterator) {
        if (entryCount_ >= kMaxEntriesPerDirectory) break;
        entries.push_back(entry);
        ++entryCount_;
    }
    std::sort(entries.begin(), entries.end(), CompareEntries);
    std::vector<std::size_t> childIndices;
    childIndices.reserve(entries.size());
    for (const auto& entry : entries) {
        Node child;
        child.path = entry.path();
        child.name = npide::path::PathToUtf8(entry.path().filename());
        std::error_code typeError;
        child.directory = entry.is_directory(typeError);
        child.depth = depth + 1;
        if (child.name == ".git" || child.name == ".svn" || child.name == ".hg") {
            child.directory = true;
        }
        childIndices.push_back(nodes_.size());
        nodes_.push_back(std::move(child));
    }
    nodes_[index].children = std::move(childIndices);
}

void FileTreePanel::expandNode(std::size_t index) {
    if (index >= nodes_.size() || !nodes_[index].directory) return;
    loadChildren(index);
    nodes_[index].expanded = true;
    rebuildRows();
}

void FileTreePanel::collapseNode(std::size_t index) {
    if (index >= nodes_.size()) return;
    nodes_[index].expanded = false;
    rebuildRows();
}

void FileTreePanel::rebuildRows() {
    rows_.clear();
    if (nodes_.empty()) return;
    const auto walk = [&](auto&& self, std::size_t index) -> void {
        rows_.push_back(index);
        if (!nodes_[index].directory || !nodes_[index].expanded) return;
        for (const std::size_t child : nodes_[index].children) {
            self(self, child);
        }
    };
    walk(walk, 0);
}

void FileTreePanel::reveal(const std::filesystem::path& file) {
    selected_ = file;
    if (nodes_.empty() || root_.empty()) return;
    std::error_code ec;
    const std::filesystem::path relative = std::filesystem::relative(file, root_, ec);
    if (ec) return;
    std::size_t index = 0;
    std::filesystem::path current = root_;
    for (const auto& part : relative) {
        loadChildren(index);
        bool found = false;
        for (const std::size_t child : nodes_[index].children) {
            if (nodes_[child].path.filename() == part) {
                index = child;
                found = true;
                break;
            }
        }
        if (!found) return;
        current /= part;
        if (nodes_[index].directory) nodes_[index].expanded = true;
    }
    rebuildRows();
    for (std::size_t row = 0; row < rows_.size(); ++row) {
        if (rows_[row] == index) {
            const float top = static_cast<float>(row) * rowHeight();
            const float viewHeight = std::max(1.0f, bounds_.height() - headerRect().height());
            if (top < scrollY_) scrollY_ = top;
            if (top + rowHeight() > scrollY_ + viewHeight) {
                scrollY_ = top + rowHeight() - viewHeight;
            }
            break;
        }
    }
}

int FileTreePanel::rowAtY(float y) const {
    if (fonts_ == nullptr) return -1;
    const RectF header = headerRect();
    if (y < header.bottom) return -1;
    const float local = scrollY_ + (y - header.bottom);
    if (local < 0.0f) return -1;
    const int row = static_cast<int>(local / rowHeight());
    if (row < 0 || row >= static_cast<int>(rows_.size())) return -1;
    return row;
}

void FileTreePanel::paint(D2DContext& context) {
    if (!visible_ || bounds_.empty()) return;
    const Theme& theme = theme_->theme();
    context.fillRect(bounds_, theme.panelBackground);
    context.drawLine({bounds_.right - 0.5f, bounds_.top}, {bounds_.right - 0.5f, bounds_.bottom},
                     theme.panelBorder, 1.0f);

    const RectF header = headerRect();
    context.fillRect(header, theme.panelHeaderBackground);
    context.drawText("资源管理器", fonts_->uiSmall(),
                     RectF::FromXYWH(header.left + 10.0f, header.top,
                                     header.width() - 60.0f, header.height()),
                     theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    icons_->draw(context, IconId::Refresh, refreshRect(), theme.panelMutedForeground);
    context.drawLine({header.left, header.bottom - 0.5f}, {header.right, header.bottom - 0.5f},
                     theme.panelBorder, 1.0f);

    context.pushClip(RectF{bounds_.left, header.bottom, bounds_.right, bounds_.bottom});
    const float rowH = rowHeight();
    const int firstRow = std::max(0, static_cast<int>(scrollY_ / rowH));
    const int visibleRows = static_cast<int>((bounds_.bottom - header.bottom) / rowH) + 2;
    for (int i = 0; i < visibleRows; ++i) {
        const int row = firstRow + i;
        if (row >= static_cast<int>(rows_.size())) break;
        const Node& node = nodes_[rows_[static_cast<std::size_t>(row)]];
        const float top = header.bottom + static_cast<float>(row) * rowH - scrollY_;
        const RectF rowRect{bounds_.left, top, bounds_.right, top + rowH};
        if (rowRect.bottom < header.bottom || rowRect.top > bounds_.bottom) continue;
        const bool selected = !selected_.empty() && selected_ == node.path;
        if (selected) {
            context.fillRect(rowRect, theme.panelSelectionBackground);
        } else if (row == hoverRow_) {
            context.fillRect(rowRect, theme.panelHoverBackground);
        }
        const float indent = 8.0f + static_cast<float>(node.depth) * kIndentStep;
        if (node.directory) {
            const RectF chevron = RectF::FromXYWH(bounds_.left + indent, top + rowH * 0.5f - 6.0f,
                                                  12.0f, 12.0f);
            icons_->draw(context, node.expanded ? IconId::ChevronDown : IconId::ChevronRight,
                         chevron, theme.panelMutedForeground);
        }
        const RectF iconBox =
            RectF::FromXYWH(bounds_.left + indent + 14.0f, top + rowH * 0.5f - 7.0f, 14.0f, 14.0f);
        IconId icon = IconId::File;
        if (node.directory) {
            icon = node.expanded ? IconId::FolderOpen : IconId::Folder;
        } else if (IsCodeExtension(node.path)) {
            icon = IconId::FileCode;
        }
        icons_->draw(context, icon, iconBox,
                     node.directory ? theme.panelForeground : theme.panelMutedForeground);
        // UI-NEW-01: RectF is {left, top, right, bottom}; the old aggregate
        // initialiser passed (width, rowHeight) as (right, bottom), which
        // produced a negative-height rectangle and hid every tree label.
        const RectF label = RectF::FromXYWH(
            bounds_.left + indent + 32.0f, top,
            std::max(8.0f, bounds_.width() - indent - 40.0f), rowH);
        // Long names / deep nesting are clipped with a trailing ellipsis.
        context.drawTextEllipsis(node.name, fonts_->uiSmall(), label, theme.panelForeground,
                                 DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    // Scrollbar.
    const float viewHeight = bounds_.bottom - header.bottom;
    const float totalHeight = static_cast<float>(rows_.size()) * rowH;
    if (totalHeight > viewHeight) {
        const float thumbHeight = std::max(20.0f, viewHeight * viewHeight / totalHeight);
        const float maxScroll = std::max(1.0f, totalHeight - viewHeight);
        const float thumbTop =
            header.bottom + (viewHeight - thumbHeight) * std::clamp(scrollY_ / maxScroll, 0.0f, 1.0f);
        context.fillRoundedRect(
            RectF::FromXYWH(bounds_.right - 7.0f, thumbTop, 4.0f, thumbHeight), 2.0f,
            theme.scrollbarThumb);
    }
    context.popClip();
}

bool FileTreePanel::onMouseMove(PointF point) {
    if (!contains(point)) {
        const bool changed = hoverRow_ != -1;
        hoverRow_ = -1;
        return changed;
    }
    const int row = rowAtY(point.y);
    const bool changed = row != hoverRow_;
    hoverRow_ = row;
    return changed;
}

bool FileTreePanel::onMouseDown(PointF point, MouseButton button) {
    if (!contains(point)) return false;
    if (button != MouseButton::Left) return true;
    if (headerRect().contains(point)) {
        if (refreshRect().contains(point) && delegate_.onRefreshRequested) {
            delegate_.onRefreshRequested();
        }
        return true;
    }
    const int row = rowAtY(point.y);
    if (row < 0) return true;
    const std::size_t index = rows_[static_cast<std::size_t>(row)];
    Node& node = nodes_[index];
    if (node.directory) {
        if (node.expanded) {
            collapseNode(index);
        } else {
            expandNode(index);
        }
        if (delegate_.onOpenFolder) delegate_.onOpenFolder(node.path);
    } else {
        selected_ = node.path;
        if (delegate_.onOpenFile) delegate_.onOpenFile(node.path);
    }
    return true;
}

bool FileTreePanel::onMouseWheel(PointF point, float delta) {
    if (!contains(point)) return false;
    const float viewHeight = std::max(1.0f, bounds_.height() - headerRect().height());
    const float totalHeight = static_cast<float>(rows_.size()) * rowHeight();
    scrollY_ -= delta * 3.0f * rowHeight();
    scrollY_ = std::clamp(scrollY_, 0.0f, std::max(0.0f, totalHeight - viewHeight));
    return true;
}

std::wstring FileTreePanel::tooltipForHovered() const {
    if (hoverRow_ < 0 || hoverRow_ >= static_cast<int>(rows_.size())) return {};
    const Node& node = nodes_[rows_[static_cast<std::size_t>(hoverRow_)]];
    return D2DContext::Utf8ToWideText(npide::path::PathToUtf8(node.path));
}

}  // namespace npide::ui
