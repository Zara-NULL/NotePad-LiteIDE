// SPDX-License-Identifier: MIT
// v1.4.0 (BR-73 / LSP-R9-03): LSP status & configuration panel implementation.
//
// The panel is a self-contained overlay card (no Win32 dialog resource): it is
// painted by MainWindow's D2DContext over the editor area and receives the
// forwarded mouse/keyboard input while visible. All data comes from the
// LspManager status snapshot; all actions go back to LspManager
// (addManualServer / restart / resetCircuit / discoverAsync).
#include "ui/LspPanel.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/PathUtil.hpp"
#include "intelligence/LspManager.hpp"
#include "intelligence/LspTypes.hpp"
#include "ui/D2DContext.hpp"
#include "ui/FileDialogs.hpp"
#include "ui/MainWindow.hpp"
#include "ui/Services.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

using Microsoft::WRL::ComPtr;

std::wstring ToWideText(std::string_view utf8) { return D2DContext::Utf8ToWideText(utf8); }

std::string TrimmedOneLine(std::string_view text, std::size_t maxChars) {
    std::string flat;
    flat.reserve(std::min<std::size_t>(text.size(), maxChars + 8));
    for (const char c : text) {
        if (c == '\r') continue;
        flat.push_back(c == '\n' || c == '\t' ? ' ' : c);
        if (flat.size() >= maxChars) {
            flat += "...";
            break;
        }
    }
    return flat;
}

std::string StateLabel(LspServerState state) {
    switch (state) {
        case LspServerState::Starting:
            return "启动中";
        case LspServerState::Ready:
            return "就绪";
        case LspServerState::Failed:
            return "失败";
        case LspServerState::CircuitOpen:
            return "已熔断";
        case LspServerState::Stopped:
        default:
            return "未启动";
    }
}

// Language token stored in a panel row -> LanguageId (LanguageRegistry has no
// fromToken helper; this is the exact set LspManager publishes).
LanguageId LanguageFromToken(std::string_view token) {
    if (token == "c") return LanguageId::C;
    if (token == "cpp") return LanguageId::Cpp;
    if (token == "lua") return LanguageId::Lua;
    if (token == "rust") return LanguageId::Rust;
    if (token == "python") return LanguageId::Python;
    if (token == "go") return LanguageId::Go;
    if (token == "csharp") return LanguageId::CSharp;
    if (token == "javascript") return LanguageId::JavaScript;
    if (token == "typescript") return LanguageId::TypeScript;
    if (token == "shellscript" || token == "shell") return LanguageId::Shell;
    return LanguageId::PlainText;
}

// T3.3 / LSP-R10-02: the overlay palette is derived from the ACTIVE
// ThemeManager theme so all 5 built-in themes (incl. High Contrast) are honoured.
// The old implementation guessed light/dark from the OS AppsUseLightTheme signal
// and therefore ignored the user's theme selection entirely.
LspPanelPalette BuildPaletteFromTheme(const Theme& theme) {
    LspPanelPalette palette;
    palette.card = theme.popupBackground;
    palette.cardBorder = theme.popupBorder;
    palette.foreground = theme.popupForeground;
    palette.muted = theme.popupMutedForeground;
    palette.accent = theme.accent;
    palette.accentForeground = theme.accentForeground;
    palette.button = theme.controlBackground;
    palette.buttonHover = theme.controlHoverBackground;
    palette.buttonBorder = theme.controlBorder;
    palette.danger = theme.error;
    palette.warning = theme.warning;
    palette.success = theme.badgeL1;
    palette.scrim = ColorHex(0x000000, theme.dark ? 0.32f : 0.18f);
    return palette;
}

// Legacy fallback used only when no ThemeManager is bound yet (very early
// startup or a window-free unit test): derives light/dark from the same system
// signal the theme manager uses.
LspPanelPalette LspPanelFallbackPalette() {
    LspPanelPalette palette;
    if (!ThemeManager::systemUsesDarkTheme()) {
        palette.scrim = ColorHex(0x000000, 0.18f);
        palette.card = ColorHex(0xF7F8FA);
        palette.cardBorder = ColorHex(0xD5D9E0);
        palette.foreground = ColorHex(0x1F2328);
        palette.muted = ColorHex(0x5B6472);
        palette.accent = ColorHex(0x1D6FE8);
        palette.accentForeground = ColorHex(0xFFFFFF);
        palette.button = ColorHex(0xE9ECF1);
        palette.buttonHover = ColorHex(0xDDE2EA);
        palette.buttonBorder = ColorHex(0xD5D9E0);
        palette.danger = ColorHex(0xC62828);
        palette.warning = ColorHex(0xA05E00);
        palette.success = ColorHex(0x1B7F3B);
    }
    return palette;
}

D2D1_COLOR_F RowStateColor(const LspPanelPalette& palette, const LspPanelRowModel& row) {
    if (row.circuitOpen || row.stateText == "已熔断") return palette.danger;
    if (row.stateText == "失败") return palette.danger;
    if (row.stateText == "就绪") return palette.success;
    if (row.stateText == "启动中") return palette.warning;
    if (!row.detail.empty()) return palette.warning;
    return palette.muted;
}

}  // namespace

// T3.3 / LSP-R10-02: the single public entry point used by paint() and by the
// window-free palette regression test. Kept outside the anonymous namespace so
// it has exactly one signature (the duplicated definition caused C2668).
LspPanelPalette LspPanelPaletteForTheme(const Theme& theme) {
    return BuildPaletteFromTheme(theme);
}

// ===========================================================================
// LspPanelModel - window-free layout / hit-testing
// ===========================================================================
void LspPanelModel::setRows(std::vector<LspPanelRowModel> rows) {
    rows_ = std::move(rows);
    scroll_ = 0.0f;
}

void LspPanelModel::layout(const RectF& bounds) {
    const float availableWidth = std::max(0.0f, bounds.width());
    const float availableHeight = std::max(0.0f, bounds.height());
    const float cardWidth = std::clamp(availableWidth - 80.0f, kCardMinWidth, kCardMaxWidth);
    const float cardHeight = std::clamp(availableHeight - 80.0f, 220.0f, kCardMaxHeight);
    const float cardLeft = bounds.left + (availableWidth - cardWidth) * 0.5f;
    const float cardTop = bounds.top + (availableHeight - cardHeight) * 0.5f;
    card_ = RectF::FromXYWH(cardLeft, cardTop, cardWidth, cardHeight);

    const float headerTop = card_.top + 10.0f;
    closeButton_ = RectF::FromXYWH(card_.right - kPadding - 64.0f, headerTop, 64.0f, kButtonHeight);
    refreshButton_ =
        RectF::FromXYWH(closeButton_.left - 8.0f - 64.0f, headerTop, 64.0f, kButtonHeight);

    viewport_ = RectF::FromLTRB(card_.left + kPadding, card_.top + kHeaderHeight,
                                card_.right - kPadding, card_.bottom - kFooterHeight);
    const float rowStride = kRowHeight + kRowGap;
    contentHeight_ = rows_.empty() ? 0.0f : static_cast<float>(rows_.size()) * rowStride - kRowGap;
    maxScroll_ = std::max(0.0f, contentHeight_ - std::max(0.0f, viewport_.height()));
    scroll_ = std::clamp(scroll_, 0.0f, maxScroll_);
    recomputeRowRects();
}

void LspPanelModel::recomputeRowRects() {
    rowRects_.clear();
    pathRects_.clear();
    restartRects_.clear();
    resetRects_.clear();
    rowRects_.reserve(rows_.size());
    pathRects_.reserve(rows_.size());
    restartRects_.reserve(rows_.size());
    resetRects_.reserve(rows_.size());
    const float rowStride = kRowHeight + kRowGap;
    const float buttonTop = kRowHeight - kButtonHeight - 9.0f;
    const float resetWidth = 84.0f;
    const float restartWidth = 58.0f;
    const float pathWidth = 84.0f;
    const float gap = 6.0f;
    for (std::size_t index = 0; index < rows_.size(); ++index) {
        const float rowTop = viewport_.top - scroll_ + static_cast<float>(index) * rowStride;
        const RectF row = RectF::FromXYWH(viewport_.left, rowTop, viewport_.width(), kRowHeight);
        rowRects_.push_back(row);
        const float right = row.right - 6.0f;
        resetRects_.push_back(
            RectF::FromXYWH(right - resetWidth, rowTop + buttonTop, resetWidth, kButtonHeight));
        restartRects_.push_back(RectF::FromXYWH(right - resetWidth - gap - restartWidth,
                                                rowTop + buttonTop, restartWidth, kButtonHeight));
        pathRects_.push_back(RectF::FromXYWH(
            right - resetWidth - gap - restartWidth - gap - pathWidth, rowTop + buttonTop,
            pathWidth, kButtonHeight));
    }
}

void LspPanelModel::setScroll(float scroll) {
    scroll_ = std::clamp(scroll, 0.0f, maxScroll_);
    recomputeRowRects();
}

void LspPanelModel::scrollBy(float delta) { setScroll(scroll_ + delta); }

bool LspPanelModel::rowVisible(std::size_t index) const {
    if (index >= rowRects_.size()) return false;
    return rowRects_[index].intersects(viewport_);
}

RectF LspPanelModel::rowPaintRect(std::size_t index) const {
    if (index >= rowRects_.size()) return RectF{};
    return rowRects_[index].intersect(viewport_);
}

LspPanelAction LspPanelModel::hitTest(PointF point, int* rowIndex) const {
    if (rowIndex != nullptr) *rowIndex = -1;
    if (!card_.contains(point)) return LspPanelAction::None;
    if (refreshButton_.contains(point)) return LspPanelAction::Refresh;
    if (closeButton_.contains(point)) return LspPanelAction::Close;
    if (!viewport_.contains(point)) return LspPanelAction::None;
    for (std::size_t index = 0; index < rowRects_.size(); ++index) {
        if (!rowRects_[index].contains(point)) continue;
        if (!rowVisible(index)) break;
        if (resetRects_[index].contains(point)) {
            if (rowIndex != nullptr) *rowIndex = static_cast<int>(index);
            return LspPanelAction::ResetCircuit;
        }
        if (restartRects_[index].contains(point)) {
            if (rowIndex != nullptr) *rowIndex = static_cast<int>(index);
            return LspPanelAction::Restart;
        }
        if (pathRects_[index].contains(point)) {
            if (rowIndex != nullptr) *rowIndex = static_cast<int>(index);
            return LspPanelAction::SelectPath;
        }
        break;
    }
    return LspPanelAction::None;
}

// ===========================================================================
// LspPanel
// ===========================================================================
struct LspPanel::Impl {
    UiServices* services = nullptr;
    // T3.3 / LSP-R10-02: active theme (owned by MainWindow). Never null in the
    // product; window-free tests may leave it null and get the legacy fallback.
    ThemeManager* theme = nullptr;
    LspPanelModel model;
    bool hovered = false;
    PointF hoverPoint{};

    // DWrite formats live as long as the D2DContext factory (process lifetime).
    ComPtr<IDWriteTextFormat> titleFormat;
    ComPtr<IDWriteTextFormat> bodyFormat;
    ComPtr<IDWriteTextFormat> smallFormat;
    ComPtr<IDWriteTextFormat> monoFormat;

    IDWriteTextFormat* Title() const {
        return titleFormat ? titleFormat.Get() : bodyFormat.Get();
    }
    IDWriteTextFormat* Body() const { return bodyFormat ? bodyFormat.Get() : smallFormat.Get(); }
    IDWriteTextFormat* Small() const { return smallFormat ? smallFormat.Get() : Body(); }
    IDWriteTextFormat* Mono() const { return monoFormat ? monoFormat.Get() : Body(); }

    void ensureFormats(D2DContext& context) {
        if (bodyFormat || context.dwriteFactory() == nullptr) return;
        IDWriteFactory* factory = context.dwriteFactory();
        const auto create = [factory](const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight,
                                      ComPtr<IDWriteTextFormat>& out) {
            factory->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, size, L"zh-cn",
                                      out.GetAddressOf());
        };
        create(L"Microsoft YaHei UI", 15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, titleFormat);
        create(L"Microsoft YaHei UI", 12.5f, DWRITE_FONT_WEIGHT_NORMAL, bodyFormat);
        create(L"Microsoft YaHei UI", 11.0f, DWRITE_FONT_WEIGHT_NORMAL, smallFormat);
        create(L"Consolas", 11.0f, DWRITE_FONT_WEIGHT_NORMAL, monoFormat);
        if (!bodyFormat) create(L"Segoe UI", 12.5f, DWRITE_FONT_WEIGHT_NORMAL, bodyFormat);
        if (!smallFormat) create(L"Segoe UI", 11.0f, DWRITE_FONT_WEIGHT_NORMAL, smallFormat);
        if (!monoFormat) create(L"Consolas", 11.0f, DWRITE_FONT_WEIGHT_NORMAL, monoFormat);
        if (bodyFormat) bodyFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (smallFormat) smallFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (monoFormat) monoFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    void drawButton(D2DContext& context, const LspPanelPalette& palette, const RectF& rect,
                    std::wstring_view label, bool primary) {
        const bool hoveredButton = hovered && rect.contains(hoverPoint);
        context.fillRoundedRect(rect, 4.0f,
                                hoveredButton ? palette.buttonHover
                                              : (primary ? palette.accent : palette.button));
        context.strokeRoundedRect(rect, 4.0f,
                                  primary ? palette.accent : palette.buttonBorder, 1.0f);
        context.drawTextEllipsis(label, Body(), rect.inset(2.0f, 0.0f),
                                 primary ? palette.accentForeground : palette.foreground,
                                 DWRITE_TEXT_ALIGNMENT_CENTER,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
};

LspPanel::LspPanel(MainWindow* owner) : impl_(std::make_unique<Impl>()), owner_(owner) {}

LspPanel::~LspPanel() = default;

void LspPanel::bindServices(UiServices* services, ThemeManager* theme) {
    impl_->services = services;
    // T3.3 / LSP-R10-02: the panel follows the active ThemeManager theme (5
    // built-in themes incl. High Contrast), not the OS dark/light flag.
    impl_->theme = theme;
    refresh();
}

void LspPanel::show() {
    visible_ = true;
    refresh();
    if (owner_ != nullptr && owner_->hwnd() != nullptr) {
        ::InvalidateRect(owner_->hwnd(), nullptr, FALSE);
    }
}

void LspPanel::hide() {
    visible_ = false;
    if (owner_ != nullptr && owner_->hwnd() != nullptr) {
        ::InvalidateRect(owner_->hwnd(), nullptr, FALSE);
    }
}

void LspPanel::refresh() {
    const float previousScroll = impl_->model.scroll();
    std::vector<LspPanelRowModel> rows;
    if (impl_->services != nullptr && impl_->services->lsp != nullptr) {
        for (const LspServerStatus& status : impl_->services->lsp->statusSnapshot()) {
            LspPanelRowModel row;
            row.languageToken = status.languageToken;
            row.stateText = StateLabel(status.state);
            if (!status.statusText.empty() &&
                (status.state == LspServerState::Ready || status.state == LspServerState::Starting)) {
                row.stateText += "（" + TrimmedOneLine(status.statusText, 40) + "）";
            }
            row.manual = status.manual;
            row.discovered = status.discovered;
            row.circuitOpen = status.circuitOpen;
            row.serverPath = status.executable;
            row.source = status.source;
            row.installHint = status.installHint;
            if (!status.launchError.empty()) {
                row.detail = TrimmedOneLine(status.launchError, 120);
            } else if (!status.discovered) {
                row.detail = "未发现本地服务器。安装：" + TrimmedOneLine(status.installHint, 100);
            } else if (status.state == LspServerState::Stopped) {
                row.detail = "尚未启动（打开对应语言的文件时自动启动）";
            }
            if (!status.stderrSummary.empty()) {
                row.stderrSummary = "stderr: " + TrimmedOneLine(status.stderrSummary, 110);
            }
            rows.push_back(std::move(row));
        }
    } else {
        LspPanelRowModel row;
        row.languageToken = "lsp";
        row.stateText = "不可用";
        row.detail = "LSP 服务尚未初始化（安全模式或服务被禁用）";
        rows.push_back(std::move(row));
    }
    impl_->model.setRows(std::move(rows));
    // Preserve the scroll position across the periodic live refresh.
    if (!impl_->model.cardRect().empty()) impl_->model.setScroll(previousScroll);
    if (owner_ != nullptr && owner_->hwnd() != nullptr) {
        ::InvalidateRect(owner_->hwnd(), nullptr, FALSE);
    }
}

const LspPanelModel& LspPanel::model() const { return impl_->model; }

void LspPanel::paint(D2DContext& context, const RectF& bounds) {
    if (!visible_ || bounds.empty()) return;
    // T3.3 / LSP-R10-02: paint() is a pure render pass now. It used to call
    // refresh() + InvalidateRect() every 400 ms, which re-triggered WM_PAINT from
    // inside WM_PAINT (busy repaint loop). Live state changes are pushed by
    // MainWindow's LspManager status callback -> visible panel refresh().
    impl_->ensureFormats(context);
    impl_->model.layout(bounds);
    const RectF& card = impl_->model.cardRect();
    if (card.empty()) return;
    const LspPanelPalette palette =
        impl_->theme != nullptr ? LspPanelPaletteForTheme(impl_->theme->theme())
                                : LspPanelFallbackPalette();

    context.fillRect(bounds, palette.scrim);
    context.fillRoundedRect(card.offset(0.0f, 2.0f), 8.0f, ColorHex(0x000000, 0.25f));
    context.fillRoundedRect(card, 8.0f, palette.card);
    context.strokeRoundedRect(card, 8.0f, palette.cardBorder, 1.0f);

    // ---- header -----------------------------------------------------------
    const RectF titleRect = RectF::FromLTRB(card.left + LspPanelModel::kPadding, card.top + 8.0f,
                                            impl_->model.refreshButtonRect().left - 10.0f,
                                            card.top + 30.0f);
    context.drawTextEllipsis(L"LSP 状态与配置", impl_->Title(), titleRect, palette.foreground);
    const RectF subtitleRect =
        RectF::FromLTRB(card.left + LspPanelModel::kPadding, card.top + 28.0f,
                        card.right - LspPanelModel::kPadding, card.top + 44.0f);
    context.drawTextEllipsis(L"用户手动路径 > servers.json > 自动探测 · Esc 关闭",
                             impl_->Small(), subtitleRect, palette.muted);
    impl_->drawButton(context, palette, impl_->model.refreshButtonRect(), L"刷新", false);
    impl_->drawButton(context, palette, impl_->model.closeButtonRect(), L"关闭", false);

    // ---- rows -------------------------------------------------------------
    context.pushClip(impl_->model.viewportRect());
    for (std::size_t index = 0; index < impl_->model.rows().size(); ++index) {
        if (!impl_->model.rowVisible(index)) continue;
        const RectF& rowRect = impl_->model.rowRects()[index];
        const LspPanelRowModel& row = impl_->model.rows()[index];
        context.fillRoundedRect(rowRect, 6.0f,
                                row.circuitOpen ? WithAlpha(palette.danger, 0.10f)
                                                : WithAlpha(palette.muted, 0.07f));
        context.fillCircle(PointF{rowRect.left + 14.0f, rowRect.top + 16.0f}, 4.0f,
                           RowStateColor(palette, row));
        const RectF languageRect = RectF::FromLTRB(rowRect.left + 26.0f, rowRect.top + 6.0f,
                                                   rowRect.right - 300.0f, rowRect.top + 26.0f);
        context.drawTextEllipsis(row.languageToken + " · " + row.stateText, impl_->Body(),
                                 languageRect, palette.foreground);
        std::string serverLine;
        if (!row.serverPath.empty()) {
            serverLine = row.manual ? "[手动] " : "";
            serverLine += row.serverPath;
            if (!row.source.empty()) serverLine += "  [" + row.source + "]";
        } else {
            serverLine = "未发现服务器";
        }
        const RectF serverRect = RectF::FromLTRB(rowRect.left + 26.0f, rowRect.top + 25.0f,
                                                  rowRect.right - 8.0f, rowRect.top + 41.0f);
        context.drawTextEllipsis(serverLine, impl_->Mono(), serverRect, palette.muted);
        const D2D1_COLOR_F detailColor =
            row.stateText.compare(0, 6, "就绪") == 0
                ? palette.muted
                : (row.circuitOpen ? palette.danger : palette.warning);
        const RectF detailRect = RectF::FromLTRB(rowRect.left + 26.0f, rowRect.top + 41.0f,
                                                  rowRect.right - 300.0f, rowRect.top + 57.0f);
        if (!row.detail.empty()) {
            context.drawTextEllipsis(row.detail, impl_->Small(), detailRect, detailColor);
        }
        // Last sanitized server stderr tail (own truncated line under the row).
        if (!row.stderrSummary.empty()) {
            const RectF stderrRect = RectF::FromLTRB(rowRect.left + 26.0f, rowRect.top + 56.0f,
                                                      rowRect.right - 8.0f, rowRect.top + 64.0f);
            context.drawTextEllipsis(row.stderrSummary, impl_->Small(), stderrRect,
                                     WithAlpha(palette.muted, 0.85f));
        }
        impl_->drawButton(context, palette, impl_->model.pathRects()[index], L"选择路径", false);
        impl_->drawButton(context, palette, impl_->model.restartRects()[index], L"重启", true);
        impl_->drawButton(context, palette, impl_->model.resetRects()[index], L"重置熔断",
                          row.circuitOpen);
    }
    context.popClip();

    // ---- scrollbar --------------------------------------------------------
    const float maxScroll = impl_->model.maxScroll();
    if (maxScroll > 0.5f) {
        const RectF& viewport = impl_->model.viewportRect();
        const float trackHeight = viewport.height();
        const float thumbHeight =
            std::max(28.0f, trackHeight * (trackHeight / (trackHeight + maxScroll)));
        const float travel = trackHeight - thumbHeight;
        const float t = maxScroll > 0.0f ? impl_->model.scroll() / maxScroll : 0.0f;
        const RectF track = RectF::FromXYWH(viewport.right - 3.0f, viewport.top, 3.0f, trackHeight);
        const RectF thumb =
            RectF::FromXYWH(track.left - 1.0f, viewport.top + travel * t, 5.0f, thumbHeight);
        context.fillRoundedRect(track, 1.5f, WithAlpha(palette.muted, 0.25f));
        context.fillRoundedRect(thumb, 2.5f, WithAlpha(palette.accent, 0.75f));
    }

    // ---- footer -----------------------------------------------------------
    const bool lspEnabled = impl_->services != nullptr && impl_->services->lsp != nullptr &&
                            impl_->services->lsp->enabled();
    const std::string footer = "共 " + std::to_string(impl_->model.rows().size()) +
                               " 门语言 · 滚轮浏览 · " + (lspEnabled ? "LSP 已启用" : "LSP 已禁用");
    const RectF footerRect =
        RectF::FromLTRB(card.left + LspPanelModel::kPadding, card.bottom - LspPanelModel::kFooterHeight,
                        card.right - LspPanelModel::kPadding, card.bottom - 8.0f);
    context.drawTextEllipsis(footer, impl_->Small(), footerRect, palette.muted,
                             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

bool LspPanel::onMouseDown(PointF point, MouseButton button) {
    if (!visible_) return false;
    if (impl_->model.cardRect().empty()) return false;
    int rowIndex = -1;
    const LspPanelAction action = impl_->model.hitTest(point, &rowIndex);
    if (action == LspPanelAction::None) return impl_->model.cardRect().contains(point);
    if (button != MouseButton::Left) return true;
    UiServices* services = impl_->services;
    const auto languageForRow = [this, rowIndex]() -> LanguageId {
        if (rowIndex < 0 || rowIndex >= static_cast<int>(impl_->model.rows().size())) {
            return LanguageId::PlainText;
        }
        return LanguageFromToken(impl_->model.rows()[static_cast<std::size_t>(rowIndex)].languageToken);
    };
    switch (action) {
        case LspPanelAction::Refresh:
            if (services != nullptr && services->lsp != nullptr) {
                services->lsp->discoverAsync([](std::vector<DiscoveredLspServer>) {});
            }
            refresh();
            break;
        case LspPanelAction::Close:
            hide();
            break;
        case LspPanelAction::SelectPath: {
            if (services == nullptr || services->lsp == nullptr) break;
            std::filesystem::path selected;
            if (owner_ != nullptr && owner_->hwnd() != nullptr &&
                ShowOpenFileDialog(owner_->hwnd(), &selected) && !selected.empty()) {
                const LanguageId language = languageForRow();
                if (language != LanguageId::PlainText) {
                    services->lsp->addManualServer(language, selected);
                    services->lsp->restart(language);
                }
            }
            refresh();
            break;
        }
        case LspPanelAction::Restart: {
            if (services == nullptr || services->lsp == nullptr) break;
            const LanguageId language = languageForRow();
            if (language != LanguageId::PlainText) services->lsp->restart(language);
            refresh();
            break;
        }
        case LspPanelAction::ResetCircuit: {
            if (services == nullptr || services->lsp == nullptr) break;
            const LanguageId language = languageForRow();
            if (language != LanguageId::PlainText) {
                services->lsp->resetCircuit(language);
                services->lsp->restart(language);
            }
            refresh();
            break;
        }
        default:
            break;
    }
    return true;
}

bool LspPanel::onMouseUp(PointF point, MouseButton button) {
    if (!visible_) return false;
    (void)button;
    return impl_->model.cardRect().contains(point);
}

bool LspPanel::onMouseMove(PointF point) {
    if (!visible_) return false;
    impl_->hovered = impl_->model.cardRect().contains(point);
    impl_->hoverPoint = point;
    return impl_->hovered;
}

bool LspPanel::onMouseWheel(PointF point, float delta) {
    if (!visible_) return false;
    if (!impl_->model.cardRect().contains(point)) return false;
    if (impl_->model.viewportRect().contains(point)) {
        impl_->model.scrollBy(-delta * 48.0f);
        if (owner_ != nullptr && owner_->hwnd() != nullptr) {
            ::InvalidateRect(owner_->hwnd(), nullptr, FALSE);
        }
    }
    return true;
}

bool LspPanel::onKeyDown(WPARAM virtualKey) {
    if (!visible_) return false;
    if (virtualKey == VK_ESCAPE) {
        hide();
        return true;
    }
    if (virtualKey == VK_F5) {
        refresh();
        return true;
    }
    if (virtualKey == VK_PRIOR) {
        impl_->model.scrollBy(-impl_->model.viewportRect().height() * 0.8f);
        return true;
    }
    if (virtualKey == VK_NEXT) {
        impl_->model.scrollBy(impl_->model.viewportRect().height() * 0.8f);
        return true;
    }
    return true;  // modal overlay: swallow navigation keys
}

bool LspPanel::onChar(wchar_t character) {
    if (!visible_) return false;
    (void)character;
    return true;  // never leak typing into the editor behind the panel
}

}  // namespace npide::ui
