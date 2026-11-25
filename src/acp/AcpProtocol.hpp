// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01): Agent Client Protocol wire layer.
//
// ACP runs JSON-RPC 2.0 over **NDJSON** (one compact JSON object per UTF-8
// line) on the local stdin/stdout pipes of a child process. There is no
// socket/HTTP import anywhere in this module (RED-11 / SV-12): the transport is
// the operating system's anonymous pipes created by ProcessRunner.
//
// This file deliberately contains no UI/D2D/Win32 dependency (NFR-09): it is
// only the framing + JSON-RPC message model reused by AcpClient (mode A),
// AcpServer (mode B, `--acp-server`) and tests/mock/mock_acp_agent.cpp.
//
// Logging rule (SR-22 ①): nothing in this module may ever write to stdout. In
// `--acp-server` mode stdout *is* the protocol channel; diagnostics go through
// core/Log (SanitizedLogger, file sink) and stderr only.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace npide::acp {

using Json = nlohmann::json;

// ---------------------------------------------------------------- limits

// Maximum NDJSON line accepted for one message (also re-exported through
// security/Limits.hpp so every transport reads its bounds from one place).
std::size_t maxLineBytes();

// Legacy stub API kept for source compatibility: appends the NDJSON frame
// terminator to an already serialized JSON-RPC message.
std::string encodeMessage(const std::string& json);

// ---------------------------------------------------------------- JSON-RPC ids

// JSON-RPC 2.0 permits a number, a string or null as the request id. ACP agents
// in the wild use integers starting at 0 and, less often, UUID strings, so the
// id is modelled explicitly instead of being coerced to an integer (the LSP
// v1.3.0 `id: 0` bug is exactly what happens when the id is not a first-class
// value).
struct JsonRpcId {
    bool hasValue = false;
    bool isString = false;
    // v1.4.1 (ACP-R10-03 / T2.4): JSON-RPC explicitly allows `"id": null`.
    // Without this flag FromJson(null) was encoded back as integer 0 and shared
    // the map key "n:0" with a real id 0, corrupting request correlation.
    bool isNull = false;
    long long number = 0;
    std::string text;

    static JsonRpcId FromJson(const Json& value);
    Json ToJson() const;
    // Stable map key: "n:<number>" / "s:<text>" / "z:null" (JSON null) /
    // "none:null" (no id member at all).
    std::string Key() const;

    friend bool operator==(const JsonRpcId& left, const JsonRpcId& right) {
        return left.hasValue == right.hasValue && left.isString == right.isString &&
               left.isNull == right.isNull && left.number == right.number &&
               left.text == right.text;
    }
};

// ---------------------------------------------------------------- message model

enum class MessageKind : std::uint8_t {
    Invalid = 0,
    Request,         // has "method" + "id"
    Notification,    // has "method", no "id"
    Response,        // has "result" + "id"
    ErrorResponse,   // has "error" + "id"
};

struct JsonRpcMessage {
    MessageKind kind = MessageKind::Invalid;
    JsonRpcId id;
    std::string method;
    Json params = Json::object();
    Json result = Json();
    int errorCode = 0;
    std::string errorMessage;
    Json errorData = Json();
};

// JSON-RPC / ACP error codes used by the client, server and mock agent.
inline constexpr int kParseError = -32700;
inline constexpr int kInvalidRequest = -32600;
inline constexpr int kMethodNotFound = -32601;
inline constexpr int kInvalidParams = -32602;
inline constexpr int kInternalError = -32603;
// ACP-style application errors (implementation defined range -32000..-32099).
inline constexpr int kPermissionDenied = -32000;
inline constexpr int kWorkspaceViolation = -32001;
inline constexpr int kLimitExceeded = -32002;
inline constexpr int kAgentUnavailable = -32003;

// ---------------------------------------------------------------- encode

// Serializes one complete JSON-RPC frame: compact UTF-8 JSON + '\n'.
std::string encodeFrame(const Json& message);

std::string encodeRequest(const JsonRpcId& id, std::string_view method,
                          const Json& params = Json::object());
std::string encodeNotification(std::string_view method,
                               const Json& params = Json::object());
std::string encodeResult(const JsonRpcId& id, const Json& result = Json());
std::string encodeError(const JsonRpcId& id, int code, std::string_view message,
                        const Json& data = Json());

// Builds a request/error/result Json object (used by AcpServer and the mock
// agent without a round-trip through the string encoder).
Json MakeRequest(const JsonRpcId& id, std::string_view method,
                 const Json& params = Json::object());
Json MakeNotification(std::string_view method, const Json& params = Json::object());
Json MakeResult(const JsonRpcId& id, const Json& result = Json());
Json MakeError(const JsonRpcId& id, int code, std::string_view message,
               const Json& data = Json());

// ---------------------------------------------------------------- parse

// Parses one NDJSON line. Accepts an optional trailing '\r' (CRLF tolerance)
// but rejects any embedded newline. Returns std::nullopt and fills `error` for
// malformed JSON, non-object payloads, invalid ids or a bad "jsonrpc" member.
//
// A top-level object without method/result/error is Invalid: the caller answers
// with kInvalidRequest instead of silently dropping the frame.
std::optional<JsonRpcMessage> parseLine(std::string_view line, std::string* error);

// Parses arbitrary JSON text into an object (empty optional on failure).
std::optional<Json> parseJson(std::string_view text, std::string* error);

// v1.4.1 (ACP-R10-02 / T2.3): shared ACP `fs/read_text_file` optional line
// window. `line` is 1-based (<= 0 means "from the first line"); `limit` <= 0
// means "to the end". Returned text keeps the original line terminators. Shared
// by AcpClient and AcpServer so both expose identical windowing semantics.
std::string ApplyLineWindow(std::string_view content, std::int64_t line,
                            std::int64_t limit);

// ---------------------------------------------------------------- NDJSON framer

// Streaming NDJSON framer. Feed it the arbitrary byte chunks that
// ProcessRunner delivers; it returns every complete line exactly once. It
// tolerates CRLF, empty lines and lines split across any number of chunks, and
// refuses a line that exceeds `maxLineBytes` (DoS bound, SR-22 ①) instead of
// growing the buffer without limit.
class NdjsonFramer {
public:
    explicit NdjsonFramer(std::size_t maxLineBytes = 0);

    // Appends `bytes`, then appends every completed line (terminator removed,
    // trailing '\r' stripped, empty lines skipped) to `lines`.
    // Returns false on over-limit; `error` receives a sanitized description.
    bool feed(std::string_view bytes, std::vector<std::string>* lines, std::string* error);

    // Terminates the current partial line (EOF handling). Returns false when the
    // leftover exceeds the limit; the partial line is NOT emitted because a
    // truncated JSON object is never valid.
    bool finish(std::string* leftover, std::string* error);

    void reset();
    std::size_t pendingBytes() const { return buffer_.size(); }
    std::size_t maxLine() const { return maxLineBytes_; }

private:
    std::string buffer_;
    std::size_t maxLineBytes_ = 0;
    // v1.4.1 (ACP-R10-03 / T2.4): after an over-limit line is refused the rest
    // of that line is dropped up to the next '\n' so it can never be mistaken
    // for the first bytes of the next frame.
    bool discarding_ = false;
};

}  // namespace npide::acp
