// SPDX-License-Identifier: MIT
// Find / replace engine (FR-04 / NP-06). Literal path uses a Boyer-Moore
// Horspool scan; regex path uses PCRE2 (BSD-3) when available.
#pragma once

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/ThreadPool.hpp"
#include "core/Types.hpp"

namespace npide {

struct SearchOptions {
    bool caseSensitive = false;
    bool wholeWord = false;
    bool regex = false;
    bool preserveCase = false;  // replacement keeps the match's case pattern
};

struct SearchMatch {
    Size offset = 0;
    Size length = 0;
    Position position;  // line/column of the match start
    Utf8String lineText;
};

struct WorkspaceSearchResult {
    std::string filePath;
    std::vector<SearchMatch> matches;
    bool truncated = false;
};

class SearchEngine {
public:
    SearchEngine();
    ~SearchEngine();
    SearchEngine(const SearchEngine&) = delete;
    SearchEngine& operator=(const SearchEngine&) = delete;

    // Compiles/prepares the pattern. Empty pattern clears the engine.
    bool setPattern(std::string_view pattern, const SearchOptions& options,
                    std::string* error = nullptr);
    bool hasPattern() const;
    std::string pattern() const;
    const SearchOptions& options() const;

    // All matches in `text` (bounded by limits::kSearchMaxResults).
    std::vector<SearchMatch> findAll(std::string_view text,
                                     std::size_t maxResults = 20000) const;

    // Next / previous match relative to `fromOffset` (wrap optional).
    std::optional<SearchMatch> findNext(std::string_view text, Size fromOffset,
                                        bool forward, bool wrap) const;

    // Regex/literal replace over the whole buffer. When preserveCase is set the
    // replacement casing follows the first matched character.
    std::string replaceAll(std::string_view text, std::string_view replacement,
                           bool preserveCase, std::string* error = nullptr) const;

    // Human-readable error of the most recent findAll/findNext/replaceAll
    // (empty when the operation completed normally). Set when the PCRE2
    // backtracking/depth/heap budget trips (VULN-04 / SR-04). Added in v1.0.1.
    std::string lastError() const;

    // Maximum replacement text length accepted for a single match.
    static constexpr std::size_t kMaxReplacementBytes = 1u << 20;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Multi-threaded workspace search (Ctrl+Shift+F): skips binaries, blacklisted
// directories, oversized files and symlink loops (SB-I03).
class WorkspaceSearcher {
public:
    using ProgressCallback = std::function<void(const WorkspaceSearchResult&)>;
    using FinishedCallback = std::function<void(bool cancelled, std::size_t fileCount)>;

    explicit WorkspaceSearcher(ThreadPool& pool);
    ~WorkspaceSearcher();

    // Starts an async search; cancels any previous run.
    void start(const std::filesystem::path& root, std::string_view pattern,
               const SearchOptions& options, ProgressCallback onProgress,
               FinishedCallback onFinished);
    void cancel();
    bool running() const;

    // Synchronous helper used by tests.
    static std::vector<WorkspaceSearchResult> searchSync(
        const std::filesystem::path& root, std::string_view pattern,
        const SearchOptions& options, std::size_t maxResultsPerFile = 200);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace npide
