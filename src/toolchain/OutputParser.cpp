// SPDX-License-Identifier: MIT
// Compiler diagnostic parsing + console byte decoding (FR-26 / W5.6 / RSK-07).
// Encodings: valid UTF-8 is passed through, then UTF-16 BOM detection, then a
// strict CP_OEMCP attempt, then CP_ACP (Chinese GBK output never turns into
// mojibake). Positions are reported 1-based, exactly as compilers print them.
#include "toolchain/OutputParser.hpp"

#include <windows.h>

#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace npide {

namespace {

bool isDigit(char c) noexcept {
    return c >= '0' && c <= '9';
}

std::string_view trimLeftView(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    return text;
}

std::string_view trimRightView(std::string_view text) noexcept {
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
        text.remove_suffix(1);
    }
    return text;
}

std::string_view trimView(std::string_view text) noexcept {
    return trimRightView(trimLeftView(text));
}

std::string trimCopy(std::string_view text) {
    return std::string(trimView(text));
}

std::string lowerAscii(std::string_view text) {
    std::string lowered(text);
    for (char& c : lowered) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return lowered;
}

bool startsWithI(std::string_view text, std::string_view prefix) noexcept {
    return lowerAscii(text.substr(0, prefix.size())) == lowerAscii(prefix);
}

bool parseUnsigned(std::string_view text, std::size_t* cursor, int* value) noexcept {
    if (*cursor >= text.size() || !isDigit(text[*cursor])) {
        return false;
    }
    long long parsed = 0;
    while (*cursor < text.size() && isDigit(text[*cursor])) {
        if (parsed < 1000000) {
            parsed = parsed * 10 + static_cast<long long>(text[*cursor] - '0');
        }
        ++*cursor;
    }
    *value = static_cast<int>(parsed);
    return true;
}

struct SeverityMatch {
    Severity severity = Severity::Error;
    std::size_t length = 0;
};

std::optional<SeverityMatch> matchSeverityWord(std::string_view text) {
    struct Word {
        const char* text;
        Severity severity;
    };
    static constexpr Word kWords[] = {
        {"fatal error", Severity::Error}, {"error", Severity::Error},
        {"warning", Severity::Warning},   {"note", Severity::Information},
        {"info", Severity::Information},  {"remark", Severity::Hint},
    };
    for (const Word& word : kWords) {
        const std::size_t length = std::char_traits<char>::length(word.text);
        if (text.size() >= length && lowerAscii(text.substr(0, length)) == word.text) {
            const std::size_t next = length < text.size() ? length : text.size();
            const char follower = next < text.size() ? text[next] : ' ';
            if (next == text.size() || follower == ':' || follower == ' ' || follower == '\t') {
                return SeverityMatch{word.severity, length};
            }
        }
    }
    return std::nullopt;
}

std::string extractBracketCode(std::string_view message) {
    const std::size_t open = message.rfind("[-W");
    if (open == std::string_view::npos) {
        return std::string();
    }
    const std::size_t close = message.find(']', open);
    if (close == std::string_view::npos || close <= open + 2) {
        return std::string();
    }
    return std::string(message.substr(open + 1, close - open - 1));
}

// "C2065" / "LNK1104" / "D9002": letters immediately followed by digits.
std::string readDiagnosticCode(std::string_view text, std::size_t* cursor) {
    std::size_t position = *cursor;
    const std::size_t begin = position;
    while (position < text.size() && std::isalpha(static_cast<unsigned char>(text[position])) != 0) {
        ++position;
    }
    const std::size_t letters = position - begin;
    const std::size_t digitBegin = position;
    while (position < text.size() && isDigit(text[position])) {
        ++position;
    }
    const std::size_t digits = position - digitBegin;
    if (letters == 0 || digits == 0) {
        return std::string();
    }
    *cursor = position;
    return std::string(text.substr(begin, position - begin));
}

}  // namespace

// ---------------------------------------------------------------------------
// Console byte decoding
// ---------------------------------------------------------------------------
namespace {

bool isValidUtf8(std::string_view text) noexcept {
    std::size_t index = 0;
    while (index < text.size()) {
        const unsigned char lead = static_cast<unsigned char>(text[index]);
        std::size_t length = 1;
        unsigned int minimum = 0;
        char32_t codePoint = 0;
        if (lead < 0x80) {
            ++index;
            continue;
        } else if ((lead & 0xE0) == 0xC0) {
            length = 2;
            minimum = 0x80;
            codePoint = lead & 0x1Fu;
        } else if ((lead & 0xF0) == 0xE0) {
            length = 3;
            minimum = 0x800;
            codePoint = lead & 0x0Fu;
        } else if ((lead & 0xF8) == 0xF0) {
            length = 4;
            minimum = 0x10000;
            codePoint = lead & 0x07u;
        } else {
            return false;
        }
        if (index + length > text.size()) {
            return false;
        }
        for (std::size_t offset = 1; offset < length; ++offset) {
            const unsigned char continuation =
                static_cast<unsigned char>(text[index + offset]);
            if ((continuation & 0xC0) != 0x80) {
                return false;
            }
            codePoint = (codePoint << 6) | (continuation & 0x3Fu);
        }
        if (codePoint < minimum || codePoint > 0x10FFFF ||
            (codePoint >= 0xD800 && codePoint <= 0xDFFF)) {
            return false;
        }
        index += length;
    }
    return true;
}

std::optional<std::wstring> decodeMultibyte(std::string_view bytes, UINT codePage) {
    if (bytes.empty()) {
        return std::wstring();
    }
    const int length = MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS, bytes.data(),
                                           static_cast<int>(bytes.size()), nullptr, 0);
    if (length <= 0) {
        return std::nullopt;
    }
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    const int written = MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS, bytes.data(),
                                            static_cast<int>(bytes.size()), wide.data(), length);
    if (written <= 0) {
        return std::nullopt;
    }
    wide.resize(static_cast<std::size_t>(written));
    return wide;
}

std::wstring decodeUtf16(std::string_view bytes, bool bigEndian) {
    std::wstring wide;
    const std::size_t units = bytes.size() / 2;
    wide.reserve(units);
    for (std::size_t index = 0; index < units; ++index) {
        const unsigned char first = static_cast<unsigned char>(bytes[index * 2]);
        const unsigned char second = static_cast<unsigned char>(bytes[index * 2 + 1]);
        wide.push_back(static_cast<wchar_t>(bigEndian ? ((first << 8) | second)
                                                      : ((second << 8) | first)));
    }
    return wide;
}

std::optional<std::wstring> decodeMultibyteLenient(std::string_view bytes, UINT codePage) {
    if (bytes.empty()) {
        return std::wstring();
    }
    const int length = MultiByteToWideChar(codePage, 0, bytes.data(),
                                           static_cast<int>(bytes.size()), nullptr, 0);
    if (length <= 0) {
        return std::nullopt;
    }
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(codePage, 0, bytes.data(), static_cast<int>(bytes.size()), wide.data(),
                        length);
    return wide;
}

std::string wideToUtf8(std::wstring_view wide) {
    if (wide.empty()) {
        return std::string();
    }
    const int length = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (length <= 0) {
        return std::string();
    }
    std::string bytes(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), bytes.data(),
                        length, nullptr, nullptr);
    return bytes;
}

}  // namespace

std::string OutputParser::decodeLine(const std::string& rawBytes) {
    std::string_view bytes(rawBytes);
    if (bytes.empty()) {
        return std::string();
    }
    // UTF-8 BOM.
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB &&
        static_cast<unsigned char>(bytes[2]) == 0xBF) {
        bytes.remove_prefix(3);
        return isValidUtf8(bytes) ? std::string(bytes) : std::string();
    }
    // UTF-16 BOMs.
    if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF &&
        static_cast<unsigned char>(bytes[1]) == 0xFE) {
        return wideToUtf8(decodeUtf16(bytes.substr(2), false));
    }
    if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFE &&
        static_cast<unsigned char>(bytes[1]) == 0xFF) {
        return wideToUtf8(decodeUtf16(bytes.substr(2), true));
    }
    // Valid UTF-8 wins (NFR-06 / RSK-07).
    if (isValidUtf8(bytes)) {
        return std::string(bytes);
    }
    // Console output fallbacks: OEM first (SB-C02 context), then ANSI/GBK.
    if (const std::optional<std::wstring> wide = decodeMultibyte(bytes, CP_OEMCP);
        wide.has_value()) {
        return wideToUtf8(*wide);
    }
    if (const std::optional<std::wstring> wide = decodeMultibyte(bytes, CP_ACP);
        wide.has_value()) {
        return wideToUtf8(*wide);
    }
    if (const std::optional<std::wstring> wide = decodeMultibyteLenient(bytes, CP_ACP);
        wide.has_value()) {
        return wideToUtf8(*wide);
    }
    return std::string();
}

// ---------------------------------------------------------------------------
// Diagnostic parsing
// ---------------------------------------------------------------------------
OutputParser::OutputParser(ToolchainKind compiler) : compiler_(compiler) {}

void OutputParser::setCompiler(ToolchainKind compiler) {
    compiler_ = compiler;
}

ToolchainKind OutputParser::compiler() const {
    return compiler_;
}

std::vector<BuildDiagnostic> OutputParser::parseLine(std::string_view line) const {
    std::vector<BuildDiagnostic> diagnostics;
    line = trimRightView(line);
    if (line.empty()) {
        return diagnostics;
    }
    const std::string raw(line);
    auto emit = [&](BuildDiagnostic diagnostic) {
        diagnostic.raw = raw;
        if (diagnostic.compiler == ToolchainKind::Unknown) {
            diagnostic.compiler = compiler_;
        }
        diagnostics.push_back(std::move(diagnostic));
    };
    // Parses " severity [CODE]: message" and fills severity/code/message.
    auto parseSeverityTail = [](std::string_view text, Severity* severity, std::string* code,
                                std::string* message) -> bool {
        const std::string_view tail = trimLeftView(text);
        const std::optional<SeverityMatch> match = matchSeverityWord(tail);
        if (!match.has_value()) {
            return false;
        }
        std::string_view rest = trimLeftView(tail.substr(match->length));
        if (!rest.empty() && rest.front() != ':') {
            std::size_t codeCursor = 0;
            *code = readDiagnosticCode(rest, &codeCursor);
            if (!code->empty()) {
                rest = trimLeftView(rest.substr(codeCursor));
            }
        }
        if (rest.empty() || rest.front() != ':') {
            return false;
        }
        rest.remove_prefix(1);
        *severity = match->severity;
        const std::string_view trimmedMessage = trimView(rest);
        if (code->empty()) {
            *code = extractBracketCode(trimmedMessage);
        }
        *message = std::string(trimmedMessage);
        return true;
    };

    // ---- MSVC: "file(line,col): error C2065: message" ---------------------
    {
        const std::size_t open = line.find('(');
        if (open != std::string_view::npos && open > 0) {
            std::size_t cursor = open + 1;
            int lineNumber = 0;
            int columnNumber = 0;
            if (parseUnsigned(line, &cursor, &lineNumber)) {
                if (cursor < line.size() && line[cursor] == ',') {
                    ++cursor;
                    if (!parseUnsigned(line, &cursor, &columnNumber)) {
                        columnNumber = 0;
                    }
                }
                if (cursor < line.size() && line[cursor] == ')') {
                    ++cursor;
                    const std::string_view afterPosition = trimLeftView(line.substr(cursor));
                    if (!afterPosition.empty() && afterPosition.front() == ':') {
                        BuildDiagnostic diagnostic;
                        Severity severity = Severity::Error;
                        std::string code;
                        std::string message;
                        if (parseSeverityTail(afterPosition.substr(1), &severity, &code,
                                              &message)) {
                            diagnostic.file = trimCopy(line.substr(0, open));
                            diagnostic.line = lineNumber;
                            diagnostic.column = columnNumber;
                            diagnostic.severity = severity;
                            diagnostic.code = std::move(code);
                            diagnostic.message = std::move(message);
                            diagnostic.compiler = (compiler_ == ToolchainKind::ClangCl ||
                                                   compiler_ == ToolchainKind::Clang)
                                                      ? compiler_
                                                      : ToolchainKind::Msvc;
                            emit(std::move(diagnostic));
                            return diagnostics;
                        }
                    }
                }
            }
        }
    }

    // ---- GCC / Clang: "file:line[:col]: error: message" -------------------
    {
        std::size_t search = 0;
        while (search < line.size()) {
            const std::size_t colon = line.find(':', search);
            if (colon == std::string_view::npos) {
                break;
            }
            std::size_t cursor = colon + 1;
            int lineNumber = 0;
            if (parseUnsigned(line, &cursor, &lineNumber) && cursor < line.size() &&
                line[cursor] == ':') {
                const std::size_t positionColon = cursor;
                int columnNumber = 0;
                ++cursor;
                std::size_t probe = cursor;
                int possibleColumn = 0;
                if (parseUnsigned(line, &probe, &possibleColumn) && probe < line.size() &&
                    line[probe] == ':') {
                    columnNumber = possibleColumn;
                    cursor = probe;
                } else {
                    cursor = positionColon;
                }
                if (cursor < line.size() && line[cursor] == ':') {
                    const std::string_view tail = trimLeftView(line.substr(cursor + 1));
                    const std::size_t severityColon = tail.find(':');
                    if (severityColon != std::string_view::npos) {
                        const std::string_view head = trimView(tail.substr(0, severityColon));
                        const std::optional<SeverityMatch> severity = matchSeverityWord(head);
                        if (severity.has_value() && severity->length == head.size()) {
                            const std::string_view rest = trimLeftView(tail.substr(severityColon + 1));
                            BuildDiagnostic diagnostic;
                            diagnostic.file = trimCopy(line.substr(0, colon));
                            diagnostic.line = lineNumber;
                            diagnostic.column = columnNumber;
                            diagnostic.severity = severity->severity;
                            diagnostic.code = extractBracketCode(rest);
                            diagnostic.message = trimCopy(rest);
                            diagnostic.compiler = compiler_ == ToolchainKind::MinGw
                                                      ? ToolchainKind::MinGw
                                                      : ToolchainKind::Gcc;
                            emit(std::move(diagnostic));
                            return diagnostics;
                        }
                    }
                }
            }
            search = colon + 1;
        }
    }

    // ---- CMake: "CMake Error at file:line (message):" ---------------------
    {
        static constexpr const char* kMarkers[] = {"CMake Error at ", "CMake Warning at ",
                                                   "CMake Deprecation Warning at "};
        for (const char* marker : kMarkers) {
            if (!startsWithI(line, marker)) {
                continue;
            }
            const std::size_t markerLength = std::char_traits<char>::length(marker);
            const std::string_view rest = trimView(line.substr(markerLength));
            const std::size_t parenthesis = rest.find('(');
            const std::string_view location =
                trimView(parenthesis == std::string_view::npos ? rest : rest.substr(0, parenthesis));
            const std::string_view detail =
                parenthesis == std::string_view::npos
                    ? std::string_view()
                    : trimView(rest.substr(parenthesis));
            std::string fileText;
            int lineNumber = 0;
            int columnNumber = 0;
            bool locationOk = false;
            const std::size_t lastColon = location.rfind(':');
            if (lastColon != std::string_view::npos) {
                std::size_t cursor = lastColon + 1;
                if (parseUnsigned(location, &cursor, &lineNumber) && cursor == location.size()) {
                    const std::string_view beforeLine = location.substr(0, lastColon);
                    const std::size_t secondLast = beforeLine.rfind(':');
                    if (secondLast != std::string_view::npos) {
                        std::size_t columnCursor = secondLast + 1;
                        int possibleColumn = 0;
                        if (parseUnsigned(beforeLine, &columnCursor, &possibleColumn) &&
                            columnCursor == beforeLine.size()) {
                            columnNumber = possibleColumn;
                            fileText = trimCopy(beforeLine.substr(0, secondLast));
                        } else {
                            fileText = trimCopy(beforeLine);
                        }
                    } else {
                        fileText = trimCopy(beforeLine);
                    }
                    locationOk = true;
                }
            }
            if (!locationOk) {
                break;
            }
            BuildDiagnostic diagnostic;
            diagnostic.file = std::move(fileText);
            diagnostic.line = lineNumber;
            diagnostic.column = columnNumber;
            diagnostic.severity =
                startsWithI(marker, "CMake Error") ? Severity::Error : Severity::Warning;
            diagnostic.message = trimCopy(detail);
            diagnostic.compiler = ToolchainKind::CMake;
            emit(std::move(diagnostic));
            return diagnostics;
        }
    }

    // ---- Plain style: "fatal error C1083: ...", "LINK : warning LNK4098: ..."
    {
        const std::string_view trimmed = trimLeftView(line);
        BuildDiagnostic diagnostic;
        Severity severity = Severity::Error;
        std::string code;
        std::string message;
        if (parseSeverityTail(trimmed, &severity, &code, &message)) {
            diagnostic.severity = severity;
            diagnostic.code = std::move(code);
            diagnostic.message = std::move(message);
            diagnostic.compiler = ToolchainKind::Msvc;
            emit(std::move(diagnostic));
            return diagnostics;
        }
        const std::size_t colon = trimmed.find(':');
        if (colon != std::string_view::npos && colon > 0 && colon <= 32) {
            const std::string_view head = trimView(trimmed.substr(0, colon));
            const bool headLooksLikePath = head.find('\\') != std::string_view::npos ||
                                           head.find('/') != std::string_view::npos;
            if (!head.empty() && !headLooksLikePath) {
                BuildDiagnostic tokenDiagnostic;
                Severity tokenSeverity = Severity::Error;
                std::string tokenCode;
                std::string tokenMessage;
                if (parseSeverityTail(trimmed.substr(colon + 1), &tokenSeverity, &tokenCode,
                                      &tokenMessage)) {
                    tokenDiagnostic.file = std::string(head);
                    tokenDiagnostic.severity = tokenSeverity;
                    tokenDiagnostic.code = std::move(tokenCode);
                    tokenDiagnostic.message = std::move(tokenMessage);
                    tokenDiagnostic.compiler = ToolchainKind::Msvc;
                    emit(std::move(tokenDiagnostic));
                    return diagnostics;
                }
            }
        }
    }
    return diagnostics;
}

std::vector<BuildDiagnostic> OutputParser::parseAll(std::string_view utf8Output) const {
    std::vector<BuildDiagnostic> diagnostics;
    std::size_t begin = 0;
    while (begin <= utf8Output.size()) {
        std::size_t end = utf8Output.find('\n', begin);
        if (end == std::string_view::npos) {
            end = utf8Output.size();
        }
        std::string_view line = utf8Output.substr(begin, end - begin);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        const std::vector<BuildDiagnostic> lineDiagnostics = parseLine(line);
        diagnostics.insert(diagnostics.end(), lineDiagnostics.begin(), lineDiagnostics.end());
        begin = end + 1;
    }
    return diagnostics;
}

bool OutputParser::looksLikeVersionBanner(std::string_view line) {
    static constexpr const char* kBannerMarkers[] = {
        "microsoft (r) c/c++ optimizing compiler",
        "clang version",
        "gcc version",
        "cmake version",
        "ninja version",
        "msbuild version",
        "code generation for",
        "lua 5.",
        "luajit",
        "lua-language-server",
        "ccache version",
        "sccache",
        "lld ",
        "rustc ",
        "cargo ",
        "go version",
    };
    const std::string lowered = lowerAscii(line);
    for (const char* marker : kBannerMarkers) {
        if (lowered.find(marker) != std::string::npos) {
            return true;
        }
    }
    return false;
}

}  // namespace npide
