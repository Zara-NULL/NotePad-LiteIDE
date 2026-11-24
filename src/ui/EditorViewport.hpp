// SPDX-License-Identifier: MIT
// Direct2D code editor viewport (W2.3 / UI-04 / UI-05): gutter, viewport-only
// line rendering with syntax spans, current line + selection, caret with
// 530 ms blink, IME composition, indent guides, bracket match, diagnostic
// squiggles, smooth scrolling, Ctrl+wheel zoom and find highlights.
#pragma once

#include <windows.h>

#include <dwrite.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/Settings.hpp"
#include "core/Types.hpp"
#include "editor/SearchEngine.hpp"
#include "ui/UiTypes.hpp"

namespace npide {
class TextDocument;
class DocumentAnalyzer;
class AutoFixEngine;
class ImeBridge;
struct AnalysisResult;
}  // namespace npide

namespace npide::ui {

class D2DContext;
class FontManager;
class ThemeManager;
class ImageAssets;

struct EditorViewportContext {
    D2DContext* d2d = nullptr;
    FontManager* fonts = nullptr;
    ThemeManager* theme = nullptr;
    ImageAssets* icons = nullptr;
    DocumentAnalyzer* analyzer = nullptr;
    AutoFixEngine* autoFix = nullptr;
    ImeBridge* ime = nullptr;

    std::function<std::vector<Diagnostic>()> diagnosticsProvider;
    std::function<void()> onCaretChanged;
    std::function<void()> onSelectionChanged;
    std::function<void()> onDocumentEdited;
    std::function<void()> onScrollChanged;
    std::function<void(int steps)> onZoomRequested;
    std::function<void(Size caretOffset, bool explicitRequest)> onCompletionRequested;
    std::function<void()> onCompositionChanged;
    std::function<void(PointF clientPoint, bool fromKeyboard)> onContextMenuRequested;
    std::function<void(Size targetOffset)> onGoToDefinitionRequested;
    // v1.1.0 (GUI-UX-01): hover diagnostic card asks the host to open the
    // existing Quick Fix entry point; the card itself never applies edits and
    // stays disabled for read-only large files.
    std::function<void(const Diagnostic& diagnostic)> onQuickFixRequested;
};

class EditorViewport {
public:
    EditorViewport();
    ~EditorViewport();

    EditorViewport(const EditorViewport&) = delete;
    EditorViewport& operator=(const EditorViewport&) = delete;

    void initialize(const EditorViewportContext& context);

    void setBounds(const RectF& bounds);
    const RectF& bounds() const { return bounds_; }

    void setDocument(std::shared_ptr<TextDocument> document, DocumentAnalyzer* analyzer);
    std::shared_ptr<TextDocument> document() const { return document_; }
    void setSettings(const EditorSettings& settings);
    const EditorSettings& settings() const { return settings_; }
    void setFocused(bool focused);
    bool focused() const { return focused_; }
    void setReadOnly(bool readOnly);
    // Overlay scrollbars (UQ-03 default on): thin translucent thumbs that grow
    // on hover and stop covering the end of long lines. Configurable through
    // editor.overlayScrollbars; the host calls this from applySettings().
    void setOverlayScrollbars(bool enabled);
    bool overlayScrollbars() const { return overlayScrollbars_; }

    // ---- geometry / caret ------------------------------------------------
    Caret caret() const { return caret_; }
    void setCaret(const Caret& caret);
    void setCaretOffset(Size offset, bool select = false);
    Size caretOffset() const;
    void selectAll();
    std::string selectedText() const;
    Size selectionCharacterCount() const;
    void ensureCaretVisible();
    Position positionAt(PointF point);
    Size offsetAt(PointF point);
    RectF caretRect();

    float scrollY() const { return scrollY_; }
    void setScrollY(float y);
    void scrollToLine(Size line, bool center = false);
    void revealOffset(Size offset, bool select = false);
    void gotoPosition(Position position, bool select = false);
    int visibleFirstLine() const;
    int visibleLineCount() const;
    Size lineCount() const;

    // ---- rendering --------------------------------------------------------
    void paint(D2DContext& context);
    void invalidateLayout();
    void onBlinkTimer();          // toggles caret visibility
    void resetCaretBlink();
    bool caretVisible() const { return caretVisible_; }

    // ---- input ------------------------------------------------------------
    bool handleKeyDown(WPARAM wParam, LPARAM lParam);
    bool handleChar(wchar_t character);
    bool handleMouseDown(PointF point, int clickCount, bool shift, bool ctrl);
    bool handleMouseMove(PointF point, bool dragging);
    bool handleMouseUp(PointF point);
    bool handleMouseWheel(PointF point, float delta, bool ctrl);
    void handleMouseLeave();
    // Hover affordances (scrollbar expansion, fold arrows, diagnostic card).
    // Returns true when the hover state changed and a repaint is needed.
    bool handleMouseHover(PointF point);
    CursorShape cursorAt(PointF point) const;

    // ---- IME ---------------------------------------------------------------
    void beginImeComposition();
    void updateImeComposition(std::wstring_view text);
    void endImeComposition();
    std::wstring_view compositionText() const { return compositionText_; }
    // Screen/client position used for the IME composition window.
    POINT compositionCaretPoint();

    // ---- edit actions -------------------------------------------------------
    void copySelection();
    void cutSelection();
    void pasteClipboard();
    void undo();
    void redo();
    void insertCompletion(std::string_view text);
    void replaceSelection(std::string_view text, bool recordUndo = true);
    void insertTextAtCaret(std::string_view text);
    void toggleComment();
    void duplicateLine();
    void deleteLine();
    void moveLine(bool up);
    void indentSelection(bool outdent);
    void trimTrailingWhitespace();

    // ---- find ----------------------------------------------------------------
    void setSearchHighlights(std::vector<SearchMatch> matches, Size currentOffset);
    void clearSearchHighlights();
    Size currentSearchOffset() const { return currentSearchOffset_; }

    // ---- diagnostics ----------------------------------------------------------
    const AnalysisResult* analysis() const;
    std::string wordAtCaret() const;

    float lineHeight() const;
    float charWidth() const;
    float gutterWidth() const;
    void notifyThemeChanged();

private:
    struct LineLayout {
        std::uint64_t revision = 0;
        std::uint64_t themeGeneration = 0;
        float width = 0.0f;
        ::Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    };
    struct HandleState {
        bool dragging = false;
        bool shiftAnchor = false;
        PointF origin{};
        Size anchorOffset = 0;
    };

    void ensureMetrics();
    void rebuildWrapMap();
    void updateChangedLine(Size line);
    Size visualLineCount() const;
    Size visualIndexOf(Size logicalLine, Size byteColumn);
    float visualLineTop(Size visualIndex) const;
    Size logicalLineForVisual(Size visualIndex, Size* segment) const;
    float lineTop(Size logicalLine) const;
    float contentHeight() const;
    float textAreaWidth() const;
    float contentLeft() const;
    float contentTop() const;
    float maxContentWidth();

    IDWriteTextLayout* layoutForLine(Size line, float width);
    float columnX(Size line, Size byteColumn);
    Size columnAtX(Size line, float x);

    void drawGutter(D2DContext& ctx);
    void drawCurrentLine(D2DContext& ctx);
    void drawSelection(D2DContext& ctx);
    void drawIndentGuides(D2DContext& ctx);
    void drawSquiggles(D2DContext& ctx);
    void drawSearchHighlights(D2DContext& ctx);
    void drawTextLines(D2DContext& ctx);
    void drawBracketMatch(D2DContext& ctx);
    void drawCaret(D2DContext& ctx);
    void drawScrollbars(D2DContext& ctx);
    void drawImeComposition(D2DContext& ctx);
    void drawDiagnosticCard(D2DContext& ctx);
    void drawFoldArrow(D2DContext& ctx, Size line, float top);
    bool hasFoldAt(Size line) const;
    int diagnosticAt(PointF point) const;
    float scrollbarInset() const;
    RectF verticalScrollbarRect() const;
    RectF horizontalScrollbarRect() const;

    void onDocumentChanged(const DocumentChange& change);
    void onCaretMoved(bool selectionChanged);
    void notifyEdited();
    void applyMicroEdit(const std::vector<TextEdit>& edits, const std::optional<Caret>& caretAfter,
                        bool coalesce);
    void deleteSelection();
    void insertNewLine();
    void insertTabCharacter();
    void backspace();
    void deleteForward();
    void moveCaretLines(int direction, bool select);
    void moveCaretHorizontal(int direction, bool select, bool byWord);
    void moveCaretHomeEnd(bool end, bool select);
    void moveCaretPage(int direction, bool select);
    std::string lineText(Size line) const;
    std::string eolString() const;
    std::string replaceEol(std::string_view text) const;
    std::string textSnapshot() const;
    void copyToClipboard(std::wstring_view text);
    std::wstring readClipboard() const;
    void clampScroll();
    void ensureLineCount();

    EditorViewportContext context_;
    RectF bounds_;
    std::shared_ptr<TextDocument> document_;
    DocumentAnalyzer* analyzer_ = nullptr;
    EditorSettings settings_;
    std::vector<SearchMatch> searchMatches_;
    std::vector<Diagnostic> diagnostics_;
    Size currentSearchOffset_ = 0;
    Size currentSearchIndex_ = static_cast<Size>(-1);

    // Caret and selection.
    Caret caret_;
    bool caretVisible_ = true;
    bool focused_ = false;
    bool readOnly_ = false;
    float goalColumn_ = 0.0f;

    // Scrolling.
    float scrollY_ = 0.0f;
    float scrollX_ = 0.0f;
    bool draggingVScroll_ = false;
    bool draggingHScroll_ = false;
    PointF scrollDragOrigin_{};
    float scrollDragStart_ = 0.0f;

    // Mouse selection.
    HandleState mouse_;
    PointF lastMouse_{};

    // IME composition.
    std::wstring compositionText_;
    wchar_t pendingSurrogate_ = 0;
    bool composing_ = false;

    // Layout / caches.
    bool metricsDirty_ = true;
    float lineHeight_ = 20.0f;
    float charWidth_ = 9.0f;
    float gutterWidth_ = 0.0f;
    Size lineCountCache_ = 0;
    float textAreaWidthCache_ = 0.0f;
    std::vector<std::uint32_t> wrapCounts_;
    std::vector<std::uint32_t> wrapStarts_;
    bool wrapMapDirty_ = true;
    std::unordered_map<Size, LineLayout> lineLayouts_;
    std::uint64_t documentRevision_ = 0;
    std::uint64_t themeGeneration_ = 0;
    Size changeListenerToken_ = 0;
    bool hasChangeListener_ = false;
    // v1.1.0 overlay scrollbar / hover state (GUI-UX-01).
    bool overlayScrollbars_ = true;
    bool hoverVerticalScrollbar_ = false;
    bool hoverHorizontalScrollbar_ = false;
    int hoverDiagnostic_ = -1;
    int hoverFoldLine_ = -1;
    bool quickFixHovered_ = false;
    RectF quickFixButtonRect_{};
    unsigned long long scrollbarRevealTick_ = 0;
    std::string cachedText_;
    bool textCacheDirty_ = true;
    std::uint64_t textCacheRevision_ = 0;
};

}  // namespace npide::ui
