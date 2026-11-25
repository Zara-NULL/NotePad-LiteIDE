// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - fundamental value types shared by every layer.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace npide {

using Size = std::size_t;
using ByteOffset = std::size_t;

// Internal text representation is always UTF-8 (NFR-06).
using Utf8String = std::string;
using Utf8View = std::string_view;

// 0-based logical position. `column` counts UTF-8 *bytes* inside the line
// (fast for editing); UI/LSP convert to display columns explicitly.
struct Position {
    Size line = 0;
    Size column = 0;

    friend bool operator==(const Position&, const Position&) = default;
    friend auto operator<=>(const Position&, const Position&) = default;
};

struct Range {
    Position start;
    Position end;

    friend bool operator==(const Range&, const Range&) = default;
    bool empty() const { return start == end; }
};

// A selection / caret pair. anchor == position means no selection.
struct Caret {
    Position position;
    Position anchor;

    bool hasSelection() const { return position != anchor; }

    Range range() const {
        if (position < anchor) return Range{position, anchor};
        return Range{anchor, position};
    }
};

enum class Severity : std::uint8_t {
    Error = 0,
    Warning = 1,
    Information = 2,
    Hint = 3,
};

const char* ToString(Severity severity);

// A single text replacement (byte offsets in the UTF-8 buffer).
struct TextEdit {
    ByteOffset offset = 0;
    Size length = 0;
    Utf8String text;
};

// Result of an edit applied to a document buffer.
struct DocumentChange {
    ByteOffset offset = 0;
    Size removedLength = 0;
    Size insertedLength = 0;
    std::uint64_t oldRevision = 0;
    std::uint64_t newRevision = 0;
    bool undoRedo = false;
    // v1.4.1 T4.1 (UI-R10-01 / BR-90): undo()/redo() additionally report the
    // exact range they restored (recovered from the pre/post buffer with a
    // common-prefix / common-suffix diff). Views remap their collapsed fold
    // regions and snippet placeholders through this instead of treating every
    // restore as an edit on line 0. The line fields describe the affected span
    // in the *pre-restore* document; `lineDelta` is the net line-count change
    // (new - old). `restoreRangeValid` is false for oversized buffers, where the
    // restore stays opaque (old behaviour).
    bool restoreRangeValid = false;
    Size firstRestoredLine = 0;
    Size lastRestoredLine = 0;
    long long lineDelta = 0;
};

struct Diagnostic {
    Range range;
    Severity severity = Severity::Error;
    Utf8String message;
    Utf8String source;  // "tree-sitter", "clangd", "cl.exe", ...
    Utf8String code;    // compiler code / LSP code, may be empty
    std::string file;   // for workspace diagnostics
};

// Simple non-owning numeric clamp helper used by many layers.
template <typename T>
constexpr T Clamp(T value, T lo, T hi) {
    return value < lo ? lo : (value > hi ? hi : value);
}

}  // namespace npide
