// SPDX-License-Identifier: MIT
// StyleId helpers shared by the highlight mapper, theme engine and tests.
#include "intelligence/Types.hpp"

#include <cstddef>
#include <string>
#include <string_view>

#include "core/LanguageId.hpp"
#include "core/Types.hpp"

namespace npide {
namespace {

struct StyleNameEntry {
    StyleId style;
    const char* name;
};

constexpr StyleNameEntry kStyleNames[] = {
    {StyleId::Plain, "plain"},
    {StyleId::Keyword, "keyword"},
    {StyleId::Type, "type"},
    {StyleId::Function, "function"},
    {StyleId::String, "string"},
    {StyleId::Number, "number"},
    {StyleId::Comment, "comment"},
    {StyleId::Operator, "operator"},
    {StyleId::Punctuation, "punctuation"},
    {StyleId::Preprocessor, "preprocessor"},
    {StyleId::Constant, "constant"},
    {StyleId::Variable, "variable"},
    {StyleId::Parameter, "parameter"},
    {StyleId::Property, "property"},
    {StyleId::Macro, "macro"},
    {StyleId::Namespace, "namespace"},
    {StyleId::Tag, "tag"},
    {StyleId::Attribute, "attribute"},
    {StyleId::Heading, "heading"},
    {StyleId::Emphasis, "emphasis"},
    {StyleId::Link, "link"},
    {StyleId::Error, "error"},
    {StyleId::Invalid, "invalid"},
};

char asciiLower(char c) {
    if (c >= 'A' && c <= 'Z') return static_cast<char>(c - 'A' + 'a');
    return c;
}

std::string lowerAscii(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (char c : text) result.push_back(asciiLower(c));
    return result;
}

std::string_view stripDecorations(std::string_view name) {
    while (!name.empty() && (name.front() == '@' || name.front() == ' ')) name.remove_prefix(1);
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.remove_suffix(1);
    return name;
}

StyleId lookupExact(std::string_view name) {
    for (const StyleNameEntry& entry : kStyleNames) {
        if (name == entry.name) return entry.style;
    }
    // Common theme token aliases.
    if (name == "type.builtin" || name == "type.parameter") return StyleId::Type;
    if (name == "keyword.return" || name == "keyword.conditional" || name == "keyword.repeat" ||
        name == "keyword.function" || name == "keyword.operator" || name == "keyword.modifier" ||
        name == "keyword.declaration") {
        return StyleId::Keyword;
    }
    if (name == "keyword.directive") return StyleId::Preprocessor;
    if (name == "string.escape" || name == "string.special.key" || name == "string.quote") {
        return StyleId::String;
    }
    if (name == "function.call" || name == "function.builtin" || name == "function.macro" ||
        name == "function.special" || name == "method" || name == "method.call") {
        return StyleId::Function;
    }
    if (name == "variable.builtin" || name == "variable.member" || name == "variable.other") {
        return StyleId::Variable;
    }
    if (name == "variable.parameter" || name == "parameter.required") return StyleId::Parameter;
    if (name == "constant.builtin" || name == "boolean" || name == "constant.numeric") {
        return StyleId::Constant;
    }
    if (name == "punctuation.bracket" || name == "punctuation.delimiter" ||
        name == "punctuation.special" || name == "delimiter") {
        return StyleId::Punctuation;
    }
    if (name == "namespace" || name == "module" || name == "namespace.scope") {
        return StyleId::Namespace;
    }
    return StyleId::Count;
}

}  // namespace

const char* ToString(StyleId style) {
    const auto index = static_cast<std::size_t>(style);
    if (index >= std::size(kStyleNames)) return "plain";
    for (const StyleNameEntry& entry : kStyleNames) {
        if (entry.style == style) return entry.name;
    }
    return "plain";
}

StyleId StyleFromName(std::string_view name) {
    name = stripDecorations(name);
    if (name.empty()) return StyleId::Plain;
    const std::string lower = lowerAscii(name);
    std::string_view view(lower);
    // Exact match, then progressively drop dotted segments ("function.call"
    // -> "function"). Never loops more than the segment count.
    std::string_view candidate = view;
    while (!candidate.empty()) {
        const StyleId style = lookupExact(candidate);
        if (style != StyleId::Count) return style;
        const std::size_t dot = candidate.find_last_of('.');
        if (dot == std::string_view::npos) break;
        candidate = candidate.substr(0, dot);
    }
    return StyleId::Plain;
}

}  // namespace npide
