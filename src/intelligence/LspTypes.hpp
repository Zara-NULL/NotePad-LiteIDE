// SPDX-License-Identifier: MIT
// LSP value types shared by the client and the UI (Q-03: auto-discovered
// local servers only, zero bundling).
#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "core/Types.hpp"

namespace npide {

// LSP positions use UTF-16 code-unit columns.
struct LspPosition {
    std::size_t line = 0;
    std::size_t character = 0;
};

struct LspRange {
    LspPosition start;
    LspPosition end;
};

struct LspDiagnostic {
    LspRange range;
    int severity = 1;  // 1 error, 2 warning, 3 info, 4 hint
    std::string message;
    std::string source;
    std::string code;
};

struct LspLocation {
    std::string uri;
    LspRange range;
};

struct LspCompletionEntry {
    std::string label;
    std::string detail;
    std::string documentation;
    std::string insertText;
    std::string kind;         // "function", "variable", "class", ...
    int sortTextRank = 0;
    bool isSnippet = false;
};

struct LspSemanticToken {
    std::size_t line = 0;
    std::size_t startChar = 0;
    std::size_t length = 0;
    std::string tokenType;
    std::string tokenModifiers;
};

struct LspHover {
    bool valid = false;
    std::string markdown;
    LspRange range;
};

struct LspCodeAction {
    std::string title;
    std::string kind;
    bool isPreferred = false;
    // WorkspaceEdit entries: uri + edits.
    std::vector<std::pair<std::string, std::vector<TextEdit>>> edits;
};

enum class LspServerState : std::uint8_t {
    Stopped = 0,
    Starting,
    Ready,
    Failed,
    CircuitOpen,
};

const char* ToString(LspServerState state);

}  // namespace npide
