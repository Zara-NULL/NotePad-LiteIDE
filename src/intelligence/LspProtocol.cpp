// SPDX-License-Identifier: MIT
// JSON-RPC 2.0 framing / LSP payload parsing (internal helper TU).
#include "intelligence/LspProtocol.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "security/Limits.hpp"

#pragma warning(push)
#pragma warning(disable : 4244 4267 4456 4458 4459 4611 4820)
#include <nlohmann/json.hpp>
#pragma warning(pop)

namespace npide::lsp {
namespace {

using json = nlohmann::json;

std::string lowerAscii(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (char c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        result.push_back(c);
    }
    return result;
}

std::string trimView(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r')) ++begin;
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r')) --end;
    return std::string(text.substr(begin, end - begin));
}

LspPosition parsePosition(const json& value) {
    LspPosition position;
    if (value.is_object()) {
        position.line = value.value("line", static_cast<std::size_t>(0));
        position.character = value.value("character", static_cast<std::size_t>(0));
    }
    return position;
}

LspRange parseRange(const json& value) {
    LspRange range;
    if (!value.is_object()) return range;
    if (value.contains("start")) range.start = parsePosition(value["start"]);
    if (value.contains("end")) range.end = parsePosition(value["end"]);
    return range;
}

std::string markupToString(const json& value) {
    if (value.is_string()) return value.get<std::string>();
    if (value.is_object()) {
        if (value.contains("value") && value["value"].is_string()) return value["value"].get<std::string>();
    }
    if (value.is_array()) {
        std::string result;
        for (const json& part : value) {
            const std::string text = markupToString(part);
            if (!text.empty()) {
                if (!result.empty()) result += "\n\n";
                result += text;
            }
        }
        return result;
    }
    return {};
}

std::string completionKindName(int kind) {
    switch (kind) {
        case 1:
            return "text";
        case 2:
            return "method";
        case 3:
            return "function";
        case 4:
            return "constructor";
        case 5:
            return "field";
        case 6:
            return "variable";
        case 7:
            return "class";
        case 8:
            return "interface";
        case 9:
            return "module";
        case 10:
            return "property";
        case 11:
            return "unit";
        case 12:
            return "value";
        case 13:
            return "enum";
        case 14:
            return "keyword";
        case 15:
            return "snippet";
        case 16:
            return "color";
        case 17:
            return "file";
        case 18:
            return "reference";
        case 19:
            return "folder";
        case 20:
            return "enumMember";
        case 21:
            return "constant";
        case 22:
            return "struct";
        case 23:
            return "event";
        case 25:
            return "typeParameter";
        default:
            return "text";
    }
}

}  // namespace

std::string encodeFrame(std::string_view jsonBody) {
    std::string frame = "Content-Length: ";
    frame += std::to_string(jsonBody.size());
    frame += "\r\n\r\n";
    frame.append(jsonBody);
    return frame;
}

void FrameDecoder::append(std::string_view bytes) {
    if (buffer_.size() + bytes.size() > limits::kLspMaxMessageBytes + 4096) {
        lastError_ = "LSP 消息超过限制";
        buffer_.clear();
        return;
    }
    buffer_.append(bytes);
}

bool FrameDecoder::next(std::string& jsonBody) {
    while (true) {
        const std::size_t headerEnd = buffer_.find("\r\n\r\n");
        if (headerEnd == std::string::npos) return false;
        const std::string_view header = std::string_view(buffer_).substr(0, headerEnd);
        std::size_t contentLength = 0;
        bool hasLength = false;
        std::size_t lineStart = 0;
        while (lineStart < header.size()) {
            const std::size_t lineEnd = header.find("\r\n", lineStart);
            const std::string_view line =
                header.substr(lineStart, lineEnd == std::string_view::npos ? header.size() - lineStart
                                                                           : lineEnd - lineStart);
            const std::size_t colon = line.find(':');
            if (colon != std::string_view::npos) {
                const std::string key = lowerAscii(trimView(line.substr(0, colon)));
                if (key == "content-length") {
                    const std::string value = trimView(line.substr(colon + 1));
                    try {
                        contentLength = static_cast<std::size_t>(std::stoull(value));
                        hasLength = true;
                    } catch (...) {
                        hasLength = false;
                    }
                }
            }
            if (lineEnd == std::string_view::npos) break;
            lineStart = lineEnd + 2;
        }
        if (!hasLength || contentLength > limits::kLspMaxMessageBytes) {
            lastError_ = "LSP 帧头缺少 Content-Length 或超过限制";
            buffer_.erase(0, headerEnd + 4);
            return false;
        }
        const std::size_t bodyStart = headerEnd + 4;
        if (buffer_.size() < bodyStart + contentLength) return false;
        jsonBody.assign(buffer_, bodyStart, contentLength);
        buffer_.erase(0, bodyStart + contentLength);
        return true;
    }
}

void FrameDecoder::reset() {
    buffer_.clear();
    lastError_.clear();
}

std::string makeRequest(int id, std::string_view method, std::string_view paramsJson) {
    json request = json::object();
    request["jsonrpc"] = "2.0";
    request["id"] = id;
    request["method"] = std::string(method);
    if (!paramsJson.empty()) {
        json params = json::parse(paramsJson, nullptr, false);
        request["params"] = params.is_discarded() ? json::object() : params;
    } else {
        request["params"] = json::object();
    }
    return request.dump(-1, ' ', false, json::error_handler_t::replace);
}

std::string makeNotification(std::string_view method, std::string_view paramsJson) {
    json notification = json::object();
    notification["jsonrpc"] = "2.0";
    notification["method"] = std::string(method);
    if (!paramsJson.empty()) {
        json params = json::parse(paramsJson, nullptr, false);
        notification["params"] = params.is_discarded() ? json::object() : params;
    }
    return notification.dump(-1, ' ', false, json::error_handler_t::replace);
}

std::string makeResultResponse(int id, std::string_view resultJson) {
    json response = json::object();
    response["jsonrpc"] = "2.0";
    response["id"] = id;
    const json result = json::parse(resultJson, nullptr, false);
    response["result"] = result.is_discarded() ? json() : result;
    return response.dump(-1, ' ', false, json::error_handler_t::replace);
}

std::string makeErrorResponse(int id, int code, std::string_view message) {
    json response = json::object();
    response["jsonrpc"] = "2.0";
    response["id"] = id;
    json error = json::object();
    error["code"] = code;
    error["message"] = std::string(message);
    response["error"] = std::move(error);
    return response.dump(-1, ' ', false, json::error_handler_t::replace);
}

std::string makeResultForRequest(const Message& request, std::string_view resultJson) {
    // Echo the exact id type: a server using `"id": "abc"` (or `"id": 0`) only
    // matches a response whose id has the same JSON type and value.
    json response = json::object();
    response["jsonrpc"] = "2.0";
    if (request.hasId) {
        if (request.idIsString) {
            response["id"] = request.stringId;
        } else {
            response["id"] = request.id;
        }
    } else {
        response["id"] = nullptr;
    }
    const json result = json::parse(resultJson, nullptr, false);
    response["result"] = result.is_discarded() ? json() : result;
    return response.dump(-1, ' ', false, json::error_handler_t::replace);
}

std::string makeErrorForRequest(const Message& request, int code, std::string_view message) {
    json response = json::object();
    response["jsonrpc"] = "2.0";
    if (request.hasId) {
        if (request.idIsString) {
            response["id"] = request.stringId;
        } else {
            response["id"] = request.id;
        }
    } else {
        response["id"] = nullptr;
    }
    json error = json::object();
    error["code"] = code;
    error["message"] = std::string(message);
    response["error"] = std::move(error);
    return response.dump(-1, ' ', false, json::error_handler_t::replace);
}

Message parseMessage(std::string_view jsonText) {
    Message message;
    message.raw = std::string(jsonText);
    const json parsed = json::parse(jsonText, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return message;
    // T2.1 / SR-20: `hasId` is the discriminator, never `id != 0`. JSON-RPC 2.0
    // allows integer ids (including 0) and string ids; both must be recognised
    // as ServerRequest and echoed back with the same JSON type.
    const auto idIt = parsed.find("id");
    if (idIt != parsed.end()) {
        if (idIt->is_number_integer()) {
            message.hasId = true;
            message.id = idIt->get<int>();
        } else if (idIt->is_number_unsigned()) {
            message.hasId = true;
            message.id = static_cast<int>(idIt->get<unsigned long long>());
        } else if (idIt->is_string()) {
            message.hasId = true;
            message.idIsString = true;
            message.stringId = idIt->get<std::string>();
        } else if (idIt->is_number()) {
            // JSON-RPC forbids fractional ids; treat them as an integer id.
            message.hasId = true;
            message.id = static_cast<int>(idIt->get<double>());
        }
        // `"id": null` is only legal on a Response (parse error): no request id.
    }
    if (parsed.contains("method") && parsed["method"].is_string()) {
        message.method = parsed["method"].get<std::string>();
        if (parsed.contains("params")) message.params = parsed["params"].dump();
        message.kind = message.hasId ? MessageKind::ServerRequest : MessageKind::Notification;
        return message;
    }
    if (parsed.contains("error")) {
        message.kind = MessageKind::ErrorResponse;
        if (parsed["error"].is_object()) {
            if (parsed["error"].contains("message") && parsed["error"]["message"].is_string()) {
                message.errorMessage = parsed["error"]["message"].get<std::string>();
            }
        }
        return message;
    }
    if (parsed.contains("result")) {
        message.kind = MessageKind::Response;
        message.result = parsed["result"].dump();
        return message;
    }
    return message;
}

int parseDiagnosticsParams(std::string_view params, std::string* uri,
                           std::vector<LspDiagnostic>* diagnostics) {
    if (uri != nullptr) uri->clear();
    if (diagnostics != nullptr) diagnostics->clear();
    const json parsed = json::parse(params, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return -1;
    if (uri != nullptr && parsed.contains("uri") && parsed["uri"].is_string()) {
        *uri = parsed["uri"].get<std::string>();
    }
    int count = 0;
    if (diagnostics != nullptr && parsed.contains("diagnostics") && parsed["diagnostics"].is_array()) {
        for (const json& item : parsed["diagnostics"]) {
            LspDiagnostic diagnostic;
            if (item.contains("range")) diagnostic.range = parseRange(item["range"]);
            diagnostic.severity = item.value("severity", 1);
            diagnostic.message = item.value("message", std::string());
            diagnostic.source = item.value("source", std::string());
            if (item.contains("code")) {
                if (item["code"].is_string()) diagnostic.code = item["code"].get<std::string>();
                else if (item["code"].is_number_integer()) diagnostic.code = std::to_string(item["code"].get<long long>());
            }
            diagnostics->push_back(std::move(diagnostic));
            ++count;
        }
    }
    return count;
}

std::vector<LspCompletionEntry> parseCompletionResult(std::string_view resultJson) {
    std::vector<LspCompletionEntry> result;
    const json parsed = json::parse(resultJson, nullptr, false);
    if (parsed.is_discarded()) return result;
    const json* items = nullptr;
    if (parsed.is_array()) {
        items = &parsed;
    } else if (parsed.is_object() && parsed.contains("items") && parsed["items"].is_array()) {
        items = &parsed["items"];
    }
    if (items == nullptr) return result;
    result.reserve(items->size());
    for (const json& item : *items) {
        if (!item.is_object()) continue;
        LspCompletionEntry entry;
        entry.label = item.value("label", std::string());
        entry.detail = item.value("detail", std::string());
        if (item.contains("documentation")) entry.documentation = markupToString(item["documentation"]);
        entry.insertText = item.value("insertText", std::string());
        if (item.contains("textEdit") && item["textEdit"].is_object()) {
            if (item["textEdit"].contains("newText") && item["textEdit"]["newText"].is_string()) {
                entry.insertText = item["textEdit"]["newText"].get<std::string>();
            }
        }
        entry.kind = completionKindName(item.value("kind", 1));
        entry.sortTextRank = 0;
        entry.isSnippet = item.value("insertTextFormat", 1) == 2;
        result.push_back(std::move(entry));
    }
    return result;
}

std::vector<LspLocation> parseLocations(std::string_view resultJson) {
    std::vector<LspLocation> result;
    const json parsed = json::parse(resultJson, nullptr, false);
    if (parsed.is_discarded() || parsed.is_null()) return result;
    const auto addLocation = [&result](const json& item) {
        if (!item.is_object()) return;
        LspLocation location;
        if (item.contains("uri") && item["uri"].is_string()) {
            location.uri = item["uri"].get<std::string>();
            if (item.contains("range")) location.range = parseRange(item["range"]);
            result.push_back(std::move(location));
        } else if (item.contains("targetUri") && item["targetUri"].is_string()) {
            location.uri = item["targetUri"].get<std::string>();
            if (item.contains("targetSelectionRange")) location.range = parseRange(item["targetSelectionRange"]);
            else if (item.contains("targetRange")) location.range = parseRange(item["targetRange"]);
            result.push_back(std::move(location));
        }
    };
    if (parsed.is_array()) {
        for (const json& item : parsed) addLocation(item);
    } else if (parsed.is_object()) {
        addLocation(parsed);
    }
    return result;
}

LspHover parseHover(std::string_view resultJson) {
    LspHover hover;
    const json parsed = json::parse(resultJson, nullptr, false);
    if (parsed.is_discarded() || parsed.is_null() || !parsed.is_object()) return hover;
    if (parsed.contains("contents")) hover.markdown = markupToString(parsed["contents"]);
    if (parsed.contains("range")) hover.range = parseRange(parsed["range"]);
    hover.valid = !hover.markdown.empty();
    return hover;
}

SignatureHelp parseSignatureHelp(std::string_view resultJson) {
    SignatureHelp help;
    const json parsed = json::parse(resultJson, nullptr, false);
    if (parsed.is_discarded() || parsed.is_null() || !parsed.is_object()) return help;
    if (parsed.contains("signatures") && parsed["signatures"].is_array()) {
        for (const json& signature : parsed["signatures"]) {
            if (!signature.is_object()) continue;
            help.signatureLabels.push_back(signature.value("label", std::string()));
        }
        help.activeSignature = parsed.value("activeSignature", static_cast<std::size_t>(0));
        help.activeParameter = parsed.value("activeParameter", static_cast<std::size_t>(0));
        if (help.activeSignature >= help.signatureLabels.size() && !help.signatureLabels.empty()) {
            help.activeSignature = 0;
        }
        help.valid = !help.signatureLabels.empty();
        if (parsed.contains("signatures") && help.activeSignature < parsed["signatures"].size()) {
            const json& active = parsed["signatures"][help.activeSignature];
            if (active.contains("documentation")) help.documentation = markupToString(active["documentation"]);
        }
    }
    return help;
}

std::vector<ProtocolCodeAction> parseCodeActions(std::string_view resultJson) {
    std::vector<ProtocolCodeAction> result;
    const json parsed = json::parse(resultJson, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_array()) return result;
    for (const json& item : parsed) {
        if (!item.is_object()) continue;
        ProtocolCodeAction action;
        action.title = item.value("title", std::string());
        action.kind = item.value("kind", std::string());
        action.isPreferred = item.value("isPreferred", false);
        if (item.contains("edit") && item["edit"].is_object() && item["edit"].contains("changes") &&
            item["edit"]["changes"].is_object()) {
            for (auto it = item["edit"]["changes"].begin(); it != item["edit"]["changes"].end(); ++it) {
                std::vector<ProtocolTextEdit> edits;
                if (it.value().is_array()) {
                    for (const json& edit : it.value()) {
                        if (!edit.is_object()) continue;
                        ProtocolTextEdit textEdit;
                        if (edit.contains("range")) textEdit.range = parseRange(edit["range"]);
                        textEdit.newText = edit.value("newText", std::string());
                        edits.push_back(std::move(textEdit));
                    }
                }
                if (!edits.empty()) action.edits.emplace_back(it.key(), std::move(edits));
            }
        }
        result.push_back(std::move(action));
    }
    return result;
}

std::vector<std::string> parseSemanticTokenLegend(std::string_view initializeResultJson) {
    std::vector<std::string> types;
    const json parsed = json::parse(initializeResultJson, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return types;
    if (!parsed.contains("capabilities") || !parsed["capabilities"].is_object()) return types;
    const json& capabilities = parsed["capabilities"];
    if (!capabilities.contains("semanticTokensProvider") || !capabilities["semanticTokensProvider"].is_object()) {
        return types;
    }
    const json& provider = capabilities["semanticTokensProvider"];
    if (!provider.contains("legend") || !provider["legend"].is_object()) return types;
    const json& legend = provider["legend"];
    if (legend.contains("tokenTypes") && legend["tokenTypes"].is_array()) {
        for (const json& type : legend["tokenTypes"]) {
            if (type.is_string()) types.push_back(type.get<std::string>());
        }
    }
    return types;
}

std::vector<LspSemanticToken> parseSemanticTokens(std::string_view resultJson,
                                                  const std::vector<std::string>& tokenTypes) {
    std::vector<LspSemanticToken> result;
    const json parsed = json::parse(resultJson, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return result;
    if (!parsed.contains("data") || !parsed["data"].is_array()) return result;
    const json& data = parsed["data"];
    std::size_t line = 0;
    std::size_t character = 0;
    for (std::size_t i = 0; i + 4 < data.size(); i += 5) {
        const std::size_t deltaLine = data[i].get<std::size_t>();
        const std::size_t deltaChar = data[i + 1].get<std::size_t>();
        const std::size_t length = data[i + 2].get<std::size_t>();
        const std::size_t tokenType = data[i + 3].get<std::size_t>();
        const std::size_t modifiers = data[i + 4].get<std::size_t>();
        line += deltaLine;
        character = deltaLine == 0 ? character + deltaChar : deltaChar;
        LspSemanticToken token;
        token.line = line;
        token.startChar = character;
        token.length = length;
        token.tokenType = tokenType < tokenTypes.size() ? tokenTypes[tokenType] : std::to_string(tokenType);
        token.tokenModifiers = std::to_string(modifiers);
        result.push_back(std::move(token));
    }
    return result;
}

}  // namespace npide::lsp
