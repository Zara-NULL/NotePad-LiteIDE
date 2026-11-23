// SPDX-License-Identifier: MIT
// Shared code-intelligence value types (highlighting / navigation / fixes).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/Types.hpp"

namespace npide {

enum class StyleId : std::uint8_t {
    Plain = 0,
    Keyword,
    Type,
    Function,
    String,
    Number,
    Comment,
    Operator,
    Punctuation,
    Preprocessor,
    Constant,
    Variable,
    Parameter,
    Property,
    Macro,
    Namespace,
    Tag,
    Attribute,
    Heading,
    Emphasis,
    Link,
    Error,
    Invalid,
    Count,
};

const char* ToString(StyleId style);
StyleId StyleFromName(std::string_view name);

struct StyledSpan {
    Size line = 0;
    Size startColumn = 0;  // UTF-8 byte column
    Size endColumn = 0;
    StyleId style = StyleId::Plain;
};

struct BreadcrumbNode {
    std::string label;
    std::string kind;   // namespace/class/struct/function/method/module/table/json-object/json-array/json-index/file
    Range range;
};

struct OutlineNode {
    std::string label;
    std::string kind;
    Range range;
    Size depth = 0;
};

struct FoldRegion {
    Size startLine = 0;
    Size endLine = 0;  // inclusive
};

struct BracketMatch {
    Size openOffset = 0;
    Size closeOffset = 0;
};

struct SignatureParameter {
    std::string label;
    std::string documentation;
};

struct SignatureHelp {
    bool valid = false;
    std::vector<std::string> signatureLabels;
    std::size_t activeSignature = 0;
    std::size_t activeParameter = 0;
    std::string documentation;
};

// Aggregated per-document analysis state (produced by DocumentAnalyzer).
struct AnalysisResult {
    std::uint64_t revision = 0;
    LanguageId language = LanguageId::PlainText;
    bool treeSitterAvailable = false;
    bool degraded = false;
    std::string degradationReason;

    // Only the requested viewport (+padding) is highlighted.
    std::vector<StyledSpan> highlights;
    std::vector<Diagnostic> syntaxDiagnostics;
    std::vector<FoldRegion> folds;
    std::vector<BreadcrumbNode> breadcrumbs;
    std::vector<OutlineNode> outline;
    std::vector<std::pair<Size, Size>> matchingBrackets;  // sorted open offsets
};

}  // namespace npide
