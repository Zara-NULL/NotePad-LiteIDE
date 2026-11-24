// SPDX-License-Identifier: MIT
// Per-document analysis pipeline: viewport tree-sitter highlighting, syntax
// diagnostics, folds, bracket matching, breadcrumbs and outline
// (W3.1 / W3.3 / W4.4 / FR-07 / FR-11 / FR-20 / CON-07 / NFR-03).
#include "intelligence/DocumentAnalyzer.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "core/Types.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/BreadcrumbTracker.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/HighlightMapper.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/TsEngine.hpp"
#include "security/Limits.hpp"

namespace npide {
namespace {

constexpr Size kDefaultViewportLines = 200;
constexpr std::size_t kMaxSyntaxDiagnostics = 200;
// Above this size the first analysis frame only parses the viewport window
// (progressive two-frame first paint); the full-document parse completes on the
// next analyze() call, so every frame stays inside the 40 ms AC-03 budget.
constexpr Size kProgressiveFirstFrameBytes = 64 * 1024;

TSPoint advancePoint(std::string_view text, Size from, Size to, TSPoint start) {
    TSPoint point = start;
    const std::size_t begin = std::min(from, text.size());
    const std::size_t end = std::min(to, text.size());
    for (std::size_t i = begin; i < end; ++i) {
        if (text[i] == '\n') {
            ++point.row;
            point.column = 0;
        } else {
            ++point.column;
        }
    }
    return point;
}

// Splits a (possibly multi-line) query capture into per-line styled spans.
void appendStyledSpan(std::vector<StyledSpan>& out, std::string_view text, const TsCaptureSpan& capture,
                      StyleId style, std::uint32_t firstAllowed, std::uint32_t lastAllowed) {
    if (style == StyleId::Plain || capture.startByte >= text.size() || capture.endByte > text.size() ||
        capture.endByte <= capture.startByte) {
        return;
    }
    std::uint32_t row = capture.startRow;
    std::size_t segmentStart = capture.startColumn;
    std::size_t column = capture.startColumn;
    for (std::size_t i = capture.startByte; i < capture.endByte; ++i) {
        if (row > lastAllowed) break;
        if (text[i] == '\n') {
            if (row >= firstAllowed && column > segmentStart) {
                out.push_back(StyledSpan{row, segmentStart, column, style});
            }
            ++row;
            column = 0;
            segmentStart = 0;
        } else {
            ++column;
        }
    }
    if (row >= firstAllowed && row <= lastAllowed && column > segmentStart) {
        out.push_back(StyledSpan{row, segmentStart, column, style});
    }
}

bool isBracketChar(char c) { return c == '(' || c == ')' || c == '[' || c == ']' || c == '{' || c == '}'; }

char matchingCloser(char open) {
    switch (open) {
        case '(':
            return ')';
        case '[':
            return ']';
        case '{':
            return '}';
        default:
            return '\0';
    }
}

bool isCloserOf(char close, char open) { return matchingCloser(open) == close; }

// Lexical bracket scanner used for rainbow brackets. Strings and comments are
// skipped so braces inside string literals never pair.
struct BracketScanner {
    std::string_view text;
    LanguageId language = LanguageId::PlainText;

    bool hashCommentLanguage() const {
        switch (language) {
            case LanguageId::CMake:
            case LanguageId::Python:
            case LanguageId::PowerShell:
            case LanguageId::Yaml:
            case LanguageId::Toml:
                return true;
            default:
                return false;
        }
    }

    bool skipLineComment(char c, std::size_t& i) const {
        const bool slashPair = c == '/' && i + 1 < text.size() && text[i + 1] == '/';
        const bool luaComment =
            c == '-' && i + 1 < text.size() && text[i + 1] == '-' && language == LanguageId::Lua;
        bool hashComment = false;
        if (!slashPair && !luaComment && c == '#' && hashCommentLanguage()) {
            if (language == LanguageId::Yaml || language == LanguageId::Toml) {
                // YAML/TOML '#' only starts a comment at line start / after space;
                // Batch is not a '#' comment language at all (FUNC-R6-03).
                hashComment = i == 0 || text[i - 1] == '\n' || text[i - 1] == ' ' || text[i - 1] == '\t';
            } else {
                hashComment = true;
            }
        }
        if (!slashPair && !hashComment && !luaComment) return false;
        const std::size_t eol = text.find('\n', i);
        i = eol == std::string_view::npos ? text.size() : eol;
        return true;
    }

    bool skipBlockComment(std::size_t& i) const {
        if (i + 1 >= text.size()) return false;
        if (text[i] == '/' && text[i + 1] == '*') {
            const std::size_t close = text.find("*/", i + 2);
            i = close == std::string_view::npos ? text.size() : close + 2;
            return true;
        }
        if (language == LanguageId::Lua && i + 2 < text.size() && text[i] == '-' && text[i + 1] == '-' &&
            text[i + 2] == '[') {
            const std::size_t close = text.find("]]", i + 3);
            i = close == std::string_view::npos ? text.size() : close + 2;
            return true;
        }
        return false;
    }

    // Rust 'a / 'static / '_ are lifetimes; they must not swallow the line.
    bool isRustLifetime(std::size_t quote) const {
        if (quote + 1 >= text.size()) return false;
        const char next = text[quote + 1];
        if (!((next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z') || next == '_')) return false;
        std::size_t end = quote + 2;
        while (end < text.size() && ((text[end] >= 'a' && text[end] <= 'z') ||
                                     (text[end] >= 'A' && text[end] <= 'Z') ||
                                     (text[end] >= '0' && text[end] <= '9') || text[end] == '_')) {
            ++end;
        }
        return !(end < text.size() && text[end] == '\'' && end == quote + 2);
    }

    std::size_t scanQuoted(std::size_t quote, bool allowNewline) const {
        const char delimiter = text[quote];
        std::size_t j = quote + 1;
        while (j < text.size()) {
            if (text[j] == '\\' && j + 1 < text.size()) {
                j += 2;
                continue;
            }
            if (text[j] == delimiter) return j + 1;
            if (text[j] == '\n' && !allowNewline) return j;
            ++j;
        }
        return text.size();
    }

    std::size_t scanVerbatim(std::size_t quote) const {
        std::size_t j = quote + 1;
        while (j < text.size()) {
            if (text[j] == '"') {
                if (j + 1 < text.size() && text[j + 1] == '"') {
                    j += 2;
                    continue;
                }
                return j + 1;
            }
            ++j;
        }
        return text.size();
    }

    bool skipString(std::size_t& i) const {
        const char quote = text[i];
        const bool isCSharp = language == LanguageId::CSharp;
        const bool isPython = language == LanguageId::Python;
        const bool isTemplate =
            (language == LanguageId::JavaScript || language == LanguageId::TypeScript) && quote == '`';

        if (isCSharp) {
            const auto scanFrom = [&](std::size_t quotePos, bool verbatim) -> bool {
                if (quotePos >= text.size() || text[quotePos] != '"') return false;
                i = verbatim ? scanVerbatim(quotePos) : scanQuoted(quotePos, false);
                return true;
            };
            if (quote == '@' && i + 1 < text.size() && text[i + 1] == '"') return scanFrom(i + 1, true);
            if (quote == '$') {
                std::size_t dollars = 0;
                while (i + dollars < text.size() && text[i + dollars] == '$') ++dollars;
                const std::size_t after = i + dollars;
                if (after + 2 < text.size() && text[after] == '@' && text[after + 1] == '"') {
                    return scanFrom(after + 1, true);
                }
                if (after + 3 < text.size() && text[after] == '"' && text[after + 1] == '"' &&
                    text[after + 2] == '"') {
                    const std::size_t close = text.find("\"\"\"", after + 3);
                    i = close == std::string_view::npos ? text.size() : close + 3;
                    return true;
                }
                if (after < text.size() && text[after] == '"') return scanFrom(after, false);
                return false;
            }
            if (quote == '"' && i + 2 < text.size() && text[i + 1] == '"' && text[i + 2] == '"') {
                const std::size_t close = text.find("\"\"\"", i + 3);
                i = close == std::string_view::npos ? text.size() : close + 3;
                return true;
            }
        }
        if (isPython && (quote == '"' || quote == '\'') && i + 2 < text.size() &&
            text[i + 1] == quote && text[i + 2] == quote) {
            const std::size_t close = text.find(std::string(3, quote), i + 3);
            i = close == std::string_view::npos ? text.size() : close + 3;
            return true;
        }
        if (isTemplate) {
            std::size_t j = i + 1;
            while (j < text.size()) {
                if (text[j] == '\\' && j + 1 < text.size()) {
                    j += 2;
                    continue;
                }
                if (text[j] == '`') {
                    i = j + 1;
                    return true;
                }
                ++j;
            }
            i = text.size();
            return true;
        }
        if (language == LanguageId::Rust && quote == '\'' && isRustLifetime(i)) return false;
        if (quote != '"' && quote != '\'') return false;
        i = scanQuoted(i, false);
        return true;
    }
};

std::optional<BracketMatch> findBracketMatch(std::string_view text, Size byteOffset, LanguageId language) {
    if (text.empty()) return std::nullopt;
    Size candidate = text.size();
    if (byteOffset < text.size() && isBracketChar(text[byteOffset])) {
        candidate = byteOffset;
    } else if (byteOffset > 0 && byteOffset - 1 < text.size() && isBracketChar(text[byteOffset - 1])) {
        candidate = byteOffset - 1;
    }
    if (candidate >= text.size()) return std::nullopt;
    const char target = text[candidate];
    const BracketScanner scanner{text, language};
    if (!isBracketChar(target)) return std::nullopt;

    if (matchingCloser(target) != '\0') {
        std::size_t depth = 0;
        std::size_t i = candidate;
        while (i < text.size()) {
            if (scanner.skipLineComment(text[i], i)) continue;
            if (scanner.skipBlockComment(i)) continue;
            if (scanner.skipString(i)) continue;
            const char c = text[i];
            if (c == target) {
                ++depth;
            } else if (isCloserOf(c, target)) {
                if (--depth == 0) return BracketMatch{candidate, i};
            }
            ++i;
        }
        return std::nullopt;
    }
    std::vector<Size> stack;
    std::size_t i = 0;
    while (i < text.size()) {
        if (scanner.skipLineComment(text[i], i)) continue;
        if (scanner.skipBlockComment(i)) continue;
        if (scanner.skipString(i)) continue;
        const char c = text[i];
        if (matchingCloser(c) != '\0') {
            stack.push_back(i);
        } else if (isBracketChar(c)) {
            if (!stack.empty() && isCloserOf(c, text[stack.back()])) {
                const Size open = stack.back();
                stack.pop_back();
                if (i == candidate) return BracketMatch{open, candidate};
            }
        }
        ++i;
    }
    return std::nullopt;
}

std::vector<std::pair<Size, Size>> viewportBracketPairs(std::string_view slice, Size sliceStart,
                                                        LanguageId language) {
    std::vector<std::pair<Size, Size>> pairs;
    if (slice.empty()) return pairs;
    const BracketScanner scanner{slice, language};
    std::vector<Size> stack;
    std::size_t i = 0;
    while (i < slice.size()) {
        if (scanner.skipLineComment(slice[i], i)) continue;
        if (scanner.skipBlockComment(i)) continue;
        if (scanner.skipString(i)) continue;
        const char c = slice[i];
        if (matchingCloser(c) != '\0') {
            stack.push_back(i);
        } else if (isBracketChar(c)) {
            if (!stack.empty() && isCloserOf(c, slice[stack.back()])) {
                pairs.emplace_back(sliceStart + stack.back(), sliceStart + i);
                stack.pop_back();
            }
        }
        ++i;
    }
    std::sort(pairs.begin(), pairs.end());
    return pairs;
}

std::string analyzeErrorText(std::string_view errorText) {
    std::size_t openCount = 0;
    std::size_t closeCount = 0;
    std::size_t quoteCount = 0;
    for (const char c : errorText) {
        if (c == '(' || c == '[' || c == '{') ++openCount;
        if (c == ')' || c == ']' || c == '}') ++closeCount;
        if (c == '"') ++quoteCount;
    }
    if (openCount > closeCount) return "括号未闭合";
    if ((quoteCount % 2) != 0) return "引号未闭合";
    return "语法错误";
}

std::string missingMessage(std::string_view type) {
    if (type == ";") return "缺少 ';'";
    if (type == "}") return "括号未闭合：缺少 '}'";
    if (type == ")") return "括号未闭合：缺少 ')'";
    if (type == "]") return "括号未闭合：缺少 ']'";
    if (type.empty()) return "语法错误：缺少记号";
    return "缺少 '" + std::string(type) + "'";
}

std::string missingCode(std::string_view type) {
    if (type == ";") return "missing-semicolon";
    if (type == "}" || type == ")" || type == "]") return "unclosed-bracket";
    if (type == "end" || type == "then" || type == "do" || type == "until") return "missing-keyword";
    return "missing-token";
}

std::string_view trimmedLineRight(std::string_view line) {
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
        line.remove_suffix(1);
    }
    return line;
}

// Returns the byte offset of the start of row `row` inside `text`.
std::size_t lineStartOffset(std::string_view text, std::size_t row) {
    std::size_t offset = 0;
    std::size_t current = 0;
    while (current < row) {
        const std::size_t eol = text.find('\n', offset);
        if (eol == std::string_view::npos) return text.size();
        offset = eol + 1;
        ++current;
    }
    return offset;
}

std::string_view lineViewAt(std::string_view text, std::size_t row) {
    const std::size_t start = lineStartOffset(text, row);
    if (start >= text.size()) return {};
    const std::size_t eol = text.find('\n', start);
    const std::size_t end = eol == std::string_view::npos ? text.size() : eol;
    return text.substr(start, end - start);
}

bool lineLooksLikeMissingSemicolon(std::string_view line) {
    const std::string_view trimmed = trimmedLineRight(line);
    if (trimmed.empty()) return false;
    const char last = trimmed.back();
    if (last == ';' || last == '{' || last == '}' || last == ':' || last == ',' || last == '\\' ||
        last == '+' || last == '-' || last == '*' || last == '/' || last == '%' || last == '=' ||
        last == '&' || last == '|' || last == '<' || last == '>' || last == '(') {
        return false;
    }
    return true;
}

// Counts Lua block openers/closers with a cheap token scan (strings/comments
// skipped) to turn a generic parser error into a precise "missing end".
int luaBlockBalance(std::string_view text) {
    int balance = 0;
    std::size_t i = 0;
    bool inLongString = false;
    while (i < text.size()) {
        const char c = text[i];
        if (inLongString) {
            if (c == ']' && i + 1 < text.size() && text[i + 1] == ']') {
                inLongString = false;
                i += 2;
            } else {
                ++i;
            }
            continue;
        }
        if (c == '-' && i + 1 < text.size() && text[i + 1] == '-') {
            const std::size_t eol = text.find('\n', i);
            i = eol == std::string_view::npos ? text.size() : eol;
            continue;
        }
        if (c == '"' || c == '\'') {
            const char quote = c;
            ++i;
            while (i < text.size() && text[i] != quote) {
                if (text[i] == '\\') ++i;
                ++i;
            }
            ++i;
            continue;
        }
        if (c == '[' && i + 1 < text.size() && text[i + 1] == '[') {
            inLongString = true;
            i += 2;
            continue;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            const std::size_t start = i;
            while (i < text.size()) {
                const char w = text[i];
                if ((w >= 'a' && w <= 'z') || (w >= 'A' && w <= 'Z') || (w >= '0' && w <= '9') || w == '_') {
                    ++i;
                } else {
                    break;
                }
            }
            const std::string_view word = text.substr(start, i - start);
            if (word == "function" || word == "if" || word == "for" || word == "while" || word == "repeat" ||
                word == "do") {
                ++balance;
            } else if (word == "end" || word == "until") {
                --balance;
            }
            continue;
        }
        ++i;
    }
    return balance;
}

// Cheap lexical nesting probe used to decide whether the (O(nodes)) AST depth
// guard is worth running. Genuine bracket bombs reach deep nesting lexically;
// ordinary source files stay far below the threshold and skip the full walk.
int maxBracketNestingDepth(std::string_view text) {
    int depth = 0;
    int maxDepth = 0;
    bool inLineComment = false;
    bool inBlockComment = false;
    bool inString = false;
    char quote = '\0';
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (inLineComment) {
            if (c == '\n') inLineComment = false;
            continue;
        }
        if (inBlockComment) {
            if (c == '*' && i + 1 < text.size() && text[i + 1] == '/') {
                inBlockComment = false;
                ++i;
            }
            continue;
        }
        if (inString) {
            if (c == '\\' && i + 1 < text.size()) {
                ++i;
            } else if (c == quote) {
                inString = false;
            }
            continue;
        }
        if (c == '/' && i + 1 < text.size()) {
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
        if (c == '"' || c == '\'') {
            inString = true;
            quote = c;
            continue;
        }
        if (c == '(' || c == '[' || c == '{') {
            ++depth;
            if (depth > maxDepth) maxDepth = depth;
        } else if ((c == ')' || c == ']' || c == '}') && depth > 0) {
            --depth;
        }
    }
    return maxDepth;
}

}  // namespace

struct DocumentAnalyzer::Impl {
    std::shared_ptr<DiagnosticBus> bus;
    AnalyzerOptions options;
    std::shared_ptr<TextDocument> document;

    LanguageId language = LanguageId::PlainText;
    bool languageExplicit = false;

    TsEngine engine;
    TsTree tree;
    std::shared_ptr<const std::string> shadowText;  // text the parse tree was built from
    std::uint64_t shadowRevision = 0;
    std::vector<DocumentChange> pendingChanges;
    bool fullReload = true;
    // Progressive first analysis frame: a viewport-sized tree was parsed and
    // the full-document parse is deferred to the next analyze() call.
    bool fullParsePending = false;

    std::shared_ptr<const std::string> lastText;  // text of the last completed analysis
    std::uint64_t lastAnalyzedRevision = 0;
    bool hasResult = false;
    Size lastFirstLine = 0;
    Size lastLastLine = 0;

    AnalysisResult result;
    BreadcrumbTracker tracker;
    bool trackerValid = false;
    // Lazy query caches: the first analysis frame only builds what the viewport
    // needs; folds/outline/breadcrumbs are materialised on first query.
    bool scopesBuilt = false;
    bool foldsBuilt = false;

    bool degraded = false;
    std::string degradationReason;
    bool nestingChecked = false;
    bool lineLengthsChecked = false;

    Size viewportFirst = 0;
    Size viewportLast = 0;
    bool viewportSet = false;

    Size resolveViewportFirst(Size lineCount) const {
        if (lineCount == 0) return 0;
        return viewportSet ? std::min(viewportFirst, lineCount - 1) : 0;
    }

    Size resolveViewportLast(Size lineCount) const {
        if (lineCount == 0) return 0;
        if (viewportSet) return std::min(viewportLast, lineCount - 1);
        return std::min(lineCount - 1, kDefaultViewportLines);
    }

    void resetAnalysis() {
        tree.reset();
        shadowText.reset();
        shadowRevision = 0;
        pendingChanges.clear();
        lastText.reset();
        hasResult = false;
        trackerValid = false;
        scopesBuilt = false;
        foldsBuilt = false;
        tracker.reset();
        degraded = false;
        degradationReason.clear();
        nestingChecked = false;
        lineLengthsChecked = false;
        fullReload = true;
        fullParsePending = false;
        lastAnalyzedRevision = 0;
    }

    void detectLanguage() {
        if (languageExplicit || !document) return;
        const LanguageId documentLanguage = document->language();
        if (documentLanguage != LanguageId::PlainText) {
            language = documentLanguage;
            return;
        }
        language = LanguageRegistry::fromPath(path::PathToUtf8(document->path()));
    }

    // Prepares the tree-sitter parser/subtree pool with the document's first
    // chunk when the document is bound to the analyzer (opening a tab), so the
    // first analyze() frame does not pay tree-sitter's cold-start cost (AC-03).
    void warmEngine() {
        if (!document) return;
        const std::shared_ptr<const std::string> snapshot = document->snapshot();
        if (!snapshot) {
            engine.warmUp(language);
            return;
        }
        constexpr Size kWarmPrefixBytes = 192 * 1024;
        const Size prefixLength = std::min<Size>(snapshot->size(), kWarmPrefixBytes);
        if (prefixLength == 0) {
            engine.warmUp(language);
            return;
        }
        engine.warmUp(language, std::string_view(snapshot->data(), prefixLength));
    }

    bool isJsonLanguage() const { return language == LanguageId::Json || language == LanguageId::Jsonc; }

    bool buildViewportSlice(Size firstLine, Size lastLine, std::string& slice, Size& sliceStart) const {
        slice.clear();
        sliceStart = 0;
        if (!document) return false;
        const PieceTable& buffer = document->buffer();
        const Size lineCount = buffer.lineCount();
        if (lineCount == 0) return false;
        firstLine = std::min(firstLine, lineCount - 1);
        lastLine = std::min(lastLine, lineCount - 1);
        if (lastLine < firstLine) return false;
        const Size start = buffer.lineStart(firstLine);
        const Size end = buffer.lineRawEnd(lastLine);
        if (end <= start) return false;
        slice = buffer.textRange(start, end - start);
        sliceStart = start;
        return true;
    }

    void invalidateTracker() {
        trackerValid = false;
        scopesBuilt = false;
        foldsBuilt = false;
        tracker.reset();
        result.folds.clear();
        result.outline.clear();
        result.breadcrumbs.clear();
    }

    // Materialises the scope index (breadcrumbs/outline). JSON uses the O(n)
    // hand-written scanner which also produces folds/diagnostics cheaply.
    bool ensureScopes() {
        if (scopesBuilt) return trackerValid;
        if (!lastText) return false;
        if (isJsonLanguage()) {
            buildJsonTracker(*lastText);
            return true;
        }
        if (!tree.valid()) {
            // Non-Tree-sitter languages (C#/Rust/Go/JS/TS/Python/YAML/TOML):
            // lexical brace/indent/section fallback keeps breadcrumbs & outline.
            tracker.buildLexical(*lastText, language, /*includeFolds=*/false);
            trackerValid = true;
            scopesBuilt = true;
            return true;
        }
        tracker.build(engine, tree, *lastText, language, /*includeFolds=*/false);
        trackerValid = true;
        scopesBuilt = true;
        return true;
    }

    // JSON structure is cheap: build it eagerly during analysis so diagnostics
    // and folds are available from the first frame.
    void buildJsonTracker(std::string_view text) {
        tracker.reset();
        tracker.buildJson(text, language);
        trackerValid = true;
        scopesBuilt = true;
        foldsBuilt = true;
        result.folds = tracker.folds();
        result.outline = tracker.outline();
    }

    // Materialises the fold index on demand (fold gutter). Requires the scope
    // build first because BreadcrumbTracker owns a single state object.
    bool ensureFolds() {
        if (!options.enableFolds) return false;
        if (foldsBuilt) return trackerValid;
        if (!ensureScopes()) return false;
        if (isJsonLanguage()) return true;
        if (!tree.valid()) {
            if (!lastText) return false;
            tracker.buildLexical(*lastText, language, /*includeFolds=*/true);
            trackerValid = true;
            scopesBuilt = true;
            foldsBuilt = true;
            result.folds = tracker.folds();
            result.outline = tracker.outline();
            return true;
        }
        if (!lastText) return false;
        tracker.buildFolds(engine, tree, *lastText, language);
        foldsBuilt = true;
        result.folds = tracker.folds();
        return true;
    }

    // Bracket-bomb guard: a cheap lexical probe skips the full AST depth walk
    // for ordinary files (which would otherwise cost an O(nodes) traversal on
    // every first frame). The guard still runs for anything suspicious.
    bool exceedsNesting(const TsTree& candidate, std::string_view text) const {
        if (!candidate.valid()) return false;
        constexpr std::size_t kCheapProbeLimit = 2ull * 1024 * 1024;
        if (text.size() > kCheapProbeLimit) {
            return TsEngine::exceedsMaxDepth(candidate, static_cast<std::uint32_t>(limits::kMaxAstDepth));
        }
        if (maxBracketNestingDepth(text) < 64) return false;
        return TsEngine::exceedsMaxDepth(candidate, static_cast<std::uint32_t>(limits::kMaxAstDepth));
    }

    // Two-layer highlight pipeline (W3.2): the lexical state machine provides
    // full coverage (comments/strings/keywords the vendored queries may not
    // cover), then tree-sitter captures are painted on top of the viewport.
    std::vector<StyledSpan> treeSitterHighlights(std::string_view text, std::string_view viewportSlice,
                                                 Size firstLine, Size sliceLineCount,
                                                 std::uint32_t startRow, std::uint32_t endRow) const {
        std::vector<StyledSpan> base;
        if (!viewportSlice.empty() && sliceLineCount > 0) {
            base = HighlightMapper::lexicalHighlights(viewportSlice, language, 0, sliceLineCount - 1);
            for (StyledSpan& span : base) span.line += firstLine;
        }
        std::vector<StyledSpan> treeSpans;
        const std::vector<TsCaptureSpan> captures =
            engine.captures(tree, text, language, TsQueryKind::Highlights, startRow, endRow);
        for (const TsCaptureSpan& capture : captures) {
            const StyleId style = HighlightMapper::styleForCapture(capture.capture);
            appendStyledSpan(treeSpans, text, capture, style, startRow, endRow);
        }
        if (base.empty() && treeSpans.empty()) return {};
        if (treeSpans.empty()) {
            std::sort(base.begin(), base.end(), [](const StyledSpan& a, const StyledSpan& b) {
                if (a.line != b.line) return a.line < b.line;
                return a.startColumn < b.startColumn;
            });
            return base;
        }
        // Merge: tree-sitter spans win; the lexical layer fills the gaps.
        std::vector<StyledSpan> merged = treeSpans;
        std::sort(merged.begin(), merged.end(), [](const StyledSpan& a, const StyledSpan& b) {
            if (a.line != b.line) return a.line < b.line;
            return a.startColumn < b.startColumn;
        });
        for (const StyledSpan& lexical : base) {
            // Subtract every tree-sitter interval of the same line from the
            // lexical span, emitting only the uncovered fragments.
            std::vector<std::pair<Size, Size>> covered;
            for (const StyledSpan& span : treeSpans) {
                if (span.line != lexical.line) continue;
                const Size start = std::max(span.startColumn, lexical.startColumn);
                const Size end = std::min(span.endColumn, lexical.endColumn);
                if (start < end) covered.emplace_back(start, end);
            }
            if (covered.empty()) {
                merged.push_back(lexical);
                continue;
            }
            std::sort(covered.begin(), covered.end());
            Size cursor = lexical.startColumn;
            for (const auto& interval : covered) {
                if (interval.first > cursor) {
                    merged.push_back(StyledSpan{lexical.line, cursor, interval.first, lexical.style});
                }
                cursor = std::max(cursor, interval.second);
            }
            if (cursor < lexical.endColumn) {
                merged.push_back(StyledSpan{lexical.line, cursor, lexical.endColumn, lexical.style});
            }
        }
        std::sort(merged.begin(), merged.end(), [](const StyledSpan& a, const StyledSpan& b) {
            if (a.line != b.line) return a.line < b.line;
            if (a.startColumn != b.startColumn) return a.startColumn < b.startColumn;
            return a.endColumn < b.endColumn;
        });
        return merged;
    }

    // Batch/cmd scripts: the grammar (and CMD itself) treats quote/paren
    // balance specially; report the two error classes that users hit in
    // practice even when the parser recovers (R2.4 / BR-09).
    void appendBatchLexicalDiagnostics(std::string_view text) {
        Size line = 0;
        Size column = 0;
        std::size_t quoteColumn = 0;
        bool inQuote = false;
        bool quoteEscaped = false;
        std::size_t quoteLine = 0;
        std::vector<std::pair<Size, Size>> parenStack;  // (line, column)
        for (std::size_t i = 0; i <= text.size(); ++i) {
            const char c = i < text.size() ? text[i] : '\n';
            if (c == '\r') continue;
            if (c == '\n') {
                if (inQuote && !quoteEscaped) {
                    Diagnostic diagnostic;
                    diagnostic.range = Range{Position{quoteLine, quoteColumn}, Position{quoteLine, quoteColumn + 1}};
                    diagnostic.severity = Severity::Error;
                    diagnostic.message = "未闭合的双引号";
                    diagnostic.source = "tree-sitter";
                    diagnostic.code = "unclosed-quote";
                    result.syntaxDiagnostics.push_back(std::move(diagnostic));
                    inQuote = false;
                }
                ++line;
                column = 0;
                continue;
            }
            if (inQuote) {
                if (quoteEscaped) {
                    quoteEscaped = false;
                } else if (c == '^') {
                    quoteEscaped = true;
                } else if (c == '"') {
                    inQuote = false;
                }
            } else if (c == '"') {
                inQuote = true;
                quoteEscaped = false;
                quoteLine = line;
                quoteColumn = column;
            } else if (c == '(') {
                parenStack.emplace_back(line, column);
            } else if (c == ')' && !parenStack.empty()) {
                parenStack.pop_back();
            } else if (c == ')') {
                Diagnostic diagnostic;
                diagnostic.range = Range{Position{line, column}, Position{line, column + 1}};
                diagnostic.severity = Severity::Error;
                diagnostic.message = "括号不匹配：多余的 ')'";
                diagnostic.source = "tree-sitter";
                diagnostic.code = "unbalanced-parenthesis";
                result.syntaxDiagnostics.push_back(std::move(diagnostic));
            }
            ++column;
        }
        for (const auto& open : parenStack) {
            if (result.syntaxDiagnostics.size() >= kMaxSyntaxDiagnostics) break;
            Diagnostic diagnostic;
            diagnostic.range = Range{Position{open.first, open.second}, Position{open.first, open.second + 1}};
            diagnostic.severity = Severity::Error;
            diagnostic.message = "未闭合的 '('";
            diagnostic.source = "tree-sitter";
            diagnostic.code = "unclosed-parenthesis";
            result.syntaxDiagnostics.push_back(std::move(diagnostic));
        }
    }

    void collectSyntaxDiagnostics(std::string_view text) {
        result.syntaxDiagnostics.clear();
        if (!options.enableSyntaxDiagnostics) return;
        if (isJsonLanguage()) {
            if (trackerValid) result.syntaxDiagnostics = tracker.jsonDiagnostics();
            return;
        }
        if (!tree.valid()) return;
        const int luaBalance = language == LanguageId::Lua ? luaBlockBalance(text) : 0;
        std::vector<TSNode> stack;
        stack.push_back(tree.root());
        std::size_t guard = 0;
        constexpr std::size_t kMaxVisited = 500000;
        while (!stack.empty() && result.syntaxDiagnostics.size() < kMaxSyntaxDiagnostics && guard < kMaxVisited) {
            ++guard;
            const TSNode node = stack.back();
            stack.pop_back();
            if (ts_node_is_null(node)) continue;
            if (ts_node_is_missing(node)) {
                const std::string_view type = ts_node_type(node);
                Diagnostic diagnostic;
                const TSPoint startPoint = ts_node_start_point(node);
                const TSPoint endPoint = ts_node_end_point(node);
                diagnostic.range = Range{Position{startPoint.row, startPoint.column},
                                         Position{endPoint.row, endPoint.column}};
                if (diagnostic.range.start == diagnostic.range.end) {
                    diagnostic.range.end.column = diagnostic.range.start.column + 1;
                }
                diagnostic.severity = Severity::Error;
                diagnostic.message = missingMessage(type);
                diagnostic.source = "tree-sitter";
                diagnostic.code = missingCode(type);
                result.syntaxDiagnostics.push_back(std::move(diagnostic));
                continue;
            }
            if (ts_node_is_error(node)) {
                Diagnostic diagnostic;
                const TSPoint startPoint = ts_node_start_point(node);
                const TSPoint endPoint = ts_node_end_point(node);
                diagnostic.range = Range{Position{startPoint.row, startPoint.column},
                                         Position{endPoint.row, endPoint.column}};
                diagnostic.message = analyzeErrorText(TsEngine::nodeText(node, text));
                bool specialized = false;
                if ((language == LanguageId::Cpp || language == LanguageId::C) && startPoint.row > 0) {
                    // A parser ERROR that starts a statement right after a line
                    // without a terminator is almost always a missing ';'.
                    const std::string_view previousLine = lineViewAt(text, startPoint.row - 1);
                    if (lineLooksLikeMissingSemicolon(previousLine)) {
                        const std::string_view trimmed = trimmedLineRight(previousLine);
                        diagnostic.range = Range{Position{startPoint.row - 1, trimmed.size()},
                                                 Position{startPoint.row - 1, trimmed.size() + 1}};
                        diagnostic.message = "缺少 ';'";
                        diagnostic.code = "missing-semicolon";
                        specialized = true;
                    }
                }
                if (!specialized && language == LanguageId::Lua && luaBalance > 0) {
                    std::size_t lastLine = 0;
                    Size lastColumn = 0;
                    for (const char c : text) {
                        if (c == '\n') {
                            ++lastLine;
                            lastColumn = 0;
                        } else {
                            ++lastColumn;
                        }
                    }
                    diagnostic.range = Range{Position{lastLine, lastColumn}, Position{lastLine, lastColumn + 1}};
                    diagnostic.message = "缺少 'end'";
                    diagnostic.code = "missing-keyword";
                    specialized = true;
                }
                if (!specialized) {
                    if (diagnostic.message == "语法错误") {
                        for (const char c : TsEngine::nodeText(node, text)) {
                            if (c == '\n' || c == '\r') break;
                            if (c == '=' || c == '+' || c == '-' || c == '*' || c == '/' || c == '%' ||
                                c == '<' || c == '>' || c == '&' || c == '|' || c == '!') {
                                diagnostic.message = "语法错误：语句不完整或缺少 ';'";
                                break;
                            }
                        }
                    }
                    diagnostic.code = "syntax-error";
                }
                diagnostic.severity = Severity::Error;
                diagnostic.source = "tree-sitter";
                result.syntaxDiagnostics.push_back(std::move(diagnostic));
                continue;
            }
            if (ts_node_has_error(node)) {
                const std::uint32_t childCount = ts_node_child_count(node);
                for (std::uint32_t i = childCount; i > 0; --i) {
                    const TSNode child = ts_node_child(node, i - 1);
                    if (!ts_node_is_null(child)) {
                        stack.push_back(child);
                    }
                }
            }
        }
        if (language == LanguageId::Batch) appendBatchLexicalDiagnostics(text);
        result.syntaxDiagnostics = DiagnosticBus::deduplicate(result.syntaxDiagnostics);
    }

    void publish(std::string_view fileKey) {
        if (!bus) return;
        bus->replace("tree-sitter", fileKey, result.syntaxDiagnostics);
        bus->notify(fileKey);
    }

    // Fills the result using the local lexical highlighter only.
    void applyLexicalAnalysis(std::string_view slice, Size sliceLineCount, Size firstLine, Size sliceStart) {
        result.treeSitterAvailable = TsEngine::grammarAvailable(language);
        result.degraded = degraded;
        result.degradationReason = degraded ? degradationReason : std::string();
        result.highlights = HighlightMapper::lexicalHighlights(slice, language, 0, sliceLineCount);
        for (StyledSpan& span : result.highlights) span.line += firstLine;
        result.matchingBrackets = viewportBracketPairs(slice, sliceStart, language);
        result.syntaxDiagnostics.clear();
        result.folds.clear();
        result.outline.clear();
        result.breadcrumbs.clear();
        result.language = language;
    }

    void applyJsonStructure(std::string_view text, Size firstLine, Size lineCount) {
        tracker.reset();
        tracker.buildJson(text, language);
        trackerValid = true;
        scopesBuilt = true;
        foldsBuilt = true;
        result.folds = tracker.folds();
        result.outline = tracker.outline();
        result.syntaxDiagnostics = tracker.jsonDiagnostics();
        const Size lineOffset = document && lineCount > 0
                                    ? document->buffer().lineStart(std::min(firstLine, lineCount - 1))
                                    : 0;
        result.breadcrumbs = tracker.breadcrumbsAt(lineOffset, text);
    }
};

DocumentAnalyzer::DocumentAnalyzer(std::shared_ptr<DiagnosticBus> bus, AnalyzerOptions options)
    : impl_(std::make_unique<Impl>()) {
    impl_->bus = std::move(bus);
    impl_->options = options;
}

DocumentAnalyzer::~DocumentAnalyzer() = default;

void DocumentAnalyzer::setDocument(std::shared_ptr<TextDocument> document) {
    impl_->document = std::move(document);
    impl_->resetAnalysis();
    impl_->detectLanguage();
    impl_->warmEngine();
}

std::shared_ptr<TextDocument> DocumentAnalyzer::document() const { return impl_->document; }

void DocumentAnalyzer::setLanguage(LanguageId language) {
    if (impl_->language == language) {
        impl_->languageExplicit = true;
        return;
    }
    impl_->language = language;
    impl_->languageExplicit = true;
    impl_->resetAnalysis();
    impl_->warmEngine();
}

LanguageId DocumentAnalyzer::language() const { return impl_->language; }

bool DocumentAnalyzer::grammarAvailable() const { return TsEngine::grammarAvailable(impl_->language); }

void DocumentAnalyzer::setViewport(std::size_t firstVisibleLine, std::size_t lastVisibleLine) {
    impl_->viewportFirst = firstVisibleLine;
    impl_->viewportLast = lastVisibleLine;
    impl_->viewportSet = true;
}

void DocumentAnalyzer::notifyChange(const DocumentChange& change) {
    if (change.offset == 0 && change.removedLength == 0 && change.insertedLength == 0) return;
    if (change.insertedLength > limits::kLongLineBytes) impl_->lineLengthsChecked = false;
    impl_->pendingChanges.push_back(change);
    if (impl_->pendingChanges.size() > 64) {
        impl_->fullReload = true;
        impl_->pendingChanges.clear();
    }
}

void DocumentAnalyzer::notifyFullReload() { impl_->resetAnalysis(); }

const AnalysisResult& DocumentAnalyzer::analyze(bool force) {
    Impl& state = *impl_;
    if (!state.document) return state.result;
    TextDocument& doc = *state.document;
    state.detectLanguage();

    const Size lineCount = doc.lineCount();
    const Size firstLine = state.resolveViewportFirst(lineCount);
    const Size lastLine = state.resolveViewportLast(lineCount);
    const std::uint64_t revision = doc.revision();

    const bool sameRevision = state.hasResult && revision == state.lastAnalyzedRevision;
    const bool sameViewport = firstLine == state.lastFirstLine && lastLine == state.lastLastLine;
    if (!force && sameRevision && sameViewport && !state.fullParsePending) return state.result;

    auto snapshot = doc.snapshot();
    if (!snapshot) {
        state.result = AnalysisResult{};
        return state.result;
    }
    const std::string_view text(*snapshot);
    state.result.revision = revision;
    state.result.language = state.language;
    bool publishNeeded = !state.hasResult;

    std::string slice;
    Size sliceStart = 0;
    const bool hasSlice = state.buildViewportSlice(firstLine, lastLine, slice, sliceStart);
    const Size sliceLineCount = lastLine >= firstLine ? lastLine - firstLine + 1 : 0;

    const auto markDegraded = [&](std::string reason) {
        state.degraded = true;
        state.degradationReason = std::move(reason);
        state.tree.reset();
        state.shadowText.reset();
        state.fullReload = true;
    };
    const auto finishAnalysis = [&]() -> const AnalysisResult& {
        state.lastText = snapshot;
        state.lastAnalyzedRevision = revision;
        state.lastFirstLine = firstLine;
        state.lastLastLine = lastLine;
        state.hasResult = true;
        if (state.bus && publishNeeded) state.publish(doc.displayPath());
        return state.result;
    };
    const auto applyLexical = [&]() {
        if (hasSlice) {
            state.applyLexicalAnalysis(slice, sliceLineCount, firstLine, sliceStart);
        } else {
            state.result = AnalysisResult{};
            state.result.revision = revision;
            state.result.language = state.language;
            state.result.treeSitterAvailable = TsEngine::grammarAvailable(state.language);
            state.result.degraded = state.degraded;
            state.result.degradationReason = state.degradationReason;
        }
        if (state.isJsonLanguage()) state.applyJsonStructure(text, firstLine, lineCount);
    };

    // ---- hard degradation checks (CON-07 / NFR-03 / SB-D03) ----------------
    if (!state.lineLengthsChecked) {
        state.lineLengthsChecked = true;
        if (text.size() > limits::kLargeFileBytes) {
            markDegraded("文件超过 20 MB，已切换纯文本/浅层词法模式");
        } else if (lineCount > limits::kLargeFileLines) {
            markDegraded("文件超过 50 万行，已切换纯文本/浅层词法模式");
        } else {
            Size maxLineLength = 0;
            Size current = 0;
            for (const char c : text) {
                if (c == '\n') {
                    maxLineLength = std::max(maxLineLength, current);
                    current = 0;
                } else {
                    ++current;
                }
            }
            maxLineLength = std::max(maxLineLength, current);
            if (maxLineLength > limits::kLongLineBytes) {
                markDegraded("存在超过 100 KB 的超长行，已禁用高精度语法着色");
            }
        }
    }

    const bool grammar = TsEngine::grammarAvailable(state.language);
    const bool lexicalOnly = state.degraded || !grammar || !state.options.enableTreeSitter ||
                             state.language == LanguageId::Jsonc || state.language == LanguageId::PlainText;
    if (lexicalOnly) {
        applyLexical();
        return finishAnalysis();
    }

    // ---- parse (full or incremental) --------------------------------------
    bool rebuild = false;
    const bool revisionChanged = !state.shadowText || revision != state.shadowRevision;
    if (revisionChanged && state.tree.valid() && state.pendingChanges.empty()) {
        // Changed without a notifyChange() hint: force a clean full parse.
        state.fullReload = true;
        state.tree.reset();
    }

    const auto parseFull = [&](bool allowRetry, double budgetMs) {
        TsTree parsedTree = state.engine.parse(text, state.language, budgetMs, nullptr);
        if (!parsedTree.valid() && allowRetry) {
            // One retry with double the budget; the UI already showed the old
            // frame once (the header contract keeps the previous result).
            parsedTree = state.engine.parse(text, state.language, budgetMs * 2.0, nullptr);
        }
        return parsedTree;
    };

    // Progressive first frame (AC-03): for large documents the first analyze()
    // call parses only the viewport window so the frame stays well below 40 ms;
    // the next analyze() call (next paint, or the first edit) completes the full
    // document parse. Small documents are parsed fully right away.
    bool viewportOnlyParse = false;
    const bool deferredFullParse = state.fullParsePending;
    if (state.fullParsePending) {
        state.fullReload = true;
    } else if (!state.hasResult && !state.tree.valid() && state.pendingChanges.empty() &&
               text.size() > kProgressiveFirstFrameBytes) {
        viewportOnlyParse = true;
    }

    if (viewportOnlyParse) {
        const std::uint32_t progressivePadding = static_cast<std::uint32_t>(state.options.viewportPadding);
        const Size rangeFirst = firstLine > progressivePadding ? firstLine - progressivePadding : 0;
        const Size rangeLast =
            std::min(lineCount == 0 ? 0 : lineCount - 1, lastLine + progressivePadding);
        const Size rangeStartByte = doc.buffer().lineStart(rangeFirst);
        const Size rangeEndByte = doc.buffer().lineRawEnd(rangeLast);
        const Position rangeStart = doc.buffer().positionAt(rangeStartByte);
        const Position rangeEnd = doc.buffer().positionAt(rangeEndByte);
        TSRange range{};
        range.start_point = TSPoint{static_cast<std::uint32_t>(rangeStart.line),
                                    static_cast<std::uint32_t>(rangeStart.column)};
        range.end_point = TSPoint{static_cast<std::uint32_t>(rangeEnd.line),
                                  static_cast<std::uint32_t>(rangeEnd.column)};
        range.start_byte = static_cast<std::uint32_t>(rangeStartByte);
        range.end_byte = static_cast<std::uint32_t>(rangeEndByte);
        TsParseStats viewportStats;
        TsTree viewportTree =
            state.engine.parseRange(text, state.language, range, state.options.frameBudgetMs, &viewportStats);
        if (viewportTree.valid()) {
            state.tree = std::move(viewportTree);
            state.shadowText = snapshot;
            state.shadowRevision = revision;
            state.pendingChanges.clear();
            state.fullParsePending = true;
            rebuild = true;
        } else {
            markDegraded("视口解析失败，已降级为词法高亮");
            state.pendingChanges.clear();
            applyLexical();
            return finishAnalysis();
        }
    } else if (!state.tree.valid() || state.fullReload || deferredFullParse) {
        // The deferred full-document parse gets a larger budget than a normal
        // frame: it is a one-off completion of the progressive first paint and
        // must not be dropped just because the host is momentarily busy.
        const double fullBudget =
            deferredFullParse ? std::max(400.0, state.options.frameBudgetMs * 8.0)
                              : state.options.frameBudgetMs;
        TsTree parsedTree = parseFull(!deferredFullParse, fullBudget);
        if (!parsedTree.valid()) {
            if (state.hasResult && state.fullParsePending) {
                // Deferred full parse did not fit this frame: keep the previous
                // (viewport/lexical) result and retry on the next analyze call.
                state.pendingChanges.clear();
                return state.result;
            }
            markDegraded("语法解析超出单帧预算，已降级为词法高亮");
            state.pendingChanges.clear();
            applyLexical();
            return finishAnalysis();
        }
        if (!state.nestingChecked) {
            state.nestingChecked = true;
            if (state.exceedsNesting(parsedTree, text)) {
                markDegraded("语法嵌套超过 256 层，已中止深层 AST 构建");
                state.pendingChanges.clear();
                applyLexical();
                return finishAnalysis();
            }
        }
        state.tree = std::move(parsedTree);
        state.shadowText = snapshot;
        state.shadowRevision = revision;
        state.pendingChanges.clear();
        state.fullReload = false;
        state.fullParsePending = false;
        rebuild = true;
    } else if (!state.pendingChanges.empty() && state.shadowText) {
        Size dirtyStart = text.size();
        Size dirtyOldEnd = 0;
        for (const DocumentChange& change : state.pendingChanges) {
            dirtyStart = std::min(dirtyStart, change.offset);
            dirtyOldEnd = std::max(dirtyOldEnd, change.offset + change.removedLength);
        }
        const std::string_view oldText(*state.shadowText);
        const std::int64_t delta = static_cast<std::int64_t>(text.size()) - static_cast<std::int64_t>(oldText.size());
        const std::int64_t newEndSigned = static_cast<std::int64_t>(dirtyOldEnd) + delta;
        const bool valid = dirtyStart <= oldText.size() && dirtyOldEnd <= oldText.size() &&
                           dirtyOldEnd >= dirtyStart && newEndSigned >= static_cast<std::int64_t>(dirtyStart) &&
                           newEndSigned <= static_cast<std::int64_t>(text.size());
        if (valid) {
            TSInputEdit edit{};
            edit.start_byte = static_cast<std::uint32_t>(dirtyStart);
            edit.old_end_byte = static_cast<std::uint32_t>(dirtyOldEnd);
            edit.new_end_byte = static_cast<std::uint32_t>(newEndSigned);
            const Position startPosition = doc.buffer().positionAt(dirtyStart);
            edit.start_point = TSPoint{static_cast<std::uint32_t>(startPosition.line),
                                       static_cast<std::uint32_t>(startPosition.column)};
            edit.old_end_point = advancePoint(oldText, dirtyStart, dirtyOldEnd, edit.start_point);
            const Position newEndPosition = doc.buffer().positionAt(static_cast<Size>(newEndSigned));
            edit.new_end_point = TSPoint{static_cast<std::uint32_t>(newEndPosition.line),
                                         static_cast<std::uint32_t>(newEndPosition.column)};
            TsEngine::editTree(state.tree.get(), edit);
            TsTree parsedTree = state.engine.parseIncremental(state.tree, text, state.language,
                                                              state.options.frameBudgetMs, nullptr);
            if (parsedTree.valid()) {
                // Incremental parses can introduce a bracket bomb as well; the
                // cheap lexical probe keeps this check ~0.1 ms for normal edits.
                if (state.exceedsNesting(parsedTree, text)) {
                    state.tree.reset();
                    state.pendingChanges.clear();
                    markDegraded("语法嵌套超过 256 层，已中止深层 AST 构建");
                    applyLexical();
                    return finishAnalysis();
                }
                state.tree = std::move(parsedTree);
                state.shadowText = snapshot;
                state.shadowRevision = revision;
                state.pendingChanges.clear();
                rebuild = true;
            } else {
                state.tree.reset();
                state.fullReload = true;
                state.pendingChanges.clear();
            }
        } else {
            state.tree.reset();
            state.fullReload = true;
            state.pendingChanges.clear();
        }
    }

    if (!state.tree.valid()) {
        if (state.hasResult) return state.result;  // keep the previous frame
        markDegraded("语法树不可用，已降级为词法高亮");
        applyLexical();
        return finishAnalysis();
    }

    if (rebuild) {
        // Lazy query caches: only the syntax diagnostics are produced in the
        // frame budget. Folds/outline/breadcrumbs are built on first query so
        // the first frame stays inside AC-03 (<40 ms for 10k lines).
        state.invalidateTracker();
        if (state.isJsonLanguage()) {
            // JSON structure (folds/outline/diagnostics) comes from the O(n)
            // scanner, which is cheap enough to keep eager.
            state.buildJsonTracker(text);
        }
        state.collectSyntaxDiagnostics(text);
        publishNeeded = true;
    }

    // ---- assemble the analysis result -------------------------------------
    const std::uint32_t padding = static_cast<std::uint32_t>(state.options.viewportPadding);
    const Size paddedFirst = firstLine > padding ? firstLine - padding : 0;
    const Size paddedLast = std::min(lineCount == 0 ? 0 : lineCount - 1, lastLine + padding);
    const std::uint32_t queryStartRow = static_cast<std::uint32_t>(std::min<Size>(paddedFirst, 0xFFFFFFFEull));
    const std::uint32_t queryEndRow = static_cast<std::uint32_t>(std::min<Size>(paddedLast, 0xFFFFFFFEull));

    state.result.revision = revision;
    state.result.language = state.language;
    state.result.treeSitterAvailable = grammar;
    state.result.degraded = false;
    state.result.degradationReason.clear();
    state.result.highlights =
        state.treeSitterHighlights(text, hasSlice ? std::string_view(slice) : std::string_view(), firstLine,
                                   sliceLineCount, queryStartRow, queryEndRow);
    state.result.matchingBrackets =
        hasSlice ? viewportBracketPairs(slice, sliceStart, state.language)
                 : std::vector<std::pair<Size, Size>>{};
    if (state.options.enableFolds && state.foldsBuilt) {
        state.result.folds = state.tracker.folds();
    }
    if (state.options.enableBreadcrumbs && state.scopesBuilt) {
        state.result.outline = state.tracker.outline();
        const Size caretOffset =
            lineCount > 0 ? doc.buffer().lineStart(std::min(firstLine, lineCount - 1)) : 0;
        state.result.breadcrumbs = state.tracker.breadcrumbsAt(caretOffset, text);
    }
    return finishAnalysis();
}

const AnalysisResult& DocumentAnalyzer::lastResult() const { return impl_->result; }

void DocumentAnalyzer::publishSyntaxDiagnostics() {
    if (!impl_->document || !impl_->bus) return;
    impl_->bus->replace("tree-sitter", impl_->document->displayPath(), impl_->result.syntaxDiagnostics);
    impl_->bus->notify(impl_->document->displayPath());
}

std::optional<BracketMatch> DocumentAnalyzer::matchBracket(Size byteOffset) const {
    std::string_view text;
    if (impl_->lastText) {
        text = *impl_->lastText;
    } else if (impl_->document) {
        const auto snapshot = impl_->document->snapshot();
        if (snapshot) text = *snapshot;
    }
    if (text.empty()) return std::nullopt;
    return findBracketMatch(text, byteOffset, impl_->language);
}

std::vector<OutlineNode> DocumentAnalyzer::outline() const {
    if (!impl_->hasResult) const_cast<DocumentAnalyzer*>(this)->analyze();
    if (!impl_->ensureScopes()) return {};
    impl_->result.outline = impl_->tracker.outline();
    return impl_->result.outline;
}

std::vector<BreadcrumbNode> DocumentAnalyzer::breadcrumbsAt(Size byteOffset) {
    if (!impl_->hasResult) analyze();
    if (!impl_->ensureScopes() || !impl_->lastText) return {};
    std::vector<BreadcrumbNode> chain = impl_->tracker.breadcrumbsAt(byteOffset, *impl_->lastText);
    impl_->result.breadcrumbs = chain;
    return chain;
}

std::string DocumentAnalyzer::scopePathAt(Size byteOffset) const {
    if (!impl_->ensureScopes() || !impl_->lastText) return {};
    return impl_->tracker.scopePathAt(byteOffset, *impl_->lastText);
}

std::string DocumentAnalyzer::jsonPathAt(Size byteOffset) const {
    if (!impl_->ensureScopes()) return {};
    return impl_->tracker.jsonPathAt(byteOffset);
}

std::vector<FoldRegion> DocumentAnalyzer::foldRegions() const {
    if (!impl_->hasResult) const_cast<DocumentAnalyzer*>(this)->analyze();
    if (!impl_->ensureFolds()) return {};
    return impl_->result.folds;
}

bool DocumentAnalyzer::degraded() const { return impl_->degraded; }

std::string DocumentAnalyzer::degradationReason() const { return impl_->degradationReason; }

}  // namespace npide
