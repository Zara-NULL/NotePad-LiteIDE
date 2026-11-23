// SPDX-License-Identifier: MIT
// Find / replace engine (FR-04 / NP-06). Literal path uses a Boyer-Moore
// Horspool scan; regex path uses PCRE2 (BSD-3, vendored).

#include "editor/SearchEngine.hpp"

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "core/Encoding.hpp"
#include "core/StringUtil.hpp"
#include "core/TextCodec.hpp"
#include "platform/AtomicFileWriter.hpp"
#include "security/Limits.hpp"
#include "security/PathSanitizer.hpp"

namespace npide {
namespace {

constexpr std::size_t kNoMatch = std::string_view::npos;

bool IsWordByte(unsigned char byte) noexcept {
    return (byte >= '0' && byte <= '9') || (byte >= 'A' && byte <= 'Z') ||
           (byte >= 'a' && byte <= 'z') || byte == '_' || byte >= 0x80;
}

bool WordBoundaryOk(std::string_view text, std::size_t offset, std::size_t length) noexcept {
    if (offset > text.size() || length > text.size() - offset) return false;
    if (offset > 0 && IsWordByte(static_cast<unsigned char>(text[offset - 1]))) return false;
    const std::size_t end = offset + length;
    if (end < text.size() && IsWordByte(static_cast<unsigned char>(text[end]))) return false;
    return true;
}

unsigned char FoldAscii(unsigned char byte) noexcept {
    if (byte >= 'A' && byte <= 'Z') return static_cast<unsigned char>(byte + ('a' - 'A'));
    return byte;
}

bool IsUpperAscii(unsigned char byte) noexcept { return byte >= 'A' && byte <= 'Z'; }
bool IsLowerAscii(unsigned char byte) noexcept { return byte >= 'a' && byte <= 'z'; }

enum class CaseShape { Unknown, AllUpper, AllLower, Capitalized };

CaseShape DetectCaseShape(std::string_view matched) {
    bool hasLetter = false;
    bool allUpper = true;
    bool allLower = true;
    bool firstIsUpper = false;
    bool firstSeen = false;
    bool restLower = true;
    for (const char raw : matched) {
        const auto byte = static_cast<unsigned char>(raw);
        if (!IsUpperAscii(byte) && !IsLowerAscii(byte)) continue;
        hasLetter = true;
        if (!firstSeen) {
            firstSeen = true;
            firstIsUpper = IsUpperAscii(byte);
        } else if (!IsLowerAscii(byte)) {
            restLower = false;
        }
        if (!IsUpperAscii(byte)) allUpper = false;
        if (!IsLowerAscii(byte)) allLower = false;
    }
    if (!hasLetter) return CaseShape::Unknown;
    if (allUpper) return CaseShape::AllUpper;
    if (allLower) return CaseShape::AllLower;
    if (firstIsUpper && restLower) return CaseShape::Capitalized;
    return CaseShape::Unknown;
}

std::string ApplyCaseShape(std::string text, CaseShape shape) {
    switch (shape) {
        case CaseShape::AllUpper:
            return str::ToUpperAscii(text);
        case CaseShape::AllLower:
            return str::ToLowerAscii(text);
        case CaseShape::Capitalized: {
            const std::string lowered = str::ToLowerAscii(text);
            std::string result = lowered;
            if (!result.empty() && result[0] >= 'a' && result[0] <= 'z') {
                result[0] = static_cast<char>(result[0] - ('a' - 'A'));
            }
            return result;
        }
        case CaseShape::Unknown:
        default:
            return text;
    }
}

// Tracks line/column while walking a buffer in ascending offset order.
class LineTracker {
public:
    explicit LineTracker(std::string_view text) : text_(text) {}

    Position PositionAt(std::size_t offset) {
        offset = std::min(offset, text_.size());
        if (offset < cursor_) {
            cursor_ = 0;
            line_ = 0;
            lineStart_ = 0;
        }
        while (cursor_ < offset) {
            const char c = text_[cursor_];
            if (c == '\r') {
                if (cursor_ + 1 < text_.size() && text_[cursor_ + 1] == '\n') ++cursor_;
                ++line_;
                ++cursor_;
                lineStart_ = cursor_;
            } else if (c == '\n') {
                ++line_;
                ++cursor_;
                lineStart_ = cursor_;
            } else {
                ++cursor_;
            }
        }
        return Position{line_, offset - lineStart_};
    }

    std::string LineTextAt(std::size_t offset) const {
        const std::size_t start = LineStartOf(offset);
        std::size_t end = start;
        while (end < text_.size() && text_[end] != '\r' && text_[end] != '\n') ++end;
        return std::string(text_.substr(start, end - start));
    }

private:
    std::size_t LineStartOf(std::size_t offset) const {
        std::size_t position = std::min(offset, text_.size());
        while (position > 0 && text_[position - 1] != '\n' && text_[position - 1] != '\r') {
            --position;
        }
        return position;
    }

    std::string_view text_;
    std::size_t cursor_ = 0;
    std::size_t line_ = 0;
    std::size_t lineStart_ = 0;
};

}  // namespace

// ===========================================================================
// SearchEngine::Impl
// ===========================================================================

namespace {

// RAII PCRE2 match context carrying the ReDoS resource budget (VULN-04/SR-04).
// A fresh context is created per search call because the same SearchEngine is
// shared by the workspace search worker threads.
struct MatchContextGuard {
    pcre2_match_context* context = nullptr;

    MatchContextGuard() {
        context = pcre2_match_context_create(nullptr);
        if (context != nullptr) {
            pcre2_set_match_limit(context, 100000);   // backtracking step budget
            pcre2_set_depth_limit(context, 1024);     // nested call depth budget
            pcre2_set_heap_limit(context, 16384);     // 16 MB heap budget (KB units)
        }
    }
    ~MatchContextGuard() {
        if (context != nullptr) pcre2_match_context_free(context);
    }
    MatchContextGuard(const MatchContextGuard&) = delete;
    MatchContextGuard& operator=(const MatchContextGuard&) = delete;

    bool valid() const { return context != nullptr; }
};

// User-facing English/Chinese message for the three PCRE2 resource errors.
constexpr char kBacktrackGuardMessage[] =
    "正则表达式复杂度过高，已触发防回溯保护（PCRE2 match/depth/heap limit）";

bool IsPcre2BudgetError(int code) noexcept {
    return code == PCRE2_ERROR_MATCHLIMIT || code == PCRE2_ERROR_DEPTHLIMIT ||
           code == PCRE2_ERROR_HEAPLIMIT;
}

}  // namespace

struct SearchEngine::Impl {
    std::string pattern;
    SearchOptions options;
    bool hasPattern = false;
    std::string error;

    // Last-operation error, kept thread-safe because WorkspaceSearcher shares
    // one engine across the thread pool (VULN-04 / SR-04 diagnostics).
    mutable std::mutex errorMutex;
    mutable std::string lastError;

    void clearLastError() const {
        std::lock_guard<std::mutex> lock(errorMutex);
        lastError.clear();
    }
    void setLastError(std::string message) const {
        std::lock_guard<std::mutex> lock(errorMutex);
        lastError = std::move(message);
    }
    std::string getLastError() const {
        std::lock_guard<std::mutex> lock(errorMutex);
        return lastError;
    }

    pcre2_code* code = nullptr;
    std::vector<unsigned char> foldedPattern;
    std::array<std::size_t, 256> bmhShift{};

    ~Impl() {
        if (code != nullptr) {
            pcre2_code_free(code);
            code = nullptr;
        }
    }

    void clearCompiled() {
        if (code != nullptr) {
            pcre2_code_free(code);
            code = nullptr;
        }
        foldedPattern.clear();
        hasPattern = false;
    }

    void buildLiteral() {
        foldedPattern.resize(pattern.size());
        for (std::size_t i = 0; i < pattern.size(); ++i) {
            foldedPattern[i] = FoldAscii(static_cast<unsigned char>(pattern[i]));
        }
        const std::size_t length = foldedPattern.size();
        bmhShift.fill(length);
        if (length > 1) {
            for (std::size_t i = 0; i + 1 < length; ++i) {
                bmhShift[foldedPattern[i]] = length - 1 - i;
            }
        }
    }

    // Boyer-Moore-Horspool: returns the first match at or after `from`.
    std::size_t findLiteral(std::string_view text, std::size_t from) const {
        const std::size_t length = foldedPattern.size();
        if (length == 0 || text.size() < length || from > text.size() - length) return kNoMatch;
        const bool caseSensitive = options.caseSensitive;
        std::size_t position = from;
        while (position + length <= text.size()) {
            std::size_t index = length - 1;
            while (true) {
                const auto haystack = static_cast<unsigned char>(text[position + index]);
                const unsigned char needle = foldedPattern[index];
                const unsigned char comparable = caseSensitive ? haystack : FoldAscii(haystack);
                if (comparable != needle) break;
                if (index == 0) return position;
                --index;
            }
            const auto last = static_cast<unsigned char>(text[position + length - 1]);
            const unsigned char key = caseSensitive ? last : FoldAscii(last);
            position += std::max<std::size_t>(1, bmhShift[key]);
        }
        return kNoMatch;
    }

    std::vector<SearchMatch> findAllLiteral(std::string_view text, std::size_t maxResults) const {
        std::vector<SearchMatch> matches;
        const std::size_t length = foldedPattern.size();
        if (length == 0 || maxResults == 0) return matches;
        LineTracker tracker(text);
        std::size_t searchFrom = 0;
        while (matches.size() < maxResults) {
            const std::size_t found = findLiteral(text, searchFrom);
            if (found == kNoMatch) break;
            if (options.wholeWord && !WordBoundaryOk(text, found, length)) {
                searchFrom = found + 1;
                continue;
            }
            SearchMatch match;
            match.offset = found;
            match.length = length;
            match.position = tracker.PositionAt(found);
            match.lineText = tracker.LineTextAt(found);
            matches.push_back(std::move(match));
            searchFrom = found + length;
        }
        return matches;
    }

    std::vector<SearchMatch> findAllRegex(std::string_view text, std::size_t maxResults) const {
        std::vector<SearchMatch> matches;
        if (code == nullptr || maxResults == 0) return matches;
        const bool validUtf8 = Utf8IsValid(text);
        if (!validUtf8) return matches;  // PCRE2_UTF requires well-formed subject
        const uint32_t matchFlags = PCRE2_NO_UTF_CHECK;

        pcre2_match_data* matchData = pcre2_match_data_create_from_pattern(code, nullptr);
        if (matchData == nullptr) {
            setLastError("无法分配正则匹配数据");
            return matches;
        }
        MatchContextGuard matchContext;
        if (!matchContext.valid()) {
            pcre2_match_data_free(matchData);
            setLastError("无法创建正则表达式匹配上下文");
            return matches;
        }
        LineTracker tracker(text);
        PCRE2_SIZE startOffset = 0;
        while (matches.size() < maxResults && startOffset <= text.size()) {
            const int result =
                pcre2_match(code, reinterpret_cast<PCRE2_SPTR>(text.data()), text.size(),
                            startOffset, matchFlags, matchData, matchContext.context);
            if (IsPcre2BudgetError(result)) {
                // ReDoS guard tripped: stop immediately, keep what we have and
                // surface a readable reason to the caller.
                setLastError(kBacktrackGuardMessage);
                break;
            }
            if (result < 0) break;  // NOMATCH or a match error: no more matches
            PCRE2_SIZE* ovector = pcre2_get_ovector_pointer(matchData);
            const std::size_t begin = ovector[0];
            const std::size_t end = ovector[1];
            if (options.wholeWord && !WordBoundaryOk(text, begin, end - begin)) {
                startOffset = begin + 1;
                continue;
            }
            SearchMatch match;
            match.offset = begin;
            match.length = end - begin;
            match.position = tracker.PositionAt(begin);
            match.lineText = tracker.LineTextAt(begin);
            matches.push_back(std::move(match));
            startOffset = end > begin ? end : begin + 1;
        }
        pcre2_match_data_free(matchData);
        return matches;
    }
};

// ===========================================================================
// SearchEngine
// ===========================================================================

SearchEngine::SearchEngine() : impl_(std::make_unique<Impl>()) {}

SearchEngine::~SearchEngine() = default;

bool SearchEngine::setPattern(std::string_view pattern, const SearchOptions& options,
                              std::string* error) {
    if (error != nullptr) error->clear();
    Impl& state = *impl_;
    state.clearCompiled();
    state.pattern.assign(pattern);
    state.options = options;
    state.error.clear();

    if (pattern.empty()) {
        // Empty pattern clears the engine; this is not an error.
        return true;
    }

    if (!options.regex) {
        state.buildLiteral();
        state.hasPattern = true;
        return true;
    }

    int errorCode = 0;
    PCRE2_SIZE errorOffset = 0;
    uint32_t flags = PCRE2_UTF | PCRE2_UCP | PCRE2_MULTILINE;
    if (!options.caseSensitive) flags |= PCRE2_CASELESS;
    pcre2_code* code = pcre2_compile(reinterpret_cast<PCRE2_SPTR>(state.pattern.data()),
                                     state.pattern.size(), flags, &errorCode, &errorOffset, nullptr);
    if (code == nullptr) {
        std::array<PCRE2_UCHAR, 256> buffer{};
        const int messageLength =
            pcre2_get_error_message(errorCode, buffer.data(), buffer.size());
        std::string message = "invalid regular expression";
        if (messageLength > 0) {
            message.assign(reinterpret_cast<const char*>(buffer.data()),
                           static_cast<std::size_t>(messageLength));
        }
        state.error = "regex error at offset " + std::to_string(errorOffset) + ": " + message;
        if (error != nullptr) *error = state.error;
        return false;
    }
    state.code = code;
    state.hasPattern = true;
    return true;
}

bool SearchEngine::hasPattern() const { return impl_->hasPattern; }

std::string SearchEngine::pattern() const { return impl_->pattern; }

const SearchOptions& SearchEngine::options() const { return impl_->options; }

std::vector<SearchMatch> SearchEngine::findAll(std::string_view text,
                                               std::size_t maxResults) const {
    const Impl& state = *impl_;
    state.clearLastError();
    if (!state.hasPattern || text.empty() || maxResults == 0) return {};
    if (state.options.regex) return state.findAllRegex(text, maxResults);
    return state.findAllLiteral(text, maxResults);
}

std::string SearchEngine::lastError() const { return impl_->getLastError(); }

std::optional<SearchMatch> SearchEngine::findNext(std::string_view text, Size fromOffset,
                                                  bool forward, bool wrap) const {
    const Impl& state = *impl_;
    state.clearLastError();
    if (!state.hasPattern || text.empty()) return std::nullopt;
    const std::size_t clamped = std::min(fromOffset, text.size());

    if (forward) {
        if (state.options.regex) {
            if (!Utf8IsValid(text)) return std::nullopt;
            pcre2_match_data* matchData = pcre2_match_data_create_from_pattern(state.code, nullptr);
            if (matchData == nullptr) {
                state.setLastError("无法分配正则匹配数据");
                return std::nullopt;
            }
            MatchContextGuard matchContext;
            if (!matchContext.valid()) {
                pcre2_match_data_free(matchData);
                state.setLastError("无法创建正则表达式匹配上下文");
                return std::nullopt;
            }
            std::optional<SearchMatch> found;
            PCRE2_SIZE startOffset = clamped;
            LineTracker tracker(text);
            while (startOffset <= text.size()) {
                const int result =
                    pcre2_match(state.code, reinterpret_cast<PCRE2_SPTR>(text.data()), text.size(),
                                startOffset, PCRE2_NO_UTF_CHECK, matchData, matchContext.context);
                if (IsPcre2BudgetError(result)) {
                    state.setLastError(kBacktrackGuardMessage);
                    break;
                }
                if (result < 0) break;
                PCRE2_SIZE* ovector = pcre2_get_ovector_pointer(matchData);
                const std::size_t begin = ovector[0];
                const std::size_t end = ovector[1];
                if (state.options.wholeWord && !WordBoundaryOk(text, begin, end - begin)) {
                    startOffset = begin + 1;
                    continue;
                }
                SearchMatch match;
                match.offset = begin;
                match.length = end - begin;
                match.position = tracker.PositionAt(begin);
                match.lineText = tracker.LineTextAt(begin);
                found = std::move(match);
                break;
            }
            pcre2_match_data_free(matchData);
            if (!found && state.getLastError().empty() && wrap && clamped > 0) {
                return findNext(text, 0, true, false);
            }
            return found;
        }

        // Literal forward scan.
        LineTracker tracker(text);
        std::size_t searchFrom = clamped;
        while (searchFrom <= text.size()) {
            const std::size_t found = state.findLiteral(text, searchFrom);
            if (found == kNoMatch) break;
            if (state.options.wholeWord &&
                !WordBoundaryOk(text, found, state.foldedPattern.size())) {
                searchFrom = found + 1;
                continue;
            }
            SearchMatch match;
            match.offset = found;
            match.length = state.foldedPattern.size();
            match.position = tracker.PositionAt(found);
            match.lineText = tracker.LineTextAt(found);
            return match;
        }
        if (wrap && clamped > 0) return findNext(text, 0, true, false);
        return std::nullopt;
    }

    // Backward: scan everything up to the caret and keep the last match.
    const std::vector<SearchMatch> matches = findAll(text, limits::kSearchMaxResults);
    std::optional<SearchMatch> best;
    for (const SearchMatch& match : matches) {
        if (match.offset >= clamped) break;
        best = match;
    }
    if (best) return best;
    if (wrap && !matches.empty()) {
        // Wrap to the last match; skip a match sitting exactly at the caret.
        std::size_t index = matches.size();
        while (index > 0) {
            --index;
            if (matches[index].offset != clamped) return matches[index];
        }
    }
    return std::nullopt;
}

std::string SearchEngine::replaceAll(std::string_view text, std::string_view replacement,
                                     bool preserveCase, std::string* error) const {
    if (error != nullptr) error->clear();
    const Impl& state = *impl_;
    state.clearLastError();
    if (!state.hasPattern) {
        if (error != nullptr) *error = "no search pattern configured";
        return std::string(text);
    }
    if (replacement.size() > kMaxReplacementBytes) {
        if (error != nullptr) *error = "replacement text exceeds the maximum size";
        return std::string(text);
    }
    if (text.empty()) return std::string(text);

    std::string output;
    output.reserve(text.size() + replacement.size());

    if (!state.options.regex) {
        const std::size_t length = state.foldedPattern.size();
        std::size_t cursor = 0;
        std::size_t searchFrom = 0;
        while (searchFrom <= text.size()) {
            const std::size_t found = state.findLiteral(text, searchFrom);
            if (found == kNoMatch) break;
            if (state.options.wholeWord && !WordBoundaryOk(text, found, length)) {
                searchFrom = found + 1;
                continue;
            }
            output.append(text.substr(cursor, found - cursor));
            std::string piece(replacement);
            if (preserveCase) {
                piece = ApplyCaseShape(std::move(piece),
                                       DetectCaseShape(text.substr(found, length)));
            }
            if (piece.size() > kMaxReplacementBytes) {
                if (error != nullptr) *error = "expanded replacement exceeds the maximum size";
                return std::string(text);
            }
            output.append(piece);
            cursor = found + length;
            searchFrom = cursor;
        }
        output.append(text.substr(cursor));
        return output;
    }

    // ---- regex replace with $1/${name}/\1 backreferences -----------------
    if (!Utf8IsValid(text)) {
        if (error != nullptr) *error = "subject text is not valid UTF-8 for a regex replace";
        return std::string(text);
    }
    pcre2_match_data* matchData = pcre2_match_data_create_from_pattern(state.code, nullptr);
    if (matchData == nullptr) {
        if (error != nullptr) *error = "cannot allocate regex match data";
        return std::string(text);
    }
    MatchContextGuard matchContext;
    if (!matchContext.valid()) {
        pcre2_match_data_free(matchData);
        state.setLastError("无法创建正则表达式匹配上下文");
        if (error != nullptr) *error = state.getLastError();
        return std::string(text);
    }

    const auto expand = [&](std::size_t begin, std::size_t end, std::size_t* outLength) {
        const PCRE2_SIZE* ovector = pcre2_get_ovector_pointer(matchData);
        const std::size_t captureCount = pcre2_get_ovector_count(matchData);
        (void)begin;
        (void)end;
        std::string expanded;
        expanded.reserve(replacement.size());
        for (std::size_t i = 0; i < replacement.size(); ++i) {
            const char c = replacement[i];
            bool handled = false;
            if ((c == '$' || c == '\\') && i + 1 < replacement.size()) {
                const char next = replacement[i + 1];
                if (c == '$' && next == '$') {
                    expanded.push_back('$');
                    ++i;
                    handled = true;
                } else if (next >= '0' && next <= '9') {
                    std::size_t group = 0;
                    std::size_t consumed = 0;
                    while (i + 1 + consumed < replacement.size() && consumed < 2 &&
                           replacement[i + 1 + consumed] >= '0' &&
                           replacement[i + 1 + consumed] <= '9') {
                        group = group * 10 +
                                static_cast<std::size_t>(replacement[i + 1 + consumed] - '0');
                        ++consumed;
                    }
                    if (group < captureCount && ovector[2 * group] != PCRE2_UNSET) {
                        expanded.append(text.substr(ovector[2 * group],
                                                    ovector[2 * group + 1] - ovector[2 * group]));
                    }
                    i += consumed;
                    handled = true;
                } else if (c == '$' && next == '{') {
                    const std::size_t close = replacement.find('}', i + 2);
                    if (close != std::string_view::npos) {
                        const std::string name(replacement.substr(i + 2, close - i - 2));
                        int group = -1;
                        if (!name.empty() && name.front() >= '0' && name.front() <= '9') {
                            group = std::atoi(name.c_str());
                        } else if (state.code != nullptr) {
                            group = pcre2_substring_number_from_name(
                                state.code, reinterpret_cast<PCRE2_SPTR>(name.c_str()));
                        }
                        if (group >= 0 && static_cast<std::size_t>(group) < captureCount &&
                            ovector[2 * group] != PCRE2_UNSET) {
                            expanded.append(
                                text.substr(ovector[2 * group],
                                            ovector[2 * group + 1] - ovector[2 * group]));
                        }
                        i = close;
                        handled = true;
                    }
                }
            }
            if (!handled) expanded.push_back(c);
        }
        if (outLength != nullptr) *outLength = expanded.size();
        return expanded;
    };

    std::size_t cursor = 0;
    PCRE2_SIZE startOffset = 0;
    while (startOffset <= text.size()) {
        const int result =
            pcre2_match(state.code, reinterpret_cast<PCRE2_SPTR>(text.data()), text.size(),
                        startOffset, PCRE2_NO_UTF_CHECK, matchData, matchContext.context);
        if (IsPcre2BudgetError(result)) {
            // ReDoS guard tripped: abort the replace and tell the caller why.
            pcre2_match_data_free(matchData);
            state.setLastError(kBacktrackGuardMessage);
            if (error != nullptr) *error = kBacktrackGuardMessage;
            return std::string(text);
        }
        if (result < 0) break;
        const PCRE2_SIZE* ovector = pcre2_get_ovector_pointer(matchData);
        const std::size_t begin = ovector[0];
        const std::size_t end = ovector[1];
        if (state.options.wholeWord && !WordBoundaryOk(text, begin, end - begin)) {
            startOffset = begin + 1;
            continue;
        }
        std::size_t expandedLength = 0;
        std::string piece = expand(begin, end, &expandedLength);
        if (expandedLength > kMaxReplacementBytes) {
            pcre2_match_data_free(matchData);
            if (error != nullptr) *error = "expanded replacement exceeds the maximum size";
            return std::string(text);
        }
        if (preserveCase) {
            piece = ApplyCaseShape(std::move(piece), DetectCaseShape(text.substr(begin, end - begin)));
        }
        output.append(text.substr(cursor, begin - cursor));
        output.append(piece);
        cursor = end;
        startOffset = end > begin ? end : begin + 1;
    }
    pcre2_match_data_free(matchData);
    output.append(text.substr(cursor));
    return output;
}

// ===========================================================================
// WorkspaceSearcher
// ===========================================================================

namespace {

struct WorkspaceSearchState {
    std::atomic<bool> running{false};
    std::mutex mutex;
    std::uint64_t generation = 0;
    std::uint64_t cancelledGeneration = 0;
};

bool IsActive(WorkspaceSearchState& state, std::uint64_t generation) {
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.generation == generation && state.cancelledGeneration < generation;
}

std::vector<std::string> EnumerateWorkspaceFiles(const std::filesystem::path& root,
                                                 WorkspaceSearchState& state,
                                                 std::uint64_t generation) {
    std::vector<std::string> files;
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec) || ec) return files;

    PathSanitizer::CycleGuard cycleGuard;
    cycleGuard.visit(root);

    std::filesystem::recursive_directory_iterator iterator(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    if (ec) return files;
    const std::filesystem::recursive_directory_iterator end;
    while (iterator != end && files.size() < limits::kWorkspaceSearchMaxFiles) {
        if (!IsActive(state, generation)) break;
        ec.clear();
        const std::filesystem::directory_entry& entry = *iterator;
        if (entry.is_directory(ec)) {
            const std::string name = WideToUtf8(entry.path().filename().native());
            if (PathSanitizer::isBlacklistedDirectory(name)) {
                iterator.disable_recursion_pending();
            } else if (!cycleGuard.visit(entry.path())) {
                iterator.disable_recursion_pending();
            }
        } else if (entry.is_regular_file(ec) && !ec) {
            std::uintmax_t size = entry.file_size(ec);
            if (!ec && size <= limits::kWorkspaceSearchMaxFileBytes) {
                files.push_back(WideToUtf8(entry.path().native()));
            }
        }
        iterator.increment(ec);
        if (ec) {
            ec.clear();
            break;
        }
    }
    return files;
}

std::optional<WorkspaceSearchResult> SearchOneFile(const SearchEngine& engine,
                                                   const std::string& filePath,
                                                   std::size_t maxResultsPerFile,
                                                   bool includeEmpty) {
    std::string bytes;
    std::string readError;
    if (!readAllBytes(std::filesystem::path(Utf8ToWide(filePath)), &bytes, &readError,
                      limits::kWorkspaceSearchMaxFileBytes)) {
        return std::nullopt;
    }
    if (LooksBinary(bytes)) return std::nullopt;  // SB-I03: never search binaries

    DecodeResult decoded = DecodeToUtf8(bytes);
    if (!decoded.ok) return std::nullopt;

    WorkspaceSearchResult result;
    result.filePath = filePath;
    std::vector<SearchMatch> matches = engine.findAll(decoded.utf8, maxResultsPerFile + 1);
    if (matches.size() > maxResultsPerFile) {
        matches.resize(maxResultsPerFile);
        result.truncated = true;
    }
    if (matches.empty() && !includeEmpty) return std::nullopt;
    result.matches = std::move(matches);
    return result;
}

}  // namespace

struct WorkspaceSearcher::Impl {
    explicit Impl(ThreadPool& threadPool)
        : pool(threadPool), state(std::make_shared<WorkspaceSearchState>()) {}

    ThreadPool& pool;
    std::shared_ptr<WorkspaceSearchState> state;
};

WorkspaceSearcher::WorkspaceSearcher(ThreadPool& pool) : impl_(std::make_unique<Impl>(pool)) {}

WorkspaceSearcher::~WorkspaceSearcher() {
    if (impl_) {
        std::lock_guard<std::mutex> lock(impl_->state->mutex);
        ++impl_->state->generation;
        impl_->state->running = false;
    }
}

void WorkspaceSearcher::start(const std::filesystem::path& root, std::string_view pattern,
                              const SearchOptions& options, ProgressCallback onProgress,
                              FinishedCallback onFinished) {
    std::shared_ptr<WorkspaceSearchState> state = impl_->state;
    std::uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        ++state->generation;
        generation = state->generation;
        state->running = true;
    }

    // Compile the pattern synchronously so an invalid regex never reaches the
    // worker threads.
    auto engine = std::make_shared<SearchEngine>();
    std::string compileError;
    if (!engine->setPattern(pattern, options, &compileError)) {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->running = false;
        }
        if (onFinished) onFinished(false, 0);
        return;
    }

    auto progress = std::make_shared<ProgressCallback>(std::move(onProgress));
    auto finished = std::make_shared<FinishedCallback>(std::move(onFinished));
    auto fileCount = std::make_shared<std::atomic<std::size_t>>(0);
    auto finishedOnce = std::make_shared<std::atomic<bool>>(false);
    const std::filesystem::path rootCopy = root;

    const auto finish = [state, generation, finished, fileCount, finishedOnce]() {
        bool expected = false;
        if (!finishedOnce->compare_exchange_strong(expected, true)) return;
        bool cancelled = false;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            cancelled = state->cancelledGeneration >= generation;
            if (state->generation == generation) state->running = false;
        }
        if (static_cast<bool>(*finished)) (*finished)(cancelled, fileCount->load());
    };

    impl_->pool.post([state, generation, engine, rootCopy, progress, finish, fileCount,
                      poolPtr = &impl_->pool]() {
        std::vector<std::string> files = EnumerateWorkspaceFiles(rootCopy, *state, generation);
        fileCount->store(files.size());
        if (files.empty() || !IsActive(*state, generation)) {
            finish();
            return;
        }
        auto remaining = std::make_shared<std::atomic<std::size_t>>(files.size());
        for (const std::string& file : files) {
            poolPtr->post([state, generation, engine, file, progress, finish, remaining]() {
                if (IsActive(*state, generation)) {
                    const auto result = SearchOneFile(*engine, file, 200, false);
                    if (result && IsActive(*state, generation) &&
                        static_cast<bool>(*progress)) {
                        (*progress)(*result);
                    }
                }
                if (remaining->fetch_sub(1) == 1) finish();
            });
        }
    });
}

void WorkspaceSearcher::cancel() {
    std::lock_guard<std::mutex> lock(impl_->state->mutex);
    impl_->state->cancelledGeneration = impl_->state->generation;
    impl_->state->running = false;
}

bool WorkspaceSearcher::running() const {
    std::lock_guard<std::mutex> lock(impl_->state->mutex);
    return impl_->state->running.load();
}

std::vector<WorkspaceSearchResult> WorkspaceSearcher::searchSync(
    const std::filesystem::path& root, std::string_view pattern, const SearchOptions& options,
    std::size_t maxResultsPerFile) {
    std::vector<WorkspaceSearchResult> results;
    SearchEngine engine;
    std::string error;
    if (!engine.setPattern(pattern, options, &error)) return results;

    WorkspaceSearchState state;
    state.generation = 1;
    std::vector<std::string> files = EnumerateWorkspaceFiles(root, state, 1);
    for (const std::string& file : files) {
        if (const auto result = SearchOneFile(engine, file, maxResultsPerFile, false)) {
            results.push_back(*result);
        }
    }
    std::sort(results.begin(), results.end(),
              [](const WorkspaceSearchResult& a, const WorkspaceSearchResult& b) {
                  return a.filePath < b.filePath;
              });
    return results;
}

}  // namespace npide
