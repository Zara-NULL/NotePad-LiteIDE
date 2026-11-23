// SPDX-License-Identifier: MIT
// R4.1 / BR-10 / RAC-12: deterministic in-process fuzz driver for the core
// parsers and security-sensitive helpers. Runs on every CTest invocation (and
// under the build/asan preset) with fixed seeds; no external fuzz runtime.
//
// Targets: PieceTable, TextCodec, SearchEngine (PCRE2), TsEngine (tree-sitter)
// and quoteWindowsArgument (CommandLineToArgvW round trip).
//
// Iteration budget: 120,000 deterministic rounds by default (>= 100,000 as
// required by R4.1); override for stress runs with NPIDE_FUZZ_ITERATIONS.
#include <windows.h>

#include <shellapi.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/Encoding.hpp"
#include "core/LanguageId.hpp"
#include "core/PieceTable.hpp"
#include "core/StringUtil.hpp"
#include "core/TextCodec.hpp"
#include "editor/SearchEngine.hpp"
#include "intelligence/TsEngine.hpp"
#include "platform/ProcessRunner.hpp"

using namespace npide;

namespace {

constexpr std::size_t kDefaultIterations = 120000;
constexpr std::size_t kMaxTextBytes = 4096;

std::size_t FuzzyIterations() {
    wchar_t buffer[32] = {};
    const DWORD count = ::GetEnvironmentVariableW(L"NPIDE_FUZZ_ITERATIONS", buffer, 32);
    if (count > 0 && count < 32) {
        long long parsed = 0;
        if (str::ParseInt(WideToUtf8(std::wstring_view(buffer, count)), parsed) && parsed > 0) {
            return static_cast<std::size_t>(parsed);
        }
    }
    return kDefaultIterations;
}

// Deterministic xorshift64* generator: reproducible across runs and configs.
class Rng {
public:
    explicit Rng(std::uint64_t seed) : state_(seed | 1u) {}

    std::uint64_t next() {
        state_ ^= state_ >> 12;
        state_ ^= state_ << 25;
        state_ ^= state_ >> 27;
        return state_ * 0x2545F4914F6CDD1Dull;
    }

    std::size_t below(std::size_t limit) {
        return limit == 0 ? 0 : static_cast<std::size_t>(next() % limit);
    }

    bool chance(std::size_t numerator, std::size_t denominator) {
        return below(denominator) < numerator;
    }

private:
    std::uint64_t state_;
};

std::vector<std::string> MakeCorpus() {
    std::vector<std::string> corpus;
    corpus.emplace_back("plain ascii text\n");
    corpus.emplace_back("\xE4\xB8\xAD\xE6\x96\x87 unicode 日志行\r\n");
    corpus.emplace_back("\xF0\x9F\x98\x80\xF0\xA0\xAE\xB7 emoji + extension B\r\n");
    corpus.emplace_back("mixed\r\nEOL\nstyles\rhere");
    corpus.emplace_back(std::string("nul\0byte", 8));             // NUL bytes
    corpus.emplace_back("\xC0\xAF\xED\xA0\x80\xF4\x90\x80\x80");  // invalid UTF-8
    corpus.emplace_back("\xD6\xD0\xCE\xC4 GBK bytes");            // GB18030
    corpus.emplace_back("\xFF\xFE\x41\x00\x42\x00");              // UTF-16LE BOM
    corpus.emplace_back("\xE4\xB8\xAD" + std::string(600, 'x') + "\n");  // long line
    corpus.emplace_back("{\"key\":[1,2,3],\"nested\":{\"a\":true}}\n");  // JSON
    corpus.emplace_back("local function f() end\n-- lua\n");
    corpus.emplace_back("int main() { return 0; }\r\n");
    return corpus;
}

std::string Mutate(std::string_view base, Rng& rng, std::size_t maxBytes) {
    std::string mutated(base.substr(0, base.size() < maxBytes ? base.size() : maxBytes));
    const int operations = 1 + static_cast<int>(rng.below(8));
    for (int operation = 0; operation < operations; ++operation) {
        switch (rng.below(6)) {
            case 0:
                if (!mutated.empty()) {
                    const std::size_t index = rng.below(mutated.size());
                    mutated[index] = static_cast<char>(rng.next() & 0xFFu);
                }
                break;
            case 1: {  // insert a random run of bytes (may be invalid UTF-8)
                const std::size_t length = rng.below(6);
                std::string inserted;
                inserted.reserve(length);
                for (std::size_t index = 0; index < length; ++index) {
                    inserted.push_back(static_cast<char>(rng.next() & 0xFFu));
                }
                const std::size_t offset = mutated.empty() ? 0 : rng.below(mutated.size());
                mutated.insert(offset, inserted);
                break;
            }
            case 2:
                if (!mutated.empty()) {
                    const std::size_t offset = rng.below(mutated.size());
                    const std::size_t length = rng.below(mutated.size() - offset) + 1;
                    mutated.erase(offset, length);
                }
                break;
            case 3: {  // extend with a valid multi-byte codepoint
                static const char* const kCodepoints[] = {
                    "\xE4\xB8\xAD", "\xF0\x9F\x98\x80", "\xF0\xA0\xAE\xB7", "\xC3\xA9",
                    "\r\n",         "\r",               "\n",               "\xEF\xBF\xBD",
                };
                const char* codepoint =
                    kCodepoints[rng.below(sizeof(kCodepoints) / sizeof(kCodepoints[0]))];
                const std::size_t offset = mutated.empty() ? 0 : rng.below(mutated.size());
                mutated.insert(offset, codepoint);
                break;
            }
            case 4:
                if (mutated.size() > 1) {
                    mutated.resize(rng.below(mutated.size()));
                }
                break;
            default:
                if (!mutated.empty()) {
                    const std::size_t source = rng.below(mutated.size());
                    const std::size_t length = rng.below(mutated.size() - source) + 1;
                    const std::size_t offset = rng.below(mutated.size());
                    mutated.insert(offset, mutated.substr(source, length));
                }
                break;
        }
        if (mutated.size() > maxBytes) {
            mutated.resize(maxBytes);
        }
    }
    return mutated;
}

std::uint16_t RandomUnit(Rng& rng) {
    static const char16_t kInteresting[] = {
        u'a', u'Z', u'0', u' ', u'\t', u'\n', u'\r', u'"', u'\\', u'\0',
        u'\x4E2D', u'\x6587', u'\xD83D', u'\xDE00', u'\xD800', u'\xDC00',
    };
    if (rng.chance(1, 2)) {
        return static_cast<std::uint16_t>(
            kInteresting[rng.below(sizeof(kInteresting) / sizeof(kInteresting[0]))]);
    }
    return static_cast<std::uint16_t>(rng.next() & 0xFFFFu);
}

std::size_t CountChunkBytes(PieceTable& table, Size offset, Size length) {
    std::size_t bytes = 0;
    table.forEachChunk(offset, length,
                       [&bytes](std::string_view chunk) { bytes += chunk.size(); });
    return bytes;
}

}  // namespace

TEST_CASE("fuzz: deterministic iteration budget", "[fuzz][br-10]") {
    // Default budget is 120,000 deterministic mutation rounds (>= 100,000 as
    // required by R4.1); NPIDE_FUZZ_ITERATIONS may override it for stress runs.
    wchar_t buffer[32] = {};
    const bool overridden = ::GetEnvironmentVariableW(L"NPIDE_FUZZ_ITERATIONS", buffer, 32) > 0;
    const std::size_t budget = FuzzyIterations();
    std::printf("[fuzz] iteration-budget=%zu overridden=%d\n", budget, overridden ? 1 : 0);
    if (!overridden) {
        CHECK(budget >= 100000);
    }
}

TEST_CASE("fuzz: PieceTable random mutation pressure", "[fuzz][core][br-10]") {
    const std::size_t iterations = FuzzyIterations() / 6;  // ~20,000 rounds
    Rng rng(0x9E3779B97F4A7C15ull);
    const std::vector<std::string> corpus = MakeCorpus();
    PieceTable table;
    for (std::size_t round = 0; round < iterations; ++round) {
        const std::string& base = corpus[rng.below(corpus.size())];
        std::string mutation = Mutate(base, rng, 512);
        switch (rng.below(4)) {
            case 0:
            case 1: {
                const Size offset = table.length() == 0 ? 0 : rng.below(table.length() + 1);
                table.insert(offset, mutation);
                break;
            }
            case 2:
                if (table.length() != 0) {
                    const Size offset = rng.below(table.length());
                    const Size length = rng.below(table.length() - offset) + 1;
                    table.erase(offset, length);
                }
                break;
            default: {
                const Size offset = table.length() == 0 ? 0 : rng.below(table.length() + 1);
                const Size clampedOffset = std::min(offset, table.length());
                const Size length = rng.below(table.length() - clampedOffset + 1);
                table.replace(clampedOffset, length, mutation);
                break;
            }
        }
        if (rng.chance(1, 16)) {
            (void)table.undo();
        } else if (rng.chance(1, 16)) {
            (void)table.redo();
        }
        if (table.length() > 65536) {
            table.reset(Mutate(base, rng, 2048));
        }
        if (round % 32 == 0) {
            REQUIRE(table.text().size() == table.length());
            const Size lines = table.lineCount();
            REQUIRE(lines >= 1);
            const Size lastStart = table.lineStart(lines - 1);
            CHECK(lastStart <= table.length());
            CHECK(table.lineRawEnd(lines - 1) >= lastStart);
            if (table.length() != 0) {
                const Size offset = rng.below(table.length());
                const Size length = rng.below(table.length() - offset + 1);
                CHECK(CountChunkBytes(table, offset, length) == length);
                CHECK(table.textRange(offset, length).size() == length);
                const Position position = table.positionAt(offset);
                CHECK(position.line < lines);
                CHECK(table.offsetAt(position) <= table.length());
                (void)table.charAt(offset);
            }
            CHECK_FALSE(table.statistics().empty());
        }
    }
    std::printf("[fuzz] piece-table rounds=%zu bytes=%zu\n", iterations, table.length());
}

TEST_CASE("fuzz: TextCodec arbitrary byte sniffing", "[fuzz][core][br-10]") {
    const std::size_t iterations = FuzzyIterations() / 10;  // ~12,000 rounds
    Rng rng(0xD1B54A32D192ED03ull);
    const std::vector<std::string> corpus = MakeCorpus();
    std::size_t decodedCount = 0;
    for (std::size_t round = 0; round < iterations; ++round) {
        const std::string& base = corpus[rng.below(corpus.size())];
        const std::string bytes = Mutate(base, rng, kMaxTextBytes);
        bool hasBom = false;
        const EncodingKind detected = DetectEncoding(bytes, &hasBom);
        CHECK(static_cast<int>(detected) <= static_cast<int>(EncodingKind::Ansi));
        const DecodeResult decoded = DecodeToUtf8(bytes);
        REQUIRE(decoded.ok);
        CHECK(decoded.meta.byteSize == bytes.size());
        CHECK(Utf8IsValid(decoded.utf8));
        CHECK(SanitizeUtf8(SanitizeUtf8(decoded.utf8)) == SanitizeUtf8(decoded.utf8));
        CHECK(Utf16ToUtf8(Utf8ToUtf16(decoded.utf8)) == SanitizeUtf8(decoded.utf8));
        const EolStatistics eol = AnalyzeLineEndings(decoded.utf8);
        CHECK(static_cast<int>(eol.dominant()) <= static_cast<int>(LineEnding::Cr));
        CHECK(DetectLineEnding(decoded.utf8) == eol.dominant());
        const std::string normalized = NormalizeToLf(decoded.utf8);
        CHECK(NormalizeToLf(normalized) == normalized);
        (void)ConvertLineEndings(decoded.utf8, LineEnding::Crlf);
        (void)ConvertLineEndings(decoded.utf8, LineEnding::Cr);
        (void)LooksBinary(bytes);
        ++decodedCount;

        std::string reencoded;
        std::string encodeError;
        if (EncodeFromUtf8(decoded.utf8, decoded.meta.encoding, &reencoded, &encodeError)) {
            const DecodeResult again = DecodeToUtf8(reencoded);
            REQUIRE(again.ok);
            // Legacy code pages are heuristic on re-detection; the stable
            // invariant only holds when the sniffed encoding is unchanged.
            if (again.meta.encoding == decoded.meta.encoding) {
                CHECK(again.utf8 == decoded.utf8);
            }
        } else {
            CHECK_FALSE(encodeError.empty());
        }
    }
    std::printf("[fuzz] text-codec rounds=%zu decoded=%zu\n", iterations, decodedCount);
}

TEST_CASE("fuzz: SearchEngine literal and regex inputs", "[fuzz][editor][br-10]") {
    const std::size_t iterations = FuzzyIterations() / 14;  // ~8,500 rounds
    Rng rng(0x94D049BB133111EBull);
    const std::vector<std::string> corpus = MakeCorpus();
    static const char* const kSafeRegexes[] = {
        "[A-Za-z_]\\w*", "\\bint\\b", "[0-9]+", "(ab|cd)+", "[ \\t]+$", "^.{0,64}$",
        "\\x{4E2D}",     "()",        "[",       "\\",       "(?i)text",
    };
    SearchEngine engine;
    for (std::size_t round = 0; round < iterations; ++round) {
        const std::string& base = corpus[rng.below(corpus.size())];
        const std::string text = Mutate(base, rng, 2048);
        if (rng.chance(3, 4)) {  // literal path
            const std::size_t length = 1 + rng.below(8);
            const std::size_t offset = text.empty() ? 0 : rng.below(text.size());
            std::string pattern =
                text.empty() ? std::string("a")
                             : text.substr(offset, std::min(length, text.size() - offset));
            if (pattern.empty()) {
                pattern = "a";
            }
            SearchOptions options;
            options.caseSensitive = rng.chance(1, 2);
            options.wholeWord = rng.chance(1, 4);
            REQUIRE(engine.setPattern(pattern, options, nullptr));
            const std::vector<SearchMatch> matches = engine.findAll(text, 2000);
            Size previousEnd = 0;
            for (const SearchMatch& match : matches) {
                CHECK(match.offset + match.length <= text.size());
                CHECK(match.offset >= previousEnd);
                previousEnd = match.offset + match.length;
            }
        } else {  // regex path (safe corpus + deliberately invalid patterns)
            const char* pattern = kSafeRegexes[rng.below(sizeof(kSafeRegexes) /
                                                         sizeof(kSafeRegexes[0]))];
            SearchOptions options;
            options.regex = true;
            options.caseSensitive = rng.chance(1, 2);
            std::string error;
            if (engine.setPattern(pattern, options, &error)) {
                const std::vector<SearchMatch> matches = engine.findAll(text, 2000);
                for (const SearchMatch& match : matches) {
                    CHECK(match.offset + match.length <= text.size());
                }
                (void)engine.replaceAll(text, "X", rng.chance(1, 2), nullptr);
            } else {
                CHECK_FALSE(error.empty());
            }
        }
    }
    std::printf("[fuzz] search-engine rounds=%zu\n", iterations);
}

TEST_CASE("fuzz: TsEngine arbitrary source parses", "[fuzz][intel][br-10]") {
    const std::size_t iterations = FuzzyIterations() / 200;  // ~600 rounds
    Rng rng(0xBF58476D1CE4E5B9ull);
    const std::vector<std::string> corpus = MakeCorpus();
    const LanguageId languages[] = {LanguageId::Cpp,       LanguageId::C,
                                    LanguageId::Lua,        LanguageId::Json,
                                    LanguageId::CMake,      LanguageId::Markdown,
                                    LanguageId::PowerShell, LanguageId::Batch};
    TsEngine engine;
    std::size_t parsed = 0;
    for (std::size_t round = 0; round < iterations; ++round) {
        const std::string& base = corpus[rng.below(corpus.size())];
        const std::string text = Mutate(base, rng, kMaxTextBytes);
        const LanguageId language = languages[rng.below(sizeof(languages) / sizeof(languages[0]))];
        TsParseStats stats;
        const TsTree tree = engine.parse(text, language, 20.0, &stats);
        CHECK(stats.elapsedMs >= 0.0);
        if (tree.valid()) {
            ++parsed;
            const std::vector<TsCaptureSpan> highlights =
                engine.capturesAll(tree, text, language, TsQueryKind::Highlights);
            for (const TsCaptureSpan& span : highlights) {
                CHECK(span.startByte <= span.endByte);
                CHECK(span.endByte <= text.size());
            }
            const std::uint32_t rowCount = 1 + static_cast<std::uint32_t>(rng.below(16));
            (void)engine.captures(tree, text, language, TsQueryKind::Tags, 0, rowCount);
            (void)TsEngine::exceedsMaxDepth(tree, 256);
            (void)TsEngine::nodeText(ts_tree_root_node(tree.get()), text);
        } else {
            CHECK((stats.failed || stats.timedOut || stats.cancelled || stats.noGrammar ||
                   !stats.started));
        }
    }
    std::printf("[fuzz] ts-engine rounds=%zu parsed=%zu\n", iterations, parsed);
}

TEST_CASE("fuzz: quoteWindowsArgument round trips through CommandLineToArgvW",
          "[fuzz][platform][br-10]") {
    const std::size_t iterations = FuzzyIterations() * 5 / 6;  // ~100,000 rounds
    Rng rng(0x6A09E667F3BCC909ull);
    const std::wstring executable = L"C:\\Program Files\\NotePad-LiteIDE\\NotePadLiteIDE.exe";
    for (std::size_t round = 0; round < iterations; ++round) {
        const std::size_t argumentCount = rng.below(4);
        std::vector<std::wstring> arguments;
        arguments.reserve(argumentCount);
        for (std::size_t index = 0; index < argumentCount; ++index) {
            const std::size_t length = rng.below(24);
            std::wstring argument;
            argument.reserve(length);
            for (std::size_t unit = 0; unit < length; ++unit) {
                argument.push_back(static_cast<wchar_t>(RandomUnit(rng)));
            }
            // Embedded NUL cannot appear inside a Windows command line.
            for (wchar_t& value : argument) {
                if (value == L'\0') {
                    value = L'x';
                }
            }
            arguments.push_back(std::move(argument));
        }
        const std::wstring commandLine = buildCommandLine(executable, arguments);
        int argc = 0;
        LPWSTR* argv = ::CommandLineToArgvW(commandLine.c_str(), &argc);
        REQUIRE(argv != nullptr);
        REQUIRE(argc == static_cast<int>(arguments.size()) + 1);
        CHECK(std::wstring(argv[0]) == executable);
        for (std::size_t index = 0; index < arguments.size(); ++index) {
            INFO("argument " << index << " round=" << round);
            REQUIRE(std::wstring(argv[index + 1]) == arguments[index]);
        }
        ::LocalFree(argv);
    }
    std::printf("[fuzz] quoting rounds=%zu\n", iterations);
}
