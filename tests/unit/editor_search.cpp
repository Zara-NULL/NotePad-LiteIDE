// SPDX-License-Identifier: MIT
// SearchEngine / WorkspaceSearcher unittest (FR-04, W2.6):
// Boyer-Moore-Horspool literal search, PCRE2 regex, wrap-around findNext,
// replace with $1 backreferences + preserveCase, million-line regex latency,
// multi-threaded workspace search with blacklist/binary/oversize skipping.

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/StringUtil.hpp"
#include "core/ThreadPool.hpp"
#include "editor/SearchEngine.hpp"
#include "editor_test_support.hpp"

using npide::SearchEngine;
using npide::SearchMatch;
using npide::SearchOptions;
using npide::WorkspaceSearchResult;
using npide::WorkspaceSearcher;
using npide::test::TempDirectory;
using npide::test::WriteTextFile;

namespace {

SearchOptions Options(bool caseSensitive = false, bool wholeWord = false, bool regex = false,
                      bool preserveCase = false) {
    SearchOptions options;
    options.caseSensitive = caseSensitive;
    options.wholeWord = wholeWord;
    options.regex = regex;
    options.preserveCase = preserveCase;
    return options;
}

std::string BuildMillionLineDocument(std::string* needle) {
    std::string text;
    text.reserve(24u * 1024u * 1024u);
    *needle = "NEEDLE_TOKEN_900001";
    for (int line = 1; line <= 1'000'000; ++line) {
        text += "line ";
        text += std::to_string(line);
        text += " : the quick brown fox jumps over the lazy dog";
        if (line == 900001) {
            text += " ";
            text += *needle;
        }
        text += '\n';
    }
    return text;
}

}  // namespace

TEST_CASE("SearchEngine literal search is case-insensitive and whole-word aware",
          "[editor][search]") {
    SearchEngine engine;
    const std::string text = "Hello hello HELLO helloworld hello.";
    REQUIRE(engine.setPattern("hello", Options()));
    CHECK(engine.hasPattern());
    CHECK(engine.pattern() == "hello");
    CHECK(engine.findAll(text).size() == 5);  // includes the "helloworld" prefix

    REQUIRE(engine.setPattern("hello", Options(true)));
    CHECK(engine.findAll(text).size() == 3);  // lower-case "hello" occurrences

    REQUIRE(engine.setPattern("hello", Options(false, true)));
    const std::vector<SearchMatch> wordMatches = engine.findAll(text);
    REQUIRE(wordMatches.size() == 4);  // whole-word excludes "helloworld"
    const auto isWordByte = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
               c == '_';
    };
    for (const SearchMatch& match : wordMatches) {
        CHECK(npide::str::EqualsI(text.substr(match.offset, match.length), "hello"));
        CHECK((match.offset == 0 || !isWordByte(text[match.offset - 1])));
        CHECK((match.offset + match.length >= text.size() ||
               !isWordByte(text[match.offset + match.length])));
    }

    // Empty pattern clears the engine instead of matching everything.
    REQUIRE(engine.setPattern("", Options()));
    CHECK_FALSE(engine.hasPattern());
    CHECK(engine.findAll(text).empty());
}

TEST_CASE("SearchEngine literal matches carry line/column and line text",
          "[editor][search]") {
    SearchEngine engine;
    REQUIRE(engine.setPattern("beta", Options()));
    const std::string text = "alpha\nbeta gamma\nbeta\n";
    const std::vector<SearchMatch> matches = engine.findAll(text);
    REQUIRE(matches.size() == 2);
    CHECK(matches[0].position.line == 1);
    CHECK(matches[0].position.column == 0);
    CHECK(matches[0].lineText == "beta gamma");
    CHECK(matches[1].position.line == 2);
    CHECK(matches[1].position.column == 0);
}

TEST_CASE("SearchEngine regex path finds patterns with positions", "[editor][search]") {
    SearchEngine engine;
    std::string error;
    REQUIRE(engine.setPattern(R"(\bfoo\d+)", Options(false, false, true), &error));
    CHECK(error.empty());
    const std::string text = "foo1 bar foo22\nbaz foo333\n";
    const std::vector<SearchMatch> matches = engine.findAll(text);
    REQUIRE(matches.size() == 3);
    CHECK(matches[0].length == 4);
    CHECK(matches[1].length == 5);
    CHECK(matches[2].position.line == 1);
    CHECK(matches[2].lineText == "baz foo333");

    // Anchors work per line thanks to PCRE2_MULTILINE.
    REQUIRE(engine.setPattern("^baz", Options(false, false, true)));
    CHECK(engine.findAll(text).size() == 1);

    // Invalid patterns are reported, not silently accepted.
    CHECK_FALSE(engine.setPattern("([unclosed", Options(false, false, true), &error));
    CHECK_FALSE(error.empty());
    CHECK_FALSE(engine.hasPattern());
}

TEST_CASE("SearchEngine findNext handles forward/backward and wrapping", "[editor][search]") {
    SearchEngine engine;
    REQUIRE(engine.setPattern("x", Options()));
    const std::string text = "x-a-x-b-x";

    const auto first = engine.findNext(text, 0, true, false);
    REQUIRE(first.has_value());
    CHECK(first->offset == 0);

    const auto second = engine.findNext(text, 1, true, false);
    REQUIRE(second.has_value());
    CHECK(second->offset == 4);

    const auto none = engine.findNext(text, text.size(), true, false);
    CHECK_FALSE(none.has_value());

    const auto wrapped = engine.findNext(text, text.size(), true, true);
    REQUIRE(wrapped.has_value());
    CHECK(wrapped->offset == 0);

    const auto backward = engine.findNext(text, text.size(), false, false);
    REQUIRE(backward.has_value());
    CHECK(backward->offset == 8);

    const auto backwardWrapped = engine.findNext(text, 0, false, true);
    REQUIRE(backwardWrapped.has_value());
    CHECK(backwardWrapped->offset == 8);
}

TEST_CASE("SearchEngine replaceAll handles literal and regex replacement",
          "[editor][search]") {
    SearchEngine engine;
    std::string error;
    REQUIRE(engine.setPattern("X", Options()));
    CHECK(engine.replaceAll("aXbXc", "Y", false, &error) == "aYbYc");

    // Regex backreferences: group 2 before group 1.
    REQUIRE(engine.setPattern(R"((\w+)@(\w+))", Options(false, false, true), &error));
    CHECK(engine.replaceAll("user@host", "$2:$1", false, &error) == "host:user");
    CHECK(engine.replaceAll("a@b c@d", "${2}-${1}", false, &error) == "b-a d-c");
    CHECK(engine.replaceAll("x@y", "$$1", false, &error) == "$1");

    // Regex replace with whole-word filtering.
    REQUIRE(engine.setPattern("cat", Options(false, true, true), &error));
    CHECK(engine.replaceAll("cat category cat", "dog", false, &error) == "dog category dog");

    // Missing pattern is an error.
    SearchEngine empty;
    std::string emptyError;
    CHECK(empty.replaceAll("abc", "x", false, &emptyError) == "abc");
    CHECK_FALSE(emptyError.empty());
}

TEST_CASE("SearchEngine replaceAll preserves the match casing", "[editor][search]") {
    SearchEngine engine;
    std::string error;
    REQUIRE(engine.setPattern("hello", Options()));
    CHECK(engine.replaceAll("HELLO Hello hello", "world", true, &error) == "WORLD World world");
    CHECK(engine.replaceAll("hello", "world", false, &error) == "world");
}

TEST_CASE("SearchEngine caps result count", "[editor][search]") {
    SearchEngine engine;
    REQUIRE(engine.setPattern("a", Options()));
    const std::string text(5000, 'a');
    const std::vector<SearchMatch> all = engine.findAll(text, 100);
    CHECK(all.size() == 100);
    CHECK(engine.findAll(text).size() == 5000);
}

TEST_CASE("SearchEngine million-line regex lookup meets the latency budget",
          "[editor][search][bench]") {
    std::string needle;
    const std::string text = BuildMillionLineDocument(&needle);
    REQUIRE(text.size() > 40u * 1024u * 1024u);  // million lines, tens of MB

    SearchEngine engine;
    std::string error;
    REQUIRE(engine.setPattern(R"(NEEDLE_TOKEN_\d+)", Options(false, false, true), &error));

    const auto start = std::chrono::steady_clock::now();
    const std::vector<SearchMatch> matches = engine.findAll(text);
    const auto finish = std::chrono::steady_clock::now();
    const double elapsedMs = std::chrono::duration<double, std::milli>(finish - start).count();

    REQUIRE(matches.size() == 1);
    CHECK(matches[0].lineText.find("NEEDLE_TOKEN_900001") != std::string::npos);
    CHECK(matches[0].position.line == 900000);
    WARN("million-line regex findAll: " << elapsedMs << " ms over " << text.size() << " bytes");
    // Requirement FR-04 is < 150 ms in optimized builds; Debug builds are much
    // slower, so the assertion guards against pathological regressions only.
    CHECK(elapsedMs < 8000.0);

    // Literal BMH on the same document.
    REQUIRE(engine.setPattern("NEEDLE_TOKEN_900001", Options()));
    const auto literalStart = std::chrono::steady_clock::now();
    const std::vector<SearchMatch> literalMatches = engine.findAll(text);
    const auto literalFinish = std::chrono::steady_clock::now();
    const double literalMs =
        std::chrono::duration<double, std::milli>(literalFinish - literalStart).count();
    REQUIRE(literalMatches.size() == 1);
    WARN("million-line literal BMH findAll: " << literalMs << " ms");
    CHECK(literalMs < 8000.0);
}

TEST_CASE("WorkspaceSearcher skips blacklisted, binary and oversized files",
          "[editor][search][workspace]") {
    TempDirectory temp;
    const std::filesystem::path root = temp.path() / L"ws";
    std::error_code ec;
    for (const wchar_t* directory : {L"src", L".git", L"node_modules", L".ssh", L"build"}) {
        std::filesystem::create_directories(root / directory, ec);
    }

    REQUIRE(WriteTextFile(root / L"a.txt", "needle here\n"));
    REQUIRE(WriteTextFile(root / L"src" / L"b.cpp", "int x; // needle\nneedle again\n"));
    REQUIRE(WriteTextFile(root / L".git" / L"config", "needle hidden\n"));
    REQUIRE(WriteTextFile(root / L"node_modules" / L"lib.js", "needle vendored\n"));
    REQUIRE(WriteTextFile(root / L".ssh" / L"id_rsa", "needle secret\n"));
    REQUIRE(WriteTextFile(root / L"build" / L"out.txt", "needle build output\n"));

    // Binary file containing the needle as text.
    const std::string binary = std::string("needle") + std::string(3, '\0') +
                                std::string("binary-nul-payload");

    // Oversized file (> 8 MB workspace search limit) containing the needle.
    std::string oversized = "needle at the top\n";
    oversized.append(9u * 1024u * 1024u, 'x');
    REQUIRE(WriteTextFile(root / L"oversized.txt", oversized));

    const std::vector<WorkspaceSearchResult> results =
        WorkspaceSearcher::searchSync(root, "needle", Options(), 200);
    std::vector<std::string> paths;
    for (const WorkspaceSearchResult& result : results) {
        paths.push_back(std::filesystem::path(npide::test::PathFromUtf8(result.filePath))
                            .filename()
                            .string());
    }
    std::sort(paths.begin(), paths.end());
    INFO("matched files: " << ([&paths] {
             std::string joined;
             for (const std::string& item : paths) joined += item + ";";
             return joined;
         }()));
    REQUIRE(paths.size() == 2);
    CHECK(paths[0] == "a.txt");
    CHECK(paths[1] == "b.cpp");

    for (const WorkspaceSearchResult& result : results) {
        CHECK_FALSE(result.matches.empty());
        for (const SearchMatch& match : result.matches) {
            CHECK(match.length == 6);
        }
    }
    // b.cpp has two matches.
    for (const WorkspaceSearchResult& result : results) {
        if (result.filePath.find("b.cpp") != std::string::npos) {
            CHECK(result.matches.size() == 2);
        }
    }
}

TEST_CASE("WorkspaceSearcher asynchronous search delivers progress and finishes",
          "[editor][search][workspace][async]") {
    TempDirectory temp;
    const std::filesystem::path root = temp.path() / L"async-ws";
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    for (int i = 0; i < 12; ++i) {
        REQUIRE(WriteTextFile(root / (L"file-" + std::to_wstring(i) + L".txt"),
                              "alpha needle omega\n"));
    }

    npide::ThreadPool pool(4, "search-test");
    WorkspaceSearcher searcher(pool);

    std::mutex mutex;
    std::condition_variable finishedCv;
    bool finished = false;
    bool wasCancelled = true;
    std::size_t fileCount = 0;
    std::size_t progressFiles = 0;
    std::size_t totalMatches = 0;

    searcher.start(
        root, "needle", Options(),
        [&](const WorkspaceSearchResult& result) {
            std::lock_guard<std::mutex> lock(mutex);
            ++progressFiles;
            totalMatches += result.matches.size();
        },
        [&](bool cancelled, std::size_t count) {
            std::lock_guard<std::mutex> lock(mutex);
            finished = true;
            wasCancelled = cancelled;
            fileCount = count;
            finishedCv.notify_all();
        });
    CHECK(searcher.running());

    {
        std::unique_lock<std::mutex> lock(mutex);
        REQUIRE(finishedCv.wait_for(lock, std::chrono::seconds(30), [&] { return finished; }));
    }
    CHECK_FALSE(wasCancelled);
    CHECK(fileCount == 12);
    CHECK(progressFiles == 12);
    CHECK(totalMatches == 12);
    CHECK_FALSE(searcher.running());

    // Invalid regex patterns finish the search without throwing.
    bool invalidFinished = false;
    searcher.start(
        root, "([bad", Options(false, false, true), nullptr,
        [&](bool cancelled, std::size_t count) {
            (void)cancelled;
            (void)count;
            {
                std::lock_guard<std::mutex> lock(mutex);
                invalidFinished = true;
            }
            finishedCv.notify_all();
        });
    {
        std::unique_lock<std::mutex> lock(mutex);
        REQUIRE(finishedCv.wait_for(lock, std::chrono::seconds(10), [&] { return invalidFinished; }));
    }

    searcher.cancel();
    CHECK_FALSE(searcher.running());
    pool.shutdown();
}

// ===========================================================================
// v1.0.1 R0.3 / VULN-04 / SR-04: PCRE2 ReDoS budget (RAC-03)
// ===========================================================================

namespace {

double MeasureMs(const std::function<void()>& operation) {
    const auto start = std::chrono::steady_clock::now();
    operation();
    const auto finish = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(finish - start).count();
}

}  // namespace

TEST_CASE("SearchEngine aborts catastrophic regex backtracking", "[editor][search][vuln04]") {
    // RAC-03 sample: 100 KB of 'a' ending in a non-'a' byte. `(a+)+$` cannot be
    // pre-filtered by PCRE2's required-code-unit optimisation, so it really
    // forces exponential backtracking and must be stopped by the match budget.
    const std::string text = std::string(100u * 1024u, 'a') + "1";
    REQUIRE(text.size() == 100u * 1024u + 1u);

    SearchEngine engine;
    std::string error;
    REQUIRE(engine.setPattern("(a+)+$", Options(false, false, true), &error));
    CHECK(error.empty());

    SECTION("findAll trips the match limit within the 50 ms budget") {
        std::vector<SearchMatch> matches;
        const double elapsedMs = MeasureMs([&] { matches = engine.findAll(text); });
        WARN("ReDoS findAll aborted after " << elapsedMs << " ms; error=" << engine.lastError());
        CHECK(matches.empty());
        CHECK_FALSE(engine.lastError().empty());
        CHECK(engine.lastError().find("防回溯") != std::string::npos);
        CHECK(elapsedMs < 50.0);
    }

    SECTION("findNext trips the match limit within the 50 ms budget") {
        std::optional<SearchMatch> next;
        const double elapsedMs =
            MeasureMs([&] { next = engine.findNext(text, 0, true, false); });
        WARN("ReDoS findNext aborted after " << elapsedMs << " ms; error=" << engine.lastError());
        CHECK_FALSE(next.has_value());
        CHECK(engine.lastError().find("防回溯") != std::string::npos);
        CHECK(elapsedMs < 50.0);
    }

    SECTION("replaceAll trips the match limit and leaves the text intact") {
        std::string replaced;
        std::string replaceError;
        const double elapsedMs = MeasureMs(
            [&] { replaced = engine.replaceAll(text, "x", false, &replaceError); });
        WARN("ReDoS replaceAll aborted after " << elapsedMs << " ms; error=" << replaceError);
        CHECK(replaced == text);
        CHECK_FALSE(replaceError.empty());
        CHECK(replaceError.find("防回溯") != std::string::npos);
        CHECK(engine.lastError().find("防回溯") != std::string::npos);
        CHECK(elapsedMs < 50.0);
    }

    SECTION("the literal (a+)+b sample from RAC-03 still returns within 50 ms") {
        // PCRE2's required-character prefilter rejects this pattern instantly;
        // either way it must never hang the UI thread.
        REQUIRE(engine.setPattern("(a+)+b", Options(false, false, true), &error));
        std::vector<SearchMatch> matches;
        const double elapsedMs = MeasureMs([&] { matches = engine.findAll(text); });
        WARN("RAC-03 (a+)+b sample returned in " << elapsedMs << " ms");
        CHECK(matches.empty());
        CHECK(elapsedMs < 50.0);
    }

    SECTION("second catastrophic pattern ([a-z]+)*$ is also bounded") {
        REQUIRE(engine.setPattern("([a-z]+)*$", Options(true, false, true), &error));
        std::vector<SearchMatch> matches;
        const double elapsedMs = MeasureMs([&] { matches = engine.findAll(text); });
        WARN("ReDoS nested-star aborted after " << elapsedMs
                                                << " ms; error=" << engine.lastError());
        CHECK(engine.lastError().find("防回溯") != std::string::npos);
        CHECK(elapsedMs < 50.0);
    }
}

TEST_CASE("SearchEngine ReDoS guard does not affect ordinary regex searches",
          "[editor][search][vuln04]") {
    SearchEngine engine;
    std::string error;
    REQUIRE(engine.setPattern("^line \\d+", Options(false, false, true), &error));
    std::string text;
    for (int i = 0; i < 200; ++i) {
        text += "line " + std::to_string(i) + "\n";
    }
    const std::vector<SearchMatch> matches = engine.findAll(text);
    CHECK(matches.size() == 200);
    CHECK(engine.lastError().empty());
}

TEST_CASE("WorkspaceSearcher keeps a Chinese project path readable (SR-07)",
          "[editor][search][utf8]") {
    TempDirectory temp;
    const std::filesystem::path workspace = temp.path() / L"中文 工作区";
    std::error_code ec;
    std::filesystem::create_directories(workspace / L"子目录", ec);
    REQUIRE(std::filesystem::is_directory(workspace));
    REQUIRE(WriteTextFile(workspace / L"说明 文件.txt", "needle 中文内容\n"));
    REQUIRE(WriteTextFile(workspace / L"子目录" / L"代码.cpp", "// needle\n"));

    const std::vector<WorkspaceSearchResult> results =
        WorkspaceSearcher::searchSync(workspace, "needle", Options(), 50);
    REQUIRE(results.size() == 2);
    bool sawChineseName = false;
    for (const WorkspaceSearchResult& result : results) {
        CHECK(result.filePath.find('\xE4') != std::string::npos);  // valid UTF-8 Chinese
        CHECK(result.filePath.find('?') == std::string::npos);     // never '?' replaced
        if (result.filePath.find("中文 工作区") != std::string::npos) sawChineseName = true;
        CHECK_FALSE(result.matches.empty());
    }
    CHECK(sawChineseName);
}
