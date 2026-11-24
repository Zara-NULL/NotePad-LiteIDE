// SPDX-License-Identifier: MIT
// Local completion engine (FR-14 / W4.5): current-file identifiers + workspace
// symbols + language keywords + built-in snippets, fuzzy filtered and ranked.
#include "intelligence/CompletionEngine.hpp"


#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/StringUtil.hpp"
#include "core/Types.hpp"
#include "intelligence/LanguageData.hpp"
#include "intelligence/WorkspaceSymbolIndex.hpp"

namespace npide {
namespace {

bool isIdentStart(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool isIdentChar(char c) { return isIdentStart(c) || (c >= '0' && c <= '9'); }

bool isAllUpper(std::string_view word) {
    bool sawLetter = false;
    for (const char c : word) {
        if (c >= 'a' && c <= 'z') return false;
        if (c >= 'A' && c <= 'Z') sawLetter = true;
    }
    return sawLetter;
}

// Blanks out comments and string literals (same byte length, newlines kept) so
// the identifier scan never suggests words from comments, strings or #include
// paths and never mistakes them for references (XREF-R7-02 / T2.3).
std::string sanitizeForCompletion(std::string_view text, LanguageId language) {
    const bool slashLine = language != LanguageId::Python && language != LanguageId::Yaml &&
                           language != LanguageId::Toml && language != LanguageId::CMake &&
                           language != LanguageId::Markdown && language != LanguageId::Batch &&
                           language != LanguageId::Lua && language != LanguageId::PlainText;
    const bool cBlock = slashLine;
    const bool hashLine = language == LanguageId::Python || language == LanguageId::Yaml ||
                          language == LanguageId::Toml || language == LanguageId::CMake ||
                          language == LanguageId::Markdown || language == LanguageId::PowerShell ||
                          language == LanguageId::Shell;
    const bool luaComments = language == LanguageId::Lua;
    const bool backtickLiterals = language == LanguageId::JavaScript || language == LanguageId::TypeScript ||
                                  language == LanguageId::Go;
    const bool tripleStrings = language == LanguageId::Python || language == LanguageId::Toml ||
                               language == LanguageId::CSharp;
    std::string sanitized(text);
    const auto blank = [&sanitized](std::size_t start, std::size_t end) {
        const std::size_t limit = std::min(end, sanitized.size());
        for (std::size_t i = start; i < limit; ++i) {
            if (sanitized[i] != '\n' && sanitized[i] != '\r') sanitized[i] = ' ';
        }
    };
    const auto singleLine = [&text](std::size_t start, char quote) {
        std::size_t i = start + 1;
        while (i < text.size()) {
            if (text[i] == '\\' && i + 1 < text.size()) {
                i += 2;
                continue;
            }
            if (text[i] == quote) return i + 1;
            if (text[i] == '\n') return i;
            ++i;
        }
        return text.size();
    };
    const auto tripleLine = [&text](std::size_t start, char quote) {
        std::size_t i = start + 3;
        while (i + 2 < text.size()) {
            if (text[i] == '\\' && i + 1 < text.size()) {
                i += 2;
                continue;
            }
            if (text[i] == quote && text[i + 1] == quote && text[i + 2] == quote) return i + 3;
            ++i;
        }
        return text.size();
    };
    std::size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        if (luaComments && c == '-' && i + 1 < text.size() && text[i + 1] == '-') {
            if (i + 2 < text.size() && text[i + 2] == '[') {
                const std::size_t close = text.find("]]", i + 3);
                const std::size_t end = close == std::string_view::npos ? text.size() : close + 2;
                blank(i, end);
                i = end;
            } else {
                const std::size_t eol = text.find('\n', i);
                const std::size_t end = eol == std::string_view::npos ? text.size() : eol;
                blank(i, end);
                i = end;
            }
            continue;
        }
        if (slashLine && c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            const std::size_t eol = text.find('\n', i);
            const std::size_t end = eol == std::string_view::npos ? text.size() : eol;
            blank(i, end);
            i = end;
            continue;
        }
        if (cBlock && c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            const std::size_t close = text.find("*/", i + 2);
            const std::size_t end = close == std::string_view::npos ? text.size() : close + 2;
            blank(i, end);
            i = end;
            continue;
        }
        if (hashLine && c == '#') {
            const std::size_t eol = text.find('\n', i);
            const std::size_t end = eol == std::string_view::npos ? text.size() : eol;
            blank(i, end);
            i = end;
            continue;
        }
        if ((c == '"' || c == '\'') && tripleStrings && i + 2 < text.size() && text[i + 1] == c &&
            text[i + 2] == c) {
            const std::size_t end = tripleLine(i, c);
            blank(i, end);
            i = end;
            continue;
        }
        if (c == '"' || c == '\'') {
            const std::size_t end = singleLine(i, c);
            blank(i, end);
            i = end;
            continue;
        }
        if (c == '`' && backtickLiterals) {
            std::size_t j = i + 1;
            while (j < text.size()) {
                if (text[j] == '\\' && j + 1 < text.size()) {
                    j += 2;
                    continue;
                }
                if (text[j] == '`') {
                    ++j;
                    break;
                }
                ++j;
            }
            blank(i, j);
            i = j;
            continue;
        }
        ++i;
    }
    return sanitized;
}

// True when the caret sits directly after `.` / `->` / `::` / `:` (member or
// qualified access) and returns the receiver identifier before it.
std::string receiverBeforeCaret(std::string_view text, Size caretOffset, Size prefixLength) {
    std::size_t cursor = caretOffset >= prefixLength ? caretOffset - prefixLength : 0;
    while (cursor > 0 && (text[cursor - 1] == ' ' || text[cursor - 1] == '\t')) --cursor;
    if (cursor == 0) return {};
    std::size_t operatorStart = cursor;
    if (text[cursor - 1] == ':') {
        if (cursor >= 2 && text[cursor - 2] == ':') {
            operatorStart = cursor - 2;
        } else {
            operatorStart = cursor - 1;
        }
    } else if (text[cursor - 1] == '>') {
        if (cursor >= 2 && text[cursor - 2] == '-') {
            operatorStart = cursor - 2;
        } else {
            return {};
        }
    } else if (text[cursor - 1] == '.') {
        operatorStart = cursor - 1;
    } else {
        return {};
    }
    std::size_t end = operatorStart;
    while (end > 0 && (text[end - 1] == ' ' || text[end - 1] == '\t')) --end;
    std::size_t start = end;
    while (start > 0 && isIdentChar(text[start - 1])) --start;
    if (start == end) return {};
    return std::string(text.substr(start, end - start));
}

const char* sourceRank(std::string_view source) {
    if (source == "local") return "0";
    if (source == "workspace") return "1";
    if (source == "snippet") return "2";
    return "3";
}

std::vector<CompletionItem> builtinSnippets(LanguageId language) {
    std::vector<CompletionItem> snippets;
    const auto add = [&snippets](const char* label, const char* insertText, const char* detail,
                                 CompletionKind kind) {
        CompletionItem item;
        item.label = label;
        item.insertText = insertText;
        item.filterText = label;
        item.detail = detail;
        item.kind = kind;
        item.score = 500;
        item.isSnippet = true;
        item.source = "snippet";
        snippets.push_back(std::move(item));
    };
    switch (language) {
        case LanguageId::Cpp:
            add("main", "int main(int argc, char** argv) {\n    $0\n}\n", "main 函数", CompletionKind::Snippet);
            add("for", "for (${1:int i = 0}; ${2:i < count}; ++${2:i}) {\n    $0\n}\n", "for 循环",
                CompletionKind::Snippet);
            add("if", "if (${1:condition}) {\n    $0\n}\n", "if 分支", CompletionKind::Snippet);
            add("class", "class ${1:Name} {\npublic:\n    ${1:Name}() = default;\n    $0\n};\n", "class 定义",
                CompletionKind::Snippet);
            add("namespace", "namespace ${1:name} {\n    $0\n}  // namespace ${1:name}\n", "namespace 定义",
                CompletionKind::Snippet);
            break;
        case LanguageId::C:
            add("main", "int main(int argc, char** argv) {\n    $0\n    return 0;\n}\n", "main 函数",
                CompletionKind::Snippet);
            add("for", "for (int i = 0; i < count; ++i) {\n    $0\n}\n", "for 循环", CompletionKind::Snippet);
            add("if", "if (condition) {\n    $0\n}\n", "if 分支", CompletionKind::Snippet);
            break;
        case LanguageId::Lua:
            add("function", "function ${1:name}(${2:...})\n    $0\nend\n", "函数定义", CompletionKind::Snippet);
            add("local", "local ${1:name} = ${2:value}\n", "局部变量", CompletionKind::Snippet);
            add("for", "for ${1:i} = ${2:1}, ${3:count} do\n    $0\nend\n", "数值 for 循环",
                CompletionKind::Snippet);
            add("if", "if ${1:condition} then\n    $0\nend\n", "if 分支", CompletionKind::Snippet);
            break;
        case LanguageId::Json:
        case LanguageId::Jsonc:
            add("\"key\": value", "\"${1:key}\": ${2:\"value\"}", "JSON 键值对模板", CompletionKind::Property);
            add("{}", "{\n    $0\n}", "JSON 对象模板", CompletionKind::Snippet);
            add("[]", "[\n    $0\n]", "JSON 数组模板", CompletionKind::Snippet);
            break;
        case LanguageId::CMake:
            add("cmake_minimum_required", "cmake_minimum_required(VERSION ${1:3.24})\n", "CMake 版本",
                CompletionKind::Snippet);
            add("project", "project(${1:name} LANGUAGES CXX)\n", "project 声明", CompletionKind::Snippet);
            add("add_executable", "add_executable(${1:name} ${2:sources})\n", "可执行目标",
                CompletionKind::Snippet);
            break;
        default:
            break;
    }
    return snippets;
}

}  // namespace

const char* ToString(CompletionKind kind) {
    switch (kind) {
        case CompletionKind::Keyword:
            return "keyword";
        case CompletionKind::Variable:
            return "variable";
        case CompletionKind::Function:
            return "function";
        case CompletionKind::Method:
            return "method";
        case CompletionKind::Class:
            return "class";
        case CompletionKind::Struct:
            return "struct";
        case CompletionKind::Enum:
            return "enum";
        case CompletionKind::EnumMember:
            return "enumMember";
        case CompletionKind::Macro:
            return "macro";
        case CompletionKind::Module:
            return "module";
        case CompletionKind::Snippet:
            return "snippet";
        case CompletionKind::Constant:
            return "constant";
        case CompletionKind::Property:
            return "property";
        case CompletionKind::File:
            return "file";
        case CompletionKind::TypeParameter:
            return "typeParameter";
        default:
            return "keyword";
    }
}

struct CompletionEngine::Impl {
    std::shared_ptr<WorkspaceSymbolIndex> index;
    std::map<LanguageId, std::vector<CompletionItem>> customSnippets;
    std::map<LanguageId, std::vector<CompletionItem>> snippetsCache;
};

CompletionEngine::CompletionEngine(std::shared_ptr<WorkspaceSymbolIndex> index)
    : impl_(std::make_unique<Impl>()) {
    impl_->index = std::move(index);
}

CompletionEngine::~CompletionEngine() = default;

void CompletionEngine::setWorkspaceIndex(std::shared_ptr<WorkspaceSymbolIndex> index) {
    impl_->index = std::move(index);
}

std::string_view CompletionEngine::prefixAt(std::string_view text, Size caretOffset) {
    const Size limit = std::min(caretOffset, text.size());
    Size start = limit;
    while (start > 0 && isIdentChar(text[start - 1])) --start;
    return text.substr(start, limit - start);
}

std::vector<CompletionItem> CompletionEngine::complete(std::string_view text, LanguageId language,
                                                       Size caretOffset, std::size_t maxItems) const {
    std::vector<CompletionItem> candidates;
    const std::string_view prefixView = prefixAt(text, caretOffset);
    const std::string prefix(prefixView);
    const auto mergeCandidate = [&candidates](CompletionItem item) { candidates.push_back(std::move(item)); };

    // ---- language keywords -------------------------------------------------
    std::size_t keywordCount = 0;
    const char* const* keywords = langdata::keywordList(language, &keywordCount);
    for (std::size_t i = 0; i < keywordCount; ++i) {
        CompletionItem item;
        item.label = keywords[i];
        item.insertText = keywords[i];
        item.filterText = keywords[i];
        item.detail = "关键字";
        item.kind = language == LanguageId::Json || language == LanguageId::Jsonc ? CompletionKind::Constant
                                                                                  : CompletionKind::Keyword;
        item.score = 300;
        item.source = "local";
        mergeCandidate(std::move(item));
    }

    // ---- member / qualified access context --------------------------------
    const std::string receiver = receiverBeforeCaret(text, caretOffset, prefix.size());
    const bool memberAccess = !receiver.empty();

    // ---- current file identifiers (full-text lexical scan) -----------------
    {
        std::unordered_map<std::string, int> counts;
        counts.reserve(512);
        const std::string sanitized = sanitizeForCompletion(text, language);
        const Size caret = std::min(caretOffset, text.size());
        const Size caretWordStart = caret >= prefix.size() ? caret - prefix.size() : 0;
        Size i = 0;
        while (i < sanitized.size()) {
            const char c = sanitized[i];
            if (!isIdentStart(c)) {
                ++i;
                continue;
            }
            const Size start = i;
            ++i;
            while (i < sanitized.size() && isIdentChar(sanitized[i])) ++i;
            if (i - start < 2) continue;
            // Skip the half-typed word at the caret itself.
            if (start == caretWordStart) continue;
            const std::string_view word(sanitized.data() + start, i - start);
            if (langdata::isKeyword(language, word)) continue;
            const Size afterWord = i;
            const auto found = counts.find(std::string(word));
            if (found != counts.end()) {
                ++found->second;
                continue;
            }
            if (counts.size() >= 6000) continue;
            int weight = 600;
            CompletionKind itemKind = CompletionKind::Variable;
            std::string detail = "当前文件标识符";
            Size probe = afterWord;
            while (probe < text.size() && (text[probe] == ' ' || text[probe] == '\t')) ++probe;
            if (probe < text.size() && text[probe] == '(') {
                itemKind = CompletionKind::Function;
                detail = "当前文件函数";
            } else if (isAllUpper(word)) {
                itemKind = CompletionKind::Constant;
                detail = "当前文件常量";
            }
            if (memberAccess) weight += 20;
            counts.emplace(std::string(word), 1);
            CompletionItem item;
            item.label = std::string(word);
            item.insertText = std::string(word);
            item.filterText = std::string(word);
            item.kind = itemKind;
            item.detail = detail;
            item.score = weight;
            item.source = "local";
            mergeCandidate(std::move(item));
        }
        // Frequency bonus for repeated identifiers.
        for (CompletionItem& item : candidates) {
            if (item.source != "local") continue;
            const auto found = counts.find(item.label);
            if (found != counts.end()) item.score += std::min(found->second, 20);
        }
    }

    // ---- workspace symbols -------------------------------------------------
    if (impl_->index) {
        const std::vector<SymbolRecord> symbols =
            impl_->index->search(prefix.empty() ? std::string_view() : std::string_view(prefix), 200);
        for (const SymbolRecord& symbol : symbols) {
            CompletionItem item;
            item.label = symbol.name;
            item.insertText = symbol.name;
            item.filterText = symbol.name;
            item.detail = symbol.kind + (symbol.container.empty() ? std::string() : (" · " + symbol.container));
            if (symbol.kind == "function" || symbol.kind == "method") {
                item.kind = CompletionKind::Function;
            } else if (symbol.kind == "class") {
                item.kind = CompletionKind::Class;
            } else if (symbol.kind == "struct" || symbol.kind == "union") {
                item.kind = CompletionKind::Struct;
            } else if (symbol.kind == "enum") {
                item.kind = CompletionKind::Enum;
            } else if (symbol.kind == "enum-member") {
                item.kind = CompletionKind::EnumMember;
            } else if (symbol.kind == "macro") {
                item.kind = CompletionKind::Macro;
            } else if (symbol.kind == "type") {
                item.kind = CompletionKind::Class;
            } else if (symbol.kind == "field" || symbol.kind == "property") {
                item.kind = CompletionKind::Property;
            } else if (symbol.kind == "module" || symbol.kind == "namespace") {
                item.kind = CompletionKind::Module;
            } else {
                item.kind = CompletionKind::Variable;
            }
            item.score = 700;
            if (memberAccess) {
                // Prefer members of the receiver (`obj.` / `ptr->` / `ns::`).
                if (symbol.container.size() >= receiver.size() &&
                    symbol.container.compare(symbol.container.size() - receiver.size(), receiver.size(),
                                             receiver) == 0) {
                    item.score += 900;
                } else if (symbol.container.empty()) {
                    item.score -= 100;
                }
            }
            item.source = "workspace";
            mergeCandidate(std::move(item));
        }
    }

    // ---- snippets (built-in + user registered) ------------------------------
    const auto builtin = impl_->snippetsCache.find(language);
    if (builtin != impl_->snippetsCache.end()) {
        for (const CompletionItem& snippet : builtin->second) mergeCandidate(snippet);
    } else {
        std::vector<CompletionItem> snippets = builtinSnippets(language);
        for (const CompletionItem& snippet : snippets) mergeCandidate(snippet);
        impl_->snippetsCache.emplace(language, std::move(snippets));
    }
    const auto custom = impl_->customSnippets.find(language);
    if (custom != impl_->customSnippets.end()) {
        for (const CompletionItem& snippet : custom->second) mergeCandidate(snippet);
    }

    // ---- fuzzy filter + rank ----------------------------------------------
    std::vector<CompletionItem> result;
    result.reserve(candidates.size());
    const bool hasPrefix = !prefix.empty();
    for (CompletionItem& item : candidates) {
        if (hasPrefix) {
            const int fuzzy = str::FuzzyMatch(item.filterText.empty() ? item.label : item.filterText, prefix, false);
            if (fuzzy < 0) continue;
            item.score += fuzzy + 400;
            if (item.label.size() >= prefix.size() && str::StartsWithI(item.label, prefix)) {
                item.score += 300;
                if (item.label.size() == prefix.size()) item.score += 400;
            }
        }
        result.push_back(std::move(item));
    }
    std::sort(result.begin(), result.end(), [](const CompletionItem& a, const CompletionItem& b) {
        if (a.score != b.score) return a.score > b.score;
        const std::string_view rankA = sourceRank(a.source);
        const std::string_view rankB = sourceRank(b.source);
        if (rankA != rankB) return rankA < rankB;
        return a.label < b.label;
    });
    result.erase(std::unique(result.begin(), result.end(), [](const CompletionItem& a, const CompletionItem& b) {
                     return a.label == b.label && a.kind == b.kind;
                 }),
                 result.end());
    if (result.size() > maxItems) result.resize(maxItems);
    return result;
}

std::vector<CompletionItem> CompletionEngine::merge(std::vector<CompletionItem> local,
                                                   std::vector<CompletionItem> lsp,
                                                   std::size_t maxItems) {
    std::vector<CompletionItem> merged = std::move(local);
    for (CompletionItem& incoming : lsp) {
        bool handled = false;
        for (CompletionItem& existing : merged) {
            if (existing.label != incoming.label) continue;
            if (existing.detail.empty()) existing.detail = incoming.detail;
            if (existing.documentation.empty()) existing.documentation = incoming.documentation;
            if (existing.insertText.empty()) existing.insertText = incoming.insertText;
            if (existing.kind == CompletionKind::Keyword && incoming.kind != CompletionKind::Keyword) {
                existing.kind = incoming.kind;
            }
            existing.score = std::max(existing.score, incoming.score);
            handled = true;
            break;
        }
        if (!handled) merged.push_back(std::move(incoming));
    }
    std::sort(merged.begin(), merged.end(), [](const CompletionItem& a, const CompletionItem& b) {
        if (a.score != b.score) return a.score > b.score;
        const std::string_view rankA = sourceRank(a.source);
        const std::string_view rankB = sourceRank(b.source);
        if (rankA != rankB) return rankA < rankB;
        return a.label < b.label;
    });
    merged.erase(std::unique(merged.begin(), merged.end(), [](const CompletionItem& a, const CompletionItem& b) {
                     return a.label == b.label;
                 }),
                 merged.end());
    if (merged.size() > maxItems) merged.resize(maxItems);
    return merged;
}

void CompletionEngine::registerSnippets(LanguageId language, std::vector<CompletionItem> snippets) {
    for (CompletionItem& snippet : snippets) {
        if (snippet.insertText.empty()) snippet.insertText = snippet.label;
        if (snippet.source.empty()) snippet.source = "snippet";
        if (snippet.score == 0) snippet.score = 500;
        snippet.isSnippet = true;
        impl_->customSnippets[language].push_back(std::move(snippet));
    }
}

const std::vector<CompletionItem>& CompletionEngine::snippets(LanguageId language) const {
    const auto found = impl_->customSnippets.find(language);
    if (found != impl_->customSnippets.end()) return found->second;
    const auto cached = impl_->snippetsCache.find(language);
    if (cached == impl_->snippetsCache.end()) {
        impl_->snippetsCache.emplace(language, builtinSnippets(language));
    }
    return impl_->snippetsCache[language];
}

}  // namespace npide
