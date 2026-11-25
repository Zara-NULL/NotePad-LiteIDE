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
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/Settings.hpp"
#include "core/Types.hpp"
#include "editor/SearchEngine.hpp"
#include "intelligence/Types.hpp"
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

// v1.2.0 T2.1: one same-symbol occurrence inside the active document. The
// viewport paints read references and write references (assignment LHS / ++ /
// --) with different frame colours and adds scrollbar ruler ticks.
struct SymbolOccurrence {
    Size line = 0;
    Size startColumn = 0;  // UTF-8 byte columns
    Size endColumn = 0;
    bool write = false;
};

// v1.2.0 T2.2: clickable inline CodeLens badge at the end of a declaration
// line ("N refs"). `offset` is the declaration's identifier offset; activating
// the badge asks the host to run Find All References for it.
struct CodeLensEntry {
    Size line = 0;
    Size offset = 0;
    std::string text;
};

// v1.2.0 T2.1: dual-source hover symbol card content assembled by the host
// (LSP hover first, then WorkspaceSymbolIndex / ContextDependencyResolver).
struct SymbolHoverCard {
    bool visible = false;
    std::string title;   // prototype / markdown first line
    std::string kind;    // function / class / variable / macro / ...
    std::string detail;  // definition file:line, container, #include origin
    std::string footer;  // reference count / hint
};

// v1.2.0 T2.2: parameter signature card shown after '(' / ','.
struct SignatureCard {
    bool visible = false;
    std::string header;  // "int add(int left, int right)"
    std::vector<std::string> parameters;
    std::size_t activeParameter = 0;
    std::string source;  // "LSP" or "静态原型"
};

// v1.2.0 T2.2: Alt+F12 read-only peek overlay (definition line +/- 10).
struct PeekPreview {
    bool visible = false;
    std::string title;               // "file:line"
    std::vector<std::string> lines;  // raw preview lines
    int highlightLine = -1;          // index into `lines`
};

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
    // v1.2.0 T2.1/T2.2: the host assembles the hover card content (LSP hover
    // first, local symbol index / dependency resolver as fallback).
    std::function<void(std::string word, PointF anchor)> onSymbolHoverRequested;
    std::function<void()> onSymbolHoverCleared;
    // v1.2.0 T2.2: '(' or ',' typed -> the host resolves the signature card.
    std::function<void(Size caretOffset)> onSignatureHelpRequested;
    // v1.2.0 T2.2: "N refs" CodeLens badge clicked / Alt+F12 peek requested.
    std::function<void(Size declaratorOffset)> onCodeLensActivated;
};

// v1.3.0 T2.5 (XREF-R8-01 / BR-64): head-less signature-help context scanner.
// Scans forward from the beginning of the statement that contains `caretOffset`
// (with a bounded look-back) while skipping string literals and comments, then
// locates the innermost unmatched '(' and counts the top-level commas after it.
// The scan still works after the user typed ',' or inside nested calls, which is
// exactly what the old "caret must be right after '('" check rejected. It is a
// pure function so the host command stays a thin wrapper and the comma /
// nesting cases are unit-testable without a window.
struct SignatureScan {
    bool found = false;
    Size openParen = 0;    // byte offset of the innermost unmatched '('
    Size calleeStart = 0;  // byte offset of the callee identifier
    Size calleeEnd = 0;
    Size activeParameter = 0;  // top-level ',' seen between '(' and the caret
};

SignatureScan ScanSignatureContext(std::string_view text, Size caretOffset);

// v1.3.0 T2.5 (XREF-R8-01 / BR-64): pure navigation-history stack helpers shared
// with MainWindow's Alt+Left / Alt+Right history. MainWindow owns the storage
// (the members predate this change); these helpers own the exact push / back /
// forward semantics so the A -> B -> C round trip can be replayed head-less:
//   push(source) before a jump, push(destination) once the jump has landed.
// Back / forward only move the cursor inside the already-recorded history, so a
// first Alt+Left fires immediately and Alt+Right returns to the exact origin.
bool NavigationHistoryPush(std::vector<std::pair<std::string, Position>>& history,
                           std::size_t& index, const std::string& file, Position position,
                           std::size_t maxEntries = 100);
std::optional<std::pair<std::string, Position>> NavigationHistoryBack(
    const std::vector<std::pair<std::string, Position>>& history, std::size_t& index);
std::optional<std::pair<std::string, Position>> NavigationHistoryForward(
    const std::vector<std::pair<std::string, Position>>& history, std::size_t& index);

// v1.3.0 T2.5 (XREF-R8-01 / BR-64): member-access context used by completion
// filtering. Recognises '.', '::' and C/C++/Rust `->` immediately before the
// caret (the v1.2.0 helper only knew '.' and ':'), so `ptr->` keeps the
// IntelliSense popup open and filters it to members.
bool IsMemberAccessContext(std::string_view text, Size offset);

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
    // v1.4.0 T0.1 (CORE-R9-01 / BR-70): visibleFirstLine() used to conflate two
    // spaces — it returned a *document* line, while every paint/layout loop fed
    // it back into logicalLineForVisual() as a *visual* row index, so a single
    // collapsed block made the row numbers explode and the whole viewport went
    // blank after scrolling. The two queries are now separate:
    //   * visibleFirstVisualLine() — display row at the top of the viewport;
    //   * visibleFirstDocLine()    — document line shown on that row.
    // Render code must start from the visual index and map each row exactly once
    // through docLineForDisplayLine()/logicalLineForVisual().
    int visibleFirstVisualLine() const;
    int visibleFirstDocLine() const;
    // Backwards-compatible alias for visibleFirstDocLine() (the pre-v1.4.0
    // contract of this public accessor).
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

    // ---- v1.2.0 xref surface (T2.1 / T2.2 / T2.5) ---------------------------
    // Same-symbol read/write occurrences of the word under the caret. The host
    // debounces the call by 120 ms; the viewport only stores + paints them.
    void refreshSymbolHighlights();
    void clearSymbolHighlights();
    bool symbolHighlightsActive() const { return !symbolOccurrences_.empty(); }
    Size symbolHighlightCount() const { return symbolOccurrences_.size(); }
    bool symbolHighlightIsWrite(Size index) const;
    const std::string& symbolHighlightWord() const { return symbolHighlightWord_; }

    // Dual-source hover symbol card (content assembled by the host).
    void setSymbolHoverCard(SymbolHoverCard card);
    void clearSymbolHoverCard();
    bool symbolHoverCardVisible() const { return hoverCard_.visible; }
    const SymbolHoverCard& symbolHoverCard() const { return hoverCard_; }
    const std::string& hoveredWord() const { return hoverWord_; }

    // Signature help card (LSP or local prototype).
    void showSignatureCard(SignatureCard card);
    void clearSignatureCard();
    bool signatureCardVisible() const { return signatureCard_.visible; }
    const SignatureCard& signatureCard() const { return signatureCard_; }

    // Alt+F12 read-only peek overlay.
    void showPeekPreview(PeekPreview preview);
    void hidePeekPreview();
    bool peekVisible() const { return peek_.visible; }
    const PeekPreview& peekPreview() const { return peek_; }

    // Inline CodeLens ("N refs") entries supplied by the host.
    void setCodeLensEntries(std::vector<CodeLensEntry> entries);
    const std::vector<CodeLensEntry>& codeLensEntries() const { return codeLens_; }

    // v1.2.0 T0.4: asynchronous semantic-token colour overlay. `style` is a
    // StyleId byte; the host guarantees generation/version checks.
    struct SemanticOverlaySpan {
        Size line = 0;
        Size startColumn = 0;
        Size endColumn = 0;
        std::uint8_t style = 0;
    };
    void setSemanticOverlay(std::vector<SemanticOverlaySpan> spans);
    void clearSemanticOverlay();
    Size semanticOverlaySpanCount() const { return semanticOverlay_.size(); }

    // Hides peek / signature / snippet UI. Returns true when something closed
    // (so the host does not also run the default Escape handling).
    bool dismissTransientOverlays();
    bool snippetSessionActive() const { return snippet_.active; }
    // v1.3.0 T2.7 (BR-65): snippet session introspection. Slots are byte offsets
    // into the live document and stay in sync while the active placeholder is
    // edited (typing no longer destroys the session).
    Size snippetSlotCount() const { return snippet_.slots.size(); }
    Size snippetNextSlot() const { return snippet_.next; }
    Size snippetSlotStart(Size index) const;
    Size snippetSlotEnd(Size index) const;
    Size snippetFinalCaret() const { return snippet_.finalCaret; }

    // ---- v1.3.0 T2.1 code folding ------------------------------------------
    // Foldable regions come from DocumentAnalyzer::AnalysisResult::folds; the
    // host may push them again after every analysis. Folding is a pure view
    // transform: document text, undo history and analyzer state are untouched.
    // The user's collapsed set survives edits via line-drift compensation.
    void setFoldRegions(std::vector<FoldRegion> regions);
    const std::vector<FoldRegion>& foldRegions() const { return foldRegions_; }
    bool hasFoldableRegion(Size docLine) const;
    bool isFoldStartFolded(Size docLine) const;
    Size foldedStartCount() const { return foldedRegions_.size(); }
    // Toggles the collapsed state of the region starting at `docLine`.
    bool toggleFold(Size docLine);
    void unfoldAll();
    // Body lines currently hidden across all collapsed regions.
    Size foldedHiddenLineCount() const;
    // Lines hidden by the collapsed region that starts at `docLine` (0 when the
    // line has no region or the region is expanded); feeds the "... N 行" chip.
    Size foldHiddenLineCount(Size docLine) const;
    bool lineHiddenByFold(Size docLine) const;
    Size totalDisplayLineCount() const;              // fold + word-wrap aware
    Size displayLineForDocLine(Size docLine) const;  // Size(-1) when hidden
    Size docLineForDisplayLine(Size displayLine) const;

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
    // v1.2.0 T2.1/T2.2/T2.5 rendering helpers.
    void drawSymbolOccurrences(D2DContext& ctx);
    void drawSymbolRulerTicks(D2DContext& ctx);
    void drawSymbolHoverCard(D2DContext& ctx);
    void drawSignatureCard(D2DContext& ctx);
    void drawPeekOverlay(D2DContext& ctx);
    void drawCodeLens(D2DContext& ctx);
    void drawCtrlHoverUnderline(D2DContext& ctx);
    void updateHoverWord(PointF point);
    void endSnippetSession();
    void activateCodeLens(std::size_t index);
    void drawFoldArrow(D2DContext& ctx, Size line, float top);
    void drawFoldChips(D2DContext& ctx);
    bool hasFoldAt(Size line) const;
    // v1.3.0 T2.1 fold layout helpers (lazy; identity fast path when unfolded).
    Size foldEndFor(Size startLine) const;
    void pruneFoldedRegions();
    void ensureFoldLayout() const;
    void rebuildFoldLayout() const;
    void syncFoldRegionsFromAnalysis();
    void compensateFoldsForChange(const DocumentChange& change);
    void sanitizeCaretOutOfFolds();
    // v1.4.0 T4.7 (HL-R9-01 / BR-78): keep live snippet placeholder byte offsets
    // in sync with every buffer change (typing / Backspace / Delete / undo /
    // redo / paste). One mapping for all edit paths means the session survives
    // in-place placeholder edits and Tab still reaches the following tabstops.
    void syncSnippetSlotsForChange(const DocumentChange& change);
    void remapSnippetSlotsForChange(Size editStart, Size removedLength, Size insertedLength);
    // undo()/redo() only emit an opaque DocumentChange (offset/length 0), so the
    // placeholder offsets are re-derived from the before/after text diff.
    void syncSnippetSlotsAfterTextRestore(const std::string& beforeText);
    bool snippetEditStaysInSession(Size editStart, Size editEnd) const;
    // v1.4.1 T4.1 (UI-R10-01 / BR-90): closes the snippet session when a restore
    // removed the whole inserted block, so no [pos, pos) ghost slot can hijack Tab.
    void endSnippetIfInsertionReverted();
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

    // ---- v1.2.0 xref surface state (T2.1 / T2.2 / T0.4 / T2.5) --------------
    std::vector<SymbolOccurrence> symbolOccurrences_;
    std::string symbolHighlightWord_;
    std::string hoverWord_;
    PointF hoverWordAnchor_{};
    Size hoverWordLine_ = 0;
    Size hoverWordStart_ = 0;
    Size hoverWordEnd_ = 0;
    SymbolHoverCard hoverCard_;
    SignatureCard signatureCard_;
    std::vector<CodeLensEntry> codeLens_;
    std::vector<RectF> codeLensHitRects_;
    int codeLensHover_ = -1;
    PeekPreview peek_;
    std::vector<SemanticOverlaySpan> semanticOverlay_;
    struct SnippetSlot {
        Size start = 0;
        Size end = 0;
    };
    struct SnippetSession {
        bool active = false;
        std::vector<SnippetSlot> slots;
        std::size_t next = 0;
        Size finalCaret = 0;
        // v1.4.1 T4.1 (UI-R10-01 / BR-90): baseline of the block inserted by
        // insertCompletion() so a full undo can be recognised even when every
        // placeholder has collapsed to [pos, pos).
        Size insertStart = 0;
        std::string insertedText;
    };
    SnippetSession snippet_;
    // v1.4.1 T4.1: set by the change listener for a restore that carried a real
    // range; undo()/redo() skip the legacy O(n) text-diff fallback in that case.
    bool lastRestoreRangeValid_ = false;

    // ---- v1.3.0 T2.1 fold state -------------------------------------------
    // Foldable regions reported by the analyzer (sorted by start line).
    std::vector<FoldRegion> foldRegions_;
    // Collapsed regions the user toggled: start line -> inclusive end line, in
    // *document* line space. Re-anchored on every buffer change (line drift).
    std::map<Size, Size> foldedRegions_;
    // Lazy display<->document map. `active == false` means "no collapsed region
    // in a valid state", and every existing (wrap-only) mapping path is used
    // unchanged so the v1.2.0 behaviour/performance is preserved.
    struct FoldLayout {
        bool valid = false;
        bool active = false;
        std::vector<Size> displayToDoc;                  // display row -> doc line
        std::vector<std::uint32_t> docToDisplayStart;    // doc line -> first row
        std::vector<std::uint8_t> hidden;                // doc line -> 1 when hidden
        Size totalDisplay = 0;
    };
    mutable FoldLayout foldLayout_;
    mutable bool foldLayoutDirty_ = true;
    Size lastKnownLineCount_ = 0;
    // Chip hit boxes recorded by the last paint ("... N 行" click target).
    std::vector<std::pair<Size, RectF>> foldChipRects_;
};

}  // namespace npide::ui
