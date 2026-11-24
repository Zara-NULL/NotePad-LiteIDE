// SPDX-License-Identifier: MIT
// Direct2D editor viewport implementation.
#include "ui/EditorViewport.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#include "core/Encoding.hpp"
#include "core/LanguageId.hpp"
#include "core/StringUtil.hpp"
#include "editor/TextDocument.hpp"
#include "editor/TextEditOperations.hpp"
#include "intelligence/AutoFixEngine.hpp"
#include "intelligence/CompletionEngine.hpp"
#include "intelligence/DocumentAnalyzer.hpp"
#include "intelligence/Types.hpp"
#include "platform/ImeBridge.hpp"
#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kScrollbarSize = 12.0f;
constexpr float kTextPaddingTop = 6.0f;
constexpr float kTextPaddingLeft = 8.0f;
constexpr float kGutterPadding = 10.0f;
constexpr float kSquiggleHeight = 3.0f;
constexpr Size kMaxLongLineRender = 20000;

std::wstring ToWide(std::string_view utf8) { return Utf8ToWide(utf8); }

bool IsWordCodePoint(char32_t ch) {
    if (ch == U'_') return true;
    if (ch >= U'0' && ch <= U'9') return true;
    if (ch >= U'a' && ch <= U'z') return true;
    if (ch >= U'A' && ch <= U'Z') return true;
    return ch > 0x7F;
}

bool IsWhitespaceAscii(char ch) { return ch == ' ' || ch == '\t'; }

int HexValue(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

}  // namespace

EditorViewport::EditorViewport() = default;

EditorViewport::~EditorViewport() {
    if (document_ && hasChangeListener_) {
        document_->removeChangeListener(changeListenerToken_);
    }
}

void EditorViewport::initialize(const EditorViewportContext& context) {
    context_ = context;
    ensureMetrics();
}

void EditorViewport::setBounds(const RectF& bounds) {
    if (bounds_ == bounds) return;
    if (std::fabs(bounds.width() - bounds_.width()) > 0.01f) {
        metricsDirty_ = true;
        wrapMapDirty_ = true;
    }
    bounds_ = bounds;
}

void EditorViewport::setDocument(std::shared_ptr<TextDocument> document,
                                 DocumentAnalyzer* analyzer) {
    if (document_ && hasChangeListener_) {
        document_->removeChangeListener(changeListenerToken_);
        hasChangeListener_ = false;
    }
    document_ = std::move(document);
    analyzer_ = analyzer;
    caret_ = Caret{};
    scrollX_ = 0.0f;
    scrollY_ = 0.0f;
    goalColumn_ = 0.0f;
    composing_ = false;
    compositionText_.clear();
    lineLayouts_.clear();
    wrapMapDirty_ = true;
    textCacheDirty_ = true;
    metricsDirty_ = true;
    caretVisible_ = true;
    if (document_) {
        changeListenerToken_ = document_->addChangeListener(
            [this](const DocumentChange& change) { onDocumentChanged(change); });
        hasChangeListener_ = true;
        documentRevision_ = document_->revision();
        if (analyzer_ != nullptr) analyzer_->setDocument(document_);
    }
    ensureMetrics();
    invalidateLayout();
}

void EditorViewport::setSettings(const EditorSettings& settings) {
    const bool layoutRelevant = settings.fontSize != settings_.fontSize ||
                                settings.tabSize != settings_.tabSize ||
                                settings.wordWrap != settings_.wordWrap ||
                                settings.showLineNumbers != settings_.showLineNumbers ||
                                settings.ligatures != settings_.ligatures;
    settings_ = settings;
    if (layoutRelevant) {
        lineLayouts_.clear();
        metricsDirty_ = true;
        wrapMapDirty_ = true;
    }
}

void EditorViewport::setFocused(bool focused) {
    focused_ = focused;
    caretVisible_ = true;
}

void EditorViewport::setReadOnly(bool readOnly) { readOnly_ = readOnly; }

void EditorViewport::setOverlayScrollbars(bool enabled) {
    if (overlayScrollbars_ == enabled) return;
    overlayScrollbars_ = enabled;
    metricsDirty_ = true;
    wrapMapDirty_ = true;
    invalidateLayout();
}

float EditorViewport::scrollbarInset() const { return overlayScrollbars_ ? 0.0f : kScrollbarSize; }

void EditorViewport::notifyThemeChanged() {
    themeGeneration_ = 0;
    lineLayouts_.clear();
}

void EditorViewport::invalidateLayout() {
    metricsDirty_ = true;
    wrapMapDirty_ = true;
    lineLayouts_.clear();
}

float EditorViewport::lineHeight() const { return lineHeight_; }
float EditorViewport::charWidth() const { return charWidth_; }
float EditorViewport::gutterWidth() const { return gutterWidth_; }
Size EditorViewport::lineCount() const { return lineCountCache_; }

void EditorViewport::ensureMetrics() {
    if (metricsDirty_ && context_.fonts != nullptr && document_) {
        lineHeight_ = context_.fonts->editorLineHeight();
        charWidth_ = context_.fonts->editorCharWidth();
        const Size count = document_->lineCount();
        if (count != lineCountCache_) {
            lineCountCache_ = count;
            wrapMapDirty_ = true;
        }
        float gutter = 0.0f;
        if (settings_.showLineNumbers) {
            Size digits = 1;
            Size value = std::max<Size>(1, lineCountCache_);
            while (value >= 10) {
                value /= 10;
                ++digits;
            }
            gutter = kGutterPadding * 2.0f + static_cast<float>(digits) * charWidth_;
        }
        if (std::fabs(gutter - gutterWidth_) > 0.01f) {
            gutterWidth_ = gutter;
            wrapMapDirty_ = true;
        }
        textAreaWidthCache_ =
            std::max(40.0f, bounds_.width() - gutterWidth_ - scrollbarInset());
        if (wrapMapDirty_ && settings_.wordWrap) rebuildWrapMap();
        if (wrapMapDirty_) wrapMapDirty_ = false;
        if (context_.theme != nullptr) themeGeneration_ = context_.theme->generation();
        metricsDirty_ = false;
    }
}

void EditorViewport::rebuildWrapMap() {
    wrapCounts_.clear();
    wrapStarts_.clear();
    if (!settings_.wordWrap || !document_) return;
    const Size count = document_->lineCount();
    if (count == 0 || count > 500000) return;
    wrapCounts_.resize(count);
    wrapStarts_.resize(count + 1);
    Size total = 0;
    const std::string eol;
    for (Size line = 0; line < count; ++line) {
        const std::string text = document_->lineText(line);
        // Estimate visual width: ASCII = 1 cell, CJK/wide = 2 cells, tab = tabSize.
        double cells = 0.0;
        for (const char ch : text) {
            const unsigned char byte = static_cast<unsigned char>(ch);
            if (byte == '\t') {
                cells += static_cast<double>(std::max(1, settings_.tabSize));
            } else if (byte < 0x80) {
                cells += 1.0;
            } else if ((byte & 0xC0) != 0x80) {
                cells += 2.0;
            }
        }
        const double width = cells * static_cast<double>(charWidth_);
        const double area = std::max(40.0, static_cast<double>(textAreaWidthCache_));
        const Size segments = static_cast<Size>(std::max(1.0, std::ceil(width / area)));
        wrapCounts_[line] = static_cast<std::uint32_t>(std::min<Size>(segments, 10000));
        wrapStarts_[line] = static_cast<std::uint32_t>(total);
        total += segments;
    }
    wrapStarts_[count] = static_cast<std::uint32_t>(total);
}

Size EditorViewport::visualLineCount() const {
    if (settings_.wordWrap && !wrapStarts_.empty()) return wrapStarts_.back();
    return lineCountCache_ == 0 ? 1 : lineCountCache_;
}

float EditorViewport::lineTop(Size logicalLine) const {
    if (settings_.wordWrap && logicalLine < wrapStarts_.size()) {
        return kTextPaddingTop + static_cast<float>(wrapStarts_[logicalLine]) * lineHeight_;
    }
    return kTextPaddingTop + static_cast<float>(logicalLine) * lineHeight_;
}

float EditorViewport::visualLineTop(Size visualIndex) const {
    return kTextPaddingTop + static_cast<float>(visualIndex) * lineHeight_;
}

Size EditorViewport::visualIndexOf(Size logicalLine, Size byteColumn) {
    if (!settings_.wordWrap || wrapStarts_.empty()) return logicalLine;
    const Size start = wrapStarts_[std::min(logicalLine, wrapCounts_.size())];
    const float x = columnX(logicalLine, byteColumn);
    const float area = std::max(40.0f, textAreaWidthCache_);
    const Size segment = static_cast<Size>(std::max(0.0f, std::floor(x / area)));
    return start + segment;
}

Size EditorViewport::logicalLineForVisual(Size visualIndex, Size* segment) const {
    if (!settings_.wordWrap || wrapStarts_.empty()) {
        if (segment != nullptr) *segment = 0;
        return std::min(visualIndex, lineCountCache_ == 0 ? 0 : lineCountCache_ - 1);
    }
    Size low = 0;
    Size high = wrapCounts_.size();
    while (low + 1 < high) {
        const Size mid = (low + high) / 2;
        if (wrapStarts_[mid] <= visualIndex) {
            low = mid;
        } else {
            high = mid;
        }
    }
    if (segment != nullptr) *segment = visualIndex - wrapStarts_[low];
    return low;
}

float EditorViewport::contentHeight() const {
    return visualLineCount() * lineHeight_ + kTextPaddingTop * 2.0f;
}

float EditorViewport::contentLeft() const { return bounds_.left + gutterWidth_; }
float EditorViewport::contentTop() const { return bounds_.top; }
float EditorViewport::textAreaWidth() const { return std::max(40.0f, textAreaWidthCache_); }

float EditorViewport::maxContentWidth() {
    if (settings_.wordWrap) return textAreaWidth();
    float widest = textAreaWidth();
    const int first = visibleFirstLine();
    const int count = visibleLineCount() + 2;
    for (int i = 0; i < count; ++i) {
        const Size line = static_cast<Size>(first + i);
        if (line >= lineCountCache_) break;
        const std::string text = document_ ? document_->lineText(line) : std::string();
        if (text.empty()) continue;
        IDWriteTextLayout* layout = layoutForLine(line, 1.0e6f);
        if (layout == nullptr) continue;
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(layout->GetMetrics(&metrics))) {
            widest = std::max(widest, metrics.widthIncludingTrailingWhitespace + 48.0f);
        }
    }
    return widest;
}

std::string EditorViewport::lineText(Size line) const {
    if (!document_) return {};
    if (line >= document_->lineCount()) return {};
    return document_->lineText(line);
}

std::string EditorViewport::eolString() const {
    if (!document_) return "\n";
    switch (document_->lineEnding()) {
        case LineEnding::Crlf: return "\r\n";
        case LineEnding::Cr: return "\r";
        default: return "\n";
    }
}

std::string EditorViewport::replaceEol(std::string_view text) const {
    const std::string eol = eolString();
    std::string out;
    out.reserve(text.size() + 16);
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (ch == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
            out += eol;
        } else if (ch == '\n') {
            out += eol;
        } else {
            out += ch;
        }
    }
    return out;
}

std::string EditorViewport::textSnapshot() const {
    if (!document_) return {};
    return document_->buffer().text();
}

IDWriteTextLayout* EditorViewport::layoutForLine(Size line, float width) {
    if (!document_ || context_.d2d == nullptr || context_.fonts == nullptr) return nullptr;
    auto& entry = lineLayouts_[line];
    const std::uint64_t revision = document_->revision();
    if (entry.layout && entry.revision == revision && entry.themeGeneration == themeGeneration_ &&
        std::fabs(entry.width - width) < 0.5f) {
        return entry.layout.Get();
    }
    std::string text = document_->lineText(line);
    if (text.size() > kMaxLongLineRender * 4) {
        // Long-line protection (SB-D03): render a truncated window of the line.
        text.resize(kMaxLongLineRender * 4);
    }
    const std::wstring wide = ToWide(text);
    ::Microsoft::WRL::ComPtr<IDWriteTextLayout> created;
    if (FAILED(context_.d2d->createTextLayout(wide, context_.fonts->editor(), width,
                                              created.GetAddressOf()))) {
        return nullptr;
    }
    created->SetWordWrapping(settings_.wordWrap ? DWRITE_WORD_WRAPPING_WRAP
                                                : DWRITE_WORD_WRAPPING_NO_WRAP);
    LineLayout newEntry;
    newEntry.layout = created;
    newEntry.revision = revision;
    newEntry.themeGeneration = themeGeneration_;
    newEntry.width = width;
    if (lineLayouts_.size() >= 1024) lineLayouts_.clear();
    LineLayout& inserted = lineLayouts_[line];
    inserted = std::move(newEntry);
    return inserted.layout.Get();
}

float EditorViewport::columnX(Size line, Size byteColumn) {
    IDWriteTextLayout* layout =
        layoutForLine(line, settings_.wordWrap ? textAreaWidth() : 1.0e6f);
    if (layout == nullptr) return 0.0f;
    const std::string text = lineText(line);
    Size clamped = std::min(byteColumn, text.size());
    const Size utf16 = Utf8ColumnToUtf16Column(text, clamped);
    FLOAT x = 0.0f;
    FLOAT y = 0.0f;
    DWRITE_HIT_TEST_METRICS metrics{};
    const BOOL trailing = utf16 >= Utf16Length(text) ? TRUE : FALSE;
    if (SUCCEEDED(layout->HitTestTextPosition(static_cast<UINT32>(utf16), trailing, &x, &y,
                                              &metrics))) {
        return x;
    }
    return 0.0f;
}

Size EditorViewport::columnAtX(Size line, float x) {
    IDWriteTextLayout* layout =
        layoutForLine(line, settings_.wordWrap ? textAreaWidth() : 1.0e6f);
    if (layout == nullptr) return 0;
    BOOL trailing = FALSE;
    BOOL inside = FALSE;
    DWRITE_HIT_TEST_METRICS metrics{};
    if (FAILED(layout->HitTestPoint(x, 1.0f, &trailing, &inside, &metrics))) return 0;
    Size utf16 = metrics.textPosition;
    if (trailing) utf16 += metrics.length;
    const std::string text = lineText(line);
    return Utf16ColumnToUtf8Column(text, std::min(utf16, Utf16Length(text)));
}

int EditorViewport::visibleFirstLine() const {
    if (lineHeight_ <= 0.0f) return 0;
    const float relative = std::max(0.0f, scrollY_ - kTextPaddingTop);
    const int visual = static_cast<int>(std::floor(relative / lineHeight_));
    Size segment = 0;
    const Size line = logicalLineForVisual(static_cast<Size>(std::max(0, visual)), &segment);
    return static_cast<int>(line);
}

int EditorViewport::visibleLineCount() const {
    if (lineHeight_ <= 0.0f) return 1;
    return static_cast<int>(std::ceil((bounds_.height() - kTextPaddingTop) / lineHeight_)) + 1;
}

void EditorViewport::clampScroll() {
    const float maxY = std::max(0.0f, contentHeight() - bounds_.height());
    scrollY_ = std::clamp(scrollY_, 0.0f, maxY);
    const float maxX = settings_.wordWrap ? 0.0f : std::max(0.0f, maxContentWidth() - textAreaWidth());
    scrollX_ = std::clamp(scrollX_, 0.0f, maxX);
}

// ---------------------------------------------------------------- rendering

void EditorViewport::paint(D2DContext& ctx) {
    if (bounds_.empty() || context_.fonts == nullptr || context_.theme == nullptr) return;
    ensureMetrics();
    const Theme& theme = context_.theme->theme();
    if (context_.theme->generation() != themeGeneration_) {
        themeGeneration_ = context_.theme->generation();
        lineLayouts_.clear();
    }
    ctx.pushClip(bounds_);
    ctx.fillRect(bounds_, theme.code.editorBackground);
    if (!document_) {
        ctx.drawText("没有打开的文档", context_.fonts->ui(),
                     bounds_, theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_CENTER,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        ctx.popClip();
        return;
    }

    if (analyzer_ != nullptr) {
        const int first = visibleFirstLine();
        analyzer_->setViewport(static_cast<Size>(std::max(0, first)),
                               static_cast<Size>(std::max(0, first + visibleLineCount() + 2)));
        analyzer_->analyze();
    }
    diagnostics_.clear();
    if (context_.diagnosticsProvider) diagnostics_ = context_.diagnosticsProvider();
    std::sort(diagnostics_.begin(), diagnostics_.end(), [](const Diagnostic& a, const Diagnostic& b) {
        if (a.range.start.line != b.range.start.line) return a.range.start.line < b.range.start.line;
        return a.range.start.column < b.range.start.column;
    });

    drawCurrentLine(ctx);
    drawGutter(ctx);
    ctx.pushClip(RectF{bounds_.left + gutterWidth_, bounds_.top,
                       bounds_.right - scrollbarInset(), bounds_.bottom - scrollbarInset()});
    drawSelection(ctx);
    drawSearchHighlights(ctx);
    drawIndentGuides(ctx);
    drawTextLines(ctx);
    drawBracketMatch(ctx);
    drawSquiggles(ctx);
    drawCaret(ctx);
    drawImeComposition(ctx);
    ctx.popClip();
    drawScrollbars(ctx);
    drawDiagnosticCard(ctx);
    ctx.popClip();
}

void EditorViewport::drawCurrentLine(D2DContext& ctx) {
    if (!settings_.highlightCurrentLine || !focused_) return;
    const Theme& theme = context_.theme->theme();
    const Size line = caret_.position.line;
    const float top = bounds_.top + lineTop(line) - scrollY_;
    if (top > bounds_.bottom || top + lineHeight_ < bounds_.top) return;
    ctx.fillRect(RectF::FromXYWH(bounds_.left + gutterWidth_, top, bounds_.width() - gutterWidth_,
                                 lineHeight_),
                 theme.code.currentLineBackground);
}

void EditorViewport::drawGutter(D2DContext& ctx) {
    if (gutterWidth_ <= 0.0f) return;
    const Theme& theme = context_.theme->theme();
    const RectF gutter{bounds_.left, bounds_.top, bounds_.left + gutterWidth_, bounds_.bottom};
    ctx.fillRect(gutter, theme.code.gutterBackground);
    ctx.pushClip(gutter);
    const Size currentLine = caret_.position.line;
    const int first = visibleFirstLine();
    const int count = visibleLineCount() + 2;
    for (int i = 0; i < count; ++i) {
        const Size line = static_cast<Size>(first + i);
        if (line >= lineCountCache_) break;
        const float top = bounds_.top + lineTop(line) - scrollY_;
        if (top > bounds_.bottom) break;
        if (top + lineHeight_ < bounds_.top) continue;
        wchar_t buffer[32]{};
        std::swprintf(buffer, 32, L"%zu", line + 1);
        const bool active = line == currentLine;
        if (active) {
            // Current line number highlight: accent bar + subtle row tint.
            ctx.fillRect(RectF::FromXYWH(bounds_.left, top, 2.5f, lineHeight_), theme.accent);
            ctx.fillRect(RectF::FromXYWH(bounds_.left, top, gutterWidth_, lineHeight_),
                         WithAlpha(theme.code.currentLineBackground, 0.8f));
        }
        const bool foldHovered = hoverFoldLine_ == static_cast<int>(line) && hasFoldAt(line);
        if (foldHovered) drawFoldArrow(ctx, line, top);
        // R1.1 / UI-DEF-01: RectF is {left, top, right, bottom}; the old code
        // passed a *height* as `bottom`, producing a negative-height rectangle for
        // every line below y=20 (line numbers were fully clipped).
        const RectF textRect = RectF::FromXYWH(bounds_.left, top,
                                               gutterWidth_ - kGutterPadding, lineHeight_);
        ctx.drawText(std::wstring_view(buffer), context_.fonts->uiSmall(), textRect,
                     active ? theme.code.gutterActiveForeground : theme.code.gutterForeground,
                     DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
        if (!diagnostics_.empty()) {
            for (const auto& diagnostic : diagnostics_) {
                if (diagnostic.range.start.line != line) continue;
                const D2D1_COLOR_F color = diagnostic.severity == Severity::Error
                                               ? theme.badgeError
                                               : theme.badgeWarning;
                ctx.fillCircle(
                    {bounds_.left + (foldHovered ? 15.0f : 4.0f), top + lineHeight_ * 0.5f},
                    2.5f, color);
                break;
            }
        }
    }
    ctx.popClip();
    ctx.drawLine({bounds_.left + gutterWidth_ - 0.5f, bounds_.top},
                 {bounds_.left + gutterWidth_ - 0.5f, bounds_.bottom}, theme.panelBorder, 1.0f);
}

void EditorViewport::drawSelection(D2DContext& ctx) {
    if (!caret_.hasSelection()) return;
    const Theme& theme = context_.theme->theme();
    const Range selection = caret_.range();
    const int first = visibleFirstLine();
    const int count = visibleLineCount() + 2;
    const D2D1_COLOR_F color = focused_ ? theme.code.selectionBackground
                                        : theme.code.selectionInactiveBackground;
    for (int i = 0; i < count; ++i) {
        const Size line = static_cast<Size>(first + i);
        if (line >= lineCountCache_) break;
        if (line < selection.start.line || line > selection.end.line) continue;
        const std::string text = lineText(line);
        Size startColumn = 0;
        Size endColumn = text.size();
        if (line == selection.start.line) startColumn = std::min(selection.start.column, text.size());
        if (line == selection.end.line) endColumn = std::min(selection.end.column, text.size());
        if (line == selection.end.line && endColumn < startColumn) endColumn = startColumn;
        const float lineTopY = bounds_.top + lineTop(line) - scrollY_;
        IDWriteTextLayout* layout = layoutForLine(
            line, settings_.wordWrap ? textAreaWidth() : 1.0e6f);
        if (layout == nullptr) continue;
        FLOAT xStart = 0.0f, yStart = 0.0f, xEnd = 0.0f, yEnd = 0.0f;
        DWRITE_HIT_TEST_METRICS m1{}, m2{};
        const Size utf16Start = Utf8ColumnToUtf16Column(text, startColumn);
        const Size utf16End = Utf8ColumnToUtf16Column(text, endColumn);
        layout->HitTestTextPosition(static_cast<UINT32>(utf16Start), FALSE, &xStart, &yStart, &m1);
        layout->HitTestTextPosition(static_cast<UINT32>(utf16End),
                                    utf16End >= Utf16Length(text) ? TRUE : FALSE, &xEnd, &yEnd,
                                    &m2);
        const float baseX = bounds_.left + gutterWidth_ - scrollX_;
        const float rowTop1 = lineTopY + yStart;
        const float rowTop2 = lineTopY + yEnd;
        if (std::fabs(yStart - yEnd) < 0.5f) {
            ctx.fillRect(RectF::FromXYWH(baseX + std::min(xStart, xEnd), rowTop1,
                                         std::fabs(xEnd - xStart), lineHeight_),
                         color);
        } else {
            ctx.fillRect(RectF::FromXYWH(baseX + xStart, rowTop1, textAreaWidth() - xStart,
                                         lineHeight_),
                         color);
            for (float y = rowTop1 + lineHeight_; y < rowTop2 - 0.5f; y += lineHeight_) {
                ctx.fillRect(RectF::FromXYWH(baseX, y, textAreaWidth(), lineHeight_), color);
            }
            ctx.fillRect(RectF::FromXYWH(baseX, rowTop2, xEnd, lineHeight_), color);
        }
    }
}

void EditorViewport::drawSearchHighlights(D2DContext& ctx) {
    if (searchMatches_.empty()) return;
    const Theme& theme = context_.theme->theme();
    const int first = visibleFirstLine();
    const int count = visibleLineCount() + 2;
    const Size firstLine = static_cast<Size>(std::max(0, first));
    const Size lastLine = firstLine + static_cast<Size>(count);
    for (const auto& match : searchMatches_) {
        if (match.position.line < firstLine || match.position.line >= lastLine) continue;
        const bool current = match.offset == currentSearchOffset_;
        const float x = bounds_.left + gutterWidth_ - scrollX_ + columnX(match.position.line,
                                                                        match.position.column);
        const std::string text = lineText(match.position.line);
        const Size endColumn = std::min(text.size(), match.position.column + match.length);
        const float x2 = bounds_.left + gutterWidth_ - scrollX_ +
                         columnX(match.position.line, endColumn);
        const float top = bounds_.top + lineTop(match.position.line) - scrollY_;
        const float height = lineHeight_;
        const RectF rect = RectF::FromXYWH(x, top, std::max(4.0f, x2 - x), height);
        ctx.fillRect(rect, current ? theme.code.findCurrentMatchBackground
                                   : theme.code.findMatchBackground);
    }
}

void EditorViewport::drawIndentGuides(D2DContext& ctx) {
    if (!settings_.showIndentGuides) return;
    const Theme& theme = context_.theme->theme();
    const int first = visibleFirstLine();
    const int count = visibleLineCount() + 2;
    const float baseX = bounds_.left + gutterWidth_ - scrollX_;
    for (int i = 0; i < count; ++i) {
        const Size line = static_cast<Size>(first + i);
        if (line >= lineCountCache_) break;
        const std::string text = lineText(line);
        if (text.empty()) continue;
        Size columns = 0;
        for (const char ch : text) {
            if (ch == ' ') {
                ++columns;
            } else if (ch == '\t') {
                columns += static_cast<Size>(std::max(1, settings_.tabSize));
            } else {
                break;
            }
        }
        if (columns == 0) continue;
        const float top = bounds_.top + lineTop(line) - scrollY_;
        for (Size column = static_cast<Size>(settings_.tabSize); column < columns;
             column += static_cast<Size>(std::max(1, settings_.tabSize))) {
            const float x = baseX + static_cast<float>(column) * charWidth_;
            ctx.drawLine({x, top + 2.0f}, {x, top + lineHeight_ - 2.0f}, theme.code.indentGuide,
                         1.0f);
        }
    }
}

void EditorViewport::drawTextLines(D2DContext& ctx) {
    const Theme& theme = context_.theme->theme();
    const auto* analysis = analyzer_ != nullptr ? &analyzer_->lastResult() : nullptr;
    const int first = visibleFirstLine();
    const int count = visibleLineCount() + 2;
    const float baseX = bounds_.left + gutterWidth_ - scrollX_;
    Size lastLogical = static_cast<Size>(-1);
    for (int i = 0; i < count; ++i) {
        const Size visual = static_cast<Size>(first + i);
        Size segment = 0;
        const Size line = logicalLineForVisual(visual, &segment);
        if (line != 0 && line == lastLogical) continue;
        lastLogical = line;
        // In wrap mode, draw the logical line only once, when its first visual
        // segment enters the viewport.
        if (settings_.wordWrap && !wrapStarts_.empty() && wrapStarts_[line] != visual &&
            visual != static_cast<Size>(first)) {
            continue;
        }
        const float top = bounds_.top + lineTop(line) - scrollY_;
        if (top > bounds_.bottom) break;
        if (top + lineHeight_ * 4.0f < bounds_.top) continue;
        const float width =
            settings_.wordWrap ? textAreaWidth() : 1.0e6f;
        IDWriteTextLayout* layout = layoutForLine(line, width);
        if (layout == nullptr) continue;
        std::string rawText = lineText(line);
        if (rawText.size() > kMaxLongLineRender * 4) rawText.resize(kMaxLongLineRender * 4);
        const std::wstring wide = ToWide(rawText);
        const UINT32 textLength = static_cast<UINT32>(wide.size());
        // Default drawing effect for the whole line.
        layout->SetDrawingEffect(context_.d2d->brush(theme.code.editorForeground),
                                 DWRITE_TEXT_RANGE{0, textLength});
        if (analysis != nullptr && analysis->treeSitterAvailable) {
            for (const auto& span : analysis->highlights) {
                if (span.line != line) continue;
                const Size startUtf16 = Utf8ColumnToUtf16Column(rawText, std::min(span.startColumn,
                                                                                  rawText.size()));
                const Size endUtf16 = Utf8ColumnToUtf16Column(rawText, std::min(span.endColumn,
                                                                                rawText.size()));
                if (endUtf16 <= startUtf16) continue;
                const std::size_t style = static_cast<std::size_t>(span.style);
                if (style >= static_cast<std::size_t>(StyleId::Count)) continue;
                layout->SetDrawingEffect(
                    context_.d2d->brush(theme.code.syntax[style]),
                    DWRITE_TEXT_RANGE{static_cast<UINT32>(startUtf16),
                                      static_cast<UINT32>(endUtf16 - startUtf16)});
            }
        }
        ctx.drawTextLayout(layout, PointF{baseX, top}, theme.code.editorForeground);
        if (settings_.showWhitespace && !rawText.empty() && rawText.size() < 4000) {
            // Render whitespace markers (dots for spaces, arrows for tabs).
            const D2D1_COLOR_F markerColor = WithAlpha(theme.code.editorForeground, 0.35f);
            for (std::size_t c = 0; c < rawText.size(); ++c) {
                const char ch = rawText[c];
                if (!IsWhitespaceAscii(ch)) continue;
                const float x = baseX + columnX(line, c);
                if (ch == ' ') {
                    ctx.fillCircle({x + charWidth_ * 0.5f, top + lineHeight_ * 0.5f}, 1.0f,
                                   markerColor);
                } else {
                    ctx.drawLine({x + 1.0f, top + lineHeight_ * 0.5f},
                                 {x + charWidth_ - 2.0f, top + lineHeight_ * 0.5f}, markerColor,
                                 1.0f);
                }
            }
        }
    }
}

void EditorViewport::drawBracketMatch(D2DContext& ctx) {
    if (!settings_.highlightMatchingBrackets || analyzer_ == nullptr || !document_) return;
    const auto& pairs = analyzer_->lastResult().matchingBrackets;
    if (pairs.empty()) return;
    const Size caretOffsetNow = caretOffset();
    const Size probe[2] = {caretOffsetNow, caretOffsetNow > 0 ? caretOffsetNow - 1 : 0};
    Size target = static_cast<Size>(-1);
    for (const auto& pair : pairs) {
        if (pair.first == probe[0] || pair.second == probe[0]) {
            target = pair.first == probe[0] ? pair.second : pair.first;
            break;
        }
        if (pair.first == probe[1] && caretOffsetNow > 0) {
            target = pair.second;
            break;
        }
        if (pair.second == probe[1] && caretOffsetNow > 0) {
            target = pair.first;
            break;
        }
    }
    if (target == static_cast<Size>(-1)) return;
    const Theme& theme = context_.theme->theme();
    const auto drawAt = [&](Size offset) {
        if (offset >= document_->length()) return;
        const Position position = document_->buffer().positionAt(offset);
        if (position.line < static_cast<Size>(std::max(0, visibleFirstLine())) ||
            position.line > static_cast<Size>(visibleFirstLine() + visibleLineCount() + 1)) {
            return;
        }
        const float x = bounds_.left + gutterWidth_ - scrollX_ +
                        columnX(position.line, position.column);
        const float top = bounds_.top + lineTop(position.line) - scrollY_;
        ctx.strokeRect(RectF::FromXYWH(x - 1.0f, top + 1.0f, charWidth_ + 2.0f,
                                       lineHeight_ - 2.0f),
                       theme.code.bracketMatchBackground, 1.5f);
    };
    drawAt(target);
    if (caretOffsetNow < document_->length()) {
        const Position current = document_->buffer().positionAt(caretOffsetNow);
        const float x = bounds_.left + gutterWidth_ - scrollX_ +
                        columnX(current.line, current.column);
        const float top = bounds_.top + lineTop(current.line) - scrollY_;
        ctx.strokeRect(RectF::FromXYWH(x - 1.0f, top + 1.0f, charWidth_ + 2.0f,
                                       lineHeight_ - 2.0f),
                       theme.code.bracketMatchBackground, 1.5f);
    }
}

void EditorViewport::drawSquiggles(D2DContext& ctx) {
    const Theme& theme = context_.theme->theme();
    const int first = visibleFirstLine();
    const int count = visibleLineCount() + 2;
    for (const auto& diagnostic : diagnostics_) {
        if (diagnostic.range.start.line < static_cast<Size>(first) ||
            diagnostic.range.start.line >= static_cast<Size>(first + count)) {
            continue;
        }
        const Size line = diagnostic.range.start.line;
        const std::string text = lineText(line);
        const Size startColumn = std::min(diagnostic.range.start.column, text.size());
        const Size endColumn = diagnostic.range.end.line == line
                                   ? std::min(diagnostic.range.end.column, text.size())
                                   : text.size();
        const float baseX = bounds_.left + gutterWidth_ - scrollX_;
        const float x1 = baseX + columnX(line, startColumn);
        const float x2 = baseX + columnX(line, std::max(startColumn, endColumn));
        const float y = bounds_.top + lineTop(line) - scrollY_ + lineHeight_ - kSquiggleHeight;
        if (y < bounds_.top || y > bounds_.bottom) continue;
        const D2D1_COLOR_F color = diagnostic.severity == Severity::Error
                                       ? theme.squiggleError
                                       : (diagnostic.severity == Severity::Warning
                                              ? theme.squiggleWarning
                                              : theme.info);
        const float width = std::min(std::max(6.0f, x2 - x1), 2000.0f);
        // Anti-aliased sine wave: a main wave plus a lighter phase-shifted echo
        // removes the stair-step look of the previous hard zig-zag.
        constexpr float kWavelength = 8.0f;
        constexpr float kAmplitude = 1.4f;
        constexpr float kStep = 2.0f;
        const int segments = std::clamp(static_cast<int>(width / kStep) + 1, 2, 2000);
        PointF previousMain{x1, y};
        PointF previousEcho{x1, y + 0.9f};
        for (int i = 1; i <= segments; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(segments);
            const float x = x1 + width * t;
            const float phase = (x - x1) / kWavelength * 6.2831853f;
            const PointF main{x, y + std::sin(phase) * kAmplitude};
            const PointF echoPoint{x, y + 0.9f + std::sin(phase + 1.9f) * (kAmplitude * 0.6f)};
            ctx.drawLine(previousMain, main, color, 1.35f);
            ctx.drawLine(previousEcho, echoPoint, WithAlpha(color, 0.45f), 1.0f);
            previousMain = main;
            previousEcho = echoPoint;
        }
    }
}

void EditorViewport::drawCaret(D2DContext& ctx) {
    if (!focused_ || !caretVisible_ || composing_) return;
    const Theme& theme = context_.theme->theme();
    const RectF rect = caretRect();
    if (rect.top < bounds_.top || rect.top > bounds_.bottom) return;
    const float width = std::max(1.25f, charWidth_ * 0.12f);
    ctx.fillRect(RectF::FromXYWH(rect.left, rect.top, width, lineHeight_), theme.code.caret);
}

void EditorViewport::drawImeComposition(D2DContext& ctx) {
    if (!composing_ || compositionText_.empty() || context_.fonts == nullptr) return;
    const Theme& theme = context_.theme->theme();
    const RectF caret = caretRect();
    const float x = caret.left;
    const float top = caret.top;
    const std::wstring text = compositionText_;
    ctx.drawText(text, context_.fonts->editor(),
                 RectF::FromXYWH(x, top, std::max(40.0f, textAreaWidth()), lineHeight_),
                 theme.code.editorForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    const float width = context_.fonts->measureWidth(text, context_.fonts->editor());
    ctx.drawLine({x, top + lineHeight_ - 1.0f}, {x + width + 2.0f, top + lineHeight_ - 1.0f},
                 theme.code.imeUnderline, 1.0f);
}

RectF EditorViewport::verticalScrollbarRect() const {
    return RectF::FromXYWH(bounds_.right - scrollbarInset(), bounds_.top, kScrollbarSize,
                           bounds_.height() - scrollbarInset());
}

RectF EditorViewport::horizontalScrollbarRect() const {
    return RectF::FromXYWH(bounds_.left + gutterWidth_, bounds_.bottom - scrollbarInset(),
                           bounds_.width() - gutterWidth_ - scrollbarInset(), kScrollbarSize);
}

void EditorViewport::drawScrollbars(D2DContext& ctx) {
    const Theme& theme = context_.theme->theme();
    const float totalHeight = contentHeight();
    const float totalWidth = settings_.wordWrap ? 0.0f : maxContentWidth();
    const bool revealTick = ::GetTickCount64() - scrollbarRevealTick_ < 900;
    const bool verticalActive = hoverVerticalScrollbar_ || revealTick;
    const bool horizontalActive = hoverHorizontalScrollbar_ || revealTick;
    const bool verticalScrollable = totalHeight > bounds_.height() + 1.0f;
    const bool horizontalScrollable =
        !settings_.wordWrap && totalWidth > textAreaWidth() + 1.0f;

    if (overlayScrollbars_) {
        // Overlay mode: a 4 DIP translucent thumb that expands to 10 DIP while
        // hovered / scrolled and never reserves text width (GUI-UX-01).
        if (verticalScrollable) {
            const float thickness = verticalActive ? 10.0f : 4.0f;
            const float trackTop = bounds_.top + 2.0f;
            const float trackHeight = bounds_.height() - 4.0f;
            const float thumbHeight = std::max(24.0f, trackHeight * (bounds_.height() / totalHeight));
            const float maxScroll = std::max(1.0f, totalHeight - bounds_.height());
            const float thumbTop =
                trackTop + (trackHeight - thumbHeight) *
                               std::clamp(scrollY_ / maxScroll, 0.0f, 1.0f);
            if (verticalActive) {
                ctx.fillRoundedRect(
                    RectF::FromXYWH(bounds_.right - thickness - 3.0f, trackTop, thickness,
                                    trackHeight),
                    thickness * 0.5f, WithAlpha(theme.scrollbarTrack, 0.35f));
            }
            ctx.fillRoundedRect(
                RectF::FromXYWH(bounds_.right - thickness - 3.0f, thumbTop, thickness, thumbHeight),
                thickness * 0.5f,
                WithAlpha(theme.scrollbarThumb, verticalActive ? 0.95f : 0.45f));
        }
        if (horizontalScrollable) {
            const float thickness = horizontalActive ? 10.0f : 4.0f;
            const float trackLeft = bounds_.left + gutterWidth_ + 2.0f;
            const float trackWidth = bounds_.width() - gutterWidth_ - 4.0f;
            const float thumbWidth = std::max(24.0f, trackWidth * (textAreaWidth() / totalWidth));
            const float maxScroll = std::max(1.0f, totalWidth - textAreaWidth());
            const float thumbLeft =
                trackLeft + (trackWidth - thumbWidth) * std::clamp(scrollX_ / maxScroll, 0.0f, 1.0f);
            if (horizontalActive) {
                ctx.fillRoundedRect(
                    RectF::FromXYWH(trackLeft, bounds_.bottom - thickness - 3.0f, trackWidth,
                                    thickness),
                    thickness * 0.5f, WithAlpha(theme.scrollbarTrack, 0.35f));
            }
            ctx.fillRoundedRect(
                RectF::FromXYWH(thumbLeft, bounds_.bottom - thickness - 3.0f, thumbWidth,
                                thickness),
                thickness * 0.5f,
                WithAlpha(theme.scrollbarThumb, horizontalActive ? 0.95f : 0.45f));
        }
        return;
    }

    // Classic always-on 12 DIP scrollbars (editor.overlayScrollbars = false).
    if (verticalScrollable) {
        const float trackX = bounds_.right - kScrollbarSize;
        const float trackTop = bounds_.top;
        const float trackHeight = bounds_.height() - kScrollbarSize;
        const float thumbHeight = std::max(24.0f, trackHeight * (bounds_.height() / totalHeight));
        const float maxScroll = std::max(1.0f, totalHeight - bounds_.height());
        const float thumbTop =
            trackTop + (trackHeight - thumbHeight) * std::clamp(scrollY_ / maxScroll, 0.0f, 1.0f);
        ctx.fillRect(RectF::FromXYWH(trackX, trackTop, kScrollbarSize, trackHeight),
                     WithAlpha(theme.scrollbarTrack, 0.55f));
        ctx.fillRoundedRect(
            RectF::FromXYWH(trackX + 2.0f, thumbTop, kScrollbarSize - 4.0f, thumbHeight), 3.0f,
            theme.scrollbarThumb);
    }
    if (horizontalScrollable) {
        const float trackY = bounds_.bottom - kScrollbarSize;
        const float trackLeft = bounds_.left + gutterWidth_;
        const float trackWidth = bounds_.width() - gutterWidth_ - kScrollbarSize;
        const float thumbWidth = std::max(24.0f, trackWidth * (textAreaWidth() / totalWidth));
        const float maxScroll = std::max(1.0f, totalWidth - textAreaWidth());
        const float thumbLeft =
            trackLeft + (trackWidth - thumbWidth) * std::clamp(scrollX_ / maxScroll, 0.0f, 1.0f);
        ctx.fillRect(RectF::FromXYWH(trackLeft, trackY, trackWidth, kScrollbarSize),
                     WithAlpha(theme.scrollbarTrack, 0.55f));
        ctx.fillRoundedRect(
            RectF::FromXYWH(thumbLeft, trackY + 2.0f, thumbWidth, kScrollbarSize - 4.0f), 3.0f,
            theme.scrollbarThumb);
    }
}

bool EditorViewport::hasFoldAt(Size line) const {
    if (analyzer_ == nullptr) return false;
    const AnalysisResult& result = analyzer_->lastResult();
    for (const auto& fold : result.folds) {
        if (fold.startLine == line && fold.endLine > fold.startLine) return true;
    }
    return false;
}

void EditorViewport::drawFoldArrow(D2DContext& ctx, Size line, float top) {
    const Theme& theme = context_.theme->theme();
    const float centerY = top + lineHeight_ * 0.5f;
    const float x = bounds_.left + 4.0f;
    const float half = 4.0f;
    ctx.drawLine({x, centerY - 2.0f}, {x + half, centerY + 1.5f}, theme.panelMutedForeground,
                 1.4f);
    ctx.drawLine({x + half, centerY + 1.5f}, {x + half * 2.0f, centerY - 2.0f},
                 theme.panelMutedForeground, 1.4f);
    (void)line;
}

int EditorViewport::diagnosticAt(PointF point) const {
    if (diagnostics_.empty() || !document_) return -1;
    const Position position = const_cast<EditorViewport*>(this)->positionAt(point);
    for (std::size_t i = 0; i < diagnostics_.size(); ++i) {
        if (diagnostics_[i].range.start.line != position.line) continue;
        return static_cast<int>(i);
    }
    return -1;
}

bool EditorViewport::handleMouseHover(PointF point) {
    const bool previousV = hoverVerticalScrollbar_;
    const bool previousH = hoverHorizontalScrollbar_;
    const int previousDiagnostic = hoverDiagnostic_;
    const int previousFold = hoverFoldLine_;
    const bool previousQuickFixHovered = quickFixHovered_;
    hoverVerticalScrollbar_ = false;
    hoverHorizontalScrollbar_ = false;
    hoverDiagnostic_ = -1;
    hoverFoldLine_ = -1;
    quickFixHovered_ = false;
    if (document_ != nullptr && bounds_.contains(point)) {
        const bool verticalScrollable = contentHeight() > bounds_.height() + 1.0f;
        const bool horizontalScrollable =
            !settings_.wordWrap && maxContentWidth() > textAreaWidth() + 1.0f;
        if (verticalScrollable && point.x >= bounds_.right - 12.0f &&
            point.y < bounds_.bottom - scrollbarInset()) {
            hoverVerticalScrollbar_ = true;
        } else if (horizontalScrollable && point.y >= bounds_.bottom - 12.0f &&
                   point.x >= bounds_.left + gutterWidth_) {
            hoverHorizontalScrollbar_ = true;
        }
        if (!hoverVerticalScrollbar_ && !hoverHorizontalScrollbar_) {
            const Position position = positionAt(point);
            if (point.x < bounds_.left + gutterWidth_) {
                hoverFoldLine_ = hasFoldAt(position.line) ? static_cast<int>(position.line) : -1;
            }
            const float lineTopPx = bounds_.top + lineTop(position.line) - scrollY_;
            // Hover band over the squiggle at the bottom of the rendered line.
            if (point.y > lineTopPx + lineHeight_ - 10.0f &&
                point.y < lineTopPx + lineHeight_ + 2.0f) {
                hoverDiagnostic_ = diagnosticAt(point);
            }
        }
        if (hoverDiagnostic_ >= 0 && !quickFixButtonRect_.empty() &&
            quickFixButtonRect_.contains(point)) {
            quickFixHovered_ = true;
        }
    }
    return hoverVerticalScrollbar_ != previousV || hoverHorizontalScrollbar_ != previousH ||
           hoverDiagnostic_ != previousDiagnostic || hoverFoldLine_ != previousFold ||
           quickFixHovered_ != previousQuickFixHovered;
}

void EditorViewport::drawDiagnosticCard(D2DContext& ctx) {
    quickFixButtonRect_ = {};
    if (hoverDiagnostic_ < 0 || readOnly_) return;
    if (hoverDiagnostic_ >= static_cast<int>(diagnostics_.size())) return;
    if (!document_ || !focused_) return;
    const Diagnostic& diagnostic = diagnostics_[static_cast<std::size_t>(hoverDiagnostic_)];
    const Theme& theme = context_.theme->theme();
    const bool error = diagnostic.severity == Severity::Error;
    const D2D1_COLOR_F accent = error ? theme.badgeError
                                      : (diagnostic.severity == Severity::Warning
                                             ? theme.badgeWarning
                                             : theme.info);
    const float cardWidth = std::min(360.0f, std::max(240.0f, bounds_.width() - 60.0f));
    const float padding = 12.0f;
    const float messageWidth = cardWidth - padding * 2.0f;
    const float messageHeight =
        std::min(72.0f, ctx.measureText(diagnostic.message, context_.fonts->uiSmall(),
                                        messageWidth, true)
                            .height);
    const float cardHeight = padding + 22.0f + messageHeight + 34.0f;
    const float lineTopPx = bounds_.top + lineTop(diagnostic.range.start.line) - scrollY_;
    float cardLeft = bounds_.right - cardWidth - 20.0f;
    if (cardLeft < bounds_.left + 8.0f) cardLeft = bounds_.left + 8.0f;
    float cardTop = lineTopPx + lineHeight_ + 8.0f;
    if (cardTop + cardHeight > bounds_.bottom - 8.0f) {
        cardTop = lineTopPx - cardHeight - 8.0f;
    }
    cardTop = std::clamp(cardTop, bounds_.top + 8.0f,
                         std::max(bounds_.top + 8.0f, bounds_.bottom - cardHeight - 8.0f));
    const RectF card = RectF::FromXYWH(cardLeft, cardTop, cardWidth, cardHeight);
    // Shadow + elevated surface so the card never visually merges with code.
    ctx.fillRoundedRect(card.offset(2.0f, 3.0f), 8.0f, theme.popupShadow);
    ctx.fillRoundedRect(card, 8.0f, theme.surfaceElevated);
    ctx.strokeRoundedRect(card, 8.0f, theme.popupBorder, 1.0f);
    ctx.strokeRoundedRect(card.inset(1.0f), 7.0f, theme.strokeInnerBorder, 1.0f);
    // Severity icon + code/severity caption.
    ctx.fillCircle({card.left + padding + 5.0f, card.top + padding + 8.0f}, 4.0f, accent);
    std::string caption = error ? "错误" : (diagnostic.severity == Severity::Warning ? "警告" : "信息");
    if (!diagnostic.code.empty()) caption += " " + diagnostic.code;
    ctx.drawText(caption, context_.fonts->uiBold(),
                 RectF::FromXYWH(card.left + padding + 16.0f, card.top + padding - 2.0f,
                                 messageWidth - 16.0f, 20.0f),
                 accent, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                 false, true);
    ctx.drawText(diagnostic.message, context_.fonts->uiSmall(),
                 RectF::FromXYWH(card.left + padding, card.top + padding + 20.0f, messageWidth,
                                 messageHeight),
                 theme.popupForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                 DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true, true);
    // Footer: jump hint left, Quick Fix button right.
    const float footerTop = card.bottom - padding - 24.0f;
    ctx.drawText("单击行跳转", context_.fonts->uiSmall(),
                 RectF::FromXYWH(card.left + padding, footerTop, 90.0f, 22.0f),
                 theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    const char* quickFixLabel = "快速修复";
    const float buttonWidth =
        context_.fonts->measureWidth(quickFixLabel, context_.fonts->uiSmall()) + 22.0f;
    const RectF button =
        RectF::FromXYWH(card.right - padding - buttonWidth, footerTop, buttonWidth, 22.0f);
    const bool enabled = context_.onQuickFixRequested != nullptr;
    ctx.fillRoundedRect(button, 4.0f,
                        enabled ? (quickFixHovered_ ? WithAlpha(theme.accent, 0.28f)
                                                    : WithAlpha(theme.accent, 0.16f))
                                : WithAlpha(theme.popupMutedForeground, 0.10f));
    ctx.strokeRoundedRect(button, 4.0f, WithAlpha(theme.accent, enabled ? 0.6f : 0.2f), 1.0f);
    ctx.drawText(quickFixLabel, context_.fonts->uiSmall(), button,
                 enabled ? theme.accent : theme.popupMutedForeground,
                 DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    if (enabled) quickFixButtonRect_ = button;
}

// ---------------------------------------------------------------- geometry

Position EditorViewport::positionAt(PointF point) {
    if (!document_) return {};
    const float relativeY = scrollY_ + (point.y - contentTop());
    const float clampedY = std::max(0.0f, relativeY - kTextPaddingTop);
    Size visual = static_cast<Size>(std::floor(clampedY / lineHeight_));
    if (visual >= visualLineCount()) visual = visualLineCount() - 1;
    Size segment = 0;
    const Size line = logicalLineForVisual(visual, &segment);
    std::string text = lineText(line);
    const float localX = point.x - contentLeft() + scrollX_;
    IDWriteTextLayout* layout =
        layoutForLine(line, settings_.wordWrap ? textAreaWidth() : 1.0e6f);
    Size column = text.size();
    if (layout != nullptr) {
        const float rowOffset = static_cast<float>(segment) * lineHeight_;
        BOOL trailing = FALSE;
        BOOL inside = FALSE;
        DWRITE_HIT_TEST_METRICS metrics{};
        if (SUCCEEDED(layout->HitTestPoint(localX, rowOffset + 1.0f, &trailing, &inside,
                                           &metrics))) {
            Size utf16 = metrics.textPosition;
            if (trailing) utf16 += metrics.length;
            column = Utf16ColumnToUtf8Column(text, std::min(utf16, Utf16Length(text)));
        }
    }
    return Position{line, column};
}

Size EditorViewport::offsetAt(PointF point) {
    if (!document_) return 0;
    const Position position = positionAt(point);
    return document_->buffer().offsetAt(position);
}

Size EditorViewport::caretOffset() const {
    if (!document_) return 0;
    return document_->buffer().offsetAt(caret_.position);
}

RectF EditorViewport::caretRect() {
    if (!document_) return {};
    const float x = bounds_.left + gutterWidth_ - scrollX_ +
                    columnX(caret_.position.line, caret_.position.column);
    IDWriteTextLayout* layout =
        layoutForLine(caret_.position.line, settings_.wordWrap ? textAreaWidth() : 1.0e6f);
    float yOffset = 0.0f;
    if (layout != nullptr) {
        const std::string text = lineText(caret_.position.line);
        const Size utf16 =
            Utf8ColumnToUtf16Column(text, std::min(caret_.position.column, text.size()));
        FLOAT xIgnore = 0.0f;
        DWRITE_HIT_TEST_METRICS metrics{};
        if (SUCCEEDED(layout->HitTestTextPosition(static_cast<UINT32>(utf16), FALSE, &xIgnore,
                                                  &yOffset, &metrics))) {
            yOffset = metrics.top;
        }
    }
    const float y = bounds_.top + lineTop(caret_.position.line) - scrollY_ + yOffset;
    return RectF::FromXYWH(x, y, 1.5f, lineHeight_);
}

void EditorViewport::setCaret(const Caret& caret) {
    if (!document_) {
        caret_ = caret;
        return;
    }
    const Size count = std::max<Size>(1, document_->lineCount());
    Caret copy = caret;
    copy.position.line = std::min(copy.position.line, count - 1);
    copy.anchor.line = std::min(copy.anchor.line, count - 1);
    const Size lineLength = lineText(copy.position.line).size();
    copy.position.column = std::min(copy.position.column, lineLength);
    const Size anchorLength = lineText(copy.anchor.line).size();
    copy.anchor.column = std::min(copy.anchor.column, anchorLength);
    caret_ = copy;
    onCaretMoved(true);
}

void EditorViewport::setCaretOffset(Size offset, bool select) {
    if (!document_) return;
    const Position position = document_->buffer().positionAt(offset);
    Caret next = caret_;
    next.position = position;
    if (!select) next.anchor = position;
    setCaret(next);
}

void EditorViewport::selectAll() {
    if (!document_) return;
    const Size count = document_->lineCount();
    const Size lastLine = count == 0 ? 0 : count - 1;
    const Size lastColumn = lineText(lastLine).size();
    Caret next;
    next.anchor = Position{0, 0};
    next.position = Position{lastLine, lastColumn};
    setCaret(next);
}

std::string EditorViewport::selectedText() const {
    if (!document_ || !caret_.hasSelection()) return {};
    const Range range = caret_.range();
    const Size start = document_->buffer().offsetAt(range.start);
    const Size end = document_->buffer().offsetAt(range.end);
    if (end <= start) return {};
    return document_->buffer().textRange(start, end - start);
}

Size EditorViewport::selectionCharacterCount() const {
    return Utf8CodePointCount(selectedText());
}

void EditorViewport::scrollToLine(Size line, bool center) {
    if (!document_) return;
    const float top = lineTop(std::min(line, lineCountCache_ - 1));
    if (center) {
        scrollY_ = top - bounds_.height() * 0.5f;
    } else {
        scrollY_ = top;
    }
    clampScroll();
    if (context_.onScrollChanged) context_.onScrollChanged();
}

void EditorViewport::revealOffset(Size offset, bool select) {
    if (!document_) return;
    const Position position = document_->buffer().positionAt(offset);
    Caret next = caret_;
    next.position = position;
    if (!select) next.anchor = position;
    setCaret(next);
    ensureCaretVisible();
    if (context_.onCaretChanged) context_.onCaretChanged();
}

void EditorViewport::gotoPosition(Position position, bool select) {
    if (!document_) return;
    const Size offset = document_->buffer().offsetAt(position);
    setCaretOffset(offset, select);
    ensureCaretVisible();
    resetCaretBlink();
}

void EditorViewport::setScrollY(float y) {
    scrollY_ = y;
    clampScroll();
    if (context_.onScrollChanged) context_.onScrollChanged();
}

void EditorViewport::ensureCaretVisible() {
    if (!document_) return;
    const RectF caret = caretRect();
    const float top = bounds_.top + kTextPaddingTop;
    const float bottom = bounds_.bottom - kScrollbarSize;
    if (caret.top < top) {
        scrollY_ -= (top - caret.top);
    } else if (caret.top + lineHeight_ > bottom) {
        scrollY_ += (caret.top + lineHeight_ - bottom);
    }
    const float left = bounds_.left + gutterWidth_ + 8.0f;
    const float right = bounds_.right - scrollbarInset() - 24.0f;
    if (caret.left < left) {
        scrollX_ = std::max(0.0f, scrollX_ - (left - caret.left));
    } else if (caret.left > right) {
        scrollX_ += (caret.left - right);
    }
    clampScroll();
    if (context_.onScrollChanged) context_.onScrollChanged();
}

void EditorViewport::onBlinkTimer() {
    if (!focused_ || composing_) return;
    caretVisible_ = !caretVisible_;
}

void EditorViewport::resetCaretBlink() { caretVisible_ = true; }

// ---------------------------------------------------------------- editing

void EditorViewport::onDocumentChanged(const DocumentChange& change) {
    textCacheDirty_ = true;
    lineLayouts_.clear();
    wrapMapDirty_ = true;
    metricsDirty_ = metricsDirty_ || document_->lineCount() != lineCountCache_;
    if (analyzer_ != nullptr) analyzer_->notifyChange(change);
    if (document_) {
        const Size count = std::max<Size>(1, document_->lineCount());
        if (caret_.position.line >= count) caret_.position.line = count - 1;
        if (caret_.anchor.line >= count) caret_.anchor.line = count - 1;
        caret_.position.column = std::min(caret_.position.column, lineText(caret_.position.line).size());
        caret_.anchor.column = std::min(caret_.anchor.column, lineText(caret_.anchor.line).size());
    }
    if (!change.undoRedo && context_.onDocumentEdited) context_.onDocumentEdited();
    if (context_.onCaretChanged) context_.onCaretChanged();
}

void EditorViewport::onCaretMoved(bool selectionChanged) {
    if (context_.onCaretChanged) context_.onCaretChanged();
    if (selectionChanged && context_.onSelectionChanged) context_.onSelectionChanged();
}

void EditorViewport::notifyEdited() {
    if (context_.onDocumentEdited) context_.onDocumentEdited();
}

void EditorViewport::applyMicroEdit(const std::vector<TextEdit>& edits,
                                    const std::optional<Caret>& caretAfter, bool coalesce) {
    if (!document_ || edits.empty()) return;
    (void)coalesce;
    document_->applyEdits(edits, true);
    if (caretAfter.has_value()) {
        setCaret(*caretAfter);
    }
    ensureCaretVisible();
    resetCaretBlink();
    notifyEdited();
}

void EditorViewport::deleteSelection() {
    if (!document_ || !caret_.hasSelection()) return;
    const Range range = caret_.range();
    const Size start = document_->buffer().offsetAt(range.start);
    const Size end = document_->buffer().offsetAt(range.end);
    Caret next;
    next.position = range.start;
    next.anchor = range.start;
    caret_ = next;
    document_->eraseRange(start, end - start, false);
    setCaret(next);
}

void EditorViewport::backspace() {
    if (!document_ || readOnly_) return;
    if (caret_.hasSelection()) {
        deleteSelection();
        return;
    }
    const Size offset = caretOffset();
    if (offset == 0) return;
    if (context_.autoFix != nullptr) {
        const std::string snapshot = document_->buffer().text();
        const auto micro = context_.autoFix->onBackspace(snapshot, offset, document_->language());
        if (micro.has_value() && !micro->edits.empty()) {
            applyMicroEdit(micro->edits, micro->caretAfter, true);
            return;
        }
    }
    const std::string snapshot = document_->buffer().text();
    const Size start = Utf8PrevCodePoint(snapshot, offset);
    Caret next = caret_;
    next.position = document_->buffer().positionAt(start);
    next.anchor = next.position;
    caret_ = next;
    document_->eraseRange(start, offset - start, true);
    setCaret(next);
    notifyEdited();
}

void EditorViewport::deleteForward() {
    if (!document_ || readOnly_) return;
    if (caret_.hasSelection()) {
        deleteSelection();
        return;
    }
    const Size offset = caretOffset();
    if (offset >= document_->length()) return;
    const std::string snapshot = document_->buffer().text();
    const Size end = Utf8NextCodePoint(snapshot, offset);
    document_->eraseRange(offset, end - offset, true);
    resetCaretBlink();
    notifyEdited();
}

void EditorViewport::insertNewLine() {
    if (!document_ || readOnly_) return;
    if (caret_.hasSelection()) deleteSelection();
    const Size offset = caretOffset();
    Caret next = caret_;
    if (context_.autoFix != nullptr && settings_.smartIndent) {
        const std::string snapshot = document_->buffer().text();
        const auto micro = context_.autoFix->onEnter(snapshot, offset, document_->language());
        if (micro.has_value() && !micro->edits.empty()) {
            applyMicroEdit(micro->edits, micro->caretAfter, false);
            return;
        }
    }
    const std::string eol = eolString();
    next.position = document_->buffer().positionAt(offset);
    next.anchor = next.position;
    caret_ = next;
    document_->insertText(offset, eol, false);
    const Size after = offset + eol.size();
    setCaretOffset(after, false);
    ensureCaretVisible();
    resetCaretBlink();
    notifyEdited();
}

std::string EditorViewport::wordAtCaret() const {
    if (!document_) return {};
    const std::string text = lineText(caret_.position.line);
    Size column = std::min(caret_.position.column, text.size());
    Size start = column;
    while (start > 0 && IsWordCodePoint(static_cast<unsigned char>(text[start - 1]))) --start;
    Size end = column;
    while (end < text.size() && IsWordCodePoint(static_cast<unsigned char>(text[end]))) ++end;
    return text.substr(start, end - start);
}

void EditorViewport::copySelection() {
    const std::string selected = selectedText();
    if (selected.empty()) return;
    std::string text = selected;
    std::string crlf;
    crlf.reserve(text.size() + 16);
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
            crlf += "\r\n";
        } else if (text[i] == '\n') {
            crlf += "\r\n";
        } else {
            crlf += text[i];
        }
    }
    copyToClipboard(Utf8ToWide(crlf));
}

void EditorViewport::cutSelection() {
    if (readOnly_) return;
    copySelection();
    deleteSelection();
    notifyEdited();
}

void EditorViewport::pasteClipboard() {
    if (!document_ || readOnly_) return;
    const std::wstring wide = readClipboard();
    if (wide.empty()) return;
    replaceSelection(Utf16ToUtf8(wide), true);
}

void EditorViewport::replaceSelection(std::string_view text, bool recordUndo) {
    if (!document_) return;
    if (caret_.hasSelection()) deleteSelection();
    const std::string converted = replaceEol(text);
    if (converted.empty()) return;
    const Size offset = caretOffset();
    document_->insertText(offset, converted, !recordUndo);
    Caret next = caret_;
    next.position = document_->buffer().positionAt(offset + converted.size());
    next.anchor = next.position;
    setCaret(next);
    ensureCaretVisible();
    resetCaretBlink();
    notifyEdited();
}

void EditorViewport::insertTextAtCaret(std::string_view text) {
    if (text.empty()) return;
    replaceSelection(text, true);
}

void EditorViewport::undo() {
    if (!document_) return;
    if (!document_->undo()) return;
    lineLayouts_.clear();
    wrapMapDirty_ = true;
    textCacheDirty_ = true;
    if (const auto restored = document_->takeRestoredCaret()) {
        caret_ = *restored;
    }
    if (analyzer_ != nullptr) analyzer_->notifyFullReload();
    if (analyzer_ != nullptr) analyzer_->setDocument(document_);
    ensureCaretVisible();
    resetCaretBlink();
    onCaretMoved(true);
    notifyEdited();
}

void EditorViewport::redo() {
    if (!document_) return;
    if (!document_->redo()) return;
    lineLayouts_.clear();
    wrapMapDirty_ = true;
    textCacheDirty_ = true;
    if (const auto restored = document_->takeRestoredCaret()) {
        caret_ = *restored;
    }
    if (analyzer_ != nullptr) analyzer_->notifyFullReload();
    if (analyzer_ != nullptr) analyzer_->setDocument(document_);
    ensureCaretVisible();
    resetCaretBlink();
    onCaretMoved(true);
    notifyEdited();
}

void EditorViewport::insertCompletion(std::string_view text) {
    if (!document_ || text.empty()) return;
    std::string insert(text);
    // Snippet cursor placeholder support: "$0" / "${0}" mark the caret.
    Size caretInSnippet = insert.size();
    std::size_t marker = insert.find("${0}");
    std::size_t markerLength = 4;
    if (marker == std::string::npos) {
        marker = insert.find("$0");
        markerLength = 2;
    }
    if (marker != std::string::npos) {
        caretInSnippet = marker;
        insert.erase(marker, markerLength);
    }
    const std::string snapshot = document_->buffer().text();
    const Size offset = caretOffset();
    const std::string_view prefix = CompletionEngine::prefixAt(snapshot, offset);
    Caret next = caret_;
    if (!prefix.empty()) {
        const Size start = offset - prefix.size();
        document_->eraseRange(start, prefix.size(), false);
        next.position = document_->buffer().positionAt(start);
        next.anchor = next.position;
        caret_ = next;
    }
    const Size insertAt = caretOffset();
    document_->insertText(insertAt, insert, false);
    setCaretOffset(insertAt + std::min(caretInSnippet, insert.size()), false);
    ensureCaretVisible();
    resetCaretBlink();
    notifyEdited();
}

void EditorViewport::toggleComment() {
    if (!document_ || readOnly_) return;
    const Range selection = caret_.range();
    const Size startOffset = document_->buffer().offsetAt(selection.start);
    const Size endOffset = document_->buffer().offsetAt(selection.end);
    if (document_->length() > 32u * 1024u * 1024u) {
        // Huge documents: only comment the current line without a full snapshot.
        const std::string token(LineCommentToken(document_->language()));
        if (token.empty()) return;
        const Size lineStart = document_->buffer().lineStart(caret_.position.line);
        const std::string text = lineText(caret_.position.line);
        const bool commented = str::TrimLeft(text).starts_with(token);
        if (commented) {
            const Size at = text.find(token);
            if (at != std::string::npos) document_->eraseRange(lineStart + at, token.size(), false);
        } else {
            document_->insertText(lineStart, token, false);
        }
        notifyEdited();
        return;
    }
    const std::string snapshot = document_->buffer().text();
    const auto edits = tedit::toggleLineComment(snapshot, startOffset, endOffset,
                                                document_->language());
    if (edits.empty()) return;
    document_->applyEdits(edits, true);
    notifyEdited();
}

void EditorViewport::duplicateLine() {
    if (!document_ || readOnly_) return;
    const Range selection = caret_.range();
    const std::string snapshot = document_->buffer().text();
    const Size startOffset = document_->buffer().offsetAt(selection.start);
    const Size endOffset = document_->buffer().offsetAt(selection.end);
    const auto edits = tedit::duplicateLines(snapshot, startOffset, endOffset);
    if (edits.empty()) return;
    document_->applyEdits(edits, true);
    notifyEdited();
}

void EditorViewport::deleteLine() {
    if (!document_ || readOnly_) return;
    const Range selection = caret_.range();
    const std::string snapshot = document_->buffer().text();
    const Size startOffset = document_->buffer().offsetAt(selection.start);
    const Size endOffset = document_->buffer().offsetAt(selection.end);
    const auto edits = tedit::deleteLines(snapshot, startOffset, endOffset);
    if (edits.empty()) return;
    document_->applyEdits(edits, true);
    const Size newOffset = std::min(startOffset, document_->length());
    setCaretOffset(newOffset, false);
    notifyEdited();
}

void EditorViewport::moveLine(bool up) {
    if (!document_ || readOnly_) return;
    const Range selection = caret_.range();
    const std::string snapshot = document_->buffer().text();
    const Size startOffset = document_->buffer().offsetAt(selection.start);
    const Size endOffset = document_->buffer().offsetAt(selection.end);
    const auto edits = up ? tedit::moveLinesUp(snapshot, startOffset, endOffset)
                          : tedit::moveLinesDown(snapshot, startOffset, endOffset);
    if (edits.empty()) return;
    document_->applyEdits(edits, true);
    const Position current = caret_.position;
    const Size line = up ? (current.line > 0 ? current.line - 1 : current.line) : current.line + 1;
    setCaret(Caret{Position{std::min(line, document_->lineCount() - 1), current.column},
                   Position{std::min(line, document_->lineCount() - 1), current.column}});
    ensureCaretVisible();
    notifyEdited();
}

void EditorViewport::indentSelection(bool outdent) {
    if (!document_ || readOnly_) return;
    const Range selection = caret_.range();
    std::string snapshot = document_->buffer().text();
    Size startOffset = document_->buffer().offsetAt(selection.start);
    Size endOffset = document_->buffer().offsetAt(selection.end);
    if (startOffset == endOffset) {
        const Size lineStart = document_->buffer().lineStart(caret_.position.line);
        const Size lineEnd = document_->buffer().lineRawEnd(caret_.position.line);
        startOffset = lineStart;
        endOffset = lineEnd;
    }
    tedit::IndentOptions options;
    options.tabSize = settings_.tabSize;
    options.insertSpaces = settings_.insertSpaces;
    const auto edits = outdent ? tedit::outdentLines(snapshot, startOffset, endOffset, options)
                               : tedit::indentLines(snapshot, startOffset, endOffset, options);
    if (edits.empty()) return;
    document_->applyEdits(edits, true);
    notifyEdited();
}

void EditorViewport::trimTrailingWhitespace() {
    if (!document_ || readOnly_ || context_.autoFix == nullptr) return;
    const std::string snapshot = document_->buffer().text();
    const auto edits = context_.autoFix->trailingWhitespaceEdits(snapshot);
    if (edits.empty()) return;
    document_->applyEdits(edits, true);
    notifyEdited();
}

void EditorViewport::copyToClipboard(std::wstring_view text) {
    if (text.empty()) return;
    if (!::OpenClipboard(nullptr)) return;
    ::EmptyClipboard();
    const SIZE_T bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (memory != nullptr) {
        void* target = ::GlobalLock(memory);
        if (target != nullptr) {
            std::memcpy(target, text.data(), text.size() * sizeof(wchar_t));
            static_cast<wchar_t*>(target)[text.size()] = L'\0';
            ::GlobalUnlock(memory);
            if (::SetClipboardData(CF_UNICODETEXT, memory) == nullptr) {
                ::GlobalFree(memory);
            }
        } else {
            ::GlobalFree(memory);
        }
    }
    ::CloseClipboard();
}

std::wstring EditorViewport::readClipboard() const {
    if (!::OpenClipboard(nullptr)) return {};
    std::wstring result;
    const HANDLE handle = ::GetClipboardData(CF_UNICODETEXT);
    if (handle != nullptr) {
        const auto* text = static_cast<const wchar_t*>(::GlobalLock(handle));
        if (text != nullptr) {
            result.assign(text);
            ::GlobalUnlock(handle);
        }
    }
    ::CloseClipboard();
    return result;
}

// ---------------------------------------------------------------- input

bool EditorViewport::handleKeyDown(WPARAM wParam, LPARAM lParam) {
    (void)lParam;
    if (!document_) return false;
    const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
    switch (wParam) {
        case VK_LEFT:
            moveCaretHorizontal(-1, shift, ctrl);
            return true;
        case VK_RIGHT:
            moveCaretHorizontal(1, shift, ctrl);
            return true;
        case VK_UP:
            if (alt) {
                moveLine(true);
                return true;
            }
            moveCaretLines(-1, shift);
            return true;
        case VK_DOWN:
            if (alt) {
                moveLine(false);
                return true;
            }
            moveCaretLines(1, shift);
            return true;
        case VK_HOME:
            moveCaretHomeEnd(false, shift);
            return true;
        case VK_END:
            moveCaretHomeEnd(true, shift);
            return true;
        case VK_PRIOR:
            moveCaretPage(-1, shift);
            return true;
        case VK_NEXT:
            moveCaretPage(1, shift);
            return true;
        case VK_BACK:
            backspace();
            ensureCaretVisible();
            return true;
        case VK_DELETE:
            deleteForward();
            ensureCaretVisible();
            return true;
        case VK_RETURN:
            insertNewLine();
            return true;
        case VK_TAB:
            if (caret_.hasSelection() || ctrl) {
                indentSelection(shift);
            } else if (shift) {
                indentSelection(true);
            } else {
                insertTabCharacter();
            }
            return true;
        case VK_SPACE:
            if (ctrl) {
                if (context_.onCompletionRequested) {
                    context_.onCompletionRequested(caretOffset(), true);
                }
                return true;
            }
            return false;
        case VK_ESCAPE:
            return false;
        default:
            return false;
    }
}

void EditorViewport::insertTabCharacter() {
    if (!document_ || readOnly_) return;
    if (settings_.insertSpaces) {
        const Size column = caret_.position.column;
        const int tabSize = std::max(1, settings_.tabSize);
        const Size spaces = static_cast<Size>(tabSize - static_cast<int>(column % tabSize));
        replaceSelection(std::string(spaces, ' '), false);
    } else {
        replaceSelection("\t", false);
    }
}

bool EditorViewport::handleChar(wchar_t character) {
    if (!document_ || readOnly_) return false;
    const std::uint32_t unit = static_cast<std::uint32_t>(character);
    if (unit >= 0xD800u && unit <= 0xDBFFu) {
        pendingSurrogate_ = character;
        return true;
    }
    char32_t code = static_cast<char32_t>(character);
    if (unit >= 0xDC00u && unit <= 0xDFFFu) {
        if (pendingSurrogate_ == 0) return true;
        const std::uint32_t high = static_cast<std::uint32_t>(pendingSurrogate_);
        pendingSurrogate_ = 0;
        code = static_cast<char32_t>(0x10000u + ((high - 0xD800u) << 10) + (unit - 0xDC00u));
    }
    if (code < 0x20 || code == 0x7F) {
        if (code != L'\t') return false;
    }
    if (character == L'\t') {
        insertTabCharacter();
        return true;
    }
    if (caret_.hasSelection()) deleteSelection();
    const Size offset = caretOffset();
    if (settings_.autoCloseBrackets && context_.autoFix != nullptr) {
        const std::string snapshot = document_->buffer().text();
        const auto micro =
            context_.autoFix->onCharacterTyped(snapshot, offset, code, document_->language());
        if (micro.has_value() && !micro->edits.empty()) {
            applyMicroEdit(micro->edits, micro->caretAfter, true);
            return true;
        }
        if (tedit::shouldSkipClosingChar(snapshot, offset, code)) {
            Caret next = caret_;
            next.position.column += 1;
            next.anchor = next.position;
            setCaret(next);
            resetCaretBlink();
            return true;
        }
    }
    std::string utf8;
    AppendUtf8(utf8, code);
    document_->insertText(offset, utf8, true);
    Caret next = caret_;
    next.position = document_->buffer().positionAt(offset + utf8.size());
    next.anchor = next.position;
    setCaret(next);
    ensureCaretVisible();
    resetCaretBlink();
    if (code == U'.' || code == U'>' || code == U':' || IsWordCodePoint(code)) {
        if (context_.onCompletionRequested) context_.onCompletionRequested(offset + utf8.size(), false);
    }
    return true;
}

void EditorViewport::moveCaretHorizontal(int direction, bool select, bool byWord) {
    const Size offset = caretOffset();
    const std::string snapshot = document_->buffer().text();
    if (!select && caret_.hasSelection()) {
        const Range range = caret_.range();
        const Position target = direction < 0 ? range.start : range.end;
        Caret next{target, target};
        setCaret(next);
        ensureCaretVisible();
        return;
    }
    Size target = offset;
    if (byWord) {
        if (direction < 0) {
            target = offset;
            while (target > 0) {
                const Size prev = Utf8PrevCodePoint(snapshot, target);
                if (IsWordCodePoint(Utf8DecodeAt(snapshot, prev))) break;
                target = prev;
            }
            while (target > 0) {
                const Size prev = Utf8PrevCodePoint(snapshot, target);
                if (!IsWordCodePoint(Utf8DecodeAt(snapshot, prev))) break;
                target = prev;
            }
        } else {
            target = offset;
            while (target < snapshot.size()) {
                if (IsWordCodePoint(Utf8DecodeAt(snapshot, target))) break;
                target = Utf8NextCodePoint(snapshot, target);
            }
            while (target < snapshot.size()) {
                if (!IsWordCodePoint(Utf8DecodeAt(snapshot, target))) break;
                target = Utf8NextCodePoint(snapshot, target);
            }
        }
    } else if (direction < 0) {
        target = Utf8PrevCodePoint(snapshot, offset);
    } else {
        target = Utf8NextCodePoint(snapshot, offset);
    }
    Caret next = caret_;
    next.position = document_->buffer().positionAt(target);
    if (!select) next.anchor = next.position;
    setCaret(next);
    goalColumn_ = -1.0f;
    ensureCaretVisible();
}

void EditorViewport::moveCaretLines(int direction, bool select) {
    float goal = goalColumn_;
    if (goal < 0.0f) {
        goal = columnX(caret_.position.line, caret_.position.column);
    }
    const Size visualNow = visualIndexOf(caret_.position.line, caret_.position.column);
    const long long targetVisual = static_cast<long long>(visualNow) + direction;
    Size segment = 0;
    const Size line =
        logicalLineForVisual(static_cast<Size>(std::max<long long>(0, targetVisual)), &segment);
    const float localX = goal;
    Caret next = caret_;
    next.position.line = line;
    next.position.column = columnAtX(line, localX);
    if (!select) next.anchor = next.position;
    setCaret(next);
    goalColumn_ = goal;
    ensureCaretVisible();
}

void EditorViewport::moveCaretHomeEnd(bool end, bool select) {
    const Position current = caret_.position;
    const std::string text = lineText(current.line);
    Position target{current.line, 0};
    if (end) {
        target.column = text.size();
    } else {
        // Smart home: first non-whitespace, then column 0.
        Size firstNonSpace = 0;
        while (firstNonSpace < text.size() && (text[firstNonSpace] == ' ' ||
                                               text[firstNonSpace] == '\t')) {
            ++firstNonSpace;
        }
        target.column = current.column > firstNonSpace ? firstNonSpace : 0;
    }
    Caret next = caret_;
    next.position = target;
    if (!select) next.anchor = target;
    setCaret(next);
    goalColumn_ = -1.0f;
    ensureCaretVisible();
}

void EditorViewport::moveCaretPage(int direction, bool select) {
    const int lines = std::max(1, visibleLineCount() - 2);
    const Size visualNow = visualIndexOf(caret_.position.line, caret_.position.column);
    const long long targetVisual = static_cast<long long>(visualNow) +
                                   static_cast<long long>(direction) * lines;
    Size segment = 0;
    const Size line =
        logicalLineForVisual(static_cast<Size>(std::max<long long>(0, targetVisual)), &segment);
    const float localX = columnX(caret_.position.line, caret_.position.column);
    Caret next = caret_;
    next.position.line = line;
    next.position.column = columnAtX(line, localX);
    if (!select) next.anchor = next.position;
    setCaret(next);
    ensureCaretVisible();
}

bool EditorViewport::handleMouseDown(PointF point, int clickCount, bool shift, bool ctrl) {
    (void)ctrl;
    if (!document_ || !bounds_.contains(point)) return false;
    // Hover diagnostic card: the Quick Fix affordance is a request only.
    if (hoverDiagnostic_ >= 0 && !quickFixButtonRect_.empty() &&
        quickFixButtonRect_.contains(point)) {
        if (!readOnly_ && hoverDiagnostic_ < static_cast<int>(diagnostics_.size()) &&
            context_.onQuickFixRequested) {
            context_.onQuickFixRequested(diagnostics_[static_cast<std::size_t>(hoverDiagnostic_)]);
        }
        return true;
    }
    // Overlay scrollbars: only a thin hot zone on the very edge captures the
    // drag so text selection near the right margin keeps working.
    const float verticalHot = overlayScrollbars_ ? 10.0f : kScrollbarSize;
    const float horizontalHot = overlayScrollbars_ ? 10.0f : kScrollbarSize;
    const bool verticalScrollable = contentHeight() > bounds_.height() + 1.0f;
    const bool horizontalScrollable =
        !settings_.wordWrap && maxContentWidth() > textAreaWidth() + 1.0f;
    if (verticalScrollable && point.x >= bounds_.right - verticalHot &&
        point.y < bounds_.bottom - (overlayScrollbars_ ? 0.0f : kScrollbarSize)) {
        draggingVScroll_ = true;
        scrollDragOrigin_ = point;
        scrollDragStart_ = scrollY_;
        scrollbarRevealTick_ = ::GetTickCount64();
        return true;
    }
    if (horizontalScrollable && point.y >= bounds_.bottom - horizontalHot &&
        point.x >= bounds_.left + gutterWidth_) {
        draggingHScroll_ = true;
        scrollDragOrigin_ = point;
        scrollDragStart_ = scrollX_;
        scrollbarRevealTick_ = ::GetTickCount64();
        return true;
    }
    if (point.x < bounds_.left + gutterWidth_) {
        // Gutter click selects the whole line.
        const Position position = positionAt(PointF{bounds_.left + gutterWidth_ + 4.0f, point.y});
        const std::string text = lineText(position.line);
        Caret next;
        next.anchor = Position{position.line, 0};
        next.position = Position{position.line, text.size()};
        setCaret(next);
        mouse_.dragging = true;
        mouse_.anchorOffset = document_->buffer().offsetAt(position);
        return true;
    }
    const Size offset = offsetAt(point);
    const Position position = document_->buffer().positionAt(offset);
    Caret next = caret_;
    if (clickCount >= 3) {
        const std::string text = lineText(position.line);
        next.anchor = Position{position.line, 0};
        next.position = Position{position.line, text.size()};
        setCaret(next);
        return true;
    }
    if (clickCount == 2) {
        const std::string text = lineText(position.line);
        Size start = std::min(position.column, text.size());
        Size end = start;
        while (start > 0) {
            const char ch = text[start - 1];
            if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' ||
                  static_cast<unsigned char>(ch) >= 0x80)) {
                break;
            }
            --start;
        }
        while (end < text.size()) {
            const char ch = text[end];
            if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' ||
                  static_cast<unsigned char>(ch) >= 0x80)) {
                break;
            }
            ++end;
        }
        next.anchor = Position{position.line, start};
        next.position = Position{position.line, end};
        setCaret(next);
        return true;
    }
    if (shift) {
        next.position = position;
    } else {
        next.position = position;
        next.anchor = position;
    }
    setCaret(next);
    mouse_.dragging = true;
    mouse_.anchorOffset = document_->buffer().offsetAt(caret_.anchor);
    lastMouse_ = point;
    return true;
}

bool EditorViewport::handleMouseMove(PointF point, bool dragging) {
    if (!document_) return false;
    if (draggingVScroll_) {
        const float trackHeight = std::max(1.0f, bounds_.height() - kScrollbarSize);
        const float total = std::max(1.0f, contentHeight());
        const float delta = (point.y - scrollDragOrigin_.y) * (total / trackHeight);
        setScrollY(scrollDragStart_ + delta);
        return true;
    }
    if (draggingHScroll_) {
        const float trackWidth = std::max(1.0f, bounds_.width() - gutterWidth_ - kScrollbarSize);
        const float total = std::max(1.0f, maxContentWidth());
        const float delta = (point.x - scrollDragOrigin_.x) * (total / trackWidth);
        scrollX_ = std::max(0.0f, scrollDragStart_ + delta);
        clampScroll();
        return true;
    }
    if (dragging && mouse_.dragging) {
        if (point.y < bounds_.top + 4.0f) {
            scrollY_ = std::max(0.0f, scrollY_ - lineHeight_);
        } else if (point.y > bounds_.bottom - kScrollbarSize - 4.0f) {
            scrollY_ = std::min(contentHeight(), scrollY_ + lineHeight_);
        }
        clampScroll();
        if (bounds_.contains(point)) {
            const Position position = positionAt(point);
            Caret next = caret_;
            next.position = position;
            setCaret(next);
        }
        lastMouse_ = point;
        return true;
    }
    lastMouse_ = point;
    return false;
}

bool EditorViewport::handleMouseUp(PointF point) {
    (void)point;
    const bool had = draggingVScroll_ || draggingHScroll_ || mouse_.dragging;
    draggingVScroll_ = false;
    draggingHScroll_ = false;
    mouse_.dragging = false;
    return had;
}

bool EditorViewport::handleMouseWheel(PointF point, float delta, bool ctrl) {
    if (!bounds_.contains(point)) return false;
    if (ctrl) {
        if (context_.onZoomRequested) {
            context_.onZoomRequested(delta > 0.0f ? 1 : -1);
            return true;
        }
    }
    const float lines = delta * 3.0f * static_cast<float>(settings_.scrollSensitivity);
    scrollY_ -= lines * lineHeight_;
    scrollbarRevealTick_ = ::GetTickCount64();
    clampScroll();
    resetCaretBlink();
    if (context_.onScrollChanged) context_.onScrollChanged();
    return true;
}

void EditorViewport::handleMouseLeave() { mouse_.dragging = false; }

CursorShape EditorViewport::cursorAt(PointF point) const {
    if (!bounds_.contains(point)) return CursorShape::Arrow;
    if (hoverVerticalScrollbar_) return CursorShape::SizeNS;
    if (hoverHorizontalScrollbar_) return CursorShape::SizeWE;
    return CursorShape::Text;
}

// ---------------------------------------------------------------- IME

void EditorViewport::beginImeComposition() {
    composing_ = true;
    compositionText_.clear();
    resetCaretBlink();
}

void EditorViewport::updateImeComposition(std::wstring_view text) {
    composing_ = true;
    compositionText_.assign(text);
    resetCaretBlink();
    if (context_.ime != nullptr) {
        const POINT point = compositionCaretPoint();
        const int lineHeightPx = static_cast<int>(std::lround(lineHeight_ *
                                                              (context_.d2d != nullptr
                                                                   ? context_.d2d->scale()
                                                                   : 1.0f)));
        context_.ime->setCompositionWindow(point, lineHeightPx);
    }
    if (context_.onCompositionChanged) context_.onCompositionChanged();
}

void EditorViewport::endImeComposition() {
    composing_ = false;
    compositionText_.clear();
    if (context_.onCompositionChanged) context_.onCompositionChanged();
}

POINT EditorViewport::compositionCaretPoint() {
    const RectF rect = caretRect();
    const float scale = context_.d2d != nullptr ? context_.d2d->scale() : 1.0f;
    // ImmSetCompositionWindow expects coordinates relative to the *window client
    // area*, not the editor sub-rectangle. caretRect() is already absolute in
    // client DIPs, so only the DPI scaling is needed here (IME-01 / R4.3).
    POINT point{};
    point.x = static_cast<LONG>(std::lround(rect.left * scale));
    point.y = static_cast<LONG>(std::lround(rect.top * scale));
    return point;
}

// ---------------------------------------------------------------- find etc.

void EditorViewport::setSearchHighlights(std::vector<SearchMatch> matches, Size currentOffset) {
    searchMatches_ = std::move(matches);
    currentSearchOffset_ = currentOffset;
    currentSearchIndex_ = static_cast<Size>(-1);
}

void EditorViewport::clearSearchHighlights() {
    searchMatches_.clear();
    currentSearchOffset_ = 0;
    currentSearchIndex_ = static_cast<Size>(-1);
}

const AnalysisResult* EditorViewport::analysis() const {
    if (analyzer_ == nullptr) return nullptr;
    return &analyzer_->lastResult();
}

}  // namespace npide::ui
