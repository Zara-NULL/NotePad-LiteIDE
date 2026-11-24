// SPDX-License-Identifier: MIT
// tree-sitter incremental parsing engine (W3.1 / FR-07 / CON-07 / SB-D03).
#include "intelligence/TsEngine.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

#include "intelligence/LanguageRegistry.hpp"

#include "npide_generated_queries.hpp"

extern "C" {
TSLanguage* tree_sitter_c(void);
TSLanguage* tree_sitter_cpp(void);
TSLanguage* tree_sitter_lua(void);
TSLanguage* tree_sitter_json(void);
TSLanguage* tree_sitter_cmake(void);
TSLanguage* tree_sitter_markdown(void);
TSLanguage* tree_sitter_powershell(void);
TSLanguage* tree_sitter_batch(void);
#if defined(NPIDE_HAS_P1_GRAMMARS)
TSLanguage* tree_sitter_python(void);
TSLanguage* tree_sitter_go(void);
TSLanguage* tree_sitter_c_sharp(void);
TSLanguage* tree_sitter_bash(void);
TSLanguage* tree_sitter_rust(void);
TSLanguage* tree_sitter_javascript(void);
TSLanguage* tree_sitter_typescript(void);
TSLanguage* tree_sitter_yaml(void);
TSLanguage* tree_sitter_toml(void);
#endif
}

namespace npide {
namespace {

using Clock = std::chrono::steady_clock;

const TSLanguage* languageFor(LanguageId language) {
    switch (language) {
        case LanguageId::C:
            return tree_sitter_c();
        case LanguageId::Cpp:
            return tree_sitter_cpp();
        case LanguageId::Lua:
            return tree_sitter_lua();
        case LanguageId::Json:
        case LanguageId::Jsonc:
            return tree_sitter_json();
        case LanguageId::CMake:
            return tree_sitter_cmake();
        case LanguageId::Markdown:
            return tree_sitter_markdown();
        case LanguageId::PowerShell:
            return tree_sitter_powershell();
        case LanguageId::Batch:
            return tree_sitter_batch();
#if defined(NPIDE_HAS_P1_GRAMMARS)
        case LanguageId::Python:
            return tree_sitter_python();
        case LanguageId::Go:
            return tree_sitter_go();
        case LanguageId::CSharp:
            return tree_sitter_c_sharp();
        case LanguageId::Shell:
            return tree_sitter_bash();
        case LanguageId::Rust:
            return tree_sitter_rust();
        case LanguageId::JavaScript:
            return tree_sitter_javascript();
        case LanguageId::TypeScript:
            return tree_sitter_typescript();
        case LanguageId::Yaml:
            return tree_sitter_yaml();
        case LanguageId::Toml:
            return tree_sitter_toml();
#endif
        default:
            return nullptr;
    }
}

std::string_view querySourceView(const char* token, TsQueryKind kind) {
    if (token == nullptr) return {};
    switch (kind) {
        case TsQueryKind::Highlights:
            return queries::highlights(token);
        case TsQueryKind::Tags:
            return queries::tags(token);
        case TsQueryKind::Folds:
            return queries::folds(token);
        default:
            return {};
    }
}

// Process-wide immutable query cache (tree-sitter queries are safe to execute
// concurrently as long as every thread owns its cursor).
struct QueryCache {
    std::mutex mutex;
    std::map<std::string, TSQuery*> queries;

    TSQuery* get(const TSLanguage* language, const char* token, TsQueryKind kind) {
        if (language == nullptr || token == nullptr) return nullptr;
        std::string key(token);
        key.push_back(':');
        key.push_back(static_cast<char>('0' + static_cast<int>(kind)));
        return getCustom(language, key, querySourceView(token, kind));
    }

    // Compiles (once) an arbitrary query source under `key`.
    TSQuery* getCustom(const TSLanguage* language, std::string_view key, std::string_view source) {
        if (language == nullptr || key.empty() || source.empty()) return nullptr;
        std::lock_guard<std::mutex> lock(mutex);
        const auto found = queries.find(std::string(key));
        if (found != queries.end()) return found->second;
        TSQuery* query = nullptr;
        std::uint32_t errorOffset = 0;
        TSQueryError errorType = TSQueryErrorNone;
        query = ts_query_new(language, source.data(), static_cast<std::uint32_t>(source.size()),
                             &errorOffset, &errorType);
        queries.emplace(std::string(key), query);
        return query;
    }
};

QueryCache& queryCache() {
    static QueryCache cache;
    return cache;
}

const char* inputRead(void* payload, std::uint32_t byteIndex, TSPoint /*position*/,
                      std::uint32_t* bytesRead) {
    const auto* text = static_cast<const std::string_view*>(payload);
    if (byteIndex >= text->size()) {
        *bytesRead = 0;
        return nullptr;
    }
    *bytesRead = static_cast<std::uint32_t>(text->size() - byteIndex);
    return text->data() + byteIndex;
}

struct ParseBudgetContext {
    std::size_t* cancellationFlag = nullptr;
    Clock::time_point deadline{};
    bool hasDeadline = false;
    bool tripped = false;
    std::uint32_t callbackCount = 0;
};

// tree-sitter treats the progress callback as a *cancellation predicate*:
// returning true aborts the parse. We return true only when the frame budget
// is exceeded or the cancellation flag was raised. The monotonic clock is
// sampled every 64 callbacks: this callback runs per token, so hitting
// steady_clock() on every token measurably slows down large parses.
bool onParseProgress(TSParseState* state) {
    auto* context = static_cast<ParseBudgetContext*>(state->payload);
    if (context == nullptr) return false;
    ++context->callbackCount;
    if ((context->callbackCount & 0x3Fu) == 0 && context->hasDeadline &&
        Clock::now() >= context->deadline) {
        *context->cancellationFlag = 1;
        context->tripped = true;
        return true;
    }
    if (*context->cancellationFlag != 0) {
        context->tripped = true;
        return true;
    }
    return false;
}

std::string_view predicateText(const TSQuery* query, const TSQueryMatch& match,
                               const TSQueryPredicateStep& step, std::string_view text) {
    if (step.type == TSQueryPredicateStepTypeCapture) {
        for (std::uint16_t i = 0; i < match.capture_count; ++i) {
            if (match.captures[i].index == step.value_id) {
                return TsEngine::nodeText(match.captures[i].node, text);
            }
        }
        return {};
    }
    std::uint32_t length = 0;
    const char* value = ts_query_string_value_for_id(query, step.value_id, &length);
    if (value == nullptr) return {};
    return std::string_view(value, length);
}

const std::regex* compiledRegex(const std::string& pattern) {
    struct RegexCache {
        std::mutex mutex;
        std::map<std::string, std::unique_ptr<std::regex>> entries;
    };
    static RegexCache cache;
    std::lock_guard<std::mutex> lock(cache.mutex);
    auto found = cache.entries.find(pattern);
    if (found != cache.entries.end()) return found->second.get();
    std::unique_ptr<std::regex> compiled;
    try {
        compiled = std::make_unique<std::regex>(pattern, std::regex::ECMAScript);
    } catch (const std::regex_error&) {
        compiled.reset();
    }
    const auto inserted = cache.entries.emplace(pattern, std::move(compiled));
    return inserted.first->second.get();
}

bool matchesRegex(std::string_view value, std::string_view pattern) {
    const std::regex* regex = compiledRegex(std::string(pattern));
    if (regex == nullptr) return true;  // unsupported syntax: do not filter out
    try {
        return std::regex_search(value.begin(), value.end(), *regex);
    } catch (const std::regex_error&) {
        return true;
    }
}

// Evaluates one predicate. Returns false when the pattern match must be dropped.
bool evaluatePredicate(const TSQuery* query, const TSQueryMatch& match,
                       const std::vector<TSQueryPredicateStep>& steps, std::string_view text) {
    if (steps.empty()) return true;
    const std::string_view name = predicateText(query, match, steps[0], text);
    if (name.empty() || name.front() != '#') return true;
    const auto operand = [&](std::size_t index) -> std::string_view {
        if (index >= steps.size()) return {};
        return predicateText(query, match, steps[index], text);
    };
    if (name == "#eq?" || name == "#not-eq?") {
        const bool equal = operand(1) == operand(2);
        return name == "#eq?" ? equal : !equal;
    }
    if (name == "#match?" || name == "#not-match?") {
        const bool found = matchesRegex(operand(1), operand(2));
        return name == "#match?" ? found : !found;
    }
    if (name == "#any-of?" || name == "#not-any-of?") {
        const std::string_view value = operand(1);
        bool any = false;
        for (std::size_t i = 2; i < steps.size(); ++i) {
            if (operand(i) == value) {
                any = true;
                break;
            }
        }
        return name == "#any-of?" ? any : !any;
    }
    // #set!, #offset!, #is?, #is-not?, #lua-match?, ... are ignored (treated as
    // satisfied); the C library stores arbitrary predicates for the host.
    return true;
}

bool matchPassesPredicates(const TSQuery* query, const TSQueryMatch& match, std::string_view text) {
    std::uint32_t stepCount = 0;
    const TSQueryPredicateStep* steps = ts_query_predicates_for_pattern(query, match.pattern_index, &stepCount);
    if (steps == nullptr || stepCount == 0) return true;
    std::vector<TSQueryPredicateStep> current;
    current.reserve(stepCount);
    for (std::uint32_t i = 0; i < stepCount; ++i) {
        if (steps[i].type == TSQueryPredicateStepTypeDone) {
            if (!evaluatePredicate(query, match, current, text)) return false;
            current.clear();
        } else {
            current.push_back(steps[i]);
        }
    }
    return true;
}

std::vector<TsCaptureSpan> runQuery(const TsTree& tree, std::string_view text, LanguageId language,
                                    TsQueryKind kind, std::uint32_t startRow, std::uint32_t endRow) {
    std::vector<TsCaptureSpan> result;
    if (!tree.valid() || text.size() > 0xFFFFFFFFull) return result;
    const char* token = TsEngine::grammarToken(language);
    const TSLanguage* tsLanguage = tree.language();
    if (tsLanguage == nullptr) tsLanguage = languageFor(language);
    TSQuery* query = queryCache().get(tsLanguage, token, kind);
    if (query == nullptr) return result;

    TSQueryCursor* cursor = ts_query_cursor_new();
    if (cursor == nullptr) return result;
    ts_query_cursor_set_match_limit(cursor, 200000);
    const bool bounded = endRow != UINT32_MAX;
    if (bounded) {
        TSPoint start{startRow, 0};
        TSPoint end{endRow, 0};
        // Point range end is exclusive-ish; widen by one column but keep the row
        // range authoritative through the span filter below.
        if (endRow < UINT32_MAX - 1) end.row = endRow + 1;
        ts_query_cursor_set_point_range(cursor, start, end);
    }
    ts_query_cursor_exec(cursor, query, tree.root());
    TSQueryMatch match{};
    while (ts_query_cursor_next_match(cursor, &match)) {
        if (!matchPassesPredicates(query, match, text)) continue;
        for (std::uint16_t c = 0; c < match.capture_count; ++c) {
            const TSQueryCapture& capture = match.captures[c];
            if (ts_node_is_null(capture.node)) continue;
            const std::uint32_t nodeStartRow = ts_node_start_point(capture.node).row;
            const std::uint32_t nodeEndRow = ts_node_end_point(capture.node).row;
            if (bounded && (nodeStartRow > endRow || nodeEndRow < startRow)) continue;
            std::uint32_t nameLength = 0;
            const char* name = ts_query_capture_name_for_id(query, capture.index, &nameLength);
            if (name == nullptr) continue;
            TsCaptureSpan span;
            span.startByte = ts_node_start_byte(capture.node);
            span.endByte = ts_node_end_byte(capture.node);
            span.startRow = nodeStartRow;
            span.startColumn = ts_node_start_point(capture.node).column;
            span.endRow = nodeEndRow;
            span.endColumn = ts_node_end_point(capture.node).column;
            span.capture = std::string_view(name, nameLength);
            result.push_back(span);
        }
    }
    ts_query_cursor_delete(cursor);
    std::sort(result.begin(), result.end(), [](const TsCaptureSpan& a, const TsCaptureSpan& b) {
        if (a.startByte != b.startByte) return a.startByte < b.startByte;
        return a.endByte < b.endByte;
    });
    // De-duplicate identical (range, capture) pairs produced by overlapping
    // patterns (the C/C++ queries intentionally overlap).
    result.erase(std::unique(result.begin(), result.end(),
                             [](const TsCaptureSpan& a, const TsCaptureSpan& b) {
                                 return a.startByte == b.startByte && a.endByte == b.endByte &&
                                        a.capture == b.capture;
                             }),
                 result.end());
    return result;
}

std::vector<TsMatchSpan> runQueryMatches(const TsTree& tree, std::string_view text, LanguageId language,
                                         std::string_view cacheKey, std::string_view querySource,
                                         std::uint32_t startRow, std::uint32_t endRow) {
    std::vector<TsMatchSpan> result;
    if (!tree.valid() || text.size() > 0xFFFFFFFFull || querySource.empty()) return result;
    const TSLanguage* tsLanguage = tree.language();
    if (tsLanguage == nullptr) tsLanguage = languageFor(language);
    TSQuery* query = queryCache().getCustom(tsLanguage, cacheKey, querySource);
    if (query == nullptr) return result;

    TSQueryCursor* cursor = ts_query_cursor_new();
    if (cursor == nullptr) return result;
    ts_query_cursor_set_match_limit(cursor, 200000);
    const bool bounded = endRow != UINT32_MAX;
    if (bounded) {
        TSPoint start{startRow, 0};
        TSPoint end{endRow < UINT32_MAX - 1 ? endRow + 1 : endRow, 0};
        ts_query_cursor_set_point_range(cursor, start, end);
    }
    ts_query_cursor_exec(cursor, query, tree.root());
    TSQueryMatch match{};
    while (ts_query_cursor_next_match(cursor, &match)) {
        if (!matchPassesPredicates(query, match, text)) continue;
        TsMatchSpan group;
        group.captures.reserve(match.capture_count);
        for (std::uint16_t c = 0; c < match.capture_count; ++c) {
            const TSQueryCapture& capture = match.captures[c];
            if (ts_node_is_null(capture.node)) continue;
            const std::uint32_t nodeStartRow = ts_node_start_point(capture.node).row;
            const std::uint32_t nodeEndRow = ts_node_end_point(capture.node).row;
            if (bounded && (nodeStartRow > endRow || nodeEndRow < startRow)) continue;
            std::uint32_t nameLength = 0;
            const char* name = ts_query_capture_name_for_id(query, capture.index, &nameLength);
            if (name == nullptr) continue;
            TsCaptureSpan span;
            span.startByte = ts_node_start_byte(capture.node);
            span.endByte = ts_node_end_byte(capture.node);
            span.startRow = nodeStartRow;
            span.startColumn = ts_node_start_point(capture.node).column;
            span.endRow = nodeEndRow;
            span.endColumn = ts_node_end_point(capture.node).column;
            span.capture = std::string_view(name, nameLength);
            group.captures.push_back(span);
        }
        if (!group.captures.empty()) result.push_back(std::move(group));
    }
    ts_query_cursor_delete(cursor);
    return result;
}

}  // namespace

TsEngine::TsEngine() = default;

TsEngine::~TsEngine() {
    destroyParsers();
}

void TsEngine::destroyParsers() noexcept {
    for (auto& entry : parsers_) {
        if (entry.second != nullptr) {
            ts_parser_delete(entry.second);
            entry.second = nullptr;
        }
    }
    parsers_.clear();
}

bool TsEngine::grammarAvailable(LanguageId language) {
    const TSLanguage* grammar = languageFor(language);
    if (grammar == nullptr) return false;
    if (ts_language_abi_version(grammar) < TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION) return false;
    const char* token = grammarToken(language);
    if (token == nullptr) return false;
    // Availability is derived from the embedded generated query tables without
    // compiling any TSQuery: idle startup must not pay for query compilation
    // (R3.3 / BR-08 / DEV-02). Actual compiles happen lazily on first use.
    const std::string_view view(token);
    return !queries::highlights(view).empty() || !queries::tags(view).empty() ||
           !queries::folds(view).empty();
}

std::size_t TsEngine::compiledQueryCount() noexcept {
    QueryCache& cache = queryCache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    return cache.queries.size();
}

const char* TsEngine::grammarToken(LanguageId language) {
    return LanguageRegistry::grammarToken(language);
}

TSParser* TsEngine::parserFor(LanguageId language) {
    const int key = static_cast<int>(language);
    const auto found = parsers_.find(key);
    if (found != parsers_.end()) return found->second;
    const TSLanguage* grammar = languageFor(language);
    TSParser* parser = nullptr;
    if (grammar != nullptr) {
        parser = ts_parser_new();
        if (parser != nullptr) {
            if (!ts_parser_set_language(parser, grammar)) {
                ts_parser_delete(parser);
                parser = nullptr;
            }
        }
    }
    parsers_.emplace(key, parser);
    return parser;
}

void TsEngine::cancelCurrentParse() noexcept {
    cancellationFlag_ = 1;
}

void TsEngine::warmUp(LanguageId language, std::string_view documentPrefix) {
    if (!grammarAvailable(language)) return;
    std::string synthetic;
    if (documentPrefix.empty()) {
        // A medium-size synthetic document grows the tree-sitter subtree pool
        // / CRT arena close to the working set of a real source file.
        switch (language) {
            case LanguageId::C:
            case LanguageId::Cpp:
                synthetic.reserve(32 * 1024);
                for (int i = 0; i < 600; ++i) {
                    synthetic += "int warmup_" + std::to_string(i) + "(int value) { if (value > " +
                                 std::to_string(i) + ") { return value + 1; } return value - 1; }\n";
                }
                break;
            case LanguageId::Lua:
                synthetic.reserve(24 * 1024);
                for (int i = 0; i < 400; ++i) {
                    synthetic += "local warmup_" + std::to_string(i) + " = " + std::to_string(i) + "\n";
                    synthetic += "function warmup_fn_" + std::to_string(i) +
                                 "(value)\n    if value > " + std::to_string(i) +
                                 " then\n        return value + 1\n    end\n    return value - 1\nend\n";
                }
                break;
            case LanguageId::Json:
            case LanguageId::Jsonc:
                synthetic.reserve(16 * 1024);
                synthetic += "{\"warmup\": [";
                for (int i = 0; i < 2000; ++i) {
                    if (i != 0) synthetic.push_back(',');
                    synthetic += std::to_string(i);
                }
                synthetic += "]}\n";
                break;
            case LanguageId::CMake:
                synthetic.reserve(8 * 1024);
                for (int i = 0; i < 200; ++i) {
                    synthetic += "set(WARMUP_" + std::to_string(i) + " " + std::to_string(i) + ")\n";
                }
                break;
            case LanguageId::Markdown:
                synthetic.reserve(8 * 1024);
                for (int i = 0; i < 120; ++i) {
                    synthetic += "# warmup " + std::to_string(i) + "\n\n- item " + std::to_string(i) +
                                 " with `code` and **bold**\n\n";
                }
                break;
            case LanguageId::PowerShell:
                synthetic.reserve(8 * 1024);
                for (int i = 0; i < 200; ++i) {
                    synthetic += "$warmup_" + std::to_string(i) + " = " + std::to_string(i) +
                                 "\nWrite-Output $warmup_" + std::to_string(i) + "\n";
                }
                break;
            default:
                return;
        }
    }
    const std::string_view sample = documentPrefix.empty() ? std::string_view(synthetic) : documentPrefix;
    TsParseStats stats;
    TsTree tree = parse(sample, language, 8000.0, &stats);
    if (!tree.valid()) return;
    // Compile/prime the shared queries and predicate regex caches.
    (void)capturesAll(tree, sample, language, TsQueryKind::Highlights);
    (void)capturesAll(tree, sample, language, TsQueryKind::Tags);
    (void)capturesAll(tree, sample, language, TsQueryKind::Folds);
}

void TsEngine::editTree(TSTree* tree, const TSInputEdit& edit) noexcept {
    if (tree != nullptr) ts_tree_edit(tree, &edit);
}

TsTree TsEngine::parse(std::string_view text, LanguageId language, double budgetMs,
                       TsParseStats* stats) {
    TsParseStats local;
    TsParseStats& out = stats != nullptr ? *stats : local;
    out = TsParseStats{};
    const Clock::time_point begin = Clock::now();
    TSParser* parser = parserFor(language);
    if (parser == nullptr) {
        out.noGrammar = true;
        out.elapsedMs = 0.0;
        return TsTree{};
    }
    out.started = true;
    cancellationFlag_ = 0;
    ParseBudgetContext budget;
    budget.cancellationFlag = &cancellationFlag_;
    budget.deadline = begin + std::chrono::microseconds(static_cast<std::int64_t>(budgetMs * 1000.0));
    budget.hasDeadline = budgetMs > 0.0;
    ts_parser_set_cancellation_flag(parser, &cancellationFlag_);

    TSParseOptions options{};
    options.payload = &budget;
    options.progress_callback = &onParseProgress;

    TSInput input{};
    input.payload = &text;
    input.read = &inputRead;
    input.encoding = TSInputEncodingUTF8;
    input.decode = nullptr;

    TSTree* tree = ts_parser_parse_with_options(parser, nullptr, input, options);
    out.elapsedMs = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    if (tree == nullptr) {
        out.timedOut = budget.hasDeadline && budget.tripped;
        out.cancelled = !out.timedOut && cancellationFlag_ != 0;
        out.failed = !out.timedOut && !out.cancelled;
        return TsTree{};
    }
    return TsTree(tree);
}

TsTree TsEngine::parseIncremental(const TsTree& previous, std::string_view text, LanguageId language,
                                  double budgetMs, TsParseStats* stats) {
    TsParseStats local;
    TsParseStats& out = stats != nullptr ? *stats : local;
    out = TsParseStats{};
    const Clock::time_point begin = Clock::now();
    TSParser* parser = parserFor(language);
    if (parser == nullptr) {
        out.noGrammar = true;
        return TsTree{};
    }
    out.started = true;
    cancellationFlag_ = 0;
    ParseBudgetContext budget;
    budget.cancellationFlag = &cancellationFlag_;
    budget.deadline = begin + std::chrono::microseconds(static_cast<std::int64_t>(budgetMs * 1000.0));
    budget.hasDeadline = budgetMs > 0.0;
    ts_parser_set_cancellation_flag(parser, &cancellationFlag_);

    TSParseOptions options{};
    options.payload = &budget;
    options.progress_callback = &onParseProgress;

    TSInput input{};
    input.payload = &text;
    input.read = &inputRead;
    input.encoding = TSInputEncodingUTF8;
    input.decode = nullptr;

    TSTree* tree = ts_parser_parse_with_options(parser, previous.get(), input, options);
    out.elapsedMs = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    if (tree == nullptr) {
        out.timedOut = budget.hasDeadline && budget.tripped;
        out.cancelled = !out.timedOut && cancellationFlag_ != 0;
        out.failed = !out.timedOut && !out.cancelled;
        return TsTree{};
    }
    return TsTree(tree);
}

TsTree TsEngine::parseRange(std::string_view text, LanguageId language, const TSRange& range,
                            double budgetMs, TsParseStats* stats) {
    TsParseStats local;
    TsParseStats& out = stats != nullptr ? *stats : local;
    out = TsParseStats{};
    const Clock::time_point begin = Clock::now();
    TSParser* parser = parserFor(language);
    if (parser == nullptr) {
        out.noGrammar = true;
        return TsTree{};
    }
    if (range.start_byte > range.end_byte || range.end_byte > text.size() ||
        range.start_point.row > range.end_point.row ||
        (range.start_point.row == range.end_point.row &&
         range.start_point.column > range.end_point.column)) {
        out.failed = true;
        return TsTree{};
    }
    out.started = true;
    cancellationFlag_ = 0;
    ParseBudgetContext budget;
    budget.cancellationFlag = &cancellationFlag_;
    budget.deadline = begin + std::chrono::microseconds(static_cast<std::int64_t>(budgetMs * 1000.0));
    budget.hasDeadline = budgetMs > 0.0;
    ts_parser_set_cancellation_flag(parser, &cancellationFlag_);

    TSParseOptions options{};
    options.payload = &budget;
    options.progress_callback = &onParseProgress;

    TSInput input{};
    input.payload = &text;
    input.read = &inputRead;
    input.encoding = TSInputEncodingUTF8;
    input.decode = nullptr;

    const bool rangeApplied = ts_parser_set_included_ranges(parser, &range, 1);
    if (!rangeApplied) {
        out.failed = true;
        out.elapsedMs = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
        return TsTree{};
    }
    TSTree* tree = ts_parser_parse_with_options(parser, nullptr, input, options);
    // Always restore "parse the whole document" for later full parses.
    ts_parser_set_included_ranges(parser, nullptr, 0);
    out.elapsedMs = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    if (tree == nullptr) {
        out.timedOut = budget.hasDeadline && budget.tripped;
        out.cancelled = !out.timedOut && cancellationFlag_ != 0;
        out.failed = !out.timedOut && !out.cancelled;
        return TsTree{};
    }
    return TsTree(tree);
}

std::vector<TsCaptureSpan> TsEngine::captures(const TsTree& tree, std::string_view text,
                                              LanguageId language, TsQueryKind kind,
                                              std::uint32_t startRow, std::uint32_t endRow) const {
    return runQuery(tree, text, language, kind, startRow, endRow);
}

std::vector<TsCaptureSpan> TsEngine::capturesAll(const TsTree& tree, std::string_view text,
                                                 LanguageId language, TsQueryKind kind) const {
    return runQuery(tree, text, language, kind, 0, UINT32_MAX);
}

std::vector<TsMatchSpan> TsEngine::queryMatches(const TsTree& tree, std::string_view text,
                                                LanguageId language, std::string_view cacheKey,
                                                std::string_view querySource, std::uint32_t startRow,
                                                std::uint32_t endRow) const {
    return runQueryMatches(tree, text, language, cacheKey, querySource, startRow, endRow);
}

bool TsEngine::exceedsMaxDepth(const TsTree& tree, std::uint32_t maxDepth) {
    if (!tree.valid()) return false;
    TSTreeCursor cursor = ts_tree_cursor_new(tree.root());
    bool exceeded = false;
    std::uint64_t visited = 0;
    constexpr std::uint64_t kMaxVisited = 4'000'000;
    if (ts_tree_cursor_goto_first_child(&cursor)) {
        while (visited < kMaxVisited) {
            ++visited;
            if (ts_tree_cursor_current_depth(&cursor) >= maxDepth) {
                exceeded = true;
                break;
            }
            if (ts_tree_cursor_goto_first_child(&cursor)) continue;
            bool moved = false;
            while (ts_tree_cursor_goto_next_sibling(&cursor)) {
                moved = true;
                break;
            }
            if (moved) continue;
            // Walk back up looking for a sibling of any ancestor.
            while (true) {
                if (!ts_tree_cursor_goto_parent(&cursor)) {
                    visited = kMaxVisited;  // finished traversal
                    break;
                }
                if (ts_tree_cursor_goto_next_sibling(&cursor)) break;
            }
        }
    }
    ts_tree_cursor_delete(&cursor);
    return exceeded;
}

std::string_view TsEngine::nodeText(TSNode node, std::string_view text) noexcept {
    if (ts_node_is_null(node)) return {};
    const std::uint32_t start = ts_node_start_byte(node);
    const std::uint32_t end = ts_node_end_byte(node);
    if (start >= text.size() || end > text.size() || end < start) return {};
    return text.substr(start, end - start);
}

}  // namespace npide
