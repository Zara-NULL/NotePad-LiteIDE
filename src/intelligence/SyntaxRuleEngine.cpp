// SPDX-License-Identifier: MIT
// Declarative syntax rule engine (v1.2.0 T1.3): O(n) single-pass lexer driven
// by embedded resources/syntaxes/*.syntax.json rules.
#include "intelligence/SyntaxRuleEngine.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

#pragma warning(push)
#pragma warning(disable : 4244 4267 4456 4458 4459 4611 4820)
#include <nlohmann/json.hpp>
#pragma warning(pop)

#include "core/PathUtil.hpp"
#include "intelligence/HighlightMapper.hpp"
#include "intelligence/TsEngine.hpp"
#include "npide_generated_syntax.hpp"

namespace npide {
namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;

constexpr std::size_t kMaxLineStateScan = 200000;  // hard O(n) guard

bool isIdentStartChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}
bool isIdentChar(char c) {
    return isIdentStartChar(c) || (c >= '0' && c <= '9');
}
bool isSpaceChar(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v'; }

std::string lowerAscii(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (char c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        result.push_back(c);
    }
    return result;
}

bool equalsAsciiIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

StyleId StyleFromRuleName(std::string_view name, StyleId fallback) {
    const StyleId style = StyleFromName(name);
    return style == StyleId::Plain && !name.empty() && name != "plain" ? fallback : style;
}

LanguageId LanguageFromToken(std::string_view token) {
    for (std::size_t i = 0; i < static_cast<std::size_t>(LanguageId::Count); ++i) {
        const LanguageId language = static_cast<LanguageId>(i);
        if (equalsAsciiIgnoreCase(ToString(language), token)) return language;
    }
    return LanguageId::PlainText;
}

struct StringRule {
    std::string start;
    std::string end;
    std::string escape;
    bool multiline = false;
    // Schema v1 backward-compatible flag (HL-R8-03 / BR-62): when false the
    // interpolation rules are NOT painted inside this literal (Shell has no
    // variable expansion inside single quotes). Defaults to true so every
    // existing rule file keeps its previous behaviour.
    bool interpolate = true;
    std::vector<std::string> prefixes;
    StyleId style = StyleId::String;
};

struct BlockCommentRule {
    std::string start;
    std::string end;
    bool nested = false;
    StyleId style = StyleId::Comment;
};

struct InterpolationRule {
    std::string start;
    std::string end;
    bool requireIdentifier = false;
    StyleId style = StyleId::Variable;
};

struct SectionRule {
    std::string regexText;
    std::regex regex;
    StyleId style = StyleId::Type;
};

struct HeredocRule {
    std::string startRegexText;
    std::string endRegexText;
    std::regex start;
    bool hasStart = false;
    StyleId style = StyleId::String;
};

struct KeywordGroup {
    StyleId style = StyleId::Keyword;
    std::unordered_set<std::string> words;
};

struct RuleSet {
    LanguageId language = LanguageId::PlainText;
    bool caseInsensitive = false;
    std::vector<std::string> lineComments;
    std::vector<BlockCommentRule> blockComments;
    std::vector<StringRule> strings;
    std::vector<InterpolationRule> interpolations;
    std::optional<HeredocRule> heredoc;
    std::vector<KeywordGroup> keywordGroups;
    std::optional<std::regex> numbers;
    StyleId numberStyle = StyleId::Number;
    std::string decoratorPrefix;
    StyleId decoratorStyle = StyleId::Attribute;
    std::vector<SectionRule> sectionRules;
    StyleId keyStyle = StyleId::Property;
    bool hasKeyStyle = false;
    bool nestedBlocks = false;
    // Schema v1 backward-compatible extension: C#/Python/JS template interpolations
    // (`{...}` / `${...}`) only exist *inside* string literals. Without this flag
    // the rule is also applied to ordinary code, where `{ ... }` is a block and the
    // coarse Variable span would mask every real token inside it (HL-R8-03).
    bool interpolationsInStringsOnly = false;
};

// Per-line continuation state (kept local to one highlight() call; callers do
// not need to cache it - the engine rescans from line 0).
struct ScanState {
    enum class Kind { None, BlockComment, String, Heredoc } kind = Kind::None;
    std::size_t ruleIndex = 0;
    int nestedDepth = 1;
    std::string heredocTerminator;
    StyleId heredocStyle = StyleId::String;
};

// `lineStateAt()` exposes whether a line starts inside a multi-line construct.
// Encoding (0 means "line starts in ordinary code"):
//   bits 0..7   : ScanState::Kind
//   bits 8..31  : rule index + 1 (which string/block-comment rule)
//   bits 32..39 : nested block-comment depth
std::uint64_t encodeScanState(const ScanState& state) {
    if (state.kind == ScanState::Kind::None) return 0;
    std::uint64_t value = static_cast<std::uint64_t>(state.kind);
    value |= (static_cast<std::uint64_t>(state.ruleIndex) + 1ull) << 8;
    const int depth = state.nestedDepth < 0 ? 0 : (state.nestedDepth > 255 ? 255 : state.nestedDepth);
    value |= static_cast<std::uint64_t>(depth) << 32;
    return value;
}

void appendSpan(std::vector<StyledSpan>& out, std::size_t line, std::size_t startColumn,
                std::size_t endColumn, StyleId style, std::size_t firstLine, std::size_t lastLine) {
    if (style == StyleId::Plain || startColumn >= endColumn) return;
    if (line < firstLine || line > lastLine) return;
    out.push_back(StyledSpan{line, startColumn, endColumn, style});
}

std::string readFileIfExists(const fs::path& path) {
    std::error_code error;
    if (!fs::is_regular_file(path, error)) return {};
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return {};
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

std::string environmentOverrideDirectory() {
    wchar_t* buffer = nullptr;
    std::size_t length = 0;
    if (_wdupenv_s(&buffer, &length, L"NPIDE_SYNTAX_DIR") != 0 || buffer == nullptr) return {};
    const std::wstring value(buffer);
    std::free(buffer);
    if (value.empty()) return {};
    return path::PathToUtf8(fs::path(value));
}

// Portable build: rules copied next to the executable under `syntaxes/`
// override the embedded copies. Standalone still works without them.
std::string executableSyntaxDirectory() {
#if defined(_WIN32)
    wchar_t buffer[32768];
    const DWORD length = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0 || length >= std::size(buffer)) return {};
    const fs::path exe(buffer, buffer + length);
    const fs::path directory = exe.parent_path() / "syntaxes";
    std::error_code error;
    if (!fs::is_directory(directory, error)) return {};
    return path::PathToUtf8(directory);
#else
    return {};
#endif
}

}  // namespace

struct SyntaxRuleEngine::Impl {
    mutable std::mutex mutex;
    // Rules are shared_ptr-owned: highlight()/lineStateAt() keep the rules alive
    // while scanning even if another thread calls setResourceDirectory() /
    // setExternalRulesEnabled() and clears the map. Returning a raw pointer into
    // the map was a use-after-free race (HL-R9-01 / BR-78).
    std::unordered_map<std::uint32_t, std::shared_ptr<const RuleSet>> rules;
    std::optional<fs::path> resourceDirectory;

    static std::uint32_t key(LanguageId language) { return static_cast<std::uint32_t>(language); }

    static RuleSet parseRules(LanguageId language, std::string_view text) {
        RuleSet set;
        set.language = language;
        const json document = json::parse(text, nullptr, false);
        if (document.is_discarded()) return set;
        if (!document.is_object()) return set;

        set.caseInsensitive = document.value("caseInsensitive", false);
        set.nestedBlocks = document.value("nestedBlocks", false);
        set.interpolationsInStringsOnly = document.value("interpolationsInStringsOnly", false);
        if (document.contains("lineComment")) {
            if (document["lineComment"].is_array()) {
                for (const auto& entry : document["lineComment"]) {
                    if (entry.is_string()) set.lineComments.push_back(entry.get<std::string>());
                }
            } else if (document["lineComment"].is_string()) {
                set.lineComments.push_back(document["lineComment"].get<std::string>());
            }
        }

        const auto styleOf = [](const json& node, std::string_view field, StyleId fallback) {
            if (node.contains(field) && node[field].is_string()) {
                return StyleFromRuleName(node[field].get<std::string>(), fallback);
            }
            return fallback;
        };

        if (document.contains("blockComment")) {
            const json& block = document["blockComment"];
            const auto addBlock = [&](const json& node) {
                if (!node.is_object() || !node.contains("start") || !node.contains("end")) return;
                BlockCommentRule rule;
                rule.start = node["start"].get<std::string>();
                rule.end = node["end"].get<std::string>();
                rule.nested = node.value("nested", set.nestedBlocks);
                rule.style = styleOf(node, "style", StyleId::Comment);
                if (!rule.start.empty() && !rule.end.empty()) set.blockComments.push_back(std::move(rule));
            };
            if (block.is_array()) {
                for (const auto& entry : block) addBlock(entry);
            } else {
                addBlock(block);
            }
        }

        if (document.contains("strings") && document["strings"].is_array()) {
            for (const auto& node : document["strings"]) {
                if (!node.is_object() || !node.contains("start")) continue;
                StringRule rule;
                rule.start = node["start"].get<std::string>();
                rule.end = node.contains("end") && node["end"].is_string()
                               ? node["end"].get<std::string>()
                               : rule.start;
                if (rule.end.empty()) rule.end = rule.start;
                rule.escape = node.value("escape", std::string("\\"));
                rule.multiline = node.value("multiline", false);
                // Schema v1 extension, backward compatible: absent => true.
                rule.interpolate = node.value("interpolate", true);
                rule.style = styleOf(node, "style", StyleId::String);
                if (node.contains("prefixes") && node["prefixes"].is_array()) {
                    for (const auto& prefix : node["prefixes"]) {
                        if (prefix.is_string()) rule.prefixes.push_back(prefix.get<std::string>());
                    }
                }
                set.strings.push_back(std::move(rule));
            }
        }

        if (document.contains("interpolations") && document["interpolations"].is_array()) {
            for (const auto& node : document["interpolations"]) {
                InterpolationRule rule;
                if (node.is_string()) {
                    rule.start = node.get<std::string>();
                    if (rule.start == "${") {
                        rule.end = "}";
                    } else if (rule.start == "$(") {
                        rule.end = ")";
                    }
                } else if (node.is_object() && node.contains("start")) {
                    rule.start = node["start"].get<std::string>();
                    rule.end = node.value("end", std::string());
                    rule.requireIdentifier = node.value("requireIdentifier", false);
                    rule.style = styleOf(node, "style", StyleId::Variable);
                }
                if (!rule.start.empty()) set.interpolations.push_back(std::move(rule));
            }
        }

        if (document.contains("heredoc") && document["heredoc"].is_object()) {
            const json& node = document["heredoc"];
            HeredocRule rule;
            rule.startRegexText = node.value("startRegex", std::string());
            rule.endRegexText = node.value("endRegex", std::string());
            rule.style = styleOf(node, "style", StyleId::String);
            if (!rule.startRegexText.empty()) {
                try {
                    rule.start = std::regex(rule.startRegexText, std::regex::ECMAScript);
                    rule.hasStart = true;
                } catch (...) {
                    rule.hasStart = false;
                }
            }
            if (rule.hasStart) set.heredoc = std::move(rule);
        }

        KeywordGroup defaultGroup;
        defaultGroup.style = styleOf(document, "keywordStyle", StyleId::Keyword);
        if (document.contains("keywords") && document["keywords"].is_array()) {
            for (const auto& word : document["keywords"]) {
                if (!word.is_string()) continue;
                defaultGroup.words.insert(worldLowerIf(set.caseInsensitive, word.get<std::string>()));
            }
        }
        if (!defaultGroup.words.empty()) set.keywordGroups.push_back(std::move(defaultGroup));
        if (document.contains("keywordGroups") && document["keywordGroups"].is_array()) {
            for (const auto& node : document["keywordGroups"]) {
                if (!node.is_object() || !node.contains("words") || !node["words"].is_array()) continue;
                KeywordGroup group;
                group.style = styleOf(node, "style", StyleId::Keyword);
                for (const auto& word : node["words"]) {
                    if (word.is_string()) group.words.insert(worldLowerIf(set.caseInsensitive, word.get<std::string>()));
                }
                if (!group.words.empty()) set.keywordGroups.push_back(std::move(group));
            }
        }

        if (document.contains("numbers")) {
            const json& node = document["numbers"];
            std::string regexText = "0[xX][0-9A-Fa-f]+|0[bB][01]+|\\d+(\\.\\d+)?([eE][+-]?\\d+)?";
            if (node.is_object()) {
                regexText = node.value("regex", regexText);
                set.numberStyle = styleOf(node, "style", StyleId::Number);
            }
            try {
                set.numbers = std::regex(regexText, std::regex::ECMAScript);
            } catch (...) {
                set.numbers.reset();
            }
        }

        set.decoratorPrefix = document.value("decoratorPrefix", std::string());
        set.decoratorStyle = styleOf(document, "decoratorStyle", StyleId::Attribute);
        set.hasKeyStyle = document.contains("keyStyle");
        set.keyStyle = styleOf(document, "keyStyle", StyleId::Property);

        if (document.contains("sectionRules") && document["sectionRules"].is_array()) {
            for (const auto& node : document["sectionRules"]) {
                if (!node.is_object() || !node.contains("regex")) continue;
                SectionRule rule;
                rule.regexText = node["regex"].get<std::string>();
                rule.style = styleOf(node, "style", StyleId::Type);
                try {
                    rule.regex = std::regex(rule.regexText, std::regex::ECMAScript);
                    set.sectionRules.push_back(std::move(rule));
                } catch (...) {
                }
            }
        }

        // Stable longest-first matching for prefixes/starts.
        std::sort(set.strings.begin(), set.strings.end(),
                  [](const StringRule& a, const StringRule& b) { return a.start.size() > b.start.size(); });
        std::sort(set.blockComments.begin(), set.blockComments.end(),
                  [](const BlockCommentRule& a, const BlockCommentRule& b) {
                      return a.start.size() > b.start.size();
                  });
        std::sort(set.lineComments.begin(), set.lineComments.end(),
                  [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
        std::sort(set.interpolations.begin(), set.interpolations.end(),
                  [](const InterpolationRule& a, const InterpolationRule& b) {
                      return a.start.size() > b.start.size();
                  });
        return set;
    }

    static std::string worldLowerIf(bool lower, std::string word) { return lower ? lowerAscii(word) : word; }

    // Caller must hold `mutex`.
    void ensureLoadedLocked() {
        if (!rules.empty() || loaded) return;
        loaded = true;
        // Strict single-exe product: only the embedded rule tables are legal.
        // External directories (NPIDE_SYNTAX_DIR / `<exeDir>/syntaxes/`) must be
        // ignored even when present (HL-R8-03 / BR-62).
        if (externalRulesEnabled) {
            // Optional portable override directory: NPIDE_SYNTAX_DIR, then a
            // `syntaxes` directory next to the executable is the caller's job.
            if (!resourceDirectory.has_value()) {
                const std::string env = environmentOverrideDirectory();
                if (!env.empty()) resourceDirectory = fs::path(env);
            }
            if (!resourceDirectory.has_value()) {
                const std::string portable = executableSyntaxDirectory();
                if (!portable.empty()) resourceDirectory = fs::path(portable);
            }
        }
        for (std::size_t i = 0; i < static_cast<std::size_t>(LanguageId::Count); ++i) {
            const LanguageId language = static_cast<LanguageId>(i);
            const std::string token = ToString(language);
            std::string content;
            if (externalRulesEnabled && resourceDirectory.has_value()) {
                content = readFileIfExists(*resourceDirectory / (token + ".syntax.json"));
            }
            if (content.empty()) content = std::string(syntaxes::ruleJson(token));
            if (content.empty()) continue;
            RuleSet parsed = parseRules(language, content);
            if (parsed.language != LanguageId::PlainText) {
                rules[key(language)] = std::make_shared<const RuleSet>(std::move(parsed));
            }
        }
    }

    void addRuleJson(LanguageId language, std::string_view content) {
        RuleSet parsed = parseRules(language, content);
        std::lock_guard<std::mutex> lock(mutex);
        loaded = true;
        rules[key(language)] = std::make_shared<const RuleSet>(std::move(parsed));
    }

    // Returns a shared owner of the language rule set (nullptr when unsupported).
    // The caller stays safe across concurrent clear()/reload calls.
    std::shared_ptr<const RuleSet> find(LanguageId language) {
        std::lock_guard<std::mutex> lock(mutex);
        ensureLoadedLocked();
        const auto found = rules.find(key(language));
        return found == rules.end() ? nullptr : found->second;
    }

    bool loaded = false;
#if defined(NPIDE_STANDALONE_EMBED_ONLY)
    // The strict single-exe product embeds its rules at build time.
    bool externalRulesEnabled = false;
#else
    bool externalRulesEnabled = true;
#endif
};

namespace {

// Finds `needle` starting at `from`; returns npos when absent.
std::size_t findFrom(std::string_view text, std::string_view needle, std::size_t from) {
    if (needle.empty() || from > text.size()) return std::string_view::npos;
    return text.find(needle, from);
}

bool isIdentifierBoundary(std::string_view text, std::size_t pos) {
    return pos == 0 || !isIdentChar(text[pos - 1]);
}

// Finds the closing delimiter of a string rule exactly, stepping one byte at a
// time so an escaped delimiter is never mistaken for the terminator
// (HL-R8-03 / BR-62):
//   * backslash-escape languages: `"a \"b\""` closes on the final quote only;
//   * doubled-delimiter languages (SQL `''`): escape == end, so two delimiters
//     in a row are one escaped delimiter and a lone delimiter closes the literal.
// Returns false when the line ends inside the literal (state stays open).
bool findStringClose(const StringRule& rule, std::string_view line, std::size_t contentStart,
                     std::size_t& closeStart, std::size_t& closeEnd) {
    const bool delimiterEscape = !rule.escape.empty() && rule.escape == rule.end && !rule.end.empty();
    std::size_t i = contentStart;
    while (i < line.size()) {
        if (delimiterEscape) {
            if (line.compare(i, rule.end.size(), rule.end) == 0) {
                // `''` inside the literal is an escaped quote; a lone quote closes.
                if (i + 2 * rule.end.size() <= line.size() &&
                    line.compare(i + rule.end.size(), rule.end.size(), rule.end) == 0) {
                    i += 2 * rule.end.size();
                    continue;
                }
                closeStart = i;
                closeEnd = i + rule.end.size();
                return true;
            }
            ++i;
            continue;
        }
        if (!rule.escape.empty() && line.compare(i, rule.escape.size(), rule.escape) == 0) {
            if (i + rule.escape.size() < line.size()) {
                i += rule.escape.size() + 1;  // skip the escaped character
                continue;
            }
            // A trailing escape cannot close the literal; keep the line open.
            return false;
        }
        if (!rule.end.empty() && line.compare(i, rule.end.size(), rule.end) == 0) {
            closeStart = i;
            closeEnd = i + rule.end.size();
            // Triple-quote literals may close with 3-5 quotes: the extra quotes
            // are content (TOML """..."""" / '''...''''' and Python/C# raw
            // strings). Consume the whole run so no stray quote re-opens a
            // string on the same line (TOML-R9-01 / RAC-62).
            if (rule.end.size() >= 3 && rule.start == rule.end) {
                const char endChar = rule.end.front();
                bool allSame = true;
                for (const char c : rule.end) {
                    if (c != endChar) {
                        allSame = false;
                        break;
                    }
                }
                if (allSame) {
                    while (closeEnd < line.size() && line[closeEnd] == endChar) ++closeEnd;
                }
            }
            return true;
        }
        ++i;
    }
    return false;
}

void highlightLine(const RuleSet& rules, std::string_view line, std::size_t lineNumber,
                   std::size_t firstLine, std::size_t lastLine, std::vector<StyledSpan>& out,
                   ScanState& state) {
    const std::size_t lineLength = line.size();
    const auto add = [&](std::size_t start, std::size_t end, StyleId style) {
        appendSpan(out, lineNumber, start, end, style, firstLine, lastLine);
    };
    // Overlay interpolations inside string literals (e.g. "$name" in a shell
    // double-quoted string). Painted after the string so a renderer that walks
    // spans in order gives the variable span priority.
    const auto addInterpolations = [&](std::size_t from, std::size_t to) {
        std::size_t cursor = from;
        while (cursor < to) {
            bool matched = false;
            for (const InterpolationRule& rule : rules.interpolations) {
                if (rule.start.empty() || line.compare(cursor, rule.start.size(), rule.start) != 0) continue;
                std::size_t end = cursor + rule.start.size();
                if (!rule.end.empty()) {
                    const std::size_t close = findFrom(line, rule.end, end);
                    end = close == std::string_view::npos ? to : close + rule.end.size();
                } else {
                    while (end < to && isIdentChar(line[end])) ++end;
                    if (end == cursor + rule.start.size() && rule.requireIdentifier) {
                        ++cursor;
                        matched = true;
                        break;
                    }
                }
                add(cursor, std::min(end, to), rule.style);
                cursor = std::min(end, to);
                matched = true;
                break;
            }
            if (!matched) ++cursor;
        }
    };
    std::size_t pos = 0;

    if (state.kind == ScanState::Kind::Heredoc) {
        // Heredoc body: the terminator may be indented (bash `<<-` strips leading
        // tabs), so only leading/trailing whitespace is ignored when comparing.
        std::string_view trimmed = line;
        while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
            trimmed.remove_prefix(1);
        }
        while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t' || trimmed.back() == '\r')) {
            trimmed.remove_suffix(1);
        }
        if (trimmed == state.heredocTerminator) {
            add(0, lineLength, state.heredocStyle);
            state = ScanState{};
        } else {
            add(0, lineLength, state.heredocStyle);
        }
        return;
    }
    if (state.kind == ScanState::Kind::BlockComment) {
        const BlockCommentRule& rule = rules.blockComments[state.ruleIndex];
        int depth = state.nestedDepth > 0 ? state.nestedDepth : 1;
        std::size_t search = 0;
        std::size_t closeEnd = std::string_view::npos;
        while (search < lineLength) {
            if (rule.nested && !rule.start.empty() &&
                line.compare(search, rule.start.size(), rule.start) == 0) {
                ++depth;
                search += rule.start.size();
                continue;
            }
            if (line.compare(search, rule.end.size(), rule.end) == 0) {
                --depth;
                search += rule.end.size();
                if (depth <= 0) {
                    closeEnd = search;
                    break;
                }
                continue;
            }
            ++search;
        }
        if (closeEnd == std::string_view::npos) {
            add(0, lineLength, rule.style);
            state.nestedDepth = depth;
            return;
        }
        add(0, closeEnd, rule.style);
        state = ScanState{};
        pos = closeEnd;
    }
    if (state.kind == ScanState::Kind::String) {
        const StringRule& rule = rules.strings[state.ruleIndex];
        std::size_t closeStart = 0;
        std::size_t closeEnd = 0;
        if (!findStringClose(rule, line, 0, closeStart, closeEnd)) {
            add(0, lineLength, rule.style);
            if (rule.interpolate) addInterpolations(0, lineLength);
            return;  // multiline string keeps state
        }
        add(0, closeEnd, rule.style);
        if (rule.interpolate) addInterpolations(0, closeEnd);
        state = ScanState{};
        pos = closeEnd;
    }

    while (pos < lineLength) {
        // Line comments (longest first).
        bool consumed = false;
        for (const std::string& prefix : rules.lineComments) {
            if (line.compare(pos, prefix.size(), prefix) == 0) {
                add(pos, lineLength, StyleId::Comment);
                pos = lineLength;
                consumed = true;
                break;
            }
        }
        if (consumed) break;

        // Block comments (nested-aware, `nested` flag from the rule file).
        for (std::size_t i = 0; i < rules.blockComments.size(); ++i) {
            const BlockCommentRule& rule = rules.blockComments[i];
            if (line.compare(pos, rule.start.size(), rule.start) != 0) continue;
            int depth = 1;
            std::size_t search = pos + rule.start.size();
            std::size_t closeEnd = std::string_view::npos;
            while (search < lineLength) {
                if (rule.nested && !rule.start.empty() &&
                    line.compare(search, rule.start.size(), rule.start) == 0) {
                    ++depth;
                    search += rule.start.size();
                    continue;
                }
                if (line.compare(search, rule.end.size(), rule.end) == 0) {
                    --depth;
                    search += rule.end.size();
                    if (depth <= 0) {
                        closeEnd = search;
                        break;
                    }
                    continue;
                }
                ++search;
            }
            if (closeEnd == std::string_view::npos) {
                add(pos, lineLength, rule.style);
                state.kind = ScanState::Kind::BlockComment;
                state.ruleIndex = i;
                state.nestedDepth = depth;
                pos = lineLength;
                consumed = true;
                break;
            }
            add(pos, closeEnd, rule.style);
            pos = closeEnd;
            consumed = true;
            break;
        }
        if (consumed) continue;

        // Heredoc start. `<<<` is a here-string / operator, never a heredoc.
        if (rules.heredoc.has_value() && line.compare(pos, 2, "<<") == 0 &&
            !(pos + 2 < lineLength && line[pos + 2] == '<')) {
            const std::string tail(line.substr(pos));
            std::smatch match;
            if (std::regex_search(tail, match, rules.heredoc->start, std::regex_constants::match_continuous) &&
                match.size() > 1) {
                std::string terminator = match[1].str();
                add(pos, lineLength, rules.heredoc->style);
                state.kind = ScanState::Kind::Heredoc;
                state.heredocStyle = rules.heredoc->style;
                state.heredocTerminator = std::move(terminator);
                pos = lineLength;
                continue;
            }
        }

        // Strings (start may be preceded by a prefix such as r/f/b).
        bool stringMatched = false;
        for (std::size_t i = 0; i < rules.strings.size(); ++i) {
            const StringRule& rule = rules.strings[i];
            std::size_t prefixLength = 0;
            for (const std::string& prefix : rule.prefixes) {
                if (line.compare(pos, prefix.size(), prefix) == 0 &&
                    line.compare(pos + prefix.size(), rule.start.size(), rule.start) == 0) {
                    prefixLength = prefix.size();
                    break;
                }
            }
            if (prefixLength == 0 && line.compare(pos, rule.start.size(), rule.start) != 0) continue;
            const std::size_t contentStart = pos + prefixLength + rule.start.size();
            std::size_t closeStart = 0;
            std::size_t closeEnd = 0;
            if (findStringClose(rule, line, contentStart, closeStart, closeEnd)) {
                add(pos, closeEnd, rule.style);
                if (rule.interpolate) addInterpolations(pos, closeEnd);
                pos = closeEnd;
            } else {
                add(pos, lineLength, rule.style);
                if (rule.interpolate) addInterpolations(pos, lineLength);
                if (rule.multiline) {
                    state.kind = ScanState::Kind::String;
                    state.ruleIndex = i;
                }
                pos = lineLength;
            }
            stringMatched = true;
            break;
        }
        if (stringMatched) continue;

        // Interpolations ($VAR / ${...} / $(...)). Languages whose interpolation
        // syntax is only meaningful inside string literals (C# `{}`, Python `{}`,
        // JS/TS `${}`) must not apply it to ordinary code, where the coarse span
        // would swallow real tokens (HL-R8-03 / ui_language_lexical regression).
        bool interpolationMatched = false;
        if (!rules.interpolationsInStringsOnly) {
            for (const InterpolationRule& rule : rules.interpolations) {
            if (line.compare(pos, rule.start.size(), rule.start) != 0) continue;
            std::size_t end = std::string_view::npos;
            if (rule.end.empty()) {
                std::size_t cursor = pos + rule.start.size();
                while (cursor < lineLength && isIdentChar(line[cursor])) ++cursor;
                if (rule.requireIdentifier && cursor == pos + rule.start.size()) continue;
                end = cursor;
            } else {
                std::size_t cursor = pos + rule.start.size();
                int depth = 1;
                while (cursor < lineLength) {
                    if (line.compare(cursor, rule.start.size(), rule.start) == 0) {
                        ++depth;
                        cursor += rule.start.size();
                        continue;
                    }
                    if (line.compare(cursor, rule.end.size(), rule.end) == 0) {
                        if (--depth == 0) {
                            cursor += rule.end.size();
                            end = cursor;
                            break;
                        }
                        cursor += rule.end.size();
                        continue;
                    }
                    ++cursor;
                }
                if (end == std::string_view::npos) end = lineLength;
            }
                add(pos, end, rule.style);
                pos = end;
                interpolationMatched = true;
                break;
            }
        }
        if (interpolationMatched) continue;

        // Decorators (@name).
        if (!rules.decoratorPrefix.empty() && line.compare(pos, rules.decoratorPrefix.size(),
                                                           rules.decoratorPrefix) == 0 &&
            isIdentifierBoundary(line, pos) && pos + rules.decoratorPrefix.size() < lineLength &&
            isIdentStartChar(line[pos + rules.decoratorPrefix.size()])) {
            std::size_t end = pos + rules.decoratorPrefix.size() + 1;
            while (end < lineLength && isIdentChar(line[end])) ++end;
            add(pos, end, rules.decoratorStyle);
            pos = end;
            continue;
        }

        // Section / key rules apply at the first non-space position.
        std::size_t firstNonSpace = 0;
        while (firstNonSpace < lineLength && isSpaceChar(line[firstNonSpace])) ++firstNonSpace;
        if (pos == firstNonSpace && !rules.sectionRules.empty()) {
            const std::string lineText(line);
            bool matched = false;
            for (const SectionRule& rule : rules.sectionRules) {
                std::smatch match;
                const std::string tail = lineText.substr(pos);
                if (std::regex_search(tail, match, rule.regex, std::regex_constants::match_continuous) &&
                    match.length() > 0) {
                    add(pos, pos + static_cast<std::size_t>(match.length()), rule.style);
                    pos += static_cast<std::size_t>(match.length());
                    matched = true;
                    break;
                }
            }
            if (matched) continue;
        }

        // Preprocessor directives (#region/#if/...) for languages whose rules do
        // not treat '#' as a line comment (C#/C/C++).
        if (pos == firstNonSpace && pos + 1 < lineLength && line[pos] == '#' &&
            ((line[pos + 1] >= 'a' && line[pos + 1] <= 'z') ||
             (line[pos + 1] >= 'A' && line[pos + 1] <= 'Z'))) {
            bool hashIsComment = false;
            for (const std::string& prefix : rules.lineComments) {
                if (!prefix.empty() && prefix.front() == '#') {
                    hashIsComment = true;
                    break;
                }
            }
            if (!hashIsComment) {
                std::size_t end = pos + 1;
                while (end < lineLength && isIdentChar(line[end])) ++end;
                add(pos, end, StyleId::Preprocessor);
                pos = end;
                continue;
            }
        }

        // Generic key rules: `key: value` / `key = value` for languages that
        // explicitly opt in with keyStyle (YAML/INI/XML/HTML/CSS attributes).
        if (rules.hasKeyStyle && pos == firstNonSpace) {
            std::size_t keyStart = pos;
            if (keyStart + 1 < lineLength && line[keyStart] == '-' &&
                (line[keyStart + 1] == ' ' || line[keyStart + 1] == '\t')) {
                keyStart = firstNonSpace + 1;
                while (keyStart < lineLength && (line[keyStart] == ' ' || line[keyStart] == '\t')) {
                    ++keyStart;
                }
            }
            std::size_t separator = keyStart;
            bool plain = keyStart < lineLength;
            while (separator < lineLength) {
                const char c = line[separator];
                if (c == ':' || c == '=') break;
                if (!(isIdentChar(c) || c == '-' || c == '.' || c == '/')) {
                    plain = false;
                    break;
                }
                ++separator;
            }
            if (plain && separator < lineLength) {
                std::size_t keyEnd = separator;
                while (keyEnd > keyStart && isSpaceChar(line[keyEnd - 1])) --keyEnd;
                bool separatorOk = true;
                if (line[separator] == ':' && separator + 1 < lineLength) {
                    separatorOk = isSpaceChar(line[separator + 1]);
                }
                if (separatorOk && keyEnd > keyStart) {
                    add(keyStart, keyEnd, rules.keyStyle);
                    pos = keyEnd;
                    continue;
                }
            }
        }

        // Numbers.
        const bool numberCandidate = (line[pos] >= '0' && line[pos] <= '9') ||
                                     ((line[pos] == '.' || line[pos] == '+' || line[pos] == '-') &&
                                      pos + 1 < lineLength && line[pos + 1] >= '0' && line[pos + 1] <= '9');
        if (rules.numbers.has_value() && numberCandidate) {
            std::smatch match;
            const std::string tail(line.substr(pos));
            if (std::regex_search(tail, match, *rules.numbers, std::regex_constants::match_continuous) &&
                match.length() > 0) {
                add(pos, pos + static_cast<std::size_t>(match.length()), rules.numberStyle);
                pos += static_cast<std::size_t>(match.length());
                continue;
            }
        }

        // Identifiers / keywords.
        if (isIdentStartChar(line[pos])) {
            std::size_t end = pos + 1;
            while (end < lineLength && isIdentChar(line[end])) ++end;
            std::string word(line.substr(pos, end - pos));
            if (rules.caseInsensitive) word = lowerAscii(word);
            for (const KeywordGroup& group : rules.keywordGroups) {
                if (group.words.find(word) != group.words.end()) {
                    add(pos, end, group.style);
                    break;
                }
            }
            pos = end;
            continue;
        }
        ++pos;
    }
}

void scanText(const RuleSet& rules, std::string_view text, std::size_t firstLine, std::size_t lineCount,
              std::vector<StyledSpan>& out) {
    // The 4th argument is the requested line count; include one extra line so a
    // caller that passes an inclusive last line (legacy API) still gets it.
    const std::size_t lastLine = firstLine + lineCount;
    ScanState state;
    std::size_t lineNumber = 0;
    std::size_t lineStart = 0;
    while (lineStart <= text.size()) {
        const std::size_t newline = text.find('\n', lineStart);
        const std::size_t lineEnd = newline == std::string_view::npos ? text.size() : newline;
        const std::string_view line = text.substr(lineStart, lineEnd - lineStart);
        if (lineNumber > lastLine) break;
        highlightLine(rules, line, lineNumber, firstLine, lastLine, out, state);
        ++lineNumber;
        if (newline == std::string_view::npos) break;
        lineStart = newline + 1;
        if (lineNumber > kMaxLineStateScan) break;
    }
}

// Appends only the fragments of `lexical` that are not already covered by a rule
// span on the same line. The rule engine used to blindly splice the full lexical
// layer on top of its own spans for Tree-sitter languages, producing two
// overlapping colour ranges per token (HL-R8-03 / BR-62). Rule spans win; the
// lexical layer only fills the gaps (multi-line raw strings etc.).
void appendUncoveredLexical(const std::vector<StyledSpan>& ruleSpans,
                            const std::vector<StyledSpan>& lexical, std::vector<StyledSpan>& out) {
    std::map<Size, std::vector<std::pair<Size, Size>>> coverage;
    for (const StyledSpan& span : ruleSpans) {
        coverage[span.line].emplace_back(span.startColumn, span.endColumn);
    }
    for (auto& entry : coverage) {
        std::sort(entry.second.begin(), entry.second.end());
    }
    for (const StyledSpan& span : lexical) {
        if (span.startColumn >= span.endColumn) continue;
        const auto found = coverage.find(span.line);
        if (found == coverage.end()) {
            out.push_back(span);
            continue;
        }
        Size cursor = span.startColumn;
        for (const auto& interval : found->second) {
            if (interval.second <= cursor) continue;
            if (interval.first > cursor) {
                out.push_back(StyledSpan{span.line, cursor, std::min(interval.first, span.endColumn), span.style});
            }
            cursor = std::max(cursor, interval.second);
            if (cursor >= span.endColumn) break;
        }
        if (cursor < span.endColumn) {
            out.push_back(StyledSpan{span.line, cursor, span.endColumn, span.style});
        }
    }
}

}  // namespace

SyntaxRuleEngine::SyntaxRuleEngine() : impl_(std::make_unique<Impl>()) {}
SyntaxRuleEngine::~SyntaxRuleEngine() = default;

SyntaxRuleEngine& SyntaxRuleEngine::instance() {
    static SyntaxRuleEngine engine;
    return engine;
}

std::string_view SyntaxRuleEngine::schemaVersion() { return syntaxes::kSchemaVersion; }

bool SyntaxRuleEngine::hasRules(LanguageId language) {
    return instance().supports(language);
}

bool SyntaxRuleEngine::supports(LanguageId language) const {
    return impl_->find(language) != nullptr;
}

std::vector<StyledSpan> SyntaxRuleEngine::highlight(std::string_view text, LanguageId language,
                                                    Size firstLine, Size lineCount) const {
    std::vector<StyledSpan> spans;
    const std::shared_ptr<const RuleSet> rules = impl_->find(language);
    const std::size_t lastLine = firstLine + lineCount;
    if (rules != nullptr) scanText(*rules, text, firstLine, lineCount, spans);
    // Tree-sitter languages also keep the richer hand-written lexical layer
    // (multi-line raw strings, C# interpolations, ...), but only as a gap filler:
    // the rule spans above take precedence so no range is painted twice.
    if (TsEngine::grammarAvailable(language)) {
        const std::vector<StyledSpan> lexical =
            HighlightMapper::lexicalHighlightsNoRules(text, language, firstLine, lastLine);
        std::vector<StyledSpan> merged = spans;
        merged.reserve(spans.size() + lexical.size());
        appendUncoveredLexical(spans, lexical, merged);
        spans = std::move(merged);
    }
    std::sort(spans.begin(), spans.end(), [](const StyledSpan& a, const StyledSpan& b) {
        if (a.line != b.line) return a.line < b.line;
        if (a.startColumn != b.startColumn) return a.startColumn < b.startColumn;
        return a.endColumn < b.endColumn;
    });
    // Exact duplicates can still appear (two rules painting the same token).
    spans.erase(std::unique(spans.begin(), spans.end(),
                            [](const StyledSpan& a, const StyledSpan& b) {
                                return a.line == b.line && a.startColumn == b.startColumn &&
                                       a.endColumn == b.endColumn && a.style == b.style;
                            }),
                spans.end());
    return spans;
}

std::uint64_t SyntaxRuleEngine::lineStateAt(std::string_view text, LanguageId language, Size line) const {
    const std::shared_ptr<const RuleSet> rules = impl_->find(language);
    if (rules == nullptr) return 0;
    // Replays the state machine from line 0 and returns the real state at the
    // start of `line` (0 == ordinary code), instead of guessing from whether the
    // line produced any span (HL-R8-03 / BR-62).
    ScanState state;
    std::vector<StyledSpan> sink;  // only the state transition matters
    std::size_t lineNumber = 0;
    std::size_t lineStart = 0;
    while (lineStart <= text.size()) {
        if (lineNumber == line) return encodeScanState(state);
        const std::size_t newline = text.find('\n', lineStart);
        const std::size_t lineEnd = newline == std::string_view::npos ? text.size() : newline;
        const std::string_view lineView = text.substr(lineStart, lineEnd - lineStart);
        highlightLine(*rules, lineView, lineNumber, 0, 0, sink, state);
        ++lineNumber;
        if (newline == std::string_view::npos) break;
        lineStart = newline + 1;
        if (lineNumber > kMaxLineStateScan) break;
    }
    return 0;
}

void SyntaxRuleEngine::setResourceDirectory(std::filesystem::path directory) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (directory.empty()) {
        impl_->resourceDirectory.reset();  // "empty disables the override"
    } else {
        impl_->resourceDirectory = std::move(directory);
    }
    impl_->rules.clear();
    impl_->loaded = false;
}

std::filesystem::path SyntaxRuleEngine::resourceDirectory() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->resourceDirectory.value_or(fs::path());
}

void SyntaxRuleEngine::setExternalRulesEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->externalRulesEnabled == enabled) return;
    impl_->externalRulesEnabled = enabled;
    impl_->rules.clear();
    impl_->loaded = false;
}

bool SyntaxRuleEngine::externalRulesEnabled() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->externalRulesEnabled;
}

bool SyntaxRuleEngine::loadRulesForTesting(LanguageId language, std::string_view jsonText) {
    impl_->addRuleJson(language, jsonText);
    return impl_->find(language) != nullptr;
}

}  // namespace npide
