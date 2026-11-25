// SPDX-License-Identifier: MIT
// Scope tracking for breadcrumbs / outline / folds and the JSONC structure
// scanner (W3.3 / FR-20 / FR-21).
#include "intelligence/BreadcrumbTracker.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "intelligence/TsEngine.hpp"

namespace npide {
namespace {

constexpr char kCppScopeQuery[] = R"QUERY(
(namespace_definition name: (_) @name) @scope.namespace
(class_specifier name: (type_identifier) @name) @scope.class
(struct_specifier name: (type_identifier) @name) @scope.struct
(union_specifier name: (type_identifier) @name) @scope.union
(enum_specifier name: (type_identifier) @name) @scope.enum
(type_definition declarator: (type_identifier) @name) @scope.type
(function_definition declarator: (function_declarator declarator: (_) @name)) @scope.function
)QUERY";

constexpr char kCScopeQuery[] = R"QUERY(
(struct_specifier name: (type_identifier) @name) @scope.struct
(union_specifier name: (type_identifier) @name) @scope.union
(enum_specifier name: (type_identifier) @name) @scope.enum
(type_definition declarator: (type_identifier) @name) @scope.type
(function_definition declarator: (function_declarator declarator: (_) @name)) @scope.function
)QUERY";

constexpr char kLuaScopeQuery[] = R"QUERY(
(function_declaration name: (_) @name) @scope.function
(assignment_statement (variable_list . name: (identifier) @name) (expression_list . value: (table_constructor))) @scope.module
(assignment_statement (variable_list . name: (_) @name) (expression_list . value: (function_definition))) @scope.function
(table_constructor (field name: (identifier) @name value: (function_definition))) @scope.function
)QUERY";

constexpr char kCMakeScopeQuery[] = R"QUERY(
(function_def (argument_list . (argument) @name)) @scope.function
(macro_def (argument_list . (argument) @name)) @scope.macro
)QUERY";

constexpr char kPowerShellScopeQuery[] = R"QUERY(
(function_statement (function_name) @name) @scope.function
)QUERY";

constexpr char kMarkdownScopeQuery[] = R"QUERY(
(atx_heading (inline) @name) @scope.heading
(setext_heading (paragraph) @name) @scope.heading
)QUERY";

constexpr char kCppFoldQuery[] = R"QUERY(
(function_definition) @fold
(class_specifier) @fold
(struct_specifier) @fold
(union_specifier) @fold
(enum_specifier) @fold
(namespace_definition) @fold
(compound_statement) @fold
)QUERY";

constexpr char kCFoldQuery[] = R"QUERY(
(function_definition) @fold
(struct_specifier) @fold
(union_specifier) @fold
(enum_specifier) @fold
(compound_statement) @fold
)QUERY";

constexpr char kLuaFoldQuery[] = R"QUERY(
(function_declaration) @fold
(function_definition) @fold
(do_statement) @fold
(if_statement) @fold
(for_statement) @fold
(while_statement) @fold
(repeat_statement) @fold
(table_constructor) @fold
)QUERY";

std::string_view scopeQueryFor(LanguageId language) {
    switch (language) {
        case LanguageId::Cpp:
            return kCppScopeQuery;
        case LanguageId::C:
            return kCScopeQuery;
        case LanguageId::Lua:
            return kLuaScopeQuery;
        case LanguageId::CMake:
            return kCMakeScopeQuery;
        case LanguageId::PowerShell:
            return kPowerShellScopeQuery;
        case LanguageId::Markdown:
            return kMarkdownScopeQuery;
        default:
            return {};
    }
}

std::string_view foldQueryFor(LanguageId language) {
    switch (language) {
        case LanguageId::Cpp:
            return kCppFoldQuery;
        case LanguageId::C:
            return kCFoldQuery;
        case LanguageId::Lua:
            return kLuaFoldQuery;
        default:
            return {};
    }
}

// Batch/cmd files are line-oriented: a `:label` line starts a region that
// lasts until the next label. The tree-sitter-batch grammar has no scope query
// for labels, so the structure index is derived lexically (R2.4 / BR-09).
std::vector<BreadcrumbTracker::Scope> batchLabelScopes(std::string_view text) {
    struct Label {
        std::uint32_t row = 0;
        Size lineStart = 0;
        std::string name;
    };
    std::vector<Label> labels;
    std::uint32_t row = 0;
    Size position = 0;
    while (position <= text.size()) {
        Size lineEnd = text.find('\n', position);
        if (lineEnd == std::string_view::npos) lineEnd = text.size();
        const std::string_view line = text.substr(position, lineEnd - position);
        std::size_t cursor = 0;
        while (cursor < line.size() && (line[cursor] == ' ' || line[cursor] == '\t')) ++cursor;
        if (cursor < line.size() && line[cursor] == ':') {
            std::size_t end = cursor + 1;
            while (end < line.size()) {
                const char c = line[end];
                const bool labelChar = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                       (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
                if (!labelChar) break;
                ++end;
            }
            if (end > cursor + 1) {
                labels.push_back(Label{row, position, std::string(line.substr(cursor + 1, end - cursor - 1))});
            }
        }
        if (lineEnd == text.size()) break;
        position = lineEnd + 1;
        ++row;
    }
    std::vector<BreadcrumbTracker::Scope> scopes;
    const std::uint32_t lastRow = row;
    for (std::size_t i = 0; i < labels.size(); ++i) {
        BreadcrumbTracker::Scope scope;
        scope.kind = "label";
        scope.label = labels[i].name;
        scope.startRow = labels[i].row;
        scope.startColumn = 0;
        scope.startByte = labels[i].lineStart;
        const bool hasNext = i + 1 < labels.size();
        scope.endRow = hasNext ? (labels[i + 1].row > 0 ? labels[i + 1].row - 1 : 0) : lastRow;
        scope.endByte = hasNext ? (labels[i + 1].lineStart > 0 ? labels[i + 1].lineStart - 1 : 0)
                                : (text.empty() ? 0 : text.size() - 1);
        if (scope.endByte < scope.startByte) scope.endByte = scope.startByte;
        scope.level = 1;
        scopes.push_back(std::move(scope));
    }
    return scopes;
}

bool isSpaceChar(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v'; }

std::string_view trimView(std::string_view text) {
    while (!text.empty() && isSpaceChar(text.front())) text.remove_prefix(1);
    while (!text.empty() && isSpaceChar(text.back())) text.remove_suffix(1);
    return text;
}

// TOML-R10-02 / T0.3: `[table] # comment` must parse as a header. Returns the
// part before the first `#` that is outside a quoted string (a `#` may legally
// appear inside `"quoted key"` / `'literal key'`).
std::string_view stripTomlLineComment(std::string_view line) {
    char quote = '\0';
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quote != '\0') {
            if (quote == '"' && c == '\\' && i + 1 < line.size()) {
                ++i;
                continue;
            }
            if (c == quote) quote = '\0';
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
            continue;
        }
        if (c == '#') return line.substr(0, i);
    }
    return line;
}

// TOML-R10-02 / T0.3: finds the key/value `=` while ignoring `=` characters
// inside quoted keys (`"a=b" = 1`). Returns npos when none remains.
std::size_t findTomlUnquotedEquals(std::string_view line) {
    char quote = '\0';
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quote != '\0') {
            if (quote == '"' && c == '\\' && i + 1 < line.size()) {
                ++i;
                continue;
            }
            if (c == quote) quote = '\0';
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
            continue;
        }
        if (c == '=') return i;
    }
    return std::string_view::npos;
}

// UTF-8 text covered by a query capture (no copy).
std::string_view spanText(const TsCaptureSpan& span, std::string_view text) {
    if (span.startByte >= text.size() || span.endByte > text.size() || span.endByte < span.startByte) return {};
    return text.substr(span.startByte, span.endByte - span.startByte);
}

std::string trimmedCopy(std::string_view text) {
    return std::string(trimView(text));
}

// Reduces "a::b::method" to "method"; keeps operator names intact.
std::string shortLabel(std::string_view text) {
    const std::string_view trimmed = trimView(text);
    const std::size_t position = trimmed.find_last_of(':');
    if (position != std::string_view::npos && position + 1 < trimmed.size()) {
        const std::string_view tail = trimmed.substr(position + 1);
        const bool onlyColons = tail.find_first_not_of(':') == std::string_view::npos;
        if (!onlyColons) return std::string(tail);
    }
    return std::string(trimmed);
}

std::uint32_t countNewlinesBefore(std::string_view text, Size offset) {
    const std::size_t limit = std::min(offset, text.size());
    std::uint32_t rows = 0;
    for (std::size_t i = 0; i < limit; ++i) {
        if (text[i] == '\n') ++rows;
    }
    return rows;
}

Range rangeOf(const BreadcrumbTracker::Scope& scope) {
    return Range{Position{scope.startRow, scope.startColumn}, Position{scope.endRow, scope.endColumn}};
}

std::string kindLabelForOutline(std::string_view kind) {
    return std::string(kind);
}

// ---------------------------------------------------------------------------
// JSON / JSONC structure scanner (comments and trailing commas tolerated; a
// strict mode reports trailing commas). Hand written on purpose: the JSONC
// superset must never depend on the strict JSON grammar (FR-07 / W4.4).
// ---------------------------------------------------------------------------
class JsonScanner {
public:
    JsonScanner(std::string_view text, bool strict)
        : text_(text), strict_(strict) {}

    void run() {
        skipTrivia();
        if (pos_ >= text_.size()) return;
        const char rootChar = text_[pos_];
        if (rootChar != '{' && rootChar != '[') {
            reportAt(pos_, pos_ + 1, "JSON 必须以对象或数组开始", "json-structure");
            return;
        }
        const std::int32_t root = addScope("root", rootChar == '{' ? "json-object" : "json-array", pos_,
                                           0, false, 0, -1);
        frames_.push_back(Frame{root, rootChar == '['});
        advance(1);
        parseContainer();
    }

    std::vector<BreadcrumbTracker::Scope> scopes;
    std::vector<Diagnostic> diagnostics;
    std::vector<FoldRegion> folds;

private:
    struct Frame {
        std::int32_t scope = -1;
        bool isArray = false;
        std::uint32_t nextIndex = 0;
        bool expectsValue = false;
    };

    char peek() const { return pos_ < text_.size() ? text_[pos_] : '\0'; }
    bool atEnd() const { return pos_ >= text_.size(); }

    void advance(std::size_t count) {
        for (std::size_t i = 0; i < count && pos_ < text_.size(); ++i) {
            if (text_[pos_] == '\n') {
                ++line_;
                lineStart_ = pos_ + 1;
            }
            ++pos_;
        }
    }

    void skipTrivia() {
        while (!atEnd()) {
            const char c = text_[pos_];
            if (isSpaceChar(c)) {
                advance(1);
                continue;
            }
            if (c == '/' && pos_ + 1 < text_.size()) {
                const char next = text_[pos_ + 1];
                if (next == '/') {
                    while (!atEnd() && text_[pos_] != '\n') advance(1);
                    continue;
                }
                if (next == '*') {
                    advance(2);
                    while (pos_ + 1 < text_.size() && !(text_[pos_] == '*' && text_[pos_ + 1] == '/')) advance(1);
                    if (pos_ + 1 < text_.size()) advance(2);
                    continue;
                }
            }
            break;
        }
    }

    void reportAt(std::size_t start, std::size_t end, std::string message, std::string code) {
        Diagnostic diagnostic;
        const std::size_t safeStart = std::min(start, text_.size());
        const std::uint32_t row = static_cast<std::uint32_t>(line_);
        const std::uint32_t column = static_cast<std::uint32_t>(safeStart >= lineStart_ ? safeStart - lineStart_ : 0);
        const std::size_t clampedEnd = std::min(end, text_.size());
        diagnostic.range = Range{Position{row, column},
                                 Position{row, column + static_cast<std::size_t>(clampedEnd - safeStart)}};
        diagnostic.severity = Severity::Error;
        diagnostic.message = std::move(message);
        diagnostic.source = "tree-sitter";
        diagnostic.code = std::move(code);
        diagnostics.push_back(std::move(diagnostic));
    }

    // Reports at the current scanner position (must be called before advance).
    void reportCurrent(std::size_t end, std::string message, std::string code) {
        reportAt(pos_, end, std::move(message), std::move(code));
    }

    std::int32_t addScope(std::string label, std::string kind, Size start, std::uint32_t level,
                          bool arrayIndex, std::uint32_t index, std::int32_t parent) {
        BreadcrumbTracker::Scope scope;
        scope.label = std::move(label);
        scope.kind = std::move(kind);
        scope.startByte = start;
        scope.endByte = start;
        scope.startRow = static_cast<std::uint32_t>(line_);
        scope.startColumn = static_cast<std::uint32_t>(start >= lineStart_ ? start - lineStart_ : 0);
        scope.endRow = static_cast<std::uint32_t>(line_);
        scope.endColumn = scope.startColumn;
        scope.parent = parent;
        scope.arrayIndex = arrayIndex;
        scope.index = index;
        scope.level = level;
        scopes.push_back(std::move(scope));
        return static_cast<std::int32_t>(scopes.size() - 1);
    }

    void closeScope(std::int32_t index, Size end) {
        if (index < 0 || static_cast<std::size_t>(index) >= scopes.size()) return;
        BreadcrumbTracker::Scope& scope = scopes[static_cast<std::size_t>(index)];
        scope.endByte = end;
        scope.endRow = static_cast<std::uint32_t>(line_);
        scope.endColumn = static_cast<std::uint32_t>(end >= lineStart_ ? end - lineStart_ : 0);
        if (scope.endRow > scope.startRow) {
            folds.push_back(FoldRegion{scope.startRow, scope.endRow});
        }
    }

    bool readString(std::string& out) {
        // pos_ points at the opening quote.
        const std::size_t quotePos = pos_;
        advance(1);
        out.clear();
        while (!atEnd()) {
            const char c = text_[pos_];
            if (c == '"') {
                advance(1);
                return true;
            }
            if (c == '\\') {
                if (pos_ + 1 < text_.size()) {
                    const char escaped = text_[pos_ + 1];
                    switch (escaped) {
                        case 'n':
                            out.push_back('\n');
                            break;
                        case 't':
                            out.push_back('\t');
                            break;
                        case 'r':
                            out.push_back('\r');
                            break;
                        case 'b':
                            out.push_back('\b');
                            break;
                        case 'f':
                            out.push_back('\f');
                            break;
                        case 'u': {
                            // Keep escape text verbatim; path labels stay readable.
                            out.push_back('\\');
                            out.push_back('u');
                            break;
                        }
                        default:
                            out.push_back(escaped);
                            break;
                    }
                    advance(2);
                    continue;
                }
                break;
            }
            if (c == '\n') break;  // unterminated
            out.push_back(c);
            advance(1);
        }
        // Unterminated string: report from the opening quote to end of line.
        const std::size_t startColumn = quotePos >= lineStart_ ? quotePos - lineStart_ : 0;
        std::size_t lineEnd = text_.find('\n', quotePos);
        if (lineEnd == std::string_view::npos) lineEnd = text_.size();
        Diagnostic diagnostic;
        diagnostic.range = Range{Position{line_, startColumn}, Position{line_, lineEnd - lineStart_}};
        diagnostic.severity = Severity::Error;
        diagnostic.message = "字符串未闭合";
        diagnostic.source = "tree-sitter";
        diagnostic.code = "unterminated-string";
        diagnostics.push_back(std::move(diagnostic));
        return false;
    }

    void skipScalar() {
        while (!atEnd()) {
            const char c = text_[pos_];
            if (isSpaceChar(c) || c == ',' || c == '}' || c == ']' || c == '/' || c == '"') break;
            advance(1);
        }
    }

    std::int32_t addValueScope(std::int32_t parent, std::string label, bool arrayIndex,
                               std::uint32_t index) {
        if (atEnd()) return -1;
        const char c = text_[pos_];
        if (c == '{' || c == '[') {
            std::string kind = c == '{' ? "json-object" : "json-array";
            const std::int32_t scopeIndex = addScope(std::move(label), std::move(kind), pos_, 0, arrayIndex,
                                                     index, parent);
            frames_.push_back(Frame{scopeIndex, c == '['});
            advance(1);
            return scopeIndex;
        }
        if (c == '"') {
            const std::size_t start = pos_;
            std::string value;
            const bool closed = readString(value);
            (void)closed;
            std::string scalarLabel = std::move(label);
            if (scalarLabel.empty()) scalarLabel = value;
            const std::int32_t scopeIndex =
                addScope(std::move(scalarLabel), "json-value", start, 0, arrayIndex, index, parent);
            closeScope(scopeIndex, pos_);
            // The scanner may have stopped at a newline for an unterminated
            // string; the value scope ends there.
            return scopeIndex;
        }
        const std::size_t start = pos_;
        skipScalar();
        std::string scalarLabel = std::move(label);
        if (scalarLabel.empty()) scalarLabel.assign(text_.substr(start, pos_ - start));
        const std::int32_t scopeIndex =
            addScope(std::move(scalarLabel), "json-value", start, 0, arrayIndex, index, parent);
        closeScope(scopeIndex, pos_);
        return scopeIndex;
    }

    void parseContainer() {
        // Called right after '{' / '[' was consumed; frames_.back() is current.
        while (!frames_.empty()) {
            Frame& frame = frames_.back();
            skipTrivia();
            if (atEnd()) break;
            const std::size_t valuePos = pos_;
            const char c = text_[pos_];
            if (c == '}' || c == ']') {
                const Size end = pos_ + 1;
                advance(1);
                const std::int32_t closingScope = frame.scope;
                frames_.pop_back();
                closeScope(closingScope, end);
                continue;
            }
            if (c == ',') {
                const std::size_t commaPos = pos_;
                advance(1);
                skipTrivia();
                if (!atEnd() && (text_[pos_] == '}' || text_[pos_] == ']')) {
                    if (strict_) {
                        const std::uint32_t column =
                            static_cast<std::uint32_t>(commaPos >= lineStart_ ? commaPos - lineStart_ : 0);
                        Diagnostic diagnostic;
                        diagnostic.range = Range{Position{line_, column}, Position{line_, column + 1}};
                        diagnostic.severity = Severity::Error;
                        diagnostic.message = "JSON 不允许尾随逗号";
                        diagnostic.source = "tree-sitter";
                        diagnostic.code = "trailing-comma";
                        diagnostics.push_back(std::move(diagnostic));
                    }
                }
                continue;
            }
            if (c == '/' ) {
                // Trivia handled above; a stray slash means unsupported content.
                advance(1);
                continue;
            }
            if (c == ':' ) {
                advance(1);
                continue;
            }
            if (frame.isArray) {
                const std::uint32_t index = frame.nextIndex++;
                std::string label = "[" + std::to_string(index) + "]";
                addValueScope(frame.scope, std::move(label), true, index);
                continue;
            }
            // Object: expect a key string.
            if (c != '"') {
                reportCurrent(pos_ + 1, "此处应为字符串键", "json-structure");
                advance(1);
                continue;
            }
            std::string key;
            if (!readString(key)) break;
            skipTrivia();
            if (atEnd()) break;
            if (text_[pos_] != ':') {
                reportCurrent(pos_ + 1, "缺少 ':'", "json-structure");
                continue;
            }
            advance(1);
            skipTrivia();
            if (atEnd()) break;
            addValueScope(frame.scope, std::move(key), false, 0);
            (void)valuePos;
        }
        if (atEnd()) {
            // Unclosed containers.
            for (const Frame& frame : frames_) {
                if (frame.scope < 0) continue;
                const BreadcrumbTracker::Scope& scope = scopes[static_cast<std::size_t>(frame.scope)];
                Diagnostic diagnostic;
                diagnostic.range =
                    Range{Position{scope.startRow, scope.startColumn}, Position{scope.startRow, scope.startColumn + 1}};
                diagnostic.severity = Severity::Error;
                diagnostic.message = "括号未闭合";
                diagnostic.source = "tree-sitter";
                diagnostic.code = "unclosed-bracket";
                diagnostics.push_back(std::move(diagnostic));
            }
            frames_.clear();
        }
    }

    std::string_view text_;
    bool strict_ = true;
    std::size_t pos_ = 0;
    std::size_t line_ = 0;
    std::size_t lineStart_ = 0;
    std::vector<Frame> frames_;
};

}  // namespace

struct BreadcrumbTracker::Impl {
    std::vector<Scope> scopes;
    std::vector<FoldRegion> folds;
    std::vector<Diagnostic> jsonDiagnostics;
    bool built = false;
    bool jsonMode = false;
    bool jsonStrict = true;
    bool foldsBuilt = false;
    LanguageId language = LanguageId::PlainText;

    std::int32_t containingScope(Size byteOffset) const {
        if (scopes.empty()) return -1;
        const auto upper = std::upper_bound(
            scopes.begin(), scopes.end(), byteOffset,
            [](Size offset, const Scope& scope) { return offset < scope.startByte; });
        if (upper == scopes.begin()) return -1;
        std::int32_t index = static_cast<std::int32_t>(std::distance(scopes.begin(), upper)) - 1;
        std::size_t guard = 0;
        while (index >= 0 && guard <= scopes.size()) {
            ++guard;
            const Scope& scope = scopes[static_cast<std::size_t>(index)];
            if (scope.startByte <= byteOffset && byteOffset <= scope.endByte) return index;
            index = scope.parent;
        }
        return -1;
    }

    std::vector<std::int32_t> chainAt(Size byteOffset) const {
        std::vector<std::int32_t> chain;
        std::int32_t index = containingScope(byteOffset);
        std::size_t guard = 0;
        while (index >= 0 && guard <= scopes.size()) {
            ++guard;
            chain.push_back(index);
            index = scopes[static_cast<std::size_t>(index)].parent;
        }
        std::reverse(chain.begin(), chain.end());
        return chain;
    }

    std::int32_t markdownHeadingAt(std::string_view text, Size byteOffset) const {
        if (scopes.empty()) return -1;
        const std::uint32_t row = countNewlinesBefore(text, byteOffset);
        std::int32_t best = -1;
        for (std::size_t i = 0; i < scopes.size(); ++i) {
            if (scopes[i].startRow <= row) {
                best = static_cast<std::int32_t>(i);
            } else {
                break;
            }
        }
        return best;
    }

    std::vector<std::int32_t> markdownChainAt(std::string_view text, Size byteOffset) const {
        std::vector<std::int32_t> chain;
        std::int32_t index = markdownHeadingAt(text, byteOffset);
        std::size_t guard = 0;
        while (index >= 0 && guard <= scopes.size()) {
            ++guard;
            chain.push_back(index);
            index = scopes[static_cast<std::size_t>(index)].parent;
        }
        std::reverse(chain.begin(), chain.end());
        return chain;
    }
};

BreadcrumbTracker::BreadcrumbTracker() : impl_(std::make_unique<Impl>()) {}

BreadcrumbTracker::~BreadcrumbTracker() = default;

void BreadcrumbTracker::reset() {
    impl_->scopes.clear();
    impl_->folds.clear();
    impl_->jsonDiagnostics.clear();
    impl_->built = false;
    impl_->jsonMode = false;
    impl_->jsonStrict = true;
    impl_->foldsBuilt = false;
    impl_->language = LanguageId::PlainText;
}

bool BreadcrumbTracker::built() const { return impl_->built; }
bool BreadcrumbTracker::foldsBuilt() const { return impl_->foldsBuilt; }
bool BreadcrumbTracker::jsonMode() const { return impl_->jsonMode; }
LanguageId BreadcrumbTracker::language() const { return impl_->language; }
const std::vector<BreadcrumbTracker::Scope>& BreadcrumbTracker::scopes() const { return impl_->scopes; }
const std::vector<FoldRegion>& BreadcrumbTracker::folds() const { return impl_->folds; }
const std::vector<Diagnostic>& BreadcrumbTracker::jsonDiagnostics() const { return impl_->jsonDiagnostics; }

void BreadcrumbTracker::build(const TsEngine& engine, const TsTree& tree, std::string_view text,
                              LanguageId language, bool includeFolds) {
    reset();
    impl_->language = language;
    impl_->built = true;
    if (!tree.valid() || language == LanguageId::PlainText) return;

    if (language == LanguageId::Batch) {
        impl_->scopes = batchLabelScopes(text);
        if (includeFolds) buildFolds(engine, tree, text, language);
        return;
    }

    const std::string_view scopeQuery = scopeQueryFor(language);
    if (!scopeQuery.empty()) {
        const std::string cacheKey = "scopes:" + std::string(TsEngine::grammarToken(language) != nullptr
                                                                 ? TsEngine::grammarToken(language)
                                                                 : "none");
        const std::vector<TsMatchSpan> matches =
            engine.queryMatches(tree, text, language, cacheKey, scopeQuery, 0, UINT32_MAX);
        for (const TsMatchSpan& match : matches) {
            const TsCaptureSpan* scopeSpan = nullptr;
            const TsCaptureSpan* nameSpan = nullptr;
            for (const TsCaptureSpan& capture : match.captures) {
                if (capture.capture == "name") {
                    nameSpan = &capture;
                } else if (capture.capture.size() > 6 && capture.capture.substr(0, 6) == "scope.") {
                    scopeSpan = &capture;
                }
            }
            if (scopeSpan == nullptr) continue;
            Scope scope;
            scope.startByte = scopeSpan->startByte;
            scope.endByte = scopeSpan->endByte;
            scope.startRow = scopeSpan->startRow;
            scope.startColumn = scopeSpan->startColumn;
            scope.endRow = scopeSpan->endRow;
            scope.endColumn = scopeSpan->endColumn;
            scope.kind = std::string(scopeSpan->capture.substr(6));
            if (nameSpan != nullptr) {
                const std::string_view nameText = trimView(spanText(*nameSpan, text));
                // C/C++ qualified declarators are reduced to the member name
                // (the enclosing class namespace is a separate crumb); Lua
                // table methods keep their "Table:method" form.
                scope.label = (scope.kind == "namespace" || language == LanguageId::Lua)
                                  ? std::string(nameText)
                                  : shortLabel(nameText);
            }
            if (scope.label.empty()) {
                if (scope.kind == "heading") {
                    // Markdown: derive the text and level from the node bytes.
                    const std::string_view headingText = text.substr(
                        scope.startByte, std::min<std::size_t>(scope.endByte - scope.startByte, text.size() - scope.startByte));
                    const std::string_view firstLine = headingText.substr(0, headingText.find('\n'));
                    const std::size_t hashCount = firstLine.find_first_not_of('#');
                    if (hashCount != std::string_view::npos && hashCount > 0 && hashCount <= 6) {
                        scope.level = static_cast<std::uint32_t>(hashCount);
                        std::string label = trimmedCopy(firstLine.substr(hashCount));
                        while (!label.empty() && label.back() == '#') label.pop_back();
                        scope.label = trimmedCopy(label);
                    } else {
                        // Setext heading: level from the underline row.
                        const std::size_t newlinePos = headingText.find('\n');
                        scope.label = trimmedCopy(firstLine);
                        if (newlinePos != std::string_view::npos) {
                            const std::string_view underline = trimView(headingText.substr(newlinePos + 1));
                            scope.level = (!underline.empty() && underline.front() == '=') ? 1u : 2u;
                        } else {
                            scope.level = 1;
                        }
                    }
                }
            }
            if (scope.label.empty()) continue;
            impl_->scopes.push_back(std::move(scope));
        }
    }

    // Folds are built lazily (see buildFolds) so the first analysis frame only
    // pays for the scope index needed by breadcrumbs/outline.

    // Markdown: headings nest by level (their ranges are not byte-nested).
    if (language == LanguageId::Markdown) {
        std::sort(impl_->scopes.begin(), impl_->scopes.end(), [](const Scope& a, const Scope& b) {
            return a.startRow < b.startRow;
        });
        std::vector<std::int32_t> levelStack;
        for (std::size_t i = 0; i < impl_->scopes.size(); ++i) {
            Scope& scope = impl_->scopes[i];
            while (!levelStack.empty() &&
                   impl_->scopes[static_cast<std::size_t>(levelStack.back())].level >= scope.level) {
                levelStack.pop_back();
            }
            scope.parent = levelStack.empty() ? -1 : levelStack.back();
            levelStack.push_back(static_cast<std::int32_t>(i));
        }
        if (includeFolds) buildFolds(engine, tree, text, language);
        return;
    }

    // Sort by start byte (pre-order) and derive nesting from range containment.
    std::sort(impl_->scopes.begin(), impl_->scopes.end(), [](const Scope& a, const Scope& b) {
        if (a.startByte != b.startByte) return a.startByte < b.startByte;
        return a.endByte > b.endByte;
    });
    impl_->scopes.erase(std::unique(impl_->scopes.begin(), impl_->scopes.end(),
                                    [](const Scope& a, const Scope& b) {
                                        return a.startByte == b.startByte && a.endByte == b.endByte &&
                                               a.kind == b.kind && a.label == b.label;
                                    }),
                        impl_->scopes.end());
    std::vector<std::int32_t> stack;
    for (std::size_t i = 0; i < impl_->scopes.size(); ++i) {
        Scope& scope = impl_->scopes[i];
        while (!stack.empty()) {
            const Scope& top = impl_->scopes[static_cast<std::size_t>(stack.back())];
            if (top.startByte <= scope.startByte && scope.endByte <= top.endByte && top.endByte >= scope.endByte) {
                break;
            }
            stack.pop_back();
        }
        scope.parent = stack.empty() ? -1 : stack.back();
        stack.push_back(static_cast<std::int32_t>(i));
    }

    // Refine function kinds: members of class/struct/union are methods.
    for (std::size_t i = 0; i < impl_->scopes.size(); ++i) {
        Scope& scope = impl_->scopes[i];
        if (scope.kind != "function") continue;
        std::int32_t parent = scope.parent;
        while (parent >= 0) {
            const Scope& candidate = impl_->scopes[static_cast<std::size_t>(parent)];
            if (candidate.kind == "class" || candidate.kind == "struct" || candidate.kind == "union") {
                scope.kind = "method";
                break;
            }
            parent = candidate.parent;
        }
    }

    if (language == LanguageId::Lua) {
        // Functions declared as `function M:init()` are logically nested inside
        // the table scope `local M = {}` even though the ranges are disjoint.
        for (std::size_t i = 0; i < impl_->scopes.size(); ++i) {
            Scope& scope = impl_->scopes[i];
            if (scope.kind != "function" || scope.parent >= 0) continue;
            const std::size_t separator = scope.label.find_first_of(".:");
            if (separator == std::string::npos || separator == 0) continue;
            const std::string tableName = scope.label.substr(0, separator);
            for (std::size_t m = 0; m < impl_->scopes.size(); ++m) {
                if (m == i) continue;
                if (impl_->scopes[m].kind == "module" && impl_->scopes[m].label == tableName) {
                    scope.parent = static_cast<std::int32_t>(m);
                    if (scope.label[separator] == ':') scope.kind = "method";
                    break;
                }
            }
        }
    }

    if (includeFolds) buildFolds(engine, tree, text, language);
}

// Lazily builds the fold index (used when build(..., includeFolds=false) was
// used for the first analysis frame). Fold queries only need the syntax tree,
// no scope index, except for Markdown where folds derive from headings.
void BreadcrumbTracker::buildFolds(const TsEngine& engine, const TsTree& tree, std::string_view text,
                                   LanguageId language) {
    if (impl_->foldsBuilt) return;
    impl_->foldsBuilt = true;
    if (impl_->jsonMode || !tree.valid() || language == LanguageId::PlainText) return;

    if (language == LanguageId::Markdown) {
        // A heading folds up to the next heading of the same or higher level.
        std::uint32_t totalLines = countNewlinesBefore(text, text.size()) + 1;
        for (std::size_t i = 0; i < impl_->scopes.size(); ++i) {
            std::uint32_t end = totalLines > 0 ? totalLines - 1 : 0;
            for (std::size_t j = i + 1; j < impl_->scopes.size(); ++j) {
                if (impl_->scopes[j].level <= impl_->scopes[i].level) {
                    end = impl_->scopes[j].startRow > 0 ? impl_->scopes[j].startRow - 1 : 0;
                    break;
                }
            }
            if (end > impl_->scopes[i].startRow) {
                impl_->folds.push_back(FoldRegion{impl_->scopes[i].startRow, end});
            }
        }
    } else {
        if (language == LanguageId::Batch) {
        for (const Scope& scope : impl_->scopes) {
            if (scope.endRow > scope.startRow) {
                impl_->folds.push_back(FoldRegion{scope.startRow, scope.endRow});
            }
        }
        return;
    }

    // Folds: custom queries for C/C++/Lua, generated folds query otherwise.
        const std::string_view foldQuery = foldQueryFor(language);
        if (!foldQuery.empty()) {
            const std::string cacheKey = "folds:" + std::string(TsEngine::grammarToken(language));
            const std::vector<TsMatchSpan> matches =
                engine.queryMatches(tree, text, language, cacheKey, foldQuery, 0, UINT32_MAX);
            for (const TsMatchSpan& match : matches) {
                for (const TsCaptureSpan& capture : match.captures) {
                    if (capture.capture != "fold") continue;
                    if (capture.endRow > capture.startRow) {
                        impl_->folds.push_back(FoldRegion{capture.startRow, capture.endRow});
                    }
                }
            }
        } else if (language == LanguageId::CMake || language == LanguageId::PowerShell) {
            const std::vector<TsCaptureSpan> captures =
                engine.capturesAll(tree, text, language, TsQueryKind::Folds);
            for (const TsCaptureSpan& capture : captures) {
                if (capture.capture != "fold") continue;
                if (capture.endRow > capture.startRow) {
                    impl_->folds.push_back(FoldRegion{capture.startRow, capture.endRow});
                }
            }
        }
    }

    // De-duplicate and sort fold regions (identical pairs collapse).
    std::stable_sort(impl_->folds.begin(), impl_->folds.end(), [](const FoldRegion& a, const FoldRegion& b) {
        if (a.startLine != b.startLine) return a.startLine < b.startLine;
        return a.endLine < b.endLine;
    });
    impl_->folds.erase(std::unique(impl_->folds.begin(), impl_->folds.end(),
                                   [](const FoldRegion& a, const FoldRegion& b) {
                                       return a.startLine == b.startLine && a.endLine == b.endLine;
                                   }),
                       impl_->folds.end());
}

void BreadcrumbTracker::buildLexical(std::string_view text, LanguageId language, bool includeFolds) {
    reset();
    impl_->language = language;
    impl_->built = true;
    if (language == LanguageId::PlainText || text.empty()) return;

    // Line table (start byte + raw length) shared by all fallback scanners.
    std::vector<Size> lineStart;
    std::vector<Size> lineLength;
    lineStart.push_back(0);
    for (Size i = 0; i < text.size(); ++i) {
        if (text[i] == '\n') {
            lineLength.push_back(i - lineStart.back());
            lineStart.push_back(i + 1);
        }
    }
    lineLength.push_back(text.size() - lineStart.back());
    const std::uint32_t lastRow = static_cast<std::uint32_t>(lineStart.size() - 1);
    const auto lineAt = [&](std::uint32_t row) {
        return text.substr(lineStart[row], lineLength[row]);
    };
    const auto setSpan = [&](Scope& scope, std::uint32_t startRow, std::uint32_t endRow) {
        scope.startRow = startRow;
        scope.endRow = endRow;
        scope.startByte = lineStart[startRow];
        scope.endByte = std::min<Size>(text.size(), lineStart[endRow] + lineLength[endRow]);
    };
    const auto pushScope = [&](std::string kind, std::string label, std::uint32_t startRow,
                               std::int32_t parent) -> std::int32_t {
        Scope scope;
        scope.kind = std::move(kind);
        scope.label = std::move(label);
        scope.parent = parent;
        setSpan(scope, startRow, startRow);
        impl_->scopes.push_back(std::move(scope));
        return static_cast<std::int32_t>(impl_->scopes.size()) - 1;
    };
    const auto finishFolds = [&]() {
        if (!includeFolds) return;
        for (const Scope& scope : impl_->scopes) {
            if (scope.endRow > scope.startRow) {
                impl_->folds.push_back(FoldRegion{scope.startRow, scope.endRow});
            }
        }
        std::stable_sort(impl_->folds.begin(), impl_->folds.end(), [](const FoldRegion& a, const FoldRegion& b) {
            if (a.startLine != b.startLine) return a.startLine < b.startLine;
            return a.endLine < b.endLine;
        });
        impl_->folds.erase(std::unique(impl_->folds.begin(), impl_->folds.end(),
                                       [](const FoldRegion& a, const FoldRegion& b) {
                                           return a.startLine == b.startLine && a.endLine == b.endLine;
                                       }),
                           impl_->folds.end());
        impl_->foldsBuilt = true;
    };
    const auto isIdentStartAt = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    };
    const auto isIdentAt = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    };
    const auto nextWord = [&](std::string_view line, std::size_t& cursor) -> std::string_view {
        while (cursor < line.size() && !isIdentStartAt(line[cursor])) ++cursor;
        const std::size_t start = cursor;
        while (cursor < line.size() && isIdentAt(line[cursor])) ++cursor;
        return line.substr(start, cursor - start);
    };

    if (language == LanguageId::Toml) {
        // TOML 1.0 table structure (TOML-R9-02 / BR-72 / RAC-63).
        //
        // `[table]` / `[[array]]` headers must be pushed onto a real scope stack
        // and stay open until the next sibling/top-level header, so the gutter
        // gets clickable folds instead of the old fake scalar folds. Multi-line
        // strings and array/inline-table brackets are masked so a `[` / `=`
        // inside a value is never mistaken for a header or assignment.
        struct TableFrame {
            std::vector<std::string> path;
            std::int32_t scope = -1;
            std::uint32_t lastContentRow = 0;
        };
        std::vector<TableFrame> tables;
        std::int32_t currentTable = -1;

        const auto closeTable = [&](const TableFrame& frame, std::uint32_t endRow) {
            Scope& scope = impl_->scopes[static_cast<std::size_t>(frame.scope)];
            setSpan(scope, scope.startRow, std::max<std::uint32_t>(scope.startRow, endRow));
        };
        const auto isStrictPrefix = [](const std::vector<std::string>& prefix,
                                       const std::vector<std::string>& full) {
            if (prefix.size() >= full.size()) return false;
            for (std::size_t i = 0; i < prefix.size(); ++i) {
                if (prefix[i] != full[i]) return false;
            }
            return true;
        };
        // TOML-R10-02 / T0.3: a header is parsed with a bracket+quote state
        // machine. `[a.b]`, `[[a.b]]`, `["quoted]key"] # tail comment` all work;
        // bare keys are validated so shell tests (`[[ -f x ]]`), JSON arrays and
        // stray brackets are never mistaken for table headers.
        const auto parseHeader = [](std::string_view body) -> std::vector<std::string> {
            std::vector<std::string> segments;
            body = trimView(body);
            if (body.size() < 3 || body.front() != '[') return segments;
            const bool arrayTable = body.size() >= 2 && body[1] == '[';
            const std::size_t openLen = arrayTable ? 2 : 1;
            const std::size_t closeLen = arrayTable ? 2 : 1;
            if (body.size() < openLen + closeLen + 1) return segments;
            const std::string_view expectedClose = arrayTable ? "]]" : "]";
            if (body.substr(body.size() - closeLen) != expectedClose) return segments;
            const std::string_view inner = body.substr(openLen, body.size() - openLen - closeLen);
            const auto isBareKeyChar = [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '_' || c == '-';
            };
            std::size_t cursor = 0;
            while (true) {
                while (cursor < inner.size() && (inner[cursor] == ' ' || inner[cursor] == '\t')) {
                    ++cursor;
                }
                if (cursor >= inner.size()) break;
                std::string segment;
                if (inner[cursor] == '"' || inner[cursor] == '\'') {
                    const char quote = inner[cursor++];
                    bool closed = false;
                    while (cursor < inner.size()) {
                        const char c = inner[cursor];
                        if (quote == '"' && c == '\\' && cursor + 1 < inner.size()) {
                            segment.push_back(inner[cursor + 1]);
                            cursor += 2;
                            continue;
                        }
                        if (c == quote) {
                            closed = true;
                            ++cursor;
                            break;
                        }
                        segment.push_back(c);
                        ++cursor;
                    }
                    if (!closed) return {};
                } else {
                    const std::size_t start = cursor;
                    while (cursor < inner.size() && inner[cursor] != '.' && inner[cursor] != ' ' &&
                           inner[cursor] != '\t') {
                        ++cursor;
                    }
                    if (cursor == start) return {};
                    for (std::size_t k = start; k < cursor; ++k) {
                        if (!isBareKeyChar(inner[k])) return {};
                    }
                    segment.assign(inner.substr(start, cursor - start));
                }
                if (segment.empty()) return {};
                segments.push_back(std::move(segment));
                while (cursor < inner.size() && (inner[cursor] == ' ' || inner[cursor] == '\t')) {
                    ++cursor;
                }
                if (cursor >= inner.size()) break;
                if (inner[cursor] != '.') return {};
                ++cursor;
            }
            return segments;
        };

        // Lexical state carried across lines: an open multi-line string, or the
        // bracket depth of an array / inline-table value.
        char multilineQuote = '\0';  // 0, '"' (basic), '\'' (literal)
        int bracketDepth = 0;
        const auto scanLineState = [&](std::string_view line) {
            std::size_t p = 0;
            while (p < line.size()) {
                const char c = line[p];
                if (multilineQuote != '\0') {
                    const char quote = multilineQuote;
                    if (quote == '"' && c == '\\' && p + 1 < line.size()) {
                        p += 2;
                        continue;
                    }
                    if (c == quote) {
                        std::size_t run = 0;
                        while (p + run < line.size() && line[p + run] == quote) ++run;
                        if (run >= 3) {
                            multilineQuote = '\0';
                            p += run;
                            continue;
                        }
                        p += run;
                        continue;
                    }
                    ++p;
                    continue;
                }
                if (c == '#') return;
                if (c == '"' || c == '\'') {
                    const bool triple = p + 2 < line.size() && line[p + 1] == c && line[p + 2] == c;
                    std::size_t j = p + (triple ? 3 : 1);
                    bool closed = false;
                    while (j < line.size()) {
                        if (!triple && j < line.size() && c == '"' && line[j] == '\\' &&
                            j + 1 < line.size()) {
                            j += 2;
                            continue;
                        }
                        if (triple && c == '"' && line[j] == '\\' && j + 1 < line.size()) {
                            j += 2;
                            continue;
                        }
                        if (line[j] == c) {
                            std::size_t run = 1;
                            while (j + run < line.size() && line[j + run] == c) ++run;
                            if (triple) {
                                if (run >= 3) {
                                    j += run;
                                    closed = true;
                                    break;
                                }
                                j += run;
                                continue;
                            }
                            j += 1;
                            closed = true;
                            break;
                        }
                        ++j;
                    }
                    if (triple && !closed) {
                        multilineQuote = c;
                        return;
                    }
                    p = j;
                    continue;
                }
                if (c == '[' || c == '{') {
                    ++bracketDepth;
                } else if ((c == ']' || c == '}') && bracketDepth > 0) {
                    --bracketDepth;
                }
                ++p;
            }
        };

        for (std::uint32_t row = 0; row <= lastRow; ++row) {
            const std::string_view raw = lineAt(row);
            const bool structural = multilineQuote == '\0' && bracketDepth == 0;
            if (structural) {
                std::string_view body = trimView(raw);
                if (body.empty() || body.front() == '#') {
                    scanLineState(raw);
                    continue;
                }
                // TOML-R10-02 / T0.3: `[table] # note` and `key = "v" # note`
                // must drop the comment before parsing (quote-aware).
                body = trimView(stripTomlLineComment(body));
                if (body.empty()) {
                    scanLineState(raw);
                    continue;
                }
                if (body.front() == '[') {
                    const std::vector<std::string> path = parseHeader(body);
                    if (!path.empty()) {
                        // A header closes every open table that is not one of
                        // its ancestors (`[a.b]` keeps `[a]` open; `[[a]]`
                        // starts a new sibling element even for the same path).
                        while (!tables.empty()) {
                            if (isStrictPrefix(tables.back().path, path)) break;
                            closeTable(tables.back(), tables.back().lastContentRow);
                            tables.pop_back();
                        }
                        // The nested header row is content of every surviving
                        // ancestor, so `[a]`'s end row covers `[a.b]` and the
                        // `[a]` fold collapses its whole child table too.
                        for (TableFrame& frame : tables) frame.lastContentRow = row;
                        const std::int32_t parent = tables.empty() ? -1 : tables.back().scope;
                        const std::int32_t index = pushScope("module", path.back(), row, parent);
                        TableFrame frame;
                        frame.path = path;
                        frame.scope = index;
                        frame.lastContentRow = row;
                        tables.push_back(std::move(frame));
                        currentTable = index;
                        scanLineState(raw);
                        continue;
                    }
                }
                if (currentTable >= 0) {
                    // TOML-R10-02 / T0.3: quoted keys may contain `=`.
                    const std::size_t equals = findTomlUnquotedEquals(body);
                    if (equals != std::string_view::npos && equals > 0) {
                        std::string label = trimmedCopy(body.substr(0, equals));
                        std::string_view keyLabel = label;
                        if (!label.empty() && (label.front() == '"' || label.front() == '\'')) {
                            const std::size_t closeQuote = label.find(label.front(), 1);
                            if (closeQuote != std::string::npos) {
                                keyLabel = std::string_view(label).substr(1, closeQuote - 1);
                            }
                        }
                        if (!keyLabel.empty() && keyLabel.size() <= 200) {
                            // Keys are single-line crumbs: never folded.
                            const std::int32_t keyIndex =
                                pushScope("key", std::string(keyLabel), row, currentTable);
                            Scope& keyScope = impl_->scopes[static_cast<std::size_t>(keyIndex)];
                            setSpan(keyScope, row, row);
                        }
                    }
                }
            }
            if (!tables.empty()) {
                // Every content row belongs to the whole open table chain, so
                // the outer `[a]` fold reaches the last row of its `[a.b]` child
                // (TOML-R10-02 / T0.3 - previously only tables.back() grew).
                for (TableFrame& frame : tables) frame.lastContentRow = row;
            }
            scanLineState(raw);
        }
        while (!tables.empty()) {
            closeTable(tables.back(), tables.back().lastContentRow);
            tables.pop_back();
        }
        finishFolds();
        return;
    }

    if (language == LanguageId::Yaml) {
        // Indentation hierarchy: nested YAML keys keep their level, so the
        // breadcrumb path is `server.tls.cert` instead of three flat siblings
        // (HL-R7-04 / BR-47).
        // TOML-R10-02 / T0.3: the TOML header branch and the never-taken
        // `language == LanguageId::Yaml` guards that used to live below were
        // dead code (TOML returns above); they are removed.
        struct IndentScope {
            Size indent = 0;
            std::int32_t scope = -1;
        };
        std::vector<IndentScope> stack;
        const auto closeScope = [&](std::int32_t index, std::uint32_t endRow) {
            Scope& scope = impl_->scopes[static_cast<std::size_t>(index)];
            setSpan(scope, scope.startRow, std::max<std::uint32_t>(scope.startRow, endRow));
        };
        for (std::uint32_t row = 0; row <= lastRow; ++row) {
            const std::string_view raw = lineAt(row);
            Size indent = 0;
            while (indent < raw.size() && (raw[indent] == ' ' || raw[indent] == '\t')) ++indent;
            std::string_view body = trimView(raw.substr(indent));
            if (body.empty() || body.front() == '#') continue;
            if (body == "---" || body == "...") continue;
            Size effectiveIndent = indent;
            if (body.size() > 1 && body.front() == '-' && (body[1] == ' ' || body[1] == '\t')) {
                body = trimView(body.substr(1));
                effectiveIndent += 2;
                if (body.empty() || body.front() == '#') continue;
            }
            // `key:` / `"quoted key":` / `- key:`; a colon inside a URL value
            // (https://) is never the first `:` + space delimiter.
            Size colon = std::string_view::npos;
            Size search = 0;
            if (!body.empty() && (body.front() == '"' || body.front() == '\'')) {
                const char quote = body.front();
                const Size closeQuote = body.find(quote, 1);
                if (closeQuote != std::string_view::npos) search = closeQuote + 1;
            }
            while (search < body.size()) {
                const Size candidate = body.find(':', search);
                if (candidate == std::string_view::npos) break;
                const bool delimiter = candidate + 1 == body.size() || body[candidate + 1] == ' ' ||
                                       body[candidate + 1] == '\t';
                if (delimiter) {
                    colon = candidate;
                    break;
                }
                search = candidate + 1;
            }
            if (colon == std::string_view::npos || colon == 0) continue;
            std::string label = trimmedCopy(body.substr(0, colon));
            if (!label.empty() && (label.front() == '"' || label.front() == '\'')) {
                const char quote = label.front();
                const Size closeQuote = label.find(quote, 1);
                if (closeQuote != std::string::npos) label = label.substr(1, closeQuote - 1);
            }
            if (label.empty() || label.size() > 200) continue;
            while (!stack.empty() && stack.back().indent >= effectiveIndent) {
                closeScope(stack.back().scope, row > 0 ? row - 1 : 0);
                stack.pop_back();
            }
            const std::int32_t parent = stack.empty() ? -1 : stack.back().scope;
            const std::int32_t index = pushScope("module", std::move(label), row, parent);
            stack.push_back(IndentScope{effectiveIndent, index});
        }
        while (!stack.empty()) {
            closeScope(stack.back().scope, lastRow);
            stack.pop_back();
        }
        finishFolds();
        return;
    }

    if (language == LanguageId::Python) {
        struct IndentFrame {
            Size indent = 0;
            std::int32_t scope = -1;
        };
        std::vector<IndentFrame> stack;
        for (std::uint32_t row = 0; row <= lastRow; ++row) {
            const std::string_view line = lineAt(row);
            Size indent = 0;
            while (indent < line.size() && (line[indent] == ' ' || line[indent] == '\t')) ++indent;
            const std::string_view body = trimView(line.substr(indent));
            if (body.empty() || body.front() == '#') continue;
            while (!stack.empty() && stack.back().indent >= indent) {
                Scope& scope = impl_->scopes[static_cast<std::size_t>(stack.back().scope)];
                setSpan(scope, scope.startRow, row > 0 ? row - 1 : 0);
                stack.pop_back();
            }
            std::string_view kind;
            std::size_t cursor = 0;
            const std::string_view first = nextWord(body, cursor);
            if (first == "async") {
                cursor = 0;
                (void)nextWord(body, cursor);
                const std::string_view second = nextWord(body, cursor);
                if (second == "def") kind = "function";
            } else if (first == "def") {
                kind = "function";
            } else if (first == "class") {
                kind = "class";
            }
            if (kind.empty()) continue;
            const std::string_view name = nextWord(body, cursor);
            if (name.empty()) continue;
            const std::int32_t parent = stack.empty() ? -1 : stack.back().scope;
            const std::int32_t index = pushScope(std::string(kind), std::string(name), row, parent);
            stack.push_back(IndentFrame{indent, index});
        }
        while (!stack.empty()) {
            Scope& scope = impl_->scopes[static_cast<std::size_t>(stack.back().scope)];
            setSpan(scope, scope.startRow, lastRow);
            stack.pop_back();
        }
        finishFolds();
        return;
    }

    if (language == LanguageId::Shell) {
        // Shell control blocks are foldable even without a tree-sitter folds
        // query: `if/fi`, `for|while|until|select/done`, `case/esac`, function
        // bodies `name() { ... }` (BR-78 / RAC-69).
        struct ShellFrame {
            std::string closer;
            std::int32_t scope = -1;
        };
        std::vector<ShellFrame> frames;
        const auto closerWord = [](std::string_view word) -> const char* {
            if (word == "if") return "fi";
            if (word == "for" || word == "while" || word == "until" || word == "select") return "done";
            if (word == "case") return "esac";
            return nullptr;
        };
        const auto popFrame = [&](std::uint32_t endRow) {
            if (frames.empty()) return;
            Scope& scope = impl_->scopes[static_cast<std::size_t>(frames.back().scope)];
            setSpan(scope, scope.startRow, endRow);
            frames.pop_back();
        };
        for (std::uint32_t row = 0; row <= lastRow; ++row) {
            const std::string_view line = lineAt(row);
            std::size_t indent = 0;
            while (indent < line.size() && (line[indent] == ' ' || line[indent] == '\t')) ++indent;
            const std::string_view body = trimView(line.substr(indent));
            if (body.empty() || body.front() == '#') continue;
            std::size_t cursor = 0;
            const std::string_view first = nextWord(body, cursor);
            // Closing keyword: `fi`, `done`, `esac`, `}`.
            if (!first.empty() && !frames.empty() && frames.back().closer == first) {
                popFrame(row);
                continue;
            }
            if (!frames.empty() && frames.back().closer == "}" && body.front() == '}') {
                popFrame(row);
                continue;
            }
            const char* closer = first.empty() ? nullptr : closerWord(first);
            bool sameLineCloser = false;
            if (closer != nullptr) {
                // `if [ x ]; then echo; fi` / `for x in y; do echo; done`:
                // do not leave a frame open until EOF.
                std::size_t scan = cursor;
                while (scan < body.size()) {
                    const std::string_view word = nextWord(body, scan);
                    if (word.empty()) break;
                    if (word == closer) {
                        sameLineCloser = true;
                        break;
                    }
                }
            }
            const bool functionBody =
                closer == nullptr && body.find('{') != std::string_view::npos &&
                (first == "function" || body.find("()") != std::string_view::npos);
            if (closer != nullptr || functionBody) {
                const char* actualCloser = functionBody ? "}" : closer;
                const std::int32_t index = pushScope(functionBody ? "function" : "module",
                                                     std::string(first.empty() ? "block" : first),
                                                     row, -1);
                Scope& scope = impl_->scopes[static_cast<std::size_t>(index)];
                setSpan(scope, row, row);
                bool closesSameLine = sameLineCloser;
                if (functionBody) {
                    const std::size_t openBrace = body.find('{');
                    closesSameLine = openBrace != std::string_view::npos &&
                                     body.find('}', openBrace + 1) != std::string_view::npos;
                }
                if (closesSameLine) {
                    // Single-line block: keep the crumb but no fold.
                    continue;
                }
                frames.push_back(ShellFrame{std::string(actualCloser), index});
            }
        }
        while (!frames.empty()) {
            popFrame(lastRow);
        }
        finishFolds();
        return;
    }

    // Brace languages (C#/Rust/Go/JS/TS and any C-family lexical fallback).
    const auto kindForKeyword = [](std::string_view word) -> const char* {
        if (word == "namespace") return "namespace";
        if (word == "class") return "class";
        if (word == "struct") return "struct";
        if (word == "interface") return "interface";
        if (word == "record") return "class";
        if (word == "enum") return "enum";
        if (word == "type") return "type";
        if (word == "trait") return "type";
        if (word == "impl") return "type";
        if (word == "mod") return "module";
        if (word == "fn") return "function";
        if (word == "func") return "function";
        if (word == "function") return "function";
        if (word == "def") return "function";
        if (word == "delegate") return "function";
        return nullptr;
    };
    const auto modifierWord = [](std::string_view word) {
        return word == "public" || word == "private" || word == "protected" || word == "internal" ||
               word == "static" || word == "sealed" || word == "abstract" || word == "partial" ||
               word == "virtual" || word == "override" || word == "async" || word == "unsafe" ||
               word == "extern" || word == "readonly" || word == "const" || word == "new" ||
               word == "required" || word == "file" || word == "export" || word == "default" ||
               word == "declare" || word == "pub" || word == "mut";
    };
    const auto controlWord = [](std::string_view word) {
        return word == "if" || word == "for" || word == "foreach" || word == "while" || word == "switch" ||
               word == "catch" || word == "using" || word == "lock" || word == "return" || word == "new" ||
               word == "throw" || word == "else" || word == "do" || word == "fixed" || word == "checked" ||
               word == "unchecked" || word == "match" || word == "when";
    };
    const auto braceDelta = [](std::string_view line) {
        int delta = 0;
        char quote = '\0';
        for (std::size_t i = 0; i < line.size(); ++i) {
            const char c = line[i];
            if (quote != '\0') {
                if (c == '\\' && i + 1 < line.size()) {
                    ++i;
                } else if (c == quote) {
                    quote = '\0';
                }
                continue;
            }
            if (c == '"' || c == '\'' || c == '`') {
                quote = c;
                continue;
            }
            if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') break;
            if (c == '{') ++delta;
            if (c == '}') --delta;
        }
        return delta;
    };

    struct BraceFrame {
        std::int32_t scope = -1;
        int depth = 0;
        bool opened = false;
    };
    std::vector<BraceFrame> stack;
    int depth = 0;
    std::int32_t fileNamespace = -1;
    for (std::uint32_t row = 0; row <= lastRow; ++row) {
        const std::string_view raw = lineAt(row);
        std::size_t indent = 0;
        while (indent < raw.size() && (raw[indent] == ' ' || raw[indent] == '\t')) ++indent;
        const std::string_view line = trimView(raw.substr(indent));
        std::string_view label;
        const char* kind = nullptr;
        bool fileScopedNamespace = false;
        if (!line.empty() && line.front() != '/' && line.front() != '*' && line.front() != '#') {
            std::vector<std::string_view> words;
            const std::size_t lineLen = line.size();
            for (std::size_t c = 0; c < lineLen;) {
                if (!isIdentStartAt(line[c])) {
                    ++c;
                    continue;
                }
                const std::size_t start = c;
                while (c < lineLen && isIdentAt(line[c])) ++c;
                words.push_back(line.substr(start, c - start));
            }
            std::size_t wordIndex = 0;
            while (wordIndex < words.size() && modifierWord(words[wordIndex])) ++wordIndex;
            if (wordIndex < words.size()) {
                const char* keyword = kindForKeyword(words[wordIndex]);
                if (keyword != nullptr && wordIndex + 1 < words.size()) {
                    kind = keyword;
                    label = words[wordIndex + 1];
                    if (words[wordIndex] == "namespace" && line.find('{') == std::string_view::npos &&
                        line.find(';') != std::string_view::npos) {
                        fileScopedNamespace = true;
                    }
                    // C# file-scoped namespace: take the dotted name (NoteIDE.Demo).
                    if (words[wordIndex] == "namespace") {
                        const std::size_t keywordPos = line.find("namespace");
                        if (keywordPos != std::string_view::npos) {
                            std::size_t end = keywordPos + 9;
                            while (end < line.size() && (isIdentAt(line[end]) || line[end] == '.')) ++end;
                            const std::string_view dotted = trimView(line.substr(keywordPos + 9, end - keywordPos - 9));
                            if (!dotted.empty()) label = dotted;
                        }
                    }
                } else if (!controlWord(words[0]) && line.find('(') != std::string_view::npos &&
                           (line.back() != ';' || line.find('{') != std::string_view::npos)) {
                    // Method/function: word immediately before '(' (handles
                    // "public static async Task<int> CountAsync(...)").
                    const std::size_t paren = line.find('(');
                    if (paren != std::string_view::npos) {
                        std::size_t end = paren;
                        while (end > 0 && (line[end - 1] == ' ' || line[end - 1] == '\t')) --end;
                        std::size_t start = end;
                        while (start > 0 && isIdentAt(line[start - 1])) --start;
                        if (start < end) {
                            const std::string_view name = line.substr(start, end - start);
                            if (!controlWord(name) && name.size() > 1) {
                                kind = "function";
                                label = name;
                            }
                        }
                    }
                }
            }
        }
        if (kind != nullptr && !label.empty()) {
            const std::int32_t parent = !stack.empty() ? stack.back().scope
                                                       : (fileNamespace >= 0 ? fileNamespace : -1);
            const std::int32_t index = pushScope(kind, std::string(label), row, parent);
            // A body-less declaration (`int add(int a, int b);` prototype or a
            // forward `class Foo;`) must not swallow the following top-level
            // symbols into its scope (XREF-R7-03 / BR-47).
            const bool declarationOnly = !line.empty() && line.back() == ';' &&
                                         line.find('{') == std::string_view::npos;
            if (fileScopedNamespace) {
                fileNamespace = index;
                Scope& scope = impl_->scopes[static_cast<std::size_t>(index)];
                setSpan(scope, row, lastRow);
            } else if (declarationOnly) {
                Scope& scope = impl_->scopes[static_cast<std::size_t>(index)];
                setSpan(scope, row, row);
            } else {
                stack.push_back(BraceFrame{index, depth});
            }
        }
        const int delta = braceDelta(line);
        const bool lineHasOpen = line.find('{') != std::string_view::npos;
        depth += delta;
        for (BraceFrame& frame : stack) {
            if (depth > frame.depth) frame.opened = true;
        }
        while (!stack.empty() && stack.back().opened && depth <= stack.back().depth) {
            Scope& scope = impl_->scopes[static_cast<std::size_t>(stack.back().scope)];
            // Close on the `}` line itself so a two-line `{ ... }` block keeps
            // startLine < endLine and stays foldable (HL-R7-04).
            setSpan(scope, scope.startRow, row);
            stack.pop_back();
        }
        // Single-line body (`void f() { }`): the depth never grows, so `opened`
        // stays false; close the frame right away instead of leaking it into
        // the next declaration's breadcrumb chain.
        if (!stack.empty() && !stack.back().opened && lineHasOpen && delta == 0 &&
            depth == stack.back().depth) {
            Scope& scope = impl_->scopes[static_cast<std::size_t>(stack.back().scope)];
            setSpan(scope, scope.startRow, row);
            stack.pop_back();
        }
    }
    while (!stack.empty()) {
        Scope& scope = impl_->scopes[static_cast<std::size_t>(stack.back().scope)];
        setSpan(scope, scope.startRow, lastRow);
        stack.pop_back();
    }
    finishFolds();
}

void BreadcrumbTracker::buildJson(std::string_view text, LanguageId language) {
    reset();
    impl_->language = language;
    impl_->jsonMode = true;
    impl_->jsonStrict = language == LanguageId::Json;
    impl_->built = true;
    JsonScanner scanner(text, impl_->jsonStrict);
    scanner.run();
    impl_->scopes = std::move(scanner.scopes);
    impl_->jsonDiagnostics = std::move(scanner.diagnostics);
    impl_->folds = std::move(scanner.folds);
    std::sort(impl_->folds.begin(), impl_->folds.end(), [](const FoldRegion& a, const FoldRegion& b) {
        if (a.startLine != b.startLine) return a.startLine < b.startLine;
        return a.endLine < b.endLine;
    });
    impl_->foldsBuilt = true;
    impl_->folds.erase(std::unique(impl_->folds.begin(), impl_->folds.end(),
                                   [](const FoldRegion& a, const FoldRegion& b) {
                                       return a.startLine == b.startLine && a.endLine == b.endLine;
                                   }),
                       impl_->folds.end());
}

std::vector<BreadcrumbNode> BreadcrumbTracker::breadcrumbsAt(Size byteOffset,
                                                             std::string_view text) const {
    std::vector<BreadcrumbNode> result;
    if (!impl_->built) return result;
    std::vector<std::int32_t> chain;
    if (impl_->language == LanguageId::Markdown) {
        chain = impl_->markdownChainAt(text, byteOffset);
    } else {
        chain = impl_->chainAt(byteOffset);
    }
    result.reserve(chain.size());
    for (const std::int32_t index : chain) {
        const Scope& scope = impl_->scopes[static_cast<std::size_t>(index)];
        BreadcrumbNode node;
        node.label = scope.label;
        node.kind = scope.kind;
        node.range = rangeOf(scope);
        result.push_back(std::move(node));
    }
    return result;
}

std::vector<OutlineNode> BreadcrumbTracker::outline() const {
    std::vector<OutlineNode> result;
    if (!impl_->built) return result;
    result.reserve(impl_->scopes.size());
    for (const Scope& scope : impl_->scopes) {
        OutlineNode node;
        node.label = scope.label;
        node.kind = kindLabelForOutline(scope.kind);
        node.range = rangeOf(scope);
        std::uint32_t depth = 0;
        std::int32_t parent = scope.parent;
        std::size_t guard = 0;
        while (parent >= 0 && guard <= impl_->scopes.size()) {
            ++guard;
            ++depth;
            parent = impl_->scopes[static_cast<std::size_t>(parent)].parent;
        }
        node.depth = depth;
        result.push_back(std::move(node));
    }
    return result;
}

std::string BreadcrumbTracker::scopePathAt(Size byteOffset, std::string_view text) const {
    if (!impl_->built) return {};
    std::vector<std::int32_t> chain;
    if (impl_->language == LanguageId::Markdown) {
        chain = impl_->markdownChainAt(text, byteOffset);
    } else {
        chain = impl_->chainAt(byteOffset);
    }
    const char* separator = "::";
    if (impl_->language == LanguageId::Lua) separator = ".";
    if (impl_->language == LanguageId::Markdown) separator = " / ";
    std::string path;
    for (const std::int32_t index : chain) {
        const Scope& scope = impl_->scopes[static_cast<std::size_t>(index)];
        if (!path.empty()) path += separator;
        path += scope.label;
    }
    return path;
}

std::string BreadcrumbTracker::jsonPathAt(Size byteOffset) const {
    if (!impl_->built || !impl_->jsonMode) return {};
    const std::vector<std::int32_t> chain = impl_->chainAt(byteOffset);
    std::string path;
    for (const std::int32_t index : chain) {
        const Scope& scope = impl_->scopes[static_cast<std::size_t>(index)];
        if (path.empty()) {
            path = scope.label;
            continue;
        }
        if (scope.arrayIndex) {
            path += "[";
            path += std::to_string(scope.index);
            path += "]";
        } else {
            path += ".";
            path += scope.label;
        }
    }
    return path;
}

}  // namespace npide
