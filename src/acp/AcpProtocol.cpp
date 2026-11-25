// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01): NDJSON + JSON-RPC 2.0 wire layer.
#include "acp/AcpProtocol.hpp"

#include <algorithm>
#include <cstddef>
#include <string>

#include "security/Limits.hpp"

namespace npide::acp {
namespace {

// Never log to stdout from this module (SR-22 ①): it is the protocol channel in
// --acp-server mode. The protocol layer stays silent by design; callers own
// diagnostics (core/Log -> SanitizedLogger).

bool IsValidIdValue(const Json& value) {
    return value.is_number_integer() || value.is_number_unsigned() || value.is_string() ||
           value.is_null();
}

}  // namespace

std::size_t maxLineBytes() { return limits::kAcpMaxLineBytes; }

std::string encodeMessage(const std::string& json) {
    std::string line = json;
    line.push_back('\n');
    return line;
}

// ---------------------------------------------------------------- ids

JsonRpcId JsonRpcId::FromJson(const Json& value) {
    JsonRpcId id;
    if (value.is_null()) {
        // Explicit JSON null: a first-class id, distinct from "no id member".
        id.hasValue = true;
        id.isNull = true;
        return id;
    }
    if (value.is_number_integer()) {
        id.hasValue = true;
        id.number = value.get<long long>();
        return id;
    }
    if (value.is_number_unsigned()) {
        id.hasValue = true;
        id.number = static_cast<long long>(value.get<unsigned long long>());
        return id;
    }
    if (value.is_string()) {
        id.hasValue = true;
        id.isString = true;
        id.text = value.get<std::string>();
        return id;
    }
    return id;  // hasValue == false: unsupported id type
}

Json JsonRpcId::ToJson() const {
    if (!hasValue) return Json();
    if (isNull) return Json(nullptr);
    if (isString) return Json(text);
    return Json(number);
}

std::string JsonRpcId::Key() const {
    if (!hasValue) return "none:null";
    if (isNull) return "z:null";
    if (isString) return "s:" + text;
    return "n:" + std::to_string(number);
}

// ---------------------------------------------------------------- encode

std::string encodeFrame(const Json& message) {
    // dump() is compact (no whitespace/newlines) and escapes control characters,
    // so one JSON object can never break the NDJSON framing.
    return message.dump() + "\n";
}

Json MakeRequest(const JsonRpcId& id, std::string_view method, const Json& params) {
    Json object = Json::object();
    object["jsonrpc"] = "2.0";
    object["id"] = id.ToJson();
    object["method"] = std::string(method);
    if (!params.is_null()) object["params"] = params;
    return object;
}

Json MakeNotification(std::string_view method, const Json& params) {
    Json object = Json::object();
    object["jsonrpc"] = "2.0";
    object["method"] = std::string(method);
    if (!params.is_null()) object["params"] = params;
    return object;
}

Json MakeResult(const JsonRpcId& id, const Json& result) {
    Json object = Json::object();
    object["jsonrpc"] = "2.0";
    object["id"] = id.ToJson();
    object["result"] = result.is_null() ? Json::object() : result;
    return object;
}

Json MakeError(const JsonRpcId& id, int code, std::string_view message, const Json& data) {
    Json error = Json::object();
    error["code"] = code;
    error["message"] = std::string(message);
    if (!data.is_null()) error["data"] = data;
    Json object = Json::object();
    object["jsonrpc"] = "2.0";
    object["id"] = id.ToJson();
    object["error"] = std::move(error);
    return object;
}

std::string encodeRequest(const JsonRpcId& id, std::string_view method, const Json& params) {
    return encodeFrame(MakeRequest(id, method, params));
}

std::string encodeNotification(std::string_view method, const Json& params) {
    return encodeFrame(MakeNotification(method, params));
}

std::string encodeResult(const JsonRpcId& id, const Json& result) {
    return encodeFrame(MakeResult(id, result));
}

std::string encodeError(const JsonRpcId& id, int code, std::string_view message,
                        const Json& data) {
    return encodeFrame(MakeError(id, code, message, data));
}

// ---------------------------------------------------------------- parse

std::optional<Json> parseJson(std::string_view text, std::string* error) {
    if (text.empty()) {
        if (error != nullptr) *error = "empty JSON payload";
        return std::nullopt;
    }
    Json parsed = Json::parse(text.begin(), text.end(), nullptr, /*allow_exceptions=*/false);
    if (parsed.is_discarded()) {
        if (error != nullptr) *error = "malformed JSON";
        return std::nullopt;
    }
    if (!parsed.is_object()) {
        if (error != nullptr) *error = "JSON-RPC payload must be an object";
        return std::nullopt;
    }
    return parsed;
}

// ---------------------------------------------------------------- line window

std::string ApplyLineWindow(std::string_view content, std::int64_t line,
                            std::int64_t limit) {
    if (line <= 1 && limit <= 0) return std::string(content);
    std::size_t offset = 0;
    for (std::int64_t skipped = 1; skipped < line && offset < content.size(); ++skipped) {
        const std::size_t newline = content.find('\n', offset);
        if (newline == std::string_view::npos) {
            offset = content.size();
            break;
        }
        offset = newline + 1;
    }
    std::size_t end = content.size();
    if (limit > 0) {
        std::size_t cursor = offset;
        for (std::int64_t consumed = 0; consumed < limit; ++consumed) {
            const std::size_t newline = content.find('\n', cursor);
            if (newline == std::string_view::npos) {
                end = content.size();
                break;
            }
            cursor = newline + 1;
            end = cursor;
        }
    }
    if (offset >= end) return {};
    return std::string(content.substr(offset, end - offset));
}

// ---------------------------------------------------------------- parse

std::optional<JsonRpcMessage> parseLine(std::string_view line, std::string* error) {
    if (error != nullptr) error->clear();
    std::string_view trimmed = line;
    while (!trimmed.empty() && (trimmed.back() == '\r' || trimmed.back() == '\n')) {
        trimmed.remove_suffix(1);
    }
    if (trimmed.empty()) {
        if (error != nullptr) *error = "empty NDJSON line";
        return std::nullopt;
    }
    if (trimmed.find('\n') != std::string_view::npos ||
        trimmed.find('\r') != std::string_view::npos) {
        if (error != nullptr) *error = "embedded newline inside a JSON-RPC frame";
        return std::nullopt;
    }
    const auto parsed = parseJson(trimmed, error);
    if (!parsed.has_value()) return std::nullopt;
    const Json& object = *parsed;

    if (const auto jsonrpc = object.find("jsonrpc"); jsonrpc != object.end()) {
        if (!jsonrpc->is_string() || jsonrpc->get<std::string>() != "2.0") {
            if (error != nullptr) *error = "unsupported jsonrpc version";
            return std::nullopt;
        }
    }

    JsonRpcMessage message;
    const auto idIt = object.find("id");
    if (idIt != object.end()) {
        message.id = JsonRpcId::FromJson(*idIt);
        if (!message.id.hasValue) {
            if (error != nullptr) *error = "invalid JSON-RPC id type";
            return std::nullopt;
        }
    }

    const auto methodIt = object.find("method");
    if (methodIt != object.end()) {
        if (!methodIt->is_string() || methodIt->get<std::string>().empty()) {
            if (error != nullptr) *error = "method must be a non-empty string";
            return std::nullopt;
        }
        message.method = methodIt->get<std::string>();
        const auto paramsIt = object.find("params");
        message.params = paramsIt == object.end() ? Json::object() : *paramsIt;
        message.kind = message.id.hasValue ? MessageKind::Request : MessageKind::Notification;
        return message;
    }

    const auto resultIt = object.find("result");
    const auto errorIt = object.find("error");
    if (resultIt != object.end()) {
        message.kind = MessageKind::Response;
        message.result = *resultIt;
        return message;
    }
    if (errorIt != object.end()) {
        message.kind = MessageKind::ErrorResponse;
        if (!errorIt->is_object()) {
            if (error != nullptr) *error = "error member must be an object";
            return std::nullopt;
        }
        const auto codeIt = errorIt->find("code");
        const auto textIt = errorIt->find("message");
        message.errorCode = codeIt != errorIt->end() && codeIt->is_number_integer()
                                ? codeIt->get<int>()
                                : kInternalError;
        message.errorMessage = textIt != errorIt->end() && textIt->is_string()
                                   ? textIt->get<std::string>()
                                   : std::string("unknown error");
        const auto dataIt = errorIt->find("data");
        if (dataIt != errorIt->end()) message.errorData = *dataIt;
        return message;
    }

    message.kind = MessageKind::Invalid;
    if (error != nullptr) *error = "object has neither method, result nor error";
    return std::nullopt;
}

// ---------------------------------------------------------------- framer

NdjsonFramer::NdjsonFramer(std::size_t maxLineBytesValue)
    : maxLineBytes_(maxLineBytesValue == 0 ? maxLineBytes() : maxLineBytesValue) {}

bool NdjsonFramer::feed(std::string_view bytes, std::vector<std::string>* lines,
                        std::string* error) {
    if (error != nullptr) error->clear();
    if (bytes.empty()) return true;
    // Over-limit recovery: drop the remainder of the offending line up to (and
    // including) its '\n' before looking at anything after it, so the tail can
    // never be parsed as a new frame.
    if (discarding_) {
        const std::size_t newline = bytes.find('\n');
        if (newline == std::string_view::npos) return true;
        bytes.remove_prefix(newline + 1);
        discarding_ = false;
        if (bytes.empty()) return true;
    }
    // Fail before growing the buffer: a peer that never sends '\n' must not be
    // able to make the process allocate without bound.
    if (buffer_.size() + bytes.size() > maxLineBytes_ &&
        bytes.find('\n') == std::string_view::npos) {
        buffer_.clear();
        discarding_ = true;
        if (error != nullptr) {
            *error = "NDJSON line exceeds " + std::to_string(maxLineBytes_) + " bytes";
        }
        return false;
    }
    buffer_.append(bytes.data(), bytes.size());

    std::size_t start = 0;
    bool overLimit = false;
    for (;;) {
        const std::size_t newline = buffer_.find('\n', start);
        if (newline == std::string::npos) break;
        std::string_view candidate(buffer_.data() + start, newline - start);
        start = newline + 1;
        if (!candidate.empty() && candidate.back() == '\r') candidate.remove_suffix(1);
        // Empty lines (a peer flushing two newlines) are harmless; skip them.
        if (candidate.empty()) continue;
        if (candidate.size() > maxLineBytes_) {
            // A complete oversized line is skipped as a whole; the following
            // frames on the same chunk stay parseable.
            overLimit = true;
            continue;
        }
        if (lines != nullptr) lines->emplace_back(candidate);
    }
    buffer_.erase(0, start);
    if (buffer_.size() > maxLineBytes_) {
        buffer_.clear();
        discarding_ = true;
        overLimit = true;
    }
    if (overLimit) {
        if (error != nullptr) {
            *error = "NDJSON line exceeds " + std::to_string(maxLineBytes_) + " bytes";
        }
        return false;
    }
    return true;
}

bool NdjsonFramer::finish(std::string* leftover, std::string* error) {
    if (error != nullptr) error->clear();
    if (leftover != nullptr) leftover->assign(discarding_ ? std::string() : buffer_);
    if (discarding_ || buffer_.size() > maxLineBytes_) {
        if (error != nullptr) {
            *error = "NDJSON line exceeds " + std::to_string(maxLineBytes_) + " bytes";
        }
        buffer_.clear();
        discarding_ = false;
        return false;
    }
    buffer_.clear();
    return true;
}

void NdjsonFramer::reset() {
    buffer_.clear();
    discarding_ = false;
}

}  // namespace npide::acp
