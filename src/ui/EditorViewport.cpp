// SPDX-License-Identifier: MIT
// Direct2D editor viewport implementation.
#include "ui/EditorViewport.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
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
#include "intelligence/WorkspaceSymbolIndex.hpp"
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
// v1.3.0 T2.1: clickable fold-arrow hot zone at the left edge of the gutter.
constexpr float kFoldArrowZone = 18.0f;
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

// ---- v1.2.0 xref helpers -------------------------------------------------

// Extracts the identifier around `column` (byte columns) from one line.
std::string WordAtColumn(const std::string& line, Size column, Size* startOut, Size* endOut) {
    Size start = std::min(column, line.size());
    while (start > 0 && IsWordCodePoint(static_cast<unsigned char>(line[start - 1]))) --start;
    Size end = std::min(column, line.size());
    while (end < line.size() && IsWordCodePoint(static_cast<unsigned char>(line[end]))) ++end;
    if (startOut != nullptr) *startOut = start;
    if (endOut != nullptr) *endOut = end;
    return line.substr(start, end - start);
}

// Heuristic read/write classification for one occurrence (T2.1).
// Writes: assignment LHS ("x =", "x +=", ...), increment/decrement, and the
// declarator of a definition ("Type name =", "Type name;"). Everything else is
// a read reference.
bool LooksLikeWrite(const std::string& line, Size start, Size end) {
    const auto skipSpace = [&line](Size at) {
        while (at < line.size() && (line[at] == ' ' || line[at] == '\t')) ++at;
        return at;
    };
    // Trailing ++ / -- (postfix) or preceding ++ / -- (prefix).
    Size after = skipSpace(end);
    if (after + 1 < line.size() && line[after] == '+' && line[after + 1] == '+') return true;
    if (after + 1 < line.size() && line[after] == '-' && line[after + 1] == '-') return true;
    if (start >= 2 && line[start - 1] == '+' && line[start - 2] == '+') return true;
    if (start >= 2 && line[start - 1] == '-' && line[start - 2] == '-') return true;
    if (after < line.size()) {
        const char next = line[after];
        // Compound assignment: += -= *= /= %= &= |= ^= <<= >>=
        if ((next == '+' || next == '-' || next == '*' || next == '/' || next == '%' ||
             next == '&' || next == '|' || next == '^') &&
            after + 1 < line.size() && line[after + 1] == '=') {
            return true;
        }
        if (next == '=' && (after + 1 >= line.size() || line[after + 1] != '=')) return true;
    }
    // Declarator: previous token is a type-ish identifier.
    Size before = start;
    while (before > 0 && (line[before - 1] == ' ' || line[before - 1] == '\t')) --before;
    if (before > 0) {
        const char prev = line[before - 1];
        const bool typeLike = IsWordCodePoint(static_cast<unsigned char>(prev)) ||
                              prev == '*' || prev == '&' || prev == '>';
        if (typeLike && after < line.size() &&
            (line[after] == ';' || line[after] == '=' || line[after] == ',' ||
             line[after] == ')')) {
            // Only a definition line (no '(' before the declarator).
            const std::string prefix = line.substr(0, before);
            if (prefix.find('(') == std::string::npos) return true;
        }
    }
    return false;
}

// v1.2.0 T2.5: parses a snippet template with ${N:default} / $N placeholders.
struct ParsedSnippet {
    std::string plain;
    // (slotStart, slotEnd) in `plain`, ordered by tabstop index 1..N.
    std::vector<std::pair<Size, Size>> slots;
    Size finalCaret = static_cast<Size>(-1);
};

ParsedSnippet ParseSnippetTemplate(std::string_view templateText) {
    ParsedSnippet parsed;
    parsed.plain.reserve(templateText.size());
    std::vector<std::pair<int, std::pair<Size, Size>>> ordered;
    for (std::size_t i = 0; i < templateText.size();) {
        const char ch = templateText[i];
        const bool isMarker = ch == '$' && i + 1 < templateText.size() &&
                              (templateText[i + 1] == '{' ||
                               (templateText[i + 1] >= '0' && templateText[i + 1] <= '9'));
        if (!isMarker) {
            parsed.plain.push_back(ch);
            ++i;
            continue;
        }
        std::size_t cursor = i + 1;
        bool braced = false;
        if (templateText[cursor] == '{') {
            braced = true;
            ++cursor;
        }
        int index = 0;
        bool haveIndex = false;
        while (cursor < templateText.size() && templateText[cursor] >= '0' &&
               templateText[cursor] <= '9') {
            index = index * 10 + (templateText[cursor] - '0');
            haveIndex = true;
            ++cursor;
        }
        if (!haveIndex) {
            parsed.plain.push_back(ch);
            ++i;
            continue;
        }
        std::string defaultValue;
        if (braced) {
            if (cursor < templateText.size() && templateText[cursor] == ':') {
                ++cursor;
                while (cursor < templateText.size() && templateText[cursor] != '}') {
                    defaultValue.push_back(templateText[cursor]);
                    ++cursor;
                }
            }
            if (cursor >= templateText.size() || templateText[cursor] != '}') {
                // Malformed placeholder: keep the raw text.
                parsed.plain.append(templateText.substr(i, cursor - i));
                i = cursor;
                continue;
            }
            ++cursor;  // consume '}'
        }
        i = cursor;
        const Size slotStart = parsed.plain.size();
        parsed.plain += defaultValue;
        const Size slotEnd = parsed.plain.size();
        if (index == 0) {
            parsed.finalCaret = slotStart;
        } else {
            ordered.push_back({index, {slotStart, slotEnd}});
        }
    }
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& entry : ordered) parsed.slots.push_back(entry.second);
    if (parsed.finalCaret == static_cast<Size>(-1)) parsed.finalCaret = parsed.plain.size();
    return parsed;
}

// ---- v1.3.0 T2.5 signature-scan byte helpers -----------------------------
bool IsIdentByte(char ch) {
    const unsigned char byte = static_cast<unsigned char>(ch);
    return ch == '_' || std::isalnum(byte) != 0 || byte >= 0x80;
}

bool IsIdentStartByte(char ch) {
    const unsigned char byte = static_cast<unsigned char>(ch);
    return ch == '_' || std::isalpha(byte) != 0 || byte >= 0x80;
}

}  // namespace

// v1.3.0 T2.5 (XREF-R8-01 / BR-64): signature-help context scanner. The old
// implementation required the byte right before the caret to be '(' and bailed
// out on every other keystroke, so typing ',' (the second, third, ... argument)
// never refreshed activeParameter. Scanning forward from the statement start and
// keeping a small stack of open '(' frames both skips nested calls / strings and
// yields the comma count of the innermost still-unclosed call.
SignatureScan ScanSignatureContext(std::string_view text, Size caretOffset) {
    SignatureScan result;
    if (text.empty()) return result;
    const Size caret = std::min<Size>(caretOffset, text.size());
    if (caret == 0) return result;
    // Bounded look-back keeps the scan O(8 KB) per keystroke. Snapping to the
    // line start means the string/comment state at the origin is clean.
    constexpr Size kMaxLookBack = 8192;
    Size scanStart = caret > kMaxLookBack ? caret - kMaxLookBack : 0;
    while (scanStart > 0 && text[scanStart - 1] != '\n') --scanStart;
    struct OpenFrame {
        Size offset = 0;
        Size commas = 0;
        // v1.4.0 T4.7 (HL-R9-01 / BR-78): brace / bracket nesting that was open
        // when this '(' was pushed. A ',' only advances the parameter count at the
        // frame's own nesting level, so `foo({1, 2}, x)` and `foo(a[i, j], x)`
        // stay on parameter 0/1 instead of counting the inner separators.
        int braceBase = 0;
        int bracketBase = 0;
    };
    std::vector<OpenFrame> stack;
    int braceDepth = 0;
    int bracketDepth = 0;
    bool inString = false;
    char quote = 0;
    bool inLineComment = false;
    bool inBlockComment = false;
    for (Size i = scanStart; i < caret; ++i) {
        const char ch = text[i];
        if (inLineComment) {
            if (ch == '\n') inLineComment = false;
            continue;
        }
        if (inBlockComment) {
            if (ch == '*' && i + 1 < caret && text[i + 1] == '/') {
                inBlockComment = false;
                ++i;
            }
            continue;
        }
        if (inString) {
            if (ch == '\\') {
                if (i + 1 < caret) ++i;
                continue;
            }
            if (ch == quote) inString = false;
            continue;
        }
        if (ch == '/' && i + 1 < caret) {
            if (text[i + 1] == '/') {
                inLineComment = true;
                ++i;
                continue;
            }
            if (text[i + 1] == '*') {
                inBlockComment = true;
                ++i;
                continue;
            }
        }
        if (ch == '"' || ch == '\'' || ch == '`') {
            inString = true;
            quote = ch;
            continue;
        }
        if (ch == '{') {
            ++braceDepth;
            continue;
        }
        if (ch == '}') {
            if (braceDepth > 0) --braceDepth;
            continue;
        }
        if (ch == '[') {
            ++bracketDepth;
            continue;
        }
        if (ch == ']') {
            if (bracketDepth > 0) --bracketDepth;
            continue;
        }
        if (ch == '(') {
            stack.push_back(OpenFrame{i, 0, braceDepth, bracketDepth});
            continue;
        }
        if (ch == ')') {
            if (!stack.empty()) stack.pop_back();
            continue;
        }
        if (ch == ',' && !stack.empty() && braceDepth == stack.back().braceBase &&
            bracketDepth == stack.back().bracketBase) {
            ++stack.back().commas;
        }
    }
    if (stack.empty()) return result;
    const OpenFrame frame = stack.back();
    // Callee identifier immediately before the unmatched '('.
    Size nameEnd = frame.offset;
    while (nameEnd > scanStart && (text[nameEnd - 1] == ' ' || text[nameEnd - 1] == '\t')) {
        --nameEnd;
    }
    Size nameStart = nameEnd;
    while (nameStart > scanStart && IsIdentByte(text[nameStart - 1])) --nameStart;
    if (nameEnd == nameStart) return result;
    if (!IsIdentStartByte(text[nameStart])) return result;
    result.found = true;
    result.openParen = frame.offset;
    result.calleeStart = nameStart;
    result.calleeEnd = nameEnd;
    result.activeParameter = frame.commas;
    return result;
}

// v1.3.0 T2.5 (XREF-R8-01 / BR-64): navigation-history stack. The host pushes the
// source position before a jump and the destination position after it landed;
// back/forward then only move the cursor inside the recorded list. This makes the
// first Alt+Left fire immediately (index 1 -> 0) and A -> B -> C round-trip
// exactly (B is never skipped and C is never lost).
bool NavigationHistoryPush(std::vector<std::pair<std::string, Position>>& history,
                           std::size_t& index, const std::string& file, Position position,
                           std::size_t maxEntries) {
    if (file.empty()) return false;
    if (!history.empty() && index < history.size()) {
        const auto& current = history[index];
        if (current.first == file && current.second == position) return false;
    }
    if (history.empty()) {
        history.emplace_back(file, position);
        index = 0;
        return true;
    }
    const std::size_t nextIndex = std::min(index + 1, history.size());
    history.resize(nextIndex);  // identical to the old forward-branch truncation
    history.emplace_back(file, position);
    if (maxEntries != 0 && history.size() > maxEntries) {
        const std::size_t drop = history.size() - maxEntries;
        history.erase(history.begin(),
                      history.begin() + static_cast<std::ptrdiff_t>(drop));
    }
    index = history.size() - 1;
    return true;
}

std::optional<std::pair<std::string, Position>> NavigationHistoryBack(
    const std::vector<std::pair<std::string, Position>>& history, std::size_t& index) {
    if (history.empty() || index == 0 || index > history.size()) return std::nullopt;
    --index;
    if (index >= history.size()) return std::nullopt;
    return history[index];
}

std::optional<std::pair<std::string, Position>> NavigationHistoryForward(
    const std::vector<std::pair<std::string, Position>>& history, std::size_t& index) {
    if (history.empty() || index + 1 >= history.size()) return std::nullopt;
    ++index;
    if (index >= history.size()) return std::nullopt;
    return history[index];
}

bool IsMemberAccessContext(std::string_view text, Size offset) {
    if (offset == 0 || offset > text.size()) return false;
    const char last = text[offset - 1];
    if (last == '.' || last == ':') return true;  // . or :: (second ':' typed)
    // C / C++ / Rust pointer member access: `ptr->`.
    if (offset >= 2 && text[offset - 2] == '-' && text[offset - 1] == '>') return true;
    return false;
}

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
    } else {
        documentRevision_ = 0;
    }
    // Switching documents invalidates every xref overlay (T2.1/T2.2/T0.4/T2.5).
    clearSymbolHighlights();
    clearSymbolHoverCard();
    clearSignatureCard();
    hidePeekPreview();
    clearSemanticOverlay();
    codeLens_.clear();
    codeLensHitRects_.clear();
    codeLensHover_ = -1;
    hoverWord_.clear();
    endSnippetSession();
    // v1.3.0 T2.1: fold regions belong to the previous document; reset the whole
    // fold state (document line space changed).
    foldRegions_.clear();
    foldedRegions_.clear();
    foldChipRects_.clear();
    foldLayout_ = FoldLayout{};
    foldLayoutDirty_ = true;
    lastKnownLineCount_ = document_ != nullptr ? document_->lineCount() : 0;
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
        foldLayoutDirty_ = true;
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
            foldLayoutDirty_ = true;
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
    foldLayoutDirty_ = true;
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
    ensureFoldLayout();
    if (foldLayout_.active && foldLayout_.totalDisplay > 0) return foldLayout_.totalDisplay;
    if (settings_.wordWrap && !wrapStarts_.empty()) return wrapStarts_.back();
    // Head-less (no font metrics yet) callers still get the document line count.
    const Size count = lineCountCache_ != 0
                           ? lineCountCache_
                           : (document_ != nullptr ? document_->lineCount() : 0);
    return count == 0 ? 1 : count;
}

float EditorViewport::lineTop(Size logicalLine) const {
    ensureFoldLayout();
    if (foldLayout_.active && logicalLine < foldLayout_.docToDisplayStart.size()) {
        return kTextPaddingTop + static_cast<float>(foldLayout_.docToDisplayStart[logicalLine]) *
                                      lineHeight_;
    }
    if (settings_.wordWrap && logicalLine < wrapStarts_.size()) {
        return kTextPaddingTop + static_cast<float>(wrapStarts_[logicalLine]) * lineHeight_;
    }
    return kTextPaddingTop + static_cast<float>(logicalLine) * lineHeight_;
}

float EditorViewport::visualLineTop(Size visualIndex) const {
    return kTextPaddingTop + static_cast<float>(visualIndex) * lineHeight_;
}

Size EditorViewport::visualIndexOf(Size logicalLine, Size byteColumn) {
    ensureFoldLayout();
    if (foldLayout_.active && logicalLine < foldLayout_.docToDisplayStart.size()) {
        Size segment = 0;
        if (settings_.wordWrap && logicalLine < wrapCounts_.size()) {
            const float x = columnX(logicalLine, byteColumn);
            const float area = std::max(40.0f, textAreaWidthCache_);
            segment = static_cast<Size>(std::max(0.0f, std::floor(x / area)));
            segment = std::min(segment, std::max<Size>(1, wrapCounts_[logicalLine]) - 1);
        }
        return foldLayout_.docToDisplayStart[logicalLine] + segment;
    }
    if (!settings_.wordWrap || wrapStarts_.empty()) return logicalLine;
    const Size start = wrapStarts_[std::min(logicalLine, wrapCounts_.size())];
    const float x = columnX(logicalLine, byteColumn);
    const float area = std::max(40.0f, textAreaWidthCache_);
    const Size segment = static_cast<Size>(std::max(0.0f, std::floor(x / area)));
    return start + segment;
}

Size EditorViewport::logicalLineForVisual(Size visualIndex, Size* segment) const {
    ensureFoldLayout();
    if (foldLayout_.active && !foldLayout_.displayToDoc.empty()) {
        const Size visual = std::min(visualIndex, foldLayout_.displayToDoc.size() - 1);
        const Size line = foldLayout_.displayToDoc[visual];
        if (segment != nullptr) {
            if (line < foldLayout_.docToDisplayStart.size()) {
                *segment = visual - foldLayout_.docToDisplayStart[line];
            } else {
                *segment = 0;
            }
        }
        return line;
    }
    if (!settings_.wordWrap || wrapStarts_.empty()) {
        if (segment != nullptr) *segment = 0;
        const Size count = lineCountCache_ != 0
                               ? lineCountCache_
                               : (document_ != nullptr ? document_->lineCount() : 0);
        return std::min(visualIndex, count == 0 ? 0 : count - 1);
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
    const int first = visibleFirstVisualLine();
    const int count = visibleLineCount() + 2;
    for (int i = 0; i < count; ++i) {
        const Size line = docLineForDisplayLine(static_cast<Size>(std::max(0, first + i)));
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

int EditorViewport::visibleFirstVisualLine() const {
    if (lineHeight_ <= 0.0f) return 0;
    const float relative = std::max(0.0f, scrollY_ - kTextPaddingTop);
    const int visual = static_cast<int>(std::floor(relative / lineHeight_));
    const int total = static_cast<int>(totalDisplayLineCount());
    return std::clamp(visual, 0, std::max(0, total - 1));
}

int EditorViewport::visibleFirstDocLine() const {
    if (document_ == nullptr) return 0;
    const int visual = visibleFirstVisualLine();
    return static_cast<int>(docLineForDisplayLine(static_cast<Size>(std::max(0, visual))));
}

int EditorViewport::visibleFirstLine() const { return visibleFirstDocLine(); }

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
        const int first = visibleFirstVisualLine();
        // v1.3.0 T2.1: the analyzer viewport is expressed in document lines while
        // screen rows skip folded bodies.
        const Size firstDoc = docLineForDisplayLine(static_cast<Size>(std::max(0, first)));
        const Size lastDoc = docLineForDisplayLine(
            static_cast<Size>(std::max(0, first + visibleLineCount() + 2)));
        analyzer_->setViewport(firstDoc, lastDoc + 1);
        analyzer_->analyze();
        syncFoldRegionsFromAnalysis();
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
    drawSymbolOccurrences(ctx);
    drawIndentGuides(ctx);
    drawTextLines(ctx);
    drawFoldChips(ctx);
    drawCtrlHoverUnderline(ctx);
    drawBracketMatch(ctx);
    drawSquiggles(ctx);
    drawCodeLens(ctx);
    drawCaret(ctx);
    drawImeComposition(ctx);
    ctx.popClip();
    drawScrollbars(ctx);
    drawSymbolRulerTicks(ctx);
    drawDiagnosticCard(ctx);
    drawSymbolHoverCard(ctx);
    drawSignatureCard(ctx);
    drawPeekOverlay(ctx);
    ctx.popClip();
}

void EditorViewport::drawCurrentLine(D2DContext& ctx) {
    if (!settings_.highlightCurrentLine || !focused_) return;
    const Theme& theme = context_.theme->theme();
    const Size line = caret_.position.line;
    if (lineHiddenByFold(line)) return;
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
    ensureFoldLayout();
    const Size currentLine = caret_.position.line;
    const int first = visibleFirstVisualLine();
    const int count = visibleLineCount() + 2;
    for (int i = 0; i < count; ++i) {
        const Size visual = static_cast<Size>(first + i);
        Size segment = 0;
        const Size line = logicalLineForVisual(visual, &segment);
        if (line >= lineCountCache_) break;
        if (segment != 0) continue;  // wrap continuation rows share one number/arrow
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
        // v1.3.0 T2.1 fold affordance: a collapsed region always shows its arrow
        // (so the hidden body is discoverable), an expanded one only while the
        // gutter row is hovered — identical to the previous hover-only arrow.
        const bool foldable = hasFoldableRegion(line);
        const bool folded = foldable && isFoldStartFolded(line);
        const bool foldHovered = foldable && hoverFoldLine_ == static_cast<int>(line);
        if (folded || foldHovered) drawFoldArrow(ctx, line, top);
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
                    {bounds_.left + (foldable ? 15.0f : 4.0f), top + lineHeight_ * 0.5f},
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
    ensureFoldLayout();
    const int first = visibleFirstVisualLine();
    const int count = visibleLineCount() + 2;
    const D2D1_COLOR_F color = focused_ ? theme.code.selectionBackground
                                        : theme.code.selectionInactiveBackground;
    for (int i = 0; i < count; ++i) {
        const Size visual = static_cast<Size>(first + i);
        Size segment = 0;
        const Size line = logicalLineForVisual(visual, &segment);
        if (line >= lineCountCache_) break;
        // A wrapped logical line is painted once (segments are handled by the
        // text layout itself); folded body lines never get a selection row.
        if (segment != 0) continue;
        if (line < selection.start.line || line > selection.end.line) continue;
        if (lineHiddenByFold(line)) continue;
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
    ensureFoldLayout();
    const int first = visibleFirstVisualLine();
    const int count = visibleLineCount() + 2;
    const Size firstLine = static_cast<Size>(std::max(0, first));
    const Size lastLine = firstLine + static_cast<Size>(count);
    for (const auto& match : searchMatches_) {
        if (lineHiddenByFold(match.position.line)) continue;
        const Size display = displayLineForDocLine(match.position.line);
        if (display == static_cast<Size>(-1) || display < firstLine || display >= lastLine) continue;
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
    ensureFoldLayout();
    const int first = visibleFirstVisualLine();
    const int count = visibleLineCount() + 2;
    const float baseX = bounds_.left + gutterWidth_ - scrollX_;
    for (int i = 0; i < count; ++i) {
        const Size visual = static_cast<Size>(first + i);
        Size segment = 0;
        const Size line = logicalLineForVisual(visual, &segment);
        if (line >= lineCountCache_) break;
        if (segment != 0) continue;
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
    const int first = visibleFirstVisualLine();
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
        // segment enters the viewport. Folds map rows to document lines, so the
        // check uses the segment returned by the (fold-aware) mapping.
        if (settings_.wordWrap && segment != 0 && visual != static_cast<Size>(first)) continue;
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
        // HL-R7-01: render every highlight the analyzer produced. The previous
        // `treeSitterAvailable` gate discarded the lexical highlights of the
        // eight non-tree-sitter languages (C#/Go/Python/...), leaving plain text.
        if (analysis != nullptr && !analysis->highlights.empty() &&
            analysis->language != LanguageId::PlainText) {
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
        // v1.2.0 T0.4: LSP semantic tokens are drawn on TOP of the lexical
        // highlights (precise macro / field / type-template / readonly colours).
        if (!semanticOverlay_.empty()) {
            for (const auto& span : semanticOverlay_) {
                if (span.line != line) continue;
                const Size startUtf16 =
                    Utf8ColumnToUtf16Column(rawText, std::min(span.startColumn, rawText.size()));
                const Size endUtf16 =
                    Utf8ColumnToUtf16Column(rawText, std::min(span.endColumn, rawText.size()));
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
        const Size display = displayLineForDocLine(position.line);
        if (display == static_cast<Size>(-1)) return;
        if (display < static_cast<Size>(std::max(0, visibleFirstVisualLine())) ||
            display > static_cast<Size>(visibleFirstVisualLine() + visibleLineCount() + 1)) {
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
        if (!lineHiddenByFold(current.line)) {
            const float x = bounds_.left + gutterWidth_ - scrollX_ +
                            columnX(current.line, current.column);
            const float top = bounds_.top + lineTop(current.line) - scrollY_;
            ctx.strokeRect(RectF::FromXYWH(x - 1.0f, top + 1.0f, charWidth_ + 2.0f,
                                           lineHeight_ - 2.0f),
                           theme.code.bracketMatchBackground, 1.5f);
        }
    }
}

void EditorViewport::drawSquiggles(D2DContext& ctx) {
    const Theme& theme = context_.theme->theme();
    ensureFoldLayout();
    const int first = visibleFirstVisualLine();
    const int count = visibleLineCount() + 2;
    const Size firstDisplay = static_cast<Size>(std::max(0, first));
    const Size lastDisplay = firstDisplay + static_cast<Size>(count);
    for (const auto& diagnostic : diagnostics_) {
        if (lineHiddenByFold(diagnostic.range.start.line)) continue;
        const Size display = displayLineForDocLine(diagnostic.range.start.line);
        if (display == static_cast<Size>(-1) || display < firstDisplay || display >= lastDisplay) {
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

bool EditorViewport::hasFoldAt(Size line) const { return hasFoldableRegion(line); }

void EditorViewport::drawFoldArrow(D2DContext& ctx, Size line, float top) {
    const Theme& theme = context_.theme->theme();
    const float centerY = top + lineHeight_ * 0.5f;
    const float x = bounds_.left + 4.0f;
    const bool folded = isFoldStartFolded(line);
    const D2D1_COLOR_F color = folded ? theme.accent : theme.panelMutedForeground;
    if (folded) {
        // Collapsed: right-pointing chevron (click to expand).
        ctx.drawLine({x + 1.0f, centerY - 4.0f}, {x + 5.5f, centerY}, color, 1.6f);
        ctx.drawLine({x + 5.5f, centerY}, {x + 1.0f, centerY + 4.0f}, color, 1.6f);
    } else {
        // Expanded: down-pointing chevron (click to collapse).
        ctx.drawLine({x + 1.0f, centerY - 4.0f}, {x + 4.5f, centerY + 0.5f}, color, 1.5f);
        ctx.drawLine({x + 8.5f, centerY - 4.0f}, {x + 4.5f, centerY + 0.5f}, color, 1.5f);
    }
}

// v1.3.0 T2.1: the "⋯ N 行" summary chip drawn at the end of a collapsed line.
// Clicking the chip expands the region (hit boxes are cached by this paint pass).
void EditorViewport::drawFoldChips(D2DContext& ctx) {
    foldChipRects_.clear();
    if (foldedRegions_.empty() || context_.theme == nullptr || context_.fonts == nullptr ||
        document_ == nullptr) {
        return;
    }
    ensureFoldLayout();
    if (!foldLayout_.active) return;
    const Theme& theme = context_.theme->theme();
    const int first = visibleFirstVisualLine();
    const int count = visibleLineCount() + 2;
    const float baseX = bounds_.left + gutterWidth_ - scrollX_;
    for (int i = 0; i < count; ++i) {
        const Size visual = static_cast<Size>(first + i);
        Size segment = 0;
        const Size line = logicalLineForVisual(visual, &segment);
        if (segment != 0) continue;
        if (!isFoldStartFolded(line)) continue;
        const Size hidden = foldHiddenLineCount(line);
        if (hidden == 0) continue;
        const std::string text = lineText(line);
        const std::string label = "⋯ " + std::to_string(hidden) + " 行";
        const float top = bounds_.top + lineTop(line) - scrollY_;
        if (top > bounds_.bottom || top + lineHeight_ < bounds_.top) continue;
        const float width = context_.fonts->measureWidth(label, context_.fonts->uiSmall()) + 12.0f;
        float left = baseX + columnX(line, text.size()) + 10.0f;
        const float rightLimit = bounds_.right - scrollbarInset() - width - 4.0f;
        if (left > rightLimit) left = std::max(baseX + 4.0f, rightLimit);
        const RectF chip = RectF::FromXYWH(left, top + 1.5f, width, lineHeight_ - 3.0f);
        foldChipRects_.push_back({line, chip});
        const bool hovered = hoverFoldLine_ == static_cast<int>(line);
        ctx.fillRoundedRect(chip, 4.0f, WithAlpha(theme.accent, hovered ? 0.26f : 0.14f));
        ctx.strokeRoundedRect(chip, 4.0f, WithAlpha(theme.accent, hovered ? 0.85f : 0.45f),
                              1.0f);
        ctx.drawText(label, context_.fonts->uiSmall(), chip, theme.accent,
                     DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
    }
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
        // v1.2.0 T2.1/T2.2: identifier hover (dual-source card) and CodeLens.
        updateHoverWord(point);
        const int previousLens = codeLensHover_;
        codeLensHover_ = -1;
        for (std::size_t i = 0; i < codeLensHitRects_.size(); ++i) {
            if (codeLensHitRects_[i].contains(point)) {
                codeLensHover_ = static_cast<int>(i);
                break;
            }
        }
        return hoverVerticalScrollbar_ != previousV || hoverHorizontalScrollbar_ != previousH ||
               hoverDiagnostic_ != previousDiagnostic || hoverFoldLine_ != previousFold ||
               quickFixHovered_ != previousQuickFixHovered || codeLensHover_ != previousLens;
    }
    updateHoverWord(point);
    const int previousLensOutside = codeLensHover_;
    codeLensHover_ = -1;
    return hoverVerticalScrollbar_ != previousV || hoverHorizontalScrollbar_ != previousH ||
           hoverDiagnostic_ != previousDiagnostic || hoverFoldLine_ != previousFold ||
           quickFixHovered_ != previousQuickFixHovered || codeLensHover_ != previousLensOutside;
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

// ------------------------------------------------- v1.2.0 xref surface

void EditorViewport::refreshSymbolHighlights() {
    symbolOccurrences_.clear();
    symbolHighlightWord_.clear();
    if (!document_) return;
    const std::string word = wordAtCaret();
    // Single characters are noise; identifiers longer than 128 bytes are not
    // sensible targets either.
    if (word.size() < 2 || word.size() > 128) return;
    // Keep the debounced scan bounded: huge buffers fall back to the old
    // "no same-symbol highlight" behaviour instead of stalling the UI thread.
    if (document_->length() > 8u * 1024u * 1024u) return;
    // v1.4.0 T4.7 (HL-R9-01 / BR-78): the raw text scan marked every same-named
    // word inside comments and string literals as a reference. Blank them out
    // first (same byte length / line breaks preserved through the shared
    // language-aware lexer) so only real code tokens can become occurrences.
    const std::string rawText = document_->buffer().text();
    const std::string text = BlankCommentsAndStrings(rawText, document_->language());
    // v1.4.1 T4.1 (UI-R10-01 / BR-90): the mask fixed the *occurrence* scan, but a
    // caret sitting inside a comment / string literal still produced a word and
    // highlighted every real identifier with the same name. Reject the caret token
    // itself when the lexer blanked out its first byte.
    const Size caretLine = std::min(caret_.position.line, document_->lineCount() - 1);
    const std::string caretLineText = lineText(caretLine);
    Size caretTokenStart = std::min(caret_.position.column, caretLineText.size());
    while (caretTokenStart > 0 &&
           IsWordCodePoint(static_cast<unsigned char>(caretLineText[caretTokenStart - 1]))) {
        --caretTokenStart;
    }
    const Size caretTokenOffset = document_->buffer().lineStart(caretLine) + caretTokenStart;
    if (caretTokenOffset < text.size() && caretTokenOffset < rawText.size() &&
        text[caretTokenOffset] != rawText[caretTokenOffset]) {
        return;  // caret is inside a comment or a string literal
    }
    const Size wordLength = word.size();
    Size lineStart = 0;
    Size line = 0;
    for (Size i = 0; i <= text.size();) {
        const Size lineEnd = text.find('\n', i);
        const Size effectiveEnd = lineEnd == std::string::npos ? text.size() : lineEnd;
        Size cursor = i;
        while (cursor < effectiveEnd) {
            if (!IsWordCodePoint(static_cast<unsigned char>(text[cursor]))) {
                ++cursor;
                continue;
            }
            const Size tokenStart = cursor;
            while (cursor < effectiveEnd &&
                   IsWordCodePoint(static_cast<unsigned char>(text[cursor]))) {
                ++cursor;
            }
            if (cursor - tokenStart != wordLength) continue;
            if (text.compare(tokenStart, wordLength, word) != 0) continue;
            SymbolOccurrence occurrence;
            occurrence.line = line;
            occurrence.startColumn = tokenStart - lineStart;
            occurrence.endColumn = cursor - lineStart;
            occurrence.write = LooksLikeWrite(text.substr(lineStart, effectiveEnd - lineStart),
                                              occurrence.startColumn, occurrence.endColumn);
            symbolOccurrences_.push_back(occurrence);
            if (symbolOccurrences_.size() >= 2000) break;
        }
        if (lineEnd == std::string::npos) break;
        if (symbolOccurrences_.size() >= 2000) break;
        lineStart = lineEnd + 1;
        ++line;
        i = lineStart;
    }
    symbolHighlightWord_ = word;
}

void EditorViewport::clearSymbolHighlights() {
    symbolOccurrences_.clear();
    symbolHighlightWord_.clear();
}

bool EditorViewport::symbolHighlightIsWrite(Size index) const {
    if (index >= symbolOccurrences_.size()) return false;
    return symbolOccurrences_[index].write;
}

void EditorViewport::setSymbolHoverCard(SymbolHoverCard card) {
    hoverCard_ = std::move(card);
}

void EditorViewport::clearSymbolHoverCard() {
    hoverCard_ = SymbolHoverCard{};
}

void EditorViewport::showSignatureCard(SignatureCard card) {
    card.visible = !card.header.empty() || !card.parameters.empty();
    signatureCard_ = std::move(card);
}

void EditorViewport::clearSignatureCard() { signatureCard_ = SignatureCard{}; }

void EditorViewport::showPeekPreview(PeekPreview preview) {
    preview.visible = !preview.lines.empty() || !preview.title.empty();
    peek_ = std::move(preview);
}

void EditorViewport::hidePeekPreview() { peek_ = PeekPreview{}; }

void EditorViewport::setCodeLensEntries(std::vector<CodeLensEntry> entries) {
    codeLens_ = std::move(entries);
    codeLensHitRects_.assign(codeLens_.size(), RectF{});
    codeLensHover_ = -1;
}

void EditorViewport::setSemanticOverlay(std::vector<SemanticOverlaySpan> spans) {
    semanticOverlay_ = std::move(spans);
}

void EditorViewport::clearSemanticOverlay() { semanticOverlay_.clear(); }

bool EditorViewport::dismissTransientOverlays() {
    bool closed = false;
    if (snippet_.active) {
        endSnippetSession();
        closed = true;
    }
    if (peek_.visible) {
        hidePeekPreview();
        closed = true;
    }
    if (signatureCard_.visible) {
        clearSignatureCard();
        closed = true;
    }
    if (hoverCard_.visible) {
        clearSymbolHoverCard();
        closed = true;
    }
    return closed;
}

void EditorViewport::endSnippetSession() { snippet_ = SnippetSession{}; }

// v1.4.0 T4.7 (HL-R9-01 / BR-78): map every live placeholder boundary through one
// buffer replacement ([offset, offset+removedLength) -> insertedLength bytes).
// Applying it from the document-change listener keeps tabstops exact for typing,
// Backspace / Delete, paste and undo / redo without per-path bookkeeping.
void EditorViewport::syncSnippetSlotsForChange(const DocumentChange& change) {
    if (!snippet_.active || document_ == nullptr) return;
    // v1.4.1 T4.1: undo()/redo() of a normal-size buffer now reports the real
    // restored range, so the common offset mapper handles restores too. Only an
    // opaque restore (oversized buffer) is re-derived from the text diff in
    // syncSnippetSlotsAfterTextRestore().
    if (change.removedLength == 0 && change.insertedLength == 0) return;
    remapSnippetSlotsForChange(change.offset, change.removedLength, change.insertedLength);
}

void EditorViewport::remapSnippetSlotsForChange(Size editStartBase, Size removedLength,
                                                Size insertedLength) {
    if (!snippet_.active || snippet_.slots.empty() || document_ == nullptr) return;
    const long long editStart = static_cast<long long>(editStartBase);
    const long long removed = static_cast<long long>(removedLength);
    const long long inserted = static_cast<long long>(insertedLength);
    const long long editEnd = editStart + removed;
    const long long delta = inserted - removed;
    const long long limit = static_cast<long long>(document_->length());
    const auto clampPos = [limit](long long value) {
        return static_cast<Size>(std::clamp<long long>(value, 0, limit));
    };
    for (SnippetSlot& slot : snippet_.slots) {
        const long long oldStart = static_cast<long long>(slot.start);
        const long long oldEnd = static_cast<long long>(slot.end);
        long long start;
        if (oldStart <= editStart) {
            start = oldStart;  // before the edit, or the insertion point itself
        } else if (oldStart >= editEnd) {
            start = oldStart + delta;  // after the replaced range: net shift
        } else {
            start = editStart;  // boundary fell inside the erased range
        }
        long long end;
        if (oldEnd < editStart) {
            end = oldEnd;
        } else if (oldEnd >= editEnd) {
            end = oldEnd + delta;
        } else {
            end = editStart + inserted;
        }
        if (end < start) end = start;
        slot.start = clampPos(start);
        slot.end = clampPos(end);
    }
    const long long finalCaret = static_cast<long long>(snippet_.finalCaret);
    if (finalCaret < editStart) {
        // unchanged
    } else if (finalCaret >= editEnd) {
        snippet_.finalCaret = clampPos(finalCaret + delta);
    } else {
        snippet_.finalCaret = clampPos(editStart + inserted);
    }
    // v1.4.1 T4.1 (UI-R10-01 / BR-90): keep the inserted-block baseline aligned
    // as well, so a later full undo can be recognised (endSnippetIfInsertionReverted).
    const long long insertStart = static_cast<long long>(snippet_.insertStart);
    if (insertStart >= editEnd) {
        snippet_.insertStart = clampPos(insertStart + delta);
    } else if (insertStart >= editStart) {
        snippet_.insertStart = clampPos(editStart + inserted);
    }
}

// undo()/redo() replace the buffer contents through an opaque change record, so the
// single replaced range is recovered with a common-prefix / common-suffix diff and
// the placeholder offsets are mapped through it exactly like a normal edit.
void EditorViewport::syncSnippetSlotsAfterTextRestore(const std::string& beforeText) {
    if (!snippet_.active || document_ == nullptr) return;
    const std::string afterText = document_->buffer().text();
    constexpr Size kMaxSnippetSyncText = 16u * 1024u * 1024u;
    if (beforeText.size() > kMaxSnippetSyncText || afterText.size() > kMaxSnippetSyncText) {
        endSnippetSession();  // huge buffer: never run an O(n) diff on the UI thread
        return;
    }
    Size prefix = 0;
    const Size maxPrefix = std::min(beforeText.size(), afterText.size());
    while (prefix < maxPrefix && beforeText[prefix] == afterText[prefix]) ++prefix;
    Size suffix = 0;
    while (suffix < maxPrefix - prefix &&
           beforeText[beforeText.size() - 1 - suffix] == afterText[afterText.size() - 1 - suffix]) {
        ++suffix;
    }
    const Size removed = beforeText.size() - prefix - suffix;
    const Size inserted = afterText.size() - prefix - suffix;
    if (removed == 0 && inserted == 0) return;
    remapSnippetSlotsForChange(prefix, removed, inserted);
}

// v1.4.1 T4.1 (UI-R10-01 / BR-90): when an undo/redo restores the buffer to the
// state before insertCompletion(), every placeholder has collapsed to [pos,pos)
// and the still-active session made the next Tab jump into that ghost slot.
// Close the session as soon as the inserted block is gone; a restore that brings
// the block back (undo of an in-place placeholder edit) keeps the session alive.
void EditorViewport::endSnippetIfInsertionReverted() {
    if (!snippet_.active || document_ == nullptr) return;
    for (const SnippetSlot& slot : snippet_.slots) {
        if (slot.end > slot.start) return;  // a live placeholder still exists
    }
    const Size limit = document_->length();
    const Size start = std::min(snippet_.insertStart, limit);
    const Size length = std::min(snippet_.insertedText.size(), limit - start);
    if (length == snippet_.insertedText.size() &&
        document_->buffer().textRange(start, length) == snippet_.insertedText) {
        return;  // the inserted block is present again
    }
    endSnippetSession();
}

// True when the pending deletion still overlaps one of the live placeholders, so
// an in-place Backspace / Delete must shrink the slot instead of ending the
// session (Tab has to keep reaching the following tabstops).
bool EditorViewport::snippetEditStaysInSession(Size editStart, Size editEnd) const {
    if (!snippet_.active) return false;
    const Size lo = std::min(editStart, editEnd);
    const Size hi = std::max(editStart, editEnd);
    for (const SnippetSlot& slot : snippet_.slots) {
        if (hi <= slot.start || lo >= slot.end) continue;
        return true;
    }
    if (lo == hi) {
        for (const SnippetSlot& slot : snippet_.slots) {
            if (lo >= slot.start && lo <= slot.end) return true;
        }
    }
    return false;
}

// ------------------------------------------------- v1.3.0 T2.1 code folding

Size EditorViewport::snippetSlotStart(Size index) const {
    if (index >= snippet_.slots.size()) return 0;
    return snippet_.slots[index].start;
}

Size EditorViewport::snippetSlotEnd(Size index) const {
    if (index >= snippet_.slots.size()) return 0;
    return snippet_.slots[index].end;
}

Size EditorViewport::foldEndFor(Size startLine) const {
    for (const auto& region : foldRegions_) {
        if (region.startLine == startLine && region.endLine > region.startLine) {
            return region.endLine;
        }
    }
    const auto folded = foldedRegions_.find(startLine);
    if (folded != foldedRegions_.end()) return folded->second;
    return startLine;
}

bool EditorViewport::hasFoldableRegion(Size docLine) const {
    for (const auto& region : foldRegions_) {
        if (region.startLine == docLine && region.endLine > region.startLine) return true;
    }
    return foldedRegions_.find(docLine) != foldedRegions_.end();
}

bool EditorViewport::isFoldStartFolded(Size docLine) const {
    return foldedRegions_.find(docLine) != foldedRegions_.end();
}

void EditorViewport::pruneFoldedRegions() {
    const Size count = document_ != nullptr ? document_->lineCount() : 0;
    const bool haveAnalysisRegions = !foldRegions_.empty();
    for (auto it = foldedRegions_.begin(); it != foldedRegions_.end();) {
        const Size start = it->first;
        if (document_ == nullptr || count == 0 || start >= count) {
            it = foldedRegions_.erase(it);
            continue;
        }
        bool analysisHasStart = false;
        for (const auto& region : foldRegions_) {
            if (region.startLine == start && region.endLine > region.startLine) {
                analysisHasStart = true;
                break;
            }
        }
        // A fresh (non-empty) analysis that no longer reports a block at this
        // start line means the construct was edited away: drop the collapsed
        // state instead of hiding unrelated code.
        if (haveAnalysisRegions && !analysisHasStart) {
            it = foldedRegions_.erase(it);
            continue;
        }
        Size end = std::min(foldEndFor(start), count - 1);
        if (end <= start) {
            it = foldedRegions_.erase(it);
            continue;
        }
        it->second = end;
        ++it;
    }
}

void EditorViewport::setFoldRegions(std::vector<FoldRegion> regions) {
    std::vector<FoldRegion> clean;
    clean.reserve(regions.size());
    for (const FoldRegion& region : regions) {
        if (region.endLine <= region.startLine) continue;  // 1-line "fold" is useless
        clean.push_back(region);
    }
    if (clean.empty()) {
        // v1.4.0 T0.1 (CORE-R9-01 / BR-70): a fresh analysis that no longer reports
        // any foldable construct must also drop the user's collapsed state.
        // The v1.3.0 early return kept the old folded ranges alive forever, so
        // deleting the last foldable block left a body permanently hidden.
        if (!foldRegions_.empty() || !foldedRegions_.empty()) {
            foldRegions_.clear();
            foldedRegions_.clear();
            foldChipRects_.clear();
            foldLayoutDirty_ = true;
            foldLayout_ = FoldLayout{};
            clampScroll();
            if (context_.onScrollChanged) context_.onScrollChanged();
        }
        return;
    }
    // Outer regions first for equal starts; dedupe afterwards.
    std::sort(clean.begin(), clean.end(), [](const FoldRegion& a, const FoldRegion& b) {
        if (a.startLine != b.startLine) return a.startLine < b.startLine;
        return a.endLine > b.endLine;
    });
    clean.erase(std::unique(clean.begin(), clean.end(),
                            [](const FoldRegion& a, const FoldRegion& b) {
                                return a.startLine == b.startLine && a.endLine == b.endLine;
                            }),
                clean.end());
    if (clean.size() == foldRegions_.size() &&
        std::equal(clean.begin(), clean.end(), foldRegions_.begin(),
                   [](const FoldRegion& a, const FoldRegion& b) {
                       return a.startLine == b.startLine && a.endLine == b.endLine;
                   })) {
        return;
    }
    foldRegions_ = std::move(clean);
    pruneFoldedRegions();
    foldLayoutDirty_ = true;
}

bool EditorViewport::toggleFold(Size docLine) {
    if (!hasFoldableRegion(docLine)) return false;
    const auto folded = foldedRegions_.find(docLine);
    if (folded != foldedRegions_.end()) {
        foldedRegions_.erase(folded);
    } else {
        const Size end = foldEndFor(docLine);
        if (end <= docLine) return false;
        foldedRegions_[docLine] = end;
    }
    foldLayoutDirty_ = true;
    foldChipRects_.clear();
    ensureFoldLayout();
    sanitizeCaretOutOfFolds();
    clampScroll();
    onCaretMoved(true);
    if (context_.onScrollChanged) context_.onScrollChanged();
    return true;
}

void EditorViewport::unfoldAll() {
    if (foldedRegions_.empty()) return;
    foldedRegions_.clear();
    foldLayoutDirty_ = true;
    foldChipRects_.clear();
    ensureFoldLayout();
    clampScroll();
    if (context_.onScrollChanged) context_.onScrollChanged();
}

void EditorViewport::ensureFoldLayout() const {
    if (foldLayoutDirty_ || !foldLayout_.valid) rebuildFoldLayout();
}

void EditorViewport::rebuildFoldLayout() const {
    FoldLayout layout;
    layout.valid = true;
    const Size count = document_ != nullptr ? document_->lineCount() : 0;
    // Collapsed ranges are already drift-compensated and re-anchored by
    // setFoldRegions(); the layout must use the stored document lines verbatim so
    // a stale analysis snapshot can never roll a user edit back.
    std::vector<FoldRegion> collapsed;
    collapsed.reserve(foldedRegions_.size());
    for (const auto& entry : foldedRegions_) {
        if (count == 0 || entry.first >= count) continue;
        const Size end = std::min(entry.second, count - 1);
        if (end <= entry.first) continue;
        collapsed.push_back(FoldRegion{entry.first, end});
    }
    std::sort(collapsed.begin(), collapsed.end(),
              [](const FoldRegion& a, const FoldRegion& b) { return a.startLine < b.startLine; });
    layout.active = !collapsed.empty() && count > 0;
    layout.docToDisplayStart.assign(count, 0);
    layout.hidden.assign(count, 0);
    foldLayout_ = std::move(layout);
    foldLayoutDirty_ = false;
    if (!foldLayout_.active) return;
    const bool wrap = settings_.wordWrap && !wrapCounts_.empty();
    FoldLayout& built = foldLayout_;
    built.displayToDoc.clear();
    built.displayToDoc.reserve(count);
    Size display = 0;
    Size rangeIndex = 0;
    Size hideUntil = 0;
    bool hiding = false;
    for (Size line = 0; line < count; ++line) {
        while (rangeIndex < collapsed.size() && collapsed[rangeIndex].startLine < line) {
            hideUntil = std::max(hideUntil, collapsed[rangeIndex].endLine);
            hiding = true;
            ++rangeIndex;
        }
        built.docToDisplayStart[line] = static_cast<std::uint32_t>(display);
        if (hiding && line <= hideUntil) {
            built.hidden[line] = 1;
            continue;
        }
        Size segments = 1;
        if (wrap && line < wrapCounts_.size()) segments = std::max<Size>(1, wrapCounts_[line]);
        for (Size segmentIndex = 0; segmentIndex < segments; ++segmentIndex) {
            built.displayToDoc.push_back(line);
        }
        display += segments;
    }
    built.totalDisplay = display;
}

bool EditorViewport::lineHiddenByFold(Size docLine) const {
    ensureFoldLayout();
    if (!foldLayout_.active || docLine >= foldLayout_.hidden.size()) return false;
    return foldLayout_.hidden[docLine] != 0;
}

Size EditorViewport::foldedHiddenLineCount() const {
    ensureFoldLayout();
    if (!foldLayout_.active) return 0;
    Size hidden = 0;
    for (const std::uint8_t flag : foldLayout_.hidden) {
        if (flag != 0) ++hidden;
    }
    return hidden;
}

Size EditorViewport::foldHiddenLineCount(Size docLine) const {
    const auto folded = foldedRegions_.find(docLine);
    if (folded == foldedRegions_.end() || document_ == nullptr) return 0;
    const Size count = document_->lineCount();
    if (count == 0) return 0;
    // The stored end is authoritative: it is drift-compensated on every edit,
    // while foldRegions_ may still hold the previous analysis snapshot.
    const Size end = std::min(folded->second, count - 1);
    return end > docLine ? end - docLine : 0;
}

Size EditorViewport::totalDisplayLineCount() const {
    ensureFoldLayout();
    if (foldLayout_.active && foldLayout_.totalDisplay > 0) return foldLayout_.totalDisplay;
    return visualLineCount();
}

Size EditorViewport::displayLineForDocLine(Size docLine) const {
    ensureFoldLayout();
    const Size count = document_ != nullptr ? document_->lineCount() : 0;
    if (count == 0) return 0;
    if (docLine >= count) return static_cast<Size>(-1);
    if (foldLayout_.active) {
        if (docLine < foldLayout_.hidden.size() && foldLayout_.hidden[docLine] != 0) {
            return static_cast<Size>(-1);
        }
        return foldLayout_.docToDisplayStart[docLine];
    }
    if (settings_.wordWrap && docLine < wrapStarts_.size()) return wrapStarts_[docLine];
    return docLine;
}

Size EditorViewport::docLineForDisplayLine(Size displayLine) const {
    ensureFoldLayout();
    const Size count = document_ != nullptr ? document_->lineCount() : 0;
    if (count == 0) return 0;
    if (foldLayout_.active && !foldLayout_.displayToDoc.empty()) {
        const Size visual = std::min(displayLine, foldLayout_.displayToDoc.size() - 1);
        return foldLayout_.displayToDoc[visual];
    }
    Size segment = 0;
    return const_cast<EditorViewport*>(this)->logicalLineForVisual(displayLine, &segment);
}

void EditorViewport::syncFoldRegionsFromAnalysis() {
    if (analyzer_ == nullptr || document_ == nullptr) return;
    // v1.4.0 T0.1 (CORE-R9-01 / BR-70): an empty analysis result is authoritative
    // ("nothing foldable remains"), not a reason to keep stale collapsed regions.
    // setFoldRegions() now clears both the foldable regions and the collapsed set
    // when the new list is empty, so this path can never leak old fold state.
    setFoldRegions(analyzer_->lastResult().folds);
}

void EditorViewport::compensateFoldsForChange(const DocumentChange& change) {
    if (document_ == nullptr) {
        foldedRegions_.clear();
        lastKnownLineCount_ = 0;
        return;
    }
    const Size newCount = document_->lineCount();
    const long long delta = static_cast<long long>(newCount) -
                            static_cast<long long>(lastKnownLineCount_);
    // v1.4.1 T4.1 (UI-R10-01 / BR-90): undo()/redo() report the real restored
    // line span + net line delta, so a restore is remapped exactly instead of
    // being treated as an edit starting on line 0 (which shifted every collapsed
    // region by the delta and destroyed folds inside the restored range).
    const bool exactRestore = change.undoRedo && change.restoreRangeValid;
    const long long shift = exactRestore ? change.lineDelta : delta;
    if (shift != 0 && !foldedRegions_.empty()) {
        long long first = 0;
        long long last = 0;
        long long editLine = 0;
        long long lastInserted = 0;
        if (exactRestore) {
            // No text scan: the restored range already describes old-line space.
            editLine = static_cast<long long>(change.firstRestoredLine);
            first = editLine;
            last = static_cast<long long>(change.lastRestoredLine);
            // T3.1 / EDIT-R11-01 / BR-100: a pure insertion (nothing removed,
            // net line gain) erased NO old line. Treating the insert line as an
            // erased line collapsed a fold anchored on it onto the new inserted
            // line: undo/redo of "insert two lines at column 0 of the folded
            // header" left the fold one line too high (the header line's fold
            // started on the newly inserted line instead of the moved old one).
            // An insertion at column 0 splits the old line, so every old line
            // >= editLine shifts down by the full delta; a mid-line insertion
            // keeps the edit line's number and only the lines below move.
            if (change.removedLength == 0 && shift > 0) {
                const Size offset =
                    std::min<Size>(change.offset, document_->buffer().length());
                if (document_->buffer().positionAt(offset).column == 0) {
                    first = editLine;
                    last = editLine - 1;  // nothing erased: [first,last] is empty
                } else {
                    first = editLine + 1;
                    last = editLine;
                }
            }
            lastInserted = last + shift;
        } else {
            const std::string snapshot = document_->buffer().text();
            const Size offset = std::min<Size>(change.offset, snapshot.size());
            const Size insertedEnd = std::min<Size>(offset + change.insertedLength, snapshot.size());
            long long insertedLines = 0;
            for (Size i = offset; i < insertedEnd; ++i) {
                if (snapshot[i] == '\n') ++insertedLines;
            }
            // removedLines is derived from the net line-count delta: the edit added
            // `insertedLines` line breaks and removed `removedLines` of them.
            const long long removedLines = std::max<long long>(0, insertedLines - delta);
            const Position editPos = document_->buffer().positionAt(offset);
            editLine = static_cast<long long>(editPos.line);
            const bool editAtLineStart = editPos.column == 0;
            // v1.4.0 T0.1 (CORE-R9-01 / BR-70): a delete+insert (e.g. replacing one
            // selected line with three) must shift every fold below the change by the
            // NET offset `delta = insertedLines - removedLines`. The v1.3.0 code
            // branched on `removedLines > 0` first and dropped `+insertedLines`, so
            // every fold below a multi-line replace drifted up by the insertion count.
            //
            // Old document-line L maps to:
            //   L > last  -> L + shift   (everything below the changed range)
            //   L < first -> L           (untouched prefix; `first` is the first line
            //                             the change starts on / the first fully
            //                             erased line for column>0 edits)
            //   otherwise -> editLine    (erased line: collapse onto the edit line)
            first = editAtLineStart ? editLine : editLine + 1;
            last = editAtLineStart ? editLine + removedLines - 1 : editLine + removedLines;
            // Last surviving line of the inserted block; a fold end that fell inside
            // the erased range is re-anchored here instead of disappearing outright.
            lastInserted =
                editAtLineStart ? editLine + insertedLines - 1 : editLine + insertedLines;
        }
        const auto mapLine = [&](long long line) -> long long {
            if (line > last) return line + shift;
            if (line < first) return line;
            return editLine;
        };
        std::map<Size, Size> moved;
        for (const auto& entry : foldedRegions_) {
            const long long oldStart = static_cast<long long>(entry.first);
            const long long oldEnd = static_cast<long long>(entry.second);
            long long start = mapLine(oldStart);
            long long end;
            if (oldEnd < first) {
                end = oldEnd;
            } else if (oldEnd > last) {
                end = oldEnd + shift;
            } else {
                end = std::max<long long>(start, lastInserted);
            }
            if (start < 0) start = 0;
            if (newCount == 0 || start >= static_cast<long long>(newCount)) continue;
            end = std::min<long long>(end, static_cast<long long>(newCount) - 1);
            if (end <= start) continue;
            moved[static_cast<Size>(start)] = static_cast<Size>(end);
        }
        foldedRegions_ = std::move(moved);
    }
    lastKnownLineCount_ = newCount;
    foldLayoutDirty_ = true;
}

void EditorViewport::sanitizeCaretOutOfFolds() {
    if (document_ == nullptr || foldedRegions_.empty()) return;
    ensureFoldLayout();
    if (!foldLayout_.active) return;
    const Size count = document_->lineCount();
    const auto visibleTarget = [&](Size line) -> Position {
        Size start = std::min(line, count > 0 ? count - 1 : 0);
        for (const auto& entry : foldedRegions_) {
            if (line > entry.first && line <= entry.second) {
                start = entry.first;
                break;
            }
        }
        return Position{start, lineText(start).size()};
    };
    bool changed = false;
    Caret next = caret_;
    if (caret_.position.line < count && lineHiddenByFold(caret_.position.line)) {
        next.position = visibleTarget(caret_.position.line);
        changed = true;
    }
    if (caret_.anchor.line < count && lineHiddenByFold(caret_.anchor.line)) {
        next.anchor = visibleTarget(caret_.anchor.line);
        changed = true;
    }
    if (!changed) return;
    caret_ = next;
    goalColumn_ = -1.0f;
}

void EditorViewport::activateCodeLens(std::size_t index) {
    if (index >= codeLens_.size()) return;
    const CodeLensEntry& entry = codeLens_[index];
    setCaretOffset(entry.offset, false);
    ensureCaretVisible();
    if (context_.onCodeLensActivated) context_.onCodeLensActivated(entry.offset);
}

void EditorViewport::updateHoverWord(PointF point) {
    std::string word;
    Size line = 0;
    Size start = 0;
    Size end = 0;
    if (document_ != nullptr && bounds_.contains(point) &&
        point.x >= bounds_.left + gutterWidth_ && point.x <= bounds_.right - scrollbarInset() &&
        point.y >= bounds_.top && point.y <= bounds_.bottom - scrollbarInset()) {
        const Position position = positionAt(point);
        line = position.line;
        const std::string text = lineText(line);
        word = WordAtColumn(text, position.column, &start, &end);
        if (word.size() > 128) word.clear();
    }
    if (word == hoverWord_) {
        hoverWordAnchor_ = point;
        return;
    }
    hoverWord_ = word;
    hoverWordAnchor_ = point;
    hoverWordLine_ = line;
    hoverWordStart_ = start;
    hoverWordEnd_ = end;
    if (hoverWord_.empty()) {
        clearSymbolHoverCard();
        if (context_.onSymbolHoverCleared) context_.onSymbolHoverCleared();
    } else if (context_.onSymbolHoverRequested) {
        context_.onSymbolHoverRequested(hoverWord_, point);
    }
}

void EditorViewport::drawSymbolOccurrences(D2DContext& ctx) {
    if (symbolOccurrences_.empty() || context_.theme == nullptr) return;
    const Theme& theme = context_.theme->theme();
    ensureFoldLayout();
    const int first = visibleFirstVisualLine();
    const int count = visibleLineCount() + 2;
    const Size firstDisplay = static_cast<Size>(std::max(0, first));
    const Size lastDisplay = firstDisplay + static_cast<Size>(count);
    const float baseX = bounds_.left + gutterWidth_ - scrollX_;
    for (const auto& occurrence : symbolOccurrences_) {
        if (lineHiddenByFold(occurrence.line)) continue;
        const Size display = displayLineForDocLine(occurrence.line);
        if (display == static_cast<Size>(-1) || display < firstDisplay || display >= lastDisplay) {
            continue;
        }
        const std::string text = lineText(occurrence.line);
        const Size start = std::min(occurrence.startColumn, text.size());
        const Size end = std::min(occurrence.endColumn, text.size());
        if (end <= start) continue;
        const float x = baseX + columnX(occurrence.line, start);
        const float width =
            std::max(charWidth_, columnX(occurrence.line, end) - columnX(occurrence.line, start));
        const float top = bounds_.top + lineTop(occurrence.line) - scrollY_;
        if (top > bounds_.bottom || top + lineHeight_ < bounds_.top) continue;
        const D2D1_COLOR_F base = occurrence.write ? theme.badgeWarning : theme.accent;
        const RectF box = RectF::FromXYWH(x - 1.0f, top + 1.5f, width + 2.0f, lineHeight_ - 3.0f);
        ctx.fillRoundedRect(box, 3.0f, WithAlpha(base, occurrence.write ? 0.20f : 0.13f));
        ctx.strokeRoundedRect(box, 3.0f, WithAlpha(base, occurrence.write ? 0.78f : 0.42f),
                              1.0f);
        if (occurrence.write) {
            ctx.fillRect(RectF::FromXYWH(x - 1.0f, top + 2.5f, 2.0f, lineHeight_ - 5.0f),
                         WithAlpha(theme.badgeWarning, 0.9f));
        }
    }
}

void EditorViewport::drawSymbolRulerTicks(D2DContext& ctx) {
    if (symbolOccurrences_.empty() || lineCountCache_ == 0) return;
    const Theme& theme = context_.theme->theme();
    ensureFoldLayout();
    const Size totalRows = std::max<Size>(1, totalDisplayLineCount());
    const float trackTop = bounds_.top + 2.0f;
    const float trackHeight = std::max(1.0f, bounds_.height() - 4.0f);
    Size lastLine = static_cast<Size>(-1);
    for (const auto& occurrence : symbolOccurrences_) {
        if (occurrence.line == lastLine) continue;
        lastLine = occurrence.line;
        const Size display = displayLineForDocLine(occurrence.line);
        if (display == static_cast<Size>(-1)) continue;
        const float ratio =
            std::clamp(static_cast<float>(display + 1) / static_cast<float>(totalRows), 0.0f,
                       1.0f);
        const float y = trackTop + ratio * trackHeight;
        const D2D1_COLOR_F color = occurrence.write ? theme.badgeWarning : theme.accent;
        const float width = occurrence.write ? 9.0f : 5.0f;
        ctx.fillRect(RectF::FromXYWH(bounds_.right - width - 4.0f, y - 1.0f, width, 2.0f),
                     WithAlpha(color, 0.85f));
    }
}

void EditorViewport::drawCtrlHoverUnderline(D2DContext& ctx) {
    if (hoverWord_.empty() || context_.theme == nullptr) return;
    if ((::GetKeyState(VK_CONTROL) & 0x8000) == 0) return;
    if (lineHiddenByFold(hoverWordLine_)) return;
    const Theme& theme = context_.theme->theme();
    const std::string text = lineText(hoverWordLine_);
    const Size start = std::min(hoverWordStart_, text.size());
    const Size end = std::min(hoverWordEnd_, text.size());
    if (end <= start) return;
    const float baseX = bounds_.left + gutterWidth_ - scrollX_;
    const float x1 = baseX + columnX(hoverWordLine_, start);
    const float x2 = baseX + columnX(hoverWordLine_, end);
    const float y = bounds_.top + lineTop(hoverWordLine_) - scrollY_ + lineHeight_ - 1.0f;
    if (y < bounds_.top || y > bounds_.bottom) return;
    ctx.drawLine({x1, y}, {x2, y}, WithAlpha(theme.accent, 0.9f), 1.5f);
}

void EditorViewport::drawSymbolHoverCard(D2DContext& ctx) {
    if (!hoverCard_.visible || context_.theme == nullptr) return;
    if (!bounds_.contains(PointF{hoverWordAnchor_.x, hoverWordAnchor_.y})) return;
    const Theme& theme = context_.theme->theme();
    const float padding = 10.0f;
    const float cardWidth = std::min(430.0f, std::max(280.0f, bounds_.width() - 40.0f));
    const float innerWidth = cardWidth - padding * 2.0f;
    const std::string bodyLine = hoverCard_.detail;
    const std::string kindLine = hoverCard_.kind;
    float titleHeight = hoverCard_.title.empty()
                            ? 0.0f
                            : ctx.measureText(hoverCard_.title, context_.fonts->editor(),
                                              innerWidth, true)
                                  .height;
    titleHeight = std::min(titleHeight, lineHeight_ * 4.0f);
    const float kindHeight =
        kindLine.empty() ? 0.0f
                         : std::min(lineHeight_ + 2.0f,
                                    ctx.measureText(kindLine, context_.fonts->uiSmall(),
                                                    innerWidth, false)
                                        .height);
    const float bodyHeight =
        bodyLine.empty() ? 0.0f
                         : std::min(lineHeight_ * 4.0f,
                                    ctx.measureText(bodyLine, context_.fonts->uiSmall(),
                                                    innerWidth, true)
                                        .height);
    const float footerHeight = hoverCard_.footer.empty() ? 0.0f : lineHeight_;
    const float cardHeight =
        padding * 2.0f + titleHeight + kindHeight + bodyHeight + footerHeight +
        (kindHeight > 0.0f ? 4.0f : 0.0f) + (bodyHeight > 0.0f ? 4.0f : 0.0f);
    float left = hoverWordAnchor_.x + 14.0f;
    if (left + cardWidth > bounds_.right - 8.0f) left = hoverWordAnchor_.x - cardWidth - 14.0f;
    left = std::clamp(left, bounds_.left + 8.0f,
                      std::max(bounds_.left + 8.0f, bounds_.right - cardWidth - 8.0f));
    float top = hoverWordAnchor_.y + lineHeight_ + 8.0f;
    if (top + cardHeight > bounds_.bottom - 8.0f) top = hoverWordAnchor_.y - cardHeight - 10.0f;
    top = std::clamp(top, bounds_.top + 8.0f,
                     std::max(bounds_.top + 8.0f, bounds_.bottom - cardHeight - 8.0f));
    const RectF card = RectF::FromXYWH(left, top, cardWidth, cardHeight);
    ctx.fillRoundedRect(card.offset(2.0f, 3.0f), 8.0f, theme.popupShadow);
    ctx.fillRoundedRect(card, 8.0f, theme.surfaceElevated);
    ctx.strokeRoundedRect(card, 8.0f, theme.popupBorder, 1.0f);
    ctx.fillRect(RectF::FromXYWH(card.left, card.top + 8.0f, 3.0f, cardHeight - 16.0f),
                 WithAlpha(theme.accent, 0.85f));
    float y = card.top + padding;
    if (!hoverCard_.title.empty()) {
        ctx.drawText(hoverCard_.title, context_.fonts->editor(),
                     RectF::FromXYWH(card.left + padding, y, innerWidth, titleHeight),
                     theme.popupForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true, true);
        y += titleHeight + 4.0f;
    }
    if (!kindLine.empty()) {
        ctx.drawText(kindLine, context_.fonts->uiSmall(),
                     RectF::FromXYWH(card.left + padding, y, innerWidth, kindHeight),
                     theme.accent, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_NEAR, false, true);
        y += kindHeight + 4.0f;
    }
    if (!bodyLine.empty()) {
        ctx.drawText(bodyLine, context_.fonts->uiSmall(),
                     RectF::FromXYWH(card.left + padding, y, innerWidth, bodyHeight),
                     theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true, true);
        y += bodyHeight + 4.0f;
    }
    if (!hoverCard_.footer.empty()) {
        ctx.drawText(hoverCard_.footer, context_.fonts->uiSmall(),
                     RectF::FromXYWH(card.left + padding, card.bottom - padding - lineHeight_,
                                     innerWidth, lineHeight_),
                     theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
}

void EditorViewport::drawSignatureCard(D2DContext& ctx) {
    if (!signatureCard_.visible || context_.theme == nullptr || !document_) return;
    if (!focused_) return;
    const Theme& theme = context_.theme->theme();
    const float padding = 10.0f;
    const float rowHeight = lineHeight_ + 2.0f;
    const float cardWidth =
        std::min(460.0f, std::max(300.0f, bounds_.width() - 60.0f));
    const float innerWidth = cardWidth - padding * 2.0f;
    const std::size_t parameterCount = signatureCard_.parameters.size();
    const float cardHeight = padding * 2.0f + lineHeight_ + 4.0f +
                             rowHeight * static_cast<float>(std::max<std::size_t>(1, parameterCount)) +
                             (signatureCard_.source.empty() ? 0.0f : lineHeight_);
    const RectF caret = caretRect();
    float left = caret.left + 10.0f;
    if (left + cardWidth > bounds_.right - 8.0f) left = bounds_.right - cardWidth - 8.0f;
    left = std::max(bounds_.left + 8.0f, left);
    float top = caret.top - cardHeight - 6.0f;
    if (top < bounds_.top + 8.0f) top = caret.top + lineHeight_ + 6.0f;
    top = std::clamp(top, bounds_.top + 8.0f,
                     std::max(bounds_.top + 8.0f, bounds_.bottom - cardHeight - 8.0f));
    const RectF card = RectF::FromXYWH(left, top, cardWidth, cardHeight);
    ctx.fillRoundedRect(card.offset(2.0f, 3.0f), 8.0f, theme.popupShadow);
    ctx.fillRoundedRect(card, 8.0f, theme.surfaceElevated);
    ctx.strokeRoundedRect(card, 8.0f, theme.popupBorder, 1.0f);
    ctx.drawText(signatureCard_.header, context_.fonts->editor(),
                 RectF::FromXYWH(card.left + padding, card.top + padding, innerWidth, lineHeight_),
                 theme.popupForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    float y = card.top + padding + lineHeight_ + 4.0f;
    if (parameterCount == 0) {
        ctx.drawText("(无参数)", context_.fonts->uiSmall(),
                     RectF::FromXYWH(card.left + padding, y, innerWidth, rowHeight),
                     theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
    for (std::size_t i = 0; i < parameterCount; ++i) {
        const bool active = i == signatureCard_.activeParameter;
        const RectF row = RectF::FromXYWH(card.left + padding - 4.0f, y, innerWidth + 8.0f,
                                          rowHeight);
        if (active) {
            ctx.fillRoundedRect(row, 4.0f, WithAlpha(theme.accent, 0.16f));
            ctx.fillRect(RectF::FromXYWH(row.left, row.top + 2.0f, 2.5f, rowHeight - 4.0f),
                         theme.accent);
        }
        ctx.drawText(signatureCard_.parameters[i], context_.fonts->uiSmall(),
                     RectF::FromXYWH(card.left + padding + 6.0f, y, innerWidth - 12.0f, rowHeight),
                     active ? theme.accent : theme.popupForeground,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
        y += rowHeight;
    }
    if (!signatureCard_.source.empty()) {
        ctx.drawText(signatureCard_.source, context_.fonts->uiSmall(),
                     RectF::FromXYWH(card.left + padding, y, innerWidth, lineHeight_),
                     theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_TRAILING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
}

void EditorViewport::drawPeekOverlay(D2DContext& ctx) {
    if (!peek_.visible || context_.theme == nullptr) return;
    const Theme& theme = context_.theme->theme();
    const float padding = 10.0f;
    const float headerHeight = lineHeight_ + 8.0f;
    const float cardWidth =
        std::max(320.0f, std::min(bounds_.width() - 40.0f, textAreaWidth() - 20.0f));
    const std::size_t lineCount = std::min<std::size_t>(peek_.lines.size(), 24);
    const float cardHeight =
        padding * 2.0f + headerHeight + lineHeight_ * static_cast<float>(lineCount) +
        (peek_.lines.size() > lineCount ? lineHeight_ : 0.0f);
    const float left = bounds_.left + gutterWidth_ +
                       std::max(8.0f, (textAreaWidth() - cardWidth) * 0.5f);
    const float top = bounds_.top +
                      std::max(8.0f, (bounds_.height() - cardHeight) * 0.35f);
    const RectF card = RectF::FromXYWH(left, top, cardWidth, cardHeight);
    ctx.fillRoundedRect(card.offset(3.0f, 4.0f), 10.0f, theme.popupShadow);
    ctx.fillRoundedRect(card, 10.0f, theme.surfaceElevated);
    ctx.strokeRoundedRect(card, 10.0f, theme.popupBorder, 1.0f);
    ctx.fillRoundedRect(
        RectF::FromXYWH(card.left, card.top, cardWidth, headerHeight), 10.0f,
        WithAlpha(theme.panelHeaderBackground, 0.95f));
    ctx.drawText(peek_.title, context_.fonts->uiBold(),
                 RectF::FromXYWH(card.left + padding, card.top + 4.0f, cardWidth - padding * 2.0f,
                                 lineHeight_),
                 theme.popupForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    ctx.drawText("Alt+F12 · Esc 关闭", context_.fonts->uiSmall(),
                 RectF::FromXYWH(card.left + padding, card.top + 4.0f, cardWidth - padding * 2.0f,
                                 lineHeight_),
                 theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_TRAILING,
                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    float y = card.top + padding + headerHeight;
    for (std::size_t i = 0; i < lineCount; ++i) {
        if (static_cast<int>(i) == peek_.highlightLine) {
            ctx.fillRect(RectF::FromXYWH(card.left + 2.0f, y, cardWidth - 4.0f, lineHeight_),
                         WithAlpha(theme.accent, 0.12f));
        }
        ctx.drawText(peek_.lines[i], context_.fonts->editor(),
                     RectF::FromXYWH(card.left + padding, y, cardWidth - padding * 2.0f,
                                     lineHeight_),
                     static_cast<int>(i) == peek_.highlightLine ? theme.popupForeground
                                                               : theme.popupMutedForeground,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
        y += lineHeight_;
    }
    if (peek_.lines.size() > lineCount) {
        ctx.drawText("… " + std::to_string(peek_.lines.size() - lineCount) + " 行未显示",
                     context_.fonts->uiSmall(),
                     RectF::FromXYWH(card.left + padding, y, cardWidth - padding * 2.0f,
                                     lineHeight_),
                     theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
}

void EditorViewport::drawCodeLens(D2DContext& ctx) {
    codeLensHitRects_.assign(codeLens_.size(), RectF{});
    if (codeLens_.empty() || context_.theme == nullptr || !document_) return;
    const Theme& theme = context_.theme->theme();
    ensureFoldLayout();
    const int first = visibleFirstVisualLine();
    const int count = visibleLineCount() + 2;
    const Size firstDisplay = static_cast<Size>(std::max(0, first));
    const Size lastDisplay = firstDisplay + static_cast<Size>(count);
    const float baseX = bounds_.left + gutterWidth_ - scrollX_;
    for (std::size_t i = 0; i < codeLens_.size(); ++i) {
        const CodeLensEntry& entry = codeLens_[i];
        if (lineHiddenByFold(entry.line)) continue;
        const Size display = displayLineForDocLine(entry.line);
        if (display == static_cast<Size>(-1) || display < firstDisplay || display >= lastDisplay) {
            continue;
        }
        const std::string text = lineText(entry.line);
        if (text.empty()) continue;
        const float lineEndX = baseX + columnX(entry.line, text.size());
        const float lensWidth =
            context_.fonts->measureWidth(entry.text, context_.fonts->uiSmall()) + 10.0f;
        if (lineEndX + lensWidth + 6.0f > bounds_.right - scrollbarInset()) continue;
        const float top = bounds_.top + lineTop(entry.line) - scrollY_;
        if (top > bounds_.bottom || top + lineHeight_ < bounds_.top) continue;
        const RectF box =
            RectF::FromXYWH(lineEndX + 8.0f, top + 2.0f, lensWidth, lineHeight_ - 4.0f);
        codeLensHitRects_[i] = box;
        const bool hovered = codeLensHover_ == static_cast<int>(i);
        ctx.fillRoundedRect(box, 4.0f,
                            WithAlpha(theme.accent, hovered ? 0.22f : 0.10f));
        ctx.strokeRoundedRect(box, 4.0f, WithAlpha(theme.accent, hovered ? 0.75f : 0.35f),
                              1.0f);
        ctx.drawText(entry.text, context_.fonts->uiSmall(), box,
                     hovered ? theme.accent : theme.popupMutedForeground,
                     DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
    }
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
    sanitizeCaretOutOfFolds();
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
    lastRestoreRangeValid_ = change.undoRedo && change.restoreRangeValid;
    // v1.3.0 T2.1: keep the user's collapsed regions anchored while lines are
    // inserted / removed, then make sure the caret never sits in a hidden body.
    compensateFoldsForChange(change);
    sanitizeCaretOutOfFolds();
    // v1.4.0 T4.7 (HL-R9-01 / BR-78): snippet tabstops follow the same change, so
    // Backspace / Delete / paste / undo / redo can no longer corrupt them.
    syncSnippetSlotsForChange(change);
    // v1.4.1 T4.1 (UI-R10-01 / BR-90): an exact undo/redo restore may have
    // removed the entire inserted snippet; close the session so the collapsed
    // [pos, pos) slots can no longer hijack Tab.
    if (change.undoRedo && change.restoreRangeValid) endSnippetIfInsertionReverted();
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
        // v1.4.0 T4.7 (HL-R9-01 / BR-78): an erase that stays inside a live
        // placeholder shrinks it and keeps the snippet session alive so Tab can
        // still reach the following tabstops (undo/redo/paste reuse the same
        // listener-driven offset sync).
        const Range range = caret_.range();
        const Size start = document_->buffer().offsetAt(range.start);
        const Size end = document_->buffer().offsetAt(range.end);
        if (snippet_.active && !snippetEditStaysInSession(start, end)) endSnippetSession();
        deleteSelection();
        return;
    }
    const Size offset = caretOffset();
    if (offset == 0) return;
    const std::string snapshot = document_->buffer().text();
    const Size previous = Utf8PrevCodePoint(snapshot, offset);
    if (snippet_.active && !snippetEditStaysInSession(previous, offset)) endSnippetSession();
    if (context_.autoFix != nullptr) {
        const auto micro = context_.autoFix->onBackspace(snapshot, offset, document_->language());
        if (micro.has_value() && !micro->edits.empty()) {
            applyMicroEdit(micro->edits, micro->caretAfter, true);
            return;
        }
    }
    const Size start = previous;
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
        const Range range = caret_.range();
        const Size start = document_->buffer().offsetAt(range.start);
        const Size end = document_->buffer().offsetAt(range.end);
        if (snippet_.active && !snippetEditStaysInSession(start, end)) endSnippetSession();
        deleteSelection();
        return;
    }
    const Size offset = caretOffset();
    if (offset >= document_->length()) return;
    const std::string snapshot = document_->buffer().text();
    const Size end = Utf8NextCodePoint(snapshot, offset);
    if (snippet_.active && !snippetEditStaysInSession(offset, end)) endSnippetSession();
    document_->eraseRange(offset, end - offset, true);
    resetCaretBlink();
    notifyEdited();
}

void EditorViewport::insertNewLine() {
    if (!document_ || readOnly_) return;
    if (snippet_.active) endSnippetSession();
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
    // v1.4.1 T4.1 (UI-R10-01 / BR-90): undo()/redo() report the real restored
    // range, and the document-change listener already remapped the collapsed
    // folds and live snippet slots through it. The pre-restore text is only kept
    // for the legacy fallback when the restore stays opaque (huge buffer).
    const std::string beforeText = snippet_.active ? document_->buffer().text() : std::string();
    lastRestoreRangeValid_ = false;
    if (!document_->undo()) return;
    lineLayouts_.clear();
    wrapMapDirty_ = true;
    textCacheDirty_ = true;
    if (const auto restored = document_->takeRestoredCaret()) {
        caret_ = *restored;
    }
    if (analyzer_ != nullptr) analyzer_->notifyFullReload();
    if (analyzer_ != nullptr) analyzer_->setDocument(document_);
    if (!lastRestoreRangeValid_) {
        if (!beforeText.empty()) syncSnippetSlotsAfterTextRestore(beforeText);
        endSnippetIfInsertionReverted();
    }
    ensureCaretVisible();
    resetCaretBlink();
    onCaretMoved(true);
    notifyEdited();
}

void EditorViewport::redo() {
    if (!document_) return;
    const std::string beforeText = snippet_.active ? document_->buffer().text() : std::string();
    lastRestoreRangeValid_ = false;
    if (!document_->redo()) return;
    lineLayouts_.clear();
    wrapMapDirty_ = true;
    textCacheDirty_ = true;
    if (const auto restored = document_->takeRestoredCaret()) {
        caret_ = *restored;
    }
    if (analyzer_ != nullptr) analyzer_->notifyFullReload();
    if (analyzer_ != nullptr) analyzer_->setDocument(document_);
    if (!lastRestoreRangeValid_) {
        if (!beforeText.empty()) syncSnippetSlotsAfterTextRestore(beforeText);
        endSnippetIfInsertionReverted();
    }
    ensureCaretVisible();
    resetCaretBlink();
    onCaretMoved(true);
    notifyEdited();
}

void EditorViewport::insertCompletion(std::string_view text) {
    if (!document_ || text.empty() || readOnly_) return;
    // v1.2.0 T2.5: full snippet support (${1:arg} / $2 / $0 tabstops). The
    // placeholder defaults are inserted literally; Tab jumps between slots and
    // the session ends on Escape or on any manual edit.
    const ParsedSnippet parsed = ParseSnippetTemplate(text);
    const std::string insert = parsed.plain;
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
    endSnippetSession();
    if (!parsed.slots.empty()) {
        snippet_.active = true;
        // v1.4.1 T4.1 (UI-R10-01 / BR-90): remember the inserted block so a full
        // undo can be detected even after every slot collapsed.
        snippet_.insertStart = insertAt;
        snippet_.insertedText = insert;
        snippet_.finalCaret = insertAt + std::min(parsed.finalCaret, insert.size());
        snippet_.slots.reserve(parsed.slots.size());
        for (const auto& slot : parsed.slots) {
            snippet_.slots.push_back(
                SnippetSlot{insertAt + slot.first, insertAt + slot.second});
        }
        const SnippetSlot& firstSlot = snippet_.slots.front();
        Caret selection;
        selection.anchor = document_->buffer().positionAt(firstSlot.start);
        selection.position = document_->buffer().positionAt(firstSlot.end);
        if (selection.anchor == selection.position && firstSlot.end > firstSlot.start) {
            selection.position = document_->buffer().positionAt(firstSlot.end);
        }
        setCaret(selection);
        snippet_.next = 1;
    } else {
        setCaretOffset(insertAt + std::min(parsed.finalCaret, insert.size()), false);
    }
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
            // v1.2.0 T2.5: Tab advances through the remaining snippet tabstops
            // (${1:arg} -> ${2:arg} -> ... -> $0) before falling back to indent.
            if (snippet_.active && document_ != nullptr) {
                // T3.1 / EDIT-R11-01 / BR-100: an empty placeholder `[pos,pos)`
                // is a legal tabstop. `foo($1, $2)$0` has no default text, so the
                // v1.4.1 "no live slot => stale session" shortcut ended the
                // session on the very first Tab instead of visiting $1/$2/$0.
                // A session is stale only when the whole snippet insertion was
                // undone (all slots collapsed AND the inserted block is gone);
                // that case keeps being closed by endSnippetIfInsertionReverted().
                if (snippet_.next < snippet_.slots.size()) {
                    const SnippetSlot& slot = snippet_.slots[snippet_.next];
                    Caret selection;
                    selection.anchor = document_->buffer().positionAt(
                        std::min(slot.start, document_->length()));
                    selection.position = document_->buffer().positionAt(
                        std::min(slot.end, document_->length()));
                    setCaret(selection);
                    ensureCaretVisible();
                    ++snippet_.next;
                    resetCaretBlink();
                    return true;
                } else {
                    const Size finalCaret =
                        std::min(snippet_.finalCaret, document_->length());
                    endSnippetSession();
                    setCaretOffset(finalCaret, false);
                    ensureCaretVisible();
                    return true;
                }
            }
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
            // Snippet session / peek / signature overlay all close on Escape.
            if (dismissTransientOverlays()) {
                resetCaretBlink();
                return true;
            }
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
    // v1.3.0 T2.7 (BR-65 / XREF-R8-03): typing inside the active snippet
    // placeholder keeps the session alive and stretches the placeholder plus all
    // later tabstop offsets by the edit delta. The v1.2.0 code called
    // endSnippetSession() on the very first character, so ${2:...} was never
    // reachable with Tab after rewriting ${1:...}.
    if (snippet_.active) {
        const Range selectionRange = caret_.range();
        const Size editStart = document_->buffer().offsetAt(selectionRange.start);
        const Size editEnd = document_->buffer().offsetAt(selectionRange.end);
        Size activeSlot = static_cast<Size>(-1);
        for (Size i = 0; i < snippet_.slots.size(); ++i) {
            const SnippetSlot& slot = snippet_.slots[i];
            if (editStart == slot.start && editEnd == slot.end) {
                activeSlot = i;
                break;
            }
            if (editStart == editEnd && editStart >= slot.start && editStart <= slot.end) {
                activeSlot = i;
                break;
            }
        }
        if (activeSlot != static_cast<Size>(-1)) {
            std::string snippetUtf8;
            AppendUtf8(snippetUtf8, code);
            const Size removed = editEnd - editStart;
            if (removed > 0) document_->eraseRange(editStart, removed, true);
            document_->insertText(editStart, snippetUtf8, true);
            const Size newEnd = std::min(editStart + snippetUtf8.size(), document_->length());
            // v1.4.0 T4.7 (HL-R9-01 / BR-78): the document-change listener runs
            // syncSnippetSlotsForChange() for every replacement, so the active
            // placeholder is already stretched and every later tabstop / $0
            // shifted by the net edit delta. Only the caret / overlay callbacks
            // stay here (the v1.3.0 code duplicated the offset bookkeeping, which
            // would now double-apply the delta).
            Caret next = caret_;
            next.position = document_->buffer().positionAt(newEnd);
            next.anchor = next.position;
            setCaret(next);
            ensureCaretVisible();
            resetCaretBlink();
            notifyEdited();
            if (code == U'(' || code == U',') {
                if (context_.onSignatureHelpRequested) {
                    context_.onSignatureHelpRequested(caretOffset());
                }
            } else if (code == U')' || code == U';' || code == U'}') {
                clearSignatureCard();
            }
            if (code == U'.' || code == U'>' || code == U':' || IsWordCodePoint(code)) {
                if (context_.onCompletionRequested) {
                    context_.onCompletionRequested(newEnd, false);
                }
            }
            return true;
        }
        // Caret left the placeholder ranges: the session is over.
        endSnippetSession();
    }
    if (caret_.hasSelection()) deleteSelection();
    const Size offset = caretOffset();
    if (settings_.autoCloseBrackets && context_.autoFix != nullptr) {
        const std::string snapshot = document_->buffer().text();
        const auto micro =
            context_.autoFix->onCharacterTyped(snapshot, offset, code, document_->language());
        if (micro.has_value() && !micro->edits.empty()) {
            applyMicroEdit(micro->edits, micro->caretAfter, true);
            // v1.2.0 T2.2: auto-closed '(' still opens the signature card.
            if ((code == U'(' || code == U',') && context_.onSignatureHelpRequested) {
                context_.onSignatureHelpRequested(caretOffset());
            }
            return true;
        }
        if (tedit::shouldSkipClosingChar(snapshot, offset, code)) {
            // v1.4.0 T4.7 (HL-R9-01 / BR-78): typing over an auto-closed ')' is
            // still a closing keystroke — the parameter signature card must close
            // here instead of being left floating over the edited line.
            if (code == U')') clearSignatureCard();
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
    // v1.2.0 T2.2: '(' / ',' ask the host for a parameter signature card;
    // ')' / ';' / '}' dismiss it.
    if (code == U'(' || code == U',') {
        if (context_.onSignatureHelpRequested) context_.onSignatureHelpRequested(caretOffset());
    } else if (code == U')' || code == U';' || code == U'}') {
        clearSignatureCard();
    }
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
    // v1.4.0 T0.1 (CORE-R9-01 / BR-70): moving right off the end of a collapsed
    // header must cross the hidden body instead of landing on a line that
    // sanitizeCaretOutOfFolds() immediately snaps back to the header — the old
    // behaviour made the caret dead-lock at the fold, so the arrow keys could
    // never pass it. Land on the line after the collapsed region (document end:
    // there is nothing visible to move onto, so stay put).
    if (direction > 0) {
        const Size lineCount = document_->lineCount();
        for (const auto& entry : foldedRegions_) {
            if (next.position.line > entry.first && next.position.line <= entry.second) {
                const Size after = entry.second + 1;
                if (after >= lineCount) {
                    ensureCaretVisible();
                    return;
                }
                next.position = Position{after, 0};
                break;
            }
        }
    }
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
    if (!document_ || !bounds_.contains(point)) return false;
    // v1.2.0 T2.2: Alt+F12 peek overlay is closed by the next click so the
    // read-only preview never traps the caret.
    if (peek_.visible) {
        hidePeekPreview();
        return true;
    }
    // v1.3.0 T2.7 (BR-65): a snippet session survives clicks inside its own
    // placeholder but ends on any click outside the placeholder ranges.
    if (snippet_.active) {
        bool insideSlot = false;
        if (point.x >= bounds_.left + gutterWidth_) {
            const Size clicked = offsetAt(point);
            for (const auto& slot : snippet_.slots) {
                if (clicked >= slot.start && clicked <= slot.end) {
                    insideSlot = true;
                    break;
                }
            }
        }
        if (!insideSlot) endSnippetSession();
    }
    // v1.3.0 T2.1: clicking a "... N 行" chip expands its collapsed region.
    for (const auto& chip : foldChipRects_) {
        if (chip.second.contains(point)) {
            toggleFold(chip.first);
            return true;
        }
    }
    // v1.2.0 T2.2: CodeLens "N refs" badge -> Find All References.
    for (std::size_t i = 0; i < codeLensHitRects_.size(); ++i) {
        if (codeLensHitRects_[i].contains(point)) {
            activateCodeLens(i);
            return true;
        }
    }
    // v1.2.0 T2.2: Ctrl+Click jumps to the definition of the clicked symbol.
    if (ctrl) {
        const Position position = positionAt(point);
        const std::string text = lineText(position.line);
        Size wordStart = 0;
        Size wordEnd = 0;
        const std::string word = WordAtColumn(text, position.column, &wordStart, &wordEnd);
        if (!word.empty()) {
            setCaretOffset(document_->buffer().offsetAt(Position{position.line, wordStart}), false);
            if (context_.onGoToDefinitionRequested) {
                context_.onGoToDefinitionRequested(caretOffset());
            }
            return true;
        }
    }
    clearSignatureCard();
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
        const Position position = positionAt(PointF{bounds_.left + gutterWidth_ + 4.0f, point.y});
        // v1.3.0 T2.1: the fold-arrow hot zone toggles the region instead of
        // selecting the whole gutter line.
        if (point.x <= bounds_.left + kFoldArrowZone && hasFoldableRegion(position.line)) {
            toggleFold(position.line);
            return true;
        }
        // Gutter click selects the whole line.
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
    // v1.2.0 T2.2: Ctrl+Hover over an identifier shows the "go to definition"
    // hand cursor; CodeLens badges are clickable too.
    if (codeLensHover_ >= 0) return CursorShape::Hand;
    if ((::GetKeyState(VK_CONTROL) & 0x8000) != 0 && !hoverWord_.empty()) {
        return CursorShape::Hand;
    }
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
