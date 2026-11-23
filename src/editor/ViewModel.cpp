// SPDX-License-Identifier: MIT
// Scroll / caret / geometry state for the Direct2D viewport (W2.3).
// Pure logic: no Win32 or D2D types appear here so it is unit-testable.

#include "editor/ViewModel.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <map>
#include <optional>
#include <vector>

#include "core/Encoding.hpp"
#include "core/Types.hpp"

namespace npide {
namespace {

// Double-width estimate: CJK ideographs / Hangul / full-width forms / emoji.
bool IsWideCodePoint(char32_t cp) noexcept {
    return (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0x303E) ||
           (cp >= 0x3041 && cp <= 0x33FF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xA000 && cp <= 0xA4CF) ||
           (cp >= 0xA960 && cp <= 0xA97F) || (cp >= 0xAC00 && cp <= 0xD7A3) ||
           (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE10 && cp <= 0xFE19) ||
           (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
           (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1F64F) ||
           (cp >= 0x1F900 && cp <= 0x1F9FF) || (cp >= 0x20000 && cp <= 0x3FFFD);
}

float AdvanceWidth(char32_t cp, float currentX, int tabSize, float charWidth) noexcept {
    if (cp == U'\t') {
        const float stop = static_cast<float>(std::max(1, tabSize)) * charWidth;
        const float offset = currentX > 0.0f ? std::fmod(currentX, stop) : 0.0f;
        return stop - offset;
    }
    return IsWideCodePoint(cp) ? charWidth * 2.0f : charWidth;
}

}  // namespace

// ===========================================================================
// ViewModel::Impl
// ===========================================================================

struct ViewModel::Impl {
    std::shared_ptr<TextDocument> document;
    ViewMetrics metrics;
    float viewportWidth = 800.0f;
    float viewportHeight = 600.0f;
    bool wrap = false;
    int tabSize = 4;
    float scrollY = 0.0f;
    Caret caret;

    bool layoutDirty = true;
    std::uint64_t cachedRevision = 0;
    bool cachedHasDocument = false;

    std::vector<Size> visualStartOfLine;  // prefix sums, size = lineCount + 1
    mutable std::map<Size, std::vector<VisualLine>> wrapCache;
    float cachedMaxContentWidth = -1.0f;

    float textAreaWidth() const {
        const float width = viewportWidth - metrics.gutterWidth - metrics.paddingLeft;
        return width > 0.0f ? width : 0.0f;
    }

    float lineHeight() const { return metrics.lineHeight > 0.0f ? metrics.lineHeight : 1.0f; }

    Size lineCount() const {
        if (!document) return 1;
        return std::max<Size>(1, document->lineCount());
    }

    Size lineContentLength(Size line) const {
        if (!document) return 0;
        const PieceTable& buffer = document->buffer();
        if (line >= buffer.lineCount()) return 0;
        const Size start = buffer.lineStart(line);
        const Size end = buffer.lineEnd(line);
        return end > start ? end - start : 0;
    }

    std::string lineText(Size line) const {
        if (!document) return {};
        return document->lineText(line);
    }

    void invalidate() {
        layoutDirty = true;
        wrapCache.clear();
        visualStartOfLine.clear();
        cachedMaxContentWidth = -1.0f;
    }

    void ensureLayout() {
        if (!document) {
            if (!cachedHasDocument) return;
        }
        const std::uint64_t revision = document ? document->revision() : 0;
        const bool hasDocument = static_cast<bool>(document);
        if (!layoutDirty && cachedRevision == revision && cachedHasDocument == hasDocument) return;
        wrapCache.clear();
        visualStartOfLine.clear();
        cachedMaxContentWidth = -1.0f;
        cachedRevision = revision;
        cachedHasDocument = hasDocument;
        layoutDirty = false;
    }

    std::vector<VisualLine> buildSegments(Size logicalLine) const {
        std::vector<VisualLine> segments;
        const std::string text = lineText(logicalLine);
        if (!wrap || text.empty() || textAreaWidth() <= 0.0f) {
            VisualLine single;
            single.logicalLine = logicalLine;
            single.startColumn = 0;
            single.endColumn = text.size();
            single.wrapped = false;
            segments.push_back(single);
            return segments;
        }

        const float available = textAreaWidth();
        Size segmentStart = 0;
        float x = 0.0f;
        Size offset = 0;
        while (offset < text.size()) {
            std::size_t next = offset;
            const char32_t cp = Utf8DecodeAt(text, offset, &next);
            if (next <= offset) next = offset + 1;  // malformed UTF-8: step one byte
            const float width = AdvanceWidth(cp, x, tabSize, metrics.charWidth);
            if (x + width > available + 0.01f && offset > segmentStart) {
                VisualLine segment;
                segment.logicalLine = logicalLine;
                segment.startColumn = segmentStart;
                segment.endColumn = offset;
                segment.wrapped = true;
                segments.push_back(segment);
                segmentStart = offset;
                x = 0.0f;
                const float reflow = AdvanceWidth(cp, x, tabSize, metrics.charWidth);
                x += reflow;
            } else {
                x += width;
            }
            offset = next;
        }

        VisualLine last;
        last.logicalLine = logicalLine;
        last.startColumn = segmentStart;
        last.endColumn = text.size();
        last.wrapped = false;
        segments.push_back(last);
        return segments;
    }

    const std::vector<VisualLine>& segmentsFor(Size logicalLine) const {
        const auto found = wrapCache.find(logicalLine);
        if (found != wrapCache.end()) return found->second;
        return wrapCache.emplace(logicalLine, buildSegments(logicalLine)).first->second;
    }

    void ensureVisualPrefix() {
        ensureLayout();
        if (!wrap) return;
        const Size lines = lineCount();
        if (visualStartOfLine.size() == lines + 1) return;
        visualStartOfLine.assign(lines + 1, 0);
        for (Size line = 0; line < lines; ++line) {
            visualStartOfLine[line + 1] = visualStartOfLine[line] + segmentsFor(line).size();
        }
    }

    Size visualLineCount() const {
        if (!document) return 1;
        if (!wrap) return std::max<Size>(1, document->lineCount());
        const_cast<Impl*>(this)->ensureVisualPrefix();
        return std::max<Size>(1, visualStartOfLine.back());
    }

    VisualLine visualLineAt(Size visualIndex) const {
        VisualLine fallback;
        fallback.logicalLine = std::min(visualIndex, lineCount() - 1);
        fallback.startColumn = 0;
        fallback.endColumn = lineContentLength(fallback.logicalLine);
        fallback.wrapped = false;
        if (!document) return fallback;
        if (!wrap) return fallback;

        Impl* self = const_cast<Impl*>(this);
        self->ensureVisualPrefix();
        const Size total = self->visualStartOfLine.back();
        if (total == 0) return fallback;
        const Size clamped = std::min(visualIndex, total - 1);
        const auto upper = std::upper_bound(self->visualStartOfLine.begin(),
                                            self->visualStartOfLine.end(), clamped);
        Size line = static_cast<Size>(upper - self->visualStartOfLine.begin());
        line = line == 0 ? 0 : line - 1;
        line = std::min(line, lineCount() - 1);
        const Size withinLine = clamped - self->visualStartOfLine[line];
        const std::vector<VisualLine>& segments = self->segmentsFor(line);
        if (withinLine < segments.size()) return segments[withinLine];
        return fallback;
    }

    Size visualIndexOf(Size logicalLine, Size byteColumn) const {
        if (!document) return 0;
        const Size line = std::min(logicalLine, lineCount() - 1);
        if (!wrap) return line;
        Impl* self = const_cast<Impl*>(this);
        self->ensureVisualPrefix();
        const std::vector<VisualLine>& segments = self->segmentsFor(line);
        Size withinLine = segments.empty() ? 0 : segments.size() - 1;
        for (Size i = 0; i < segments.size(); ++i) {
            if (byteColumn < segments[i].endColumn) {
                withinLine = i;
                break;
            }
        }
        const Size base = self->visualStartOfLine.empty() ? 0 : self->visualStartOfLine[line];
        const Size total = self->visualStartOfLine.empty() ? 1 : self->visualStartOfLine.back();
        const Size candidate = base + withinLine;
        return candidate < total ? candidate : (total == 0 ? 0 : total - 1);
    }

    float measureLineWidth(const std::string& text) const {
        float x = 0.0f;
        Size offset = 0;
        while (offset < text.size()) {
            std::size_t next = offset;
            const char32_t cp = Utf8DecodeAt(text, offset, &next);
            if (next <= offset) next = offset + 1;
            x += AdvanceWidth(cp, x, tabSize, metrics.charWidth);
            offset = next;
        }
        return x;
    }

    float maxContentWidth() {
        ensureLayout();
        if (!document) return 0.0f;
        if (wrap) return textAreaWidth();
        if (cachedMaxContentWidth >= 0.0f) return cachedMaxContentWidth;
        const Size lines = lineCount();
        float maximum = 0.0f;
        // Large files: sample rather than walking millions of lines per edit.
        constexpr Size kFullScanLineLimit = 200'000;
        const Size scan = std::min(lines, kFullScanLineLimit);
        for (Size line = 0; line < scan; ++line) {
            maximum = std::max(maximum, measureLineWidth(lineText(line)));
        }
        if (scan < lines) {
            // At least guarantee a sensible horizontal scroll range.
            maximum = std::max(maximum, textAreaWidth());
        }
        cachedMaxContentWidth = maximum;
        return maximum;
    }

    float lineTop(Size logicalLine) const {
        if (!document) return 0.0f;
        const Size line = std::min(logicalLine, lineCount() - 1);
        if (!wrap) return static_cast<float>(line) * lineHeight();
        Impl* self = const_cast<Impl*>(this);
        self->ensureVisualPrefix();
        return static_cast<float>(self->visualStartOfLine[line]) * lineHeight();
    }

    float columnX(Size logicalLine, Size byteColumn) const {
        if (!document) return 0.0f;
        const std::string text = lineText(std::min(logicalLine, lineCount() - 1));
        const Size limit = std::min(byteColumn, text.size());
        float x = 0.0f;
        Size offset = 0;
        while (offset < limit) {
            std::size_t next = offset;
            const char32_t cp = Utf8DecodeAt(text, offset, &next);
            if (next <= offset) next = offset + 1;
            x += AdvanceWidth(cp, x, tabSize, metrics.charWidth);
            offset = next;
        }
        return x;
    }

    Size columnAtX(Size logicalLine, float x) const {
        if (!document) return 0;
        const std::string text = lineText(std::min(logicalLine, lineCount() - 1));
        if (x <= 0.0f) return 0;
        float current = 0.0f;
        Size offset = 0;
        while (offset < text.size()) {
            std::size_t next = offset;
            const char32_t cp = Utf8DecodeAt(text, offset, &next);
            if (next <= offset) next = offset + 1;
            const float width = AdvanceWidth(cp, current, tabSize, metrics.charWidth);
            if (current + width > x) return offset;
            current += width;
            offset = next;
        }
        return text.size();
    }

    void clampScroll() {
        const float total = static_cast<float>(visualLineCount()) * lineHeight();
        const float maximum = std::max(0.0f, total - viewportHeight);
        scrollY = Clamp(scrollY, 0.0f, maximum);
    }
};

// ===========================================================================
// ViewModel
// ===========================================================================

ViewModel::ViewModel() : impl_(std::make_unique<Impl>()) {}

ViewModel::~ViewModel() = default;

void ViewModel::setDocument(std::shared_ptr<TextDocument> document) {
    const bool same = impl_->document == document;
    impl_->document = std::move(document);
    if (!same) {
        impl_->invalidate();
        impl_->clampScroll();
    }
}

std::shared_ptr<TextDocument> ViewModel::document() const { return impl_->document; }

void ViewModel::setMetrics(const ViewMetrics& metrics) {
    if (impl_->metrics.charWidth == metrics.charWidth &&
        impl_->metrics.lineHeight == metrics.lineHeight &&
        impl_->metrics.gutterWidth == metrics.gutterWidth &&
        impl_->metrics.paddingLeft == metrics.paddingLeft) {
        impl_->metrics = metrics;
        return;
    }
    impl_->metrics = metrics;
    impl_->invalidate();
    impl_->clampScroll();
}

const ViewMetrics& ViewModel::metrics() const { return impl_->metrics; }

void ViewModel::setViewportSize(float width, float height) {
    const float clampedWidth = std::max(0.0f, width);
    const float clampedHeight = std::max(0.0f, height);
    const bool widthChanged = clampedWidth != impl_->viewportWidth;
    impl_->viewportWidth = clampedWidth;
    impl_->viewportHeight = clampedHeight;
    if (widthChanged) impl_->invalidate();
    impl_->clampScroll();
}

float ViewModel::viewportWidth() const { return impl_->viewportWidth; }

float ViewModel::viewportHeight() const { return impl_->viewportHeight; }

float ViewModel::textAreaWidth() const { return impl_->textAreaWidth(); }

void ViewModel::setWordWrap(bool wrap) {
    if (impl_->wrap == wrap) return;
    impl_->wrap = wrap;
    impl_->invalidate();
    impl_->clampScroll();
}

bool ViewModel::wordWrap() const { return impl_->wrap; }

void ViewModel::setTabSize(int tabSize) {
    const int clamped = std::max(1, tabSize);
    if (impl_->tabSize == clamped) return;
    impl_->tabSize = clamped;
    impl_->invalidate();
}

int ViewModel::tabSize() const { return impl_->tabSize; }

float ViewModel::scrollY() const { return impl_->scrollY; }

void ViewModel::setScrollY(float y) {
    if (!std::isfinite(y)) y = 0.0f;
    impl_->scrollY = y;
    impl_->clampScroll();
}

void ViewModel::scrollByPixels(float deltaY) {
    if (!std::isfinite(deltaY)) return;
    setScrollY(impl_->scrollY + deltaY);
}

void ViewModel::scrollByLines(float lines) {
    if (!std::isfinite(lines)) return;
    setScrollY(impl_->scrollY + lines * impl_->lineHeight());
}

void ViewModel::scrollToLine(Size line, bool center) {
    impl_->ensureLayout();
    float top = impl_->lineTop(line);
    if (center) top -= (impl_->viewportHeight - impl_->lineHeight()) * 0.5f;
    setScrollY(top);
}

Size ViewModel::firstVisibleVisualLine() const {
    Impl* self = impl_.get();
    self->ensureLayout();
    const Size total = self->visualLineCount();
    if (total == 0) return 0;
    const float index = self->scrollY / self->lineHeight();
    const Size clamped = static_cast<Size>(std::max(0.0f, std::floor(index)));
    return std::min(clamped, total - 1);
}

Size ViewModel::visibleVisualLineCount() const {
    Impl* self = impl_.get();
    self->ensureLayout();
    const Size total = self->visualLineCount();
    if (total == 0 || self->viewportHeight <= 0.0f) return 0;
    const float height = self->lineHeight();
    const Size first = firstVisibleVisualLine();
    const float lastPosition = self->scrollY + self->viewportHeight;
    Size last = static_cast<Size>(std::ceil(lastPosition / height));
    last = std::min(last, total);
    if (last <= first) return 1;
    return std::min(last - first, total - first);
}

float ViewModel::totalContentHeight() const {
    Impl* self = impl_.get();
    self->ensureLayout();
    return static_cast<float>(self->visualLineCount()) * self->lineHeight();
}

float ViewModel::maxContentWidth() const { return impl_.get()->maxContentWidth(); }

std::vector<VisualLine> ViewModel::wrapSegments(Size logicalLine) const {
    impl_->ensureLayout();
    return impl_->buildSegments(std::min(logicalLine, impl_->lineCount() - 1));
}

Size ViewModel::visualIndexOf(Size logicalLine, Size byteColumn) const {
    impl_->ensureLayout();
    return impl_->visualIndexOf(logicalLine, byteColumn);
}

Size ViewModel::visualLineCount() const { return impl_->visualLineCount(); }

VisualLine ViewModel::visualLineAt(Size visualIndex) const { return impl_->visualLineAt(visualIndex); }

Caret ViewModel::caret() const { return impl_->caret; }

void ViewModel::setCaret(const Caret& caret) { impl_->caret = caret; }

void ViewModel::ensureCaretsVisible() {
    Impl* self = impl_.get();
    self->ensureLayout();
    const Size line = std::min(self->caret.position.line, self->lineCount() - 1);
    const Size visualIndex = self->visualIndexOf(line, self->caret.position.column);
    const float top = static_cast<float>(visualIndex) * self->lineHeight();
    const float bottom = top + self->lineHeight();
    if (top < self->scrollY) {
        setScrollY(top);
    } else if (bottom > self->scrollY + self->viewportHeight) {
        setScrollY(bottom - self->viewportHeight);
    }
}

float ViewModel::lineTop(Size logicalLine) const {
    impl_->ensureLayout();
    return impl_->lineTop(logicalLine);
}

float ViewModel::visualLineTop(Size visualIndex) const {
    return static_cast<float>(visualIndex) * impl_->lineHeight();
}

float ViewModel::columnX(Size logicalLine, Size byteColumn) const {
    impl_->ensureLayout();
    return impl_->columnX(logicalLine, byteColumn);
}

Size ViewModel::columnAtX(Size logicalLine, float x) const {
    impl_->ensureLayout();
    return impl_->columnAtX(logicalLine, x);
}

Position ViewModel::positionAtPoint(float x, float y) const {
    Impl* self = impl_.get();
    self->ensureLayout();
    const Size total = self->visualLineCount();
    if (total == 0) return Position{0, 0};
    const float height = self->lineHeight();
    Size visualIndex = y <= 0.0f ? 0 : static_cast<Size>(std::floor(y / height));
    visualIndex = std::min(visualIndex, total - 1);
    const VisualLine segment = self->visualLineAt(visualIndex);

    const float localX = x - self->metrics.gutterWidth - self->metrics.paddingLeft;
    const std::string text = self->lineText(segment.logicalLine);
    const Size startColumn = std::min(segment.startColumn, text.size());
    const Size endColumn = std::min(std::max(segment.endColumn, startColumn), text.size());
    if (localX <= 0.0f) return Position{segment.logicalLine, startColumn};

    float current = 0.0f;
    Size offset = startColumn;
    while (offset < endColumn) {
        std::size_t next = offset;
        const char32_t cp = Utf8DecodeAt(text, offset, &next);
        if (next <= offset) next = offset + 1;
        if (next > endColumn) next = endColumn;
        const float width = AdvanceWidth(cp, current, self->tabSize, self->metrics.charWidth);
        if (current + width > localX) return Position{segment.logicalLine, offset};
        current += width;
        offset = next;
    }
    return Position{segment.logicalLine, endColumn};
}

void ViewModel::invalidateLayout() { impl_->invalidate(); }

}  // namespace npide
