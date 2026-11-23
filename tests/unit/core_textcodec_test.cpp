// SPDX-License-Identifier: MIT
// Unit tests for core/TextCodec: BOM / strict UTF-8 / UTF-16 heuristic /
// GB18030 / ANSI detection, lossless encode round trips and EOL analysis.
#include <cstddef>
#include <string>
#include <string_view>

#include "catch_amalgamated.hpp"
#include "core/TextCodec.hpp"

using namespace npide;

namespace {

std::string Utf16LeBytes(std::wstring_view text, bool withBom) {
    std::string bytes;
    if (withBom) {
        bytes.append("\xFF\xFE");
    }
    for (const wchar_t value : text) {
        bytes.push_back(static_cast<char>(value & 0xFF));
        bytes.push_back(static_cast<char>((value >> 8) & 0xFF));
    }
    return bytes;
}

}  // namespace

TEST_CASE("Encoding detection precedence", "[core][codec][detect]") {
    bool bom = false;
    CHECK(DetectEncoding("\xEF\xBB\xBFhello", &bom) == EncodingKind::Utf8Bom);
    CHECK(bom);
    CHECK(DetectEncoding("\xEF\xBB\xBF", &bom) == EncodingKind::Utf8Bom);
    CHECK(bom);

    const std::string utf16leBom("\xFF\xFE\x41\x00");
    CHECK(DetectEncoding(utf16leBom, &bom) == EncodingKind::Utf16LE);
    CHECK(bom);
    const std::string utf16beBom("\xFE\xFF\x00\x41");
    CHECK(DetectEncoding(utf16beBom, &bom) == EncodingKind::Utf16BE);
    CHECK(bom);

    CHECK(DetectEncoding("plain ascii", &bom) == EncodingKind::Ascii);
    CHECK_FALSE(bom);
    CHECK(DetectEncoding("caf\xC3\xA9", &bom) == EncodingKind::Utf8);
    CHECK_FALSE(bom);
    CHECK(DetectEncoding("\xE4\xB8\xAD\xE6\x96\x87", &bom) == EncodingKind::Utf8);

    // UTF-16 without BOM uses the zero byte pattern heuristic.
    CHECK(DetectEncoding(Utf16LeBytes(L"hello", false)) == EncodingKind::Utf16LE);
    std::string be;
    for (const wchar_t value : std::wstring(L"hello")) {
        be.push_back(static_cast<char>((value >> 8) & 0xFF));
        be.push_back(static_cast<char>(value & 0xFF));
    }
    CHECK(DetectEncoding(be) == EncodingKind::Utf16BE);

    // GB18030 (GBK subset) for 涓枃.
    CHECK(DetectEncoding("\xD6\xD0\xCE\xC4") == EncodingKind::Gb18030);
    // A lone GB18030 lead byte is neither UTF-8 nor GB18030 -> ANSI fallback.
    CHECK(DetectEncoding("\x81") == EncodingKind::Ansi);
    CHECK(DetectEncoding("") == EncodingKind::Ascii);
}

TEST_CASE("Decode with BOM and UTF-16 variants", "[core][codec][decode]") {
    const DecodeResult bomDecoded = DecodeToUtf8("\xEF\xBB\xBF" "hello");
    CHECK(bomDecoded.ok);
    CHECK(bomDecoded.meta.encoding == EncodingKind::Utf8Bom);
    CHECK(bomDecoded.meta.hasBom);
    CHECK(bomDecoded.utf8 == "hello");
    CHECK(bomDecoded.meta.byteSize == 8);

    const std::string utf16 = Utf16LeBytes(L"\x4E2D\x6587\xD83D\xDE00", true);  // 涓枃馃榾
    const DecodeResult utf16Decoded = DecodeToUtf8(utf16);
    CHECK(utf16Decoded.ok);
    CHECK(utf16Decoded.meta.encoding == EncodingKind::Utf16LE);
    CHECK(utf16Decoded.meta.hasBom);
    CHECK(utf16Decoded.utf8 == "\xE4\xB8\xAD\xE6\x96\x87\xF0\x9F\x98\x80");

    // Odd UTF-16 payload: still decodes (last byte dropped) but reports it.
    const DecodeResult odd = DecodeToUtf8(std::string("\xFF\xFE\x41\x00\x42", 5));
    CHECK(odd.ok);
    CHECK_FALSE(odd.error.empty());
    CHECK(odd.utf8 == "A");

    const DecodeResult gb = DecodeToUtf8("\xD6\xD0\xCE\xC4");
    CHECK(gb.ok);
    CHECK(gb.meta.encoding == EncodingKind::Gb18030);
    CHECK(gb.utf8 == "\xE4\xB8\xAD\xE6\x96\x87");

    const DecodeResult ansi = DecodeToUtf8("\x81");
    CHECK(ansi.ok);
    CHECK(ansi.meta.encoding == EncodingKind::Ansi);
    CHECK_FALSE(ansi.utf8.empty());

    const DecodeResult empty = DecodeToUtf8("");
    CHECK(empty.ok);
    CHECK(empty.utf8.empty());
    CHECK(empty.meta.byteSize == 0);
    CHECK(empty.meta.lineEnding == LineEnding::None);
}

TEST_CASE("Encode from UTF-8 is lossless and BOM aware", "[core][codec][encode]") {
    std::string out;
    std::string error;

    REQUIRE(EncodeFromUtf8("hello", EncodingKind::Utf8, &out, &error));
    CHECK(out == "hello");
    REQUIRE(EncodeFromUtf8("hello", EncodingKind::Utf8Bom, &out, &error));
    CHECK(out == "\xEF\xBB\xBF" "hello");

    REQUIRE(EncodeFromUtf8("\xE4\xB8\xAD\xE6\x96\x87", EncodingKind::Gb18030, &out, &error));
    CHECK(out == "\xD6\xD0\xCE\xC4");

    REQUIRE(EncodeFromUtf8("\xE4\xB8\xAD", EncodingKind::Utf16LE, &out, &error));
    REQUIRE(out.size() == 4);
    CHECK(static_cast<unsigned char>(out[0]) == 0xFF);
    CHECK(static_cast<unsigned char>(out[1]) == 0xFE);
    CHECK(out[2] == '\x2D');
    CHECK(out[3] == '\x4E');

    REQUIRE(EncodeFromUtf8("\xE4\xB8\xAD", EncodingKind::Utf16BE, &out, &error));
    REQUIRE(out.size() == 4);
    CHECK(static_cast<unsigned char>(out[0]) == 0xFE);
    CHECK(static_cast<unsigned char>(out[1]) == 0xFF);
    CHECK(out[2] == '\x4E');
    CHECK(out[3] == '\x2D');

    REQUIRE(EncodeFromUtf8("plain", EncodingKind::Ascii, &out, &error));
    CHECK(out == "plain");
    CHECK_FALSE(EncodeFromUtf8("\xE4\xB8\xAD", EncodingKind::Ascii, &out, &error));
    CHECK_FALSE(error.empty());

    REQUIRE(EncodeFromUtf8("plain", EncodingKind::Ansi, &out, &error));
    CHECK(out == "plain");

    // Unknown is treated as UTF-8 and invalid input is rejected.
    REQUIRE(EncodeFromUtf8("abc", EncodingKind::Unknown, &out, &error));
    CHECK(out == "abc");
    CHECK_FALSE(EncodeFromUtf8("a\x80", EncodingKind::Utf8, &out, &error));
    CHECK_FALSE(error.empty());
}

TEST_CASE("Encode / decode round trips preserve text and encoding", "[core][codec][roundtrip]") {
    struct Sample {
        std::string text;
        EncodingKind kind;
    };
    const Sample samples[] = {
        {"plain ascii", EncodingKind::Utf8},
        {"caf\xC3\xA9", EncodingKind::Utf8},
        {"\xE4\xB8\xAD\xE6\x96\x87\xE6\xB5\x8B\xE8\xAF\x95", EncodingKind::Gb18030},
        {"\xE4\xB8\xAD\xE6\x96\x87", EncodingKind::Utf16LE},
        {"\xE4\xB8\xAD\xE6\x96\x87", EncodingKind::Utf16BE},
        {"with BOM", EncodingKind::Utf8Bom},
    };
    for (const Sample& sample : samples) {
        std::string encoded;
        std::string error;
        REQUIRE(EncodeFromUtf8(sample.text, sample.kind, &encoded, &error));
        CHECK(error.empty());
        const DecodeResult decoded = DecodeToUtf8(encoded);
        CHECK(decoded.ok);
        CHECK(decoded.utf8 == sample.text);
        EncodingKind expectedEncoding = sample.kind;
        if (expectedEncoding == EncodingKind::Utf8) {
            bool pureAscii = true;
            for (const char value : sample.text) {
                if (static_cast<unsigned char>(value) >= 0x80u) {
                    pureAscii = false;
                    break;
                }
            }
            if (pureAscii) {
                expectedEncoding = EncodingKind::Ascii;
            }
        }
        CHECK(decoded.meta.encoding == expectedEncoding);
        CHECK(decoded.meta.hasBom ==
              (sample.kind == EncodingKind::Utf8Bom || sample.kind == EncodingKind::Utf16LE ||
               sample.kind == EncodingKind::Utf16BE));
    }
}

TEST_CASE("EOL statistics and dominant detection", "[core][codec][eol]") {
    EolStatistics none = AnalyzeLineEndings("no line breaks");
    CHECK(none.total() == 0);
    CHECK(none.crlf == 0);
    CHECK(none.lf == 0);
    CHECK(none.cr == 0);
    CHECK(none.mixedLines == 0);
    CHECK(none.dominant() == LineEnding::None);

    EolStatistics crlf = AnalyzeLineEndings("a\r\nb\r\n");
    CHECK(crlf.crlf == 2);
    CHECK(crlf.lf == 0);
    CHECK(crlf.cr == 0);
    CHECK(crlf.mixedLines == 0);
    CHECK(crlf.dominant() == LineEnding::Crlf);

    EolStatistics lf = AnalyzeLineEndings("a\nb\nc");
    CHECK(lf.lf == 2);
    CHECK(lf.dominant() == LineEnding::Lf);

    EolStatistics cr = AnalyzeLineEndings("a\rb\r");
    CHECK(cr.cr == 2);
    CHECK(cr.dominant() == LineEnding::Cr);

    EolStatistics mixed = AnalyzeLineEndings("a\r\nb\nc\rd");
    CHECK(mixed.crlf == 1);
    CHECK(mixed.lf == 1);
    CHECK(mixed.cr == 1);
    CHECK(mixed.total() == 3);
    CHECK(mixed.mixedLines == 2);
    CHECK(mixed.dominant() == LineEnding::Crlf);

    CHECK(DetectLineEnding("a\r\nb") == LineEnding::Crlf);
    CHECK(DetectLineEnding("a\nb") == LineEnding::Lf);
    CHECK(DetectLineEnding("a\rb") == LineEnding::Cr);
    CHECK(DetectLineEnding("abc") == LineEnding::None);
}

TEST_CASE("Line ending conversion is lossless for the chosen style", "[core][codec][eol]") {
    const std::string mixed = "a\r\nb\rc\nd";
    CHECK(ConvertLineEndings(mixed, LineEnding::Crlf) == "a\r\nb\r\nc\r\nd");
    CHECK(ConvertLineEndings(mixed, LineEnding::Lf) == "a\nb\nc\nd");
    CHECK(ConvertLineEndings(mixed, LineEnding::Cr) == "a\rb\rc\rd");
    CHECK(ConvertLineEndings(mixed, LineEnding::Mixed) == mixed);
    CHECK(ConvertLineEndings(mixed, LineEnding::None) == mixed);
    CHECK(NormalizeToLf(mixed) == "a\nb\nc\nd");
    CHECK(ConvertLineEndings("no newline", LineEnding::Crlf) == "no newline");
    CHECK(ConvertLineEndings("", LineEnding::Crlf).empty());
}

TEST_CASE("Mixed EOL bytes survive an unrelated line edit", "[core][codec][eol]") {
    const std::string original = "\xE7\xAC\xAC\xE4\xB8\x80\xE8\xA1\x8C\r\n"
                                 "\xE7\xAC\xAC\xE4\xBA\x8C\xE8\xA1\x8C\n"
                                 "\xE7\xAC\xAC\xE4\xB8\x89\xE8\xA1\x8C\r";  // 涓夎娣峰悎 EOL
    const DecodeResult decoded = DecodeToUtf8(original);
    REQUIRE(decoded.ok);
    CHECK(decoded.meta.eol.crlf == 1);
    CHECK(decoded.meta.eol.lf == 1);
    CHECK(decoded.meta.eol.cr == 1);
    CHECK(decoded.meta.lineEnding == LineEnding::Crlf);
    CHECK(decoded.meta.hadMixedEol);

    std::string edited = decoded.utf8;
    const std::size_t position = edited.find("\xE7\xAC\xAC\xE4\xBA\x8C\xE8\xA1\x8C");
    REQUIRE(position != std::string::npos);
    edited.replace(position, std::string("\xE7\xAC\xAC\xE4\xBA\x8C\xE8\xA1\x8C").size(), "SECOND");
    std::string reencoded;
    std::string error;
    REQUIRE(EncodeFromUtf8(edited, decoded.meta.encoding, &reencoded, &error));
    const std::string expected = "\xE7\xAC\xAC\xE4\xB8\x80\xE8\xA1\x8C\r\nSECOND\n"
                                 "\xE7\xAC\xAC\xE4\xB8\x89\xE8\xA1\x8C\r";
    CHECK(reencoded == expected);
}

TEST_CASE("Binary sniffing", "[core][codec][binary]") {
    CHECK_FALSE(LooksBinary(""));
    CHECK_FALSE(LooksBinary("plain text\nwith lines\r\n"));
    CHECK(LooksBinary(std::string("a\0b", 3)));
    std::string controls(32, '\x01');
    CHECK(LooksBinary(controls));
    CHECK_FALSE(LooksBinary("tab\tand\nnewline"));
    CHECK(LooksBinary(std::string_view("\x00\x01\x02\x03", 4)));
}

TEST_CASE("Encoding and line ending names", "[core][codec][names]") {
    CHECK(std::string(ToString(EncodingKind::Utf8)) == "UTF-8");
    CHECK(std::string(ToString(EncodingKind::Utf8Bom)) == "UTF-8 BOM");
    CHECK(std::string(ToString(EncodingKind::Utf16LE)) == "UTF-16 LE");
    CHECK(std::string(ToString(EncodingKind::Gb18030)) == "GB18030");
    CHECK(std::string(ToString(LineEnding::Crlf)) == "CRLF");
    CHECK(std::string(ToString(LineEnding::Lf)) == "LF");
    CHECK(std::string(ToString(LineEnding::Cr)) == "CR");

    CHECK(EncodingFromName("utf-8") == EncodingKind::Utf8);
    CHECK(EncodingFromName("UTF8") == EncodingKind::Utf8);
    CHECK(EncodingFromName("utf-8 bom") == EncodingKind::Utf8Bom);
    CHECK(EncodingFromName("utf-16le") == EncodingKind::Utf16LE);
    CHECK(EncodingFromName("utf-16 be") == EncodingKind::Utf16BE);
    CHECK(EncodingFromName("gbk") == EncodingKind::Gb18030);
    CHECK(EncodingFromName("gb18030") == EncodingKind::Gb18030);
    CHECK(EncodingFromName("ansi") == EncodingKind::Ansi);
    CHECK(EncodingFromName("ascii") == EncodingKind::Ascii);
    CHECK(EncodingFromName("auto") == EncodingKind::Unknown);
    CHECK(EncodingFromName("bogus") == EncodingKind::Unknown);

    CHECK(LineEndingFromName("crlf") == LineEnding::Crlf);
    CHECK(LineEndingFromName("LF") == LineEnding::Lf);
    CHECK(LineEndingFromName("cr") == LineEnding::Cr);
    CHECK(LineEndingFromName("mixed") == LineEnding::Mixed);
    CHECK(LineEndingFromName("auto") == LineEnding::None);
    CHECK(EncodingToName(EncodingKind::Utf16LE) == "UTF-16 LE");
}
