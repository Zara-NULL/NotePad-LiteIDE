// SPDX-License-Identifier: MIT
// Compiler diagnostics extraction from raw build output (FR-26 / W5.6 / RSK-07).
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/Types.hpp"
#include "toolchain/ToolchainTypes.hpp"

namespace npide {

struct BuildDiagnostic {
    std::string file;
    int line = 0;         // 1-based
    int column = 0;       // 1-based (0 when unknown)
    Severity severity = Severity::Error;
    std::string code;     // C2065 / -Wunused...
    std::string message;
    std::string raw;
    ToolchainKind compiler = ToolchainKind::Unknown;
};

class OutputParser {
public:
    OutputParser() = default;
    explicit OutputParser(ToolchainKind compiler);

    void setCompiler(ToolchainKind compiler);
    ToolchainKind compiler() const;

    // Feeds one already-decoded UTF-8 line; returns any diagnostics found.
    std::vector<BuildDiagnostic> parseLine(std::string_view line) const;

    // Decodes raw process bytes using UTF-8 validity, then OEM/ACP fallback.
    static std::string decodeLine(const std::string& rawBytes);

    // Parses a whole compiler output blob (tests / paste-in restore).
    std::vector<BuildDiagnostic> parseAll(std::string_view utf8Output) const;

    // Recognizes the "compiler version banner" line (for the output panel).
    static bool looksLikeVersionBanner(std::string_view line);

private:
    ToolchainKind compiler_ = ToolchainKind::Unknown;
};

}  // namespace npide
