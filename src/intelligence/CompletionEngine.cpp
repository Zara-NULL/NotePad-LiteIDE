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

    // ---- current file identifiers (lexical scan, de-duplicated) ------------
    {
        std::unordered_map<std::string, int> counts;
        counts.reserve(256);
        const Size limit = std::min(caretOffset, text.size());
        Size i = 0;
        while (i < limit) {
            const char c = text[i];
            if (!isIdentStart(c)) {
                ++i;
                continue;
            }
            const Size start = i;
            ++i;
            while (i < limit && isIdentChar(text[i])) ++i;
            if (i - start < 2) continue;
            const std::string_view word = text.substr(start, i - start);
            if (langdata::isKeyword(language, word)) continue;
            const Size cursor = i;
            const auto found = counts.find(std::string(word));
            if (found != counts.end()) {
                ++found->second;
                continue;
            }
            if (counts.size() >= 4000) continue;
            int weight = 600;
            char kindChar = 'v';
            if (cursor < text.size() && text[cursor] == '(') kindChar = 'f';
            if (isAllUpper(word)) kindChar = 'c';
            counts.emplace(std::string(word), 1);
            CompletionItem item;
            item.label = std::string(word);
            item.insertText = std::string(word);
            item.filterText = std::string(word);
            item.kind = kindChar == 'f' ? CompletionKind::Function
                                        : (kindChar == 'c' ? CompletionKind::Constant : CompletionKind::Variable);
            item.detail = kindChar == 'f' ? "当前文件函数" : "当前文件标识符";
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
            item.kind = symbol.kind == "function" || symbol.kind == "method"
                            ? CompletionKind::Function
                            : (symbol.kind == "class" ? CompletionKind::Class
                                                      : (symbol.kind == "struct" ? CompletionKind::Struct
                                                                                 : CompletionKind::Variable));
            item.score = 700;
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
