// SPDX-License-Identifier: MIT
// Unit tests for core/Encoding: strict UTF-8 validation, UTF-16/32 round
// trips, surrogate handling, column conversion and codepoint navigation.
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/Encoding.hpp"

using namespace npide;

TEST_CASE("UTF-8 validation accepts well formed text", "[core][encoding][utf8]") {
    CHECK(Utf8IsValid(""));
    CHECK(Utf8IsValid("plain ascii"));
    CHECK(Utf8IsValid("\xC3\xA9"));                    // é
    CHECK(Utf8IsValid("\xE4\xB8\xAD\xE6\x96\x87"));    // 中文
    CHECK(Utf8IsValid("\xF0\x9F\x98\x80"));            // 😀 U+1F600
    CHECK(Utf8IsValid("\xF0\xA0\xAE\xB7"));            // 𠮷 U+20BB7 (extension B)
    CHECK(Utf8IsValid("a\xE4\xB8\xAD\xF0\x9F\x98\x80" "b"));
    CHECK(Utf8IsValid("\xF4\x8F\xBF\xBF"));            // U+10FFFF
}

TEST_CASE("UTF-8 validation rejects malformed sequences", "[core][encoding][utf8]") {
    // Overlong encodings.
    CHECK_FALSE(Utf8IsValid("\xC0\xAF"));
    CHECK_FALSE(Utf8IsValid("\xE0\x80\xAF"));
    CHECK_FALSE(Utf8IsValid("\xF0\x80\x80\xAF"));
    // Surrogate halves.
    CHECK_FALSE(Utf8IsValid("\xED\xA0\x80"));
    CHECK_FALSE(Utf8IsValid("\xED\xBF\xBF"));
    // Above U+10FFFF.
    CHECK_FALSE(Utf8IsValid("\xF4\x90\x80\x80"));
    CHECK_FALSE(Utf8IsValid("\xF5\x80\x80\x80"));
    // Truncated / lone continuation / 5-byte form.
    CHECK_FALSE(Utf8IsValid("\xE4\xB8"));
    CHECK_FALSE(Utf8IsValid("\xF0\x9F\x98"));
    CHECK_FALSE(Utf8IsValid("\x80"));
    CHECK_FALSE(Utf8IsValid("abc\x80"));
    CHECK_FALSE(Utf8IsValid("\xF8\x88\x80\x80\x80"));

    std::size_t badOffset = 999;
    CHECK_FALSE(Utf8Validate("ab\xC0\xAF", &badOffset));
    CHECK(badOffset == 2);
    CHECK(Utf8Validate("ab", &badOffset));
    CHECK(badOffset == 2);
}

TEST_CASE("UTF-8 codepoint and UTF-16 unit counts", "[core][encoding]") {
    const std::string text = "a\xE4\xB8\xAD\xE6\x96\x87\xF0\x9F\x98\x80";  // a中文😀
    CHECK(Utf8CodePointCount(text) == 4);
    CHECK(Utf16Length(text) == 5);  // 3 BMP + 1 surrogate pair
    CHECK(Utf8CodePointCount("") == 0);
    CHECK(Utf16Length("") == 0);
}

TEST_CASE("UTF-8 <-> UTF-16 <-> UTF-32 round trips", "[core][encoding]") {
    const std::vector<std::string> samples = {
        "",
        "plain ascii",
        "caf\xC3\xA9 na\xC3\xAFve",              // café naïve
        "\xE4\xB8\xAD\xE6\x96\x87\xE6\xB5\x8B\xE8\xAF\x95",  // 中文测试
        "\xF0\x9F\x98\x80\xF0\x9F\x98\x81\xF0\x9F\x8E\x89",  // 😀😁🎉
        "\xF0\xA0\xAE\xB7",                      // 𠮷
        "mixed \xE4\xB8\xAD \xF0\x9F\x98\x80 end",
    };
    for (const std::string& sample : samples) {
        const std::wstring wide = Utf8ToUtf16(sample);
        CHECK(Utf16ToUtf8(wide) == sample);
        CHECK(Utf8ToWide(sample) == wide);
        CHECK(WideToUtf8(wide) == sample);
        const std::u32string utf32 = Utf8ToUtf32(sample);
        CHECK(Utf32ToUtf8(utf32) == sample);
        CHECK(Utf8ToUtf16(Utf16ToUtf8(wide)) == wide);
    }
    CHECK(Utf8ToUtf16("\xF0\xA0\xAE\xB7").size() == 2);
    CHECK(Utf8ToUtf16("a\xF0\x9F\x98\x80").size() == 3);
}

TEST_CASE("Malformed input is replaced with U+FFFD", "[core][encoding]") {
    const std::string replacement = "\xEF\xBF\xBD";
    CHECK(SanitizeUtf8("a\x80" "b") == "a" + replacement + "b");
    CHECK(SanitizeUtf8("a\xC0\xAF" "b") == "a" + replacement + replacement + "b");
    CHECK(SanitizeUtf8("valid \xE4\xB8\xAD") == "valid \xE4\xB8\xAD");
    CHECK(Utf16ToUtf8(std::wstring(1, static_cast<wchar_t>(0xD800))) == replacement);
    CHECK(Utf16ToUtf8(std::wstring(1, static_cast<wchar_t>(0xDC00))) == replacement);
    const std::wstring pair = {static_cast<wchar_t>(0xD83D), static_cast<wchar_t>(0xDE00)};
    CHECK(Utf16ToUtf8(pair) == "\xF0\x9F\x98\x80");
    CHECK(Utf8ToUtf16("a\x80" "b") == Utf8ToUtf16("a" + replacement + "b"));

    std::string appended;
    AppendUtf8(appended, 0x1F600);
    CHECK(appended == "\xF0\x9F\x98\x80");
    AppendUtf8(appended, 0xD800);  // lone surrogate -> U+FFFD
    CHECK(appended == "\xF0\x9F\x98\x80" + replacement);
    std::wstring wideAppended;
    AppendUtf16(wideAppended, 0x20BB7);
    CHECK(wideAppended.size() == 2);
    CHECK(Utf16ToUtf8(wideAppended) == "\xF0\xA0\xAE\xB7");
}

TEST_CASE("Codepoint navigation is boundary safe", "[core][encoding]") {
    const std::string text = "a\xE4\xB8\xAD\xF0\x9F\x98\x80" "b";  // a中😀b
    REQUIRE(text.size() == 9);
    CHECK(Utf8NextCodePoint(text, 0) == 1);
    CHECK(Utf8NextCodePoint(text, 1) == 4);
    CHECK(Utf8NextCodePoint(text, 4) == 8);
    CHECK(Utf8NextCodePoint(text, 8) == 9);
    CHECK(Utf8NextCodePoint(text, 9) == 9);
    CHECK(Utf8NextCodePoint(text, 100) == 9);

    CHECK(Utf8PrevCodePoint(text, 9) == 8);
    CHECK(Utf8PrevCodePoint(text, 8) == 4);
    CHECK(Utf8PrevCodePoint(text, 4) == 1);
    CHECK(Utf8PrevCodePoint(text, 1) == 0);
    CHECK(Utf8PrevCodePoint(text, 0) == 0);
    CHECK(Utf8PrevCodePoint(text, 5) == 4);  // inside the emoji -> its start
    CHECK(Utf8PrevCodePoint(text, 3) == 1);  // inside 中 -> its start

    std::size_t next = 0;
    CHECK(Utf8DecodeAt(text, 0, &next) == U'a');
    CHECK(next == 1);
    CHECK(Utf8DecodeAt(text, 1, &next) == 0x4E2Du);
    CHECK(next == 4);
    CHECK(Utf8DecodeAt(text, 4, &next) == 0x1F600u);
    CHECK(next == 8);
    CHECK(Utf8DecodeAt(text, 100, &next) == 0);
    CHECK(next == 9);
    CHECK(Utf8DecodeAt("\x80", 0, &next) == 0xFFFDu);
    CHECK(next == 1);
}

TEST_CASE("UTF-16 and UTF-8 column conversion", "[core][encoding]") {
    const std::string line = "a\xE4\xB8\xAD\xF0\x9F\x98\x80" "b";  // a中😀b, 9 bytes
    CHECK(Utf16ColumnToUtf8Column(line, 0) == 0);
    CHECK(Utf16ColumnToUtf8Column(line, 1) == 1);
    CHECK(Utf16ColumnToUtf8Column(line, 2) == 4);
    CHECK(Utf16ColumnToUtf8Column(line, 3) == 4);  // inside surrogate pair clamps
    CHECK(Utf16ColumnToUtf8Column(line, 4) == 8);
    CHECK(Utf16ColumnToUtf8Column(line, 5) == 9);
    CHECK(Utf16ColumnToUtf8Column(line, 99) == 9);

    CHECK(Utf8ColumnToUtf16Column(line, 0) == 0);
    CHECK(Utf8ColumnToUtf16Column(line, 1) == 1);
    CHECK(Utf8ColumnToUtf16Column(line, 2) == 1);  // mid 中
    CHECK(Utf8ColumnToUtf16Column(line, 3) == 1);
    CHECK(Utf8ColumnToUtf16Column(line, 4) == 2);
    CHECK(Utf8ColumnToUtf16Column(line, 5) == 2);   // mid surrogate half
    CHECK(Utf8ColumnToUtf16Column(line, 8) == 4);
    CHECK(Utf8ColumnToUtf16Column(line, 9) == 5);
    CHECK(Utf8ColumnToUtf16Column(line, 99) == 5);

    CHECK(Utf16ColumnToUtf8Column("", 3) == 0);
    CHECK(Utf8ColumnToUtf16Column("", 3) == 0);
    CHECK(Utf16ColumnToUtf8Column("\xE4\xB8\xAD", 1) == 3);
    CHECK(Utf8ColumnToUtf16Column("\xE4\xB8\xAD", 3) == 1);
}
