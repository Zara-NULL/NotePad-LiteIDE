// SPDX-License-Identifier: MIT
// Scroll / caret / geometry state for the Direct2D viewport (W2.3).
// Pure logic: no Win32 or D2D types appear here so it is unit-testable.
#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <vector>

#include "core/Types.hpp"
#include "editor/TextDocument.hpp"

namespace npide {

struct ViewMetrics {
    float lineHeight = 18.0f;
    float charWidth = 8.0f;   // advance of a regular ASCII glyph
    float ascent = 14.0f;
    float descent = 4.0f;
    float paddingLeft = 8.0f;
    float gutterWidth = 60.0f;
};

// One visual (possibly wrapped) segment of a logical line.
struct VisualLine {
    Size logicalLine = 0;
    Size startColumn = 0;  // UTF-8 byte column
    Size endColumn = 0;
    bool wrapped = false;
};

class ViewModel {
public:
    ViewModel();
    ~ViewModel();

    void setDocument(std::shared_ptr<TextDocument> document);
    std::shared_ptr<TextDocument> document() const;

    void setMetrics(const ViewMetrics& metrics);
    const ViewMetrics& metrics() const;

    void setViewportSize(float width, float height);
    float viewportWidth() const;
    float viewportHeight() const;
    // Width available for text (viewport width minus gutter).
    float textAreaWidth() const;

    void setWordWrap(bool wrap);
    bool wordWrap() const;
    void setTabSize(int tabSize);
    int tabSize() const;

    // ---- scrolling ------------------------------------------------------
    float scrollY() const;
    void setScrollY(float y);
    void scrollByPixels(float deltaY);
    void scrollByLines(float lines);
    void scrollToLine(Size line, bool center = false);

    Size firstVisibleVisualLine() const;
    Size visibleVisualLineCount() const;
    float totalContentHeight() const;   // may be estimated while wrapping
    float maxContentWidth() const;

    // ---- wrapping -------------------------------------------------------
    // Visual segments of one logical line for the current text area width.
    std::vector<VisualLine> wrapSegments(Size logicalLine) const;
    // Visual line index <-> logical line. Returns the visual index whose
    // segment contains the given logical byte position.
    Size visualIndexOf(Size logicalLine, Size byteColumn) const;
    // Total visual line count (computed lazily; equals lineCount when off).
    Size visualLineCount() const;
    // Segment at a visual index.
    VisualLine visualLineAt(Size visualIndex) const;

    // ---- caret / selection ---------------------------------------------
    Caret caret() const;
    void setCaret(const Caret& caret);
    void ensureCaretsVisible();

    float lineTop(Size logicalLine) const;   // content-space y
    float visualLineTop(Size visualIndex) const;
    float columnX(Size logicalLine, Size byteColumn) const;  // tab expanded
    Size columnAtX(Size logicalLine, float x) const;
    // Maps a hit test to a logical position (visual y -> segment).
    Position positionAtPoint(float x, float y) const;

    void invalidateLayout();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace npide
