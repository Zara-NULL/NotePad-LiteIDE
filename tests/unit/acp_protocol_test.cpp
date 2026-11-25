// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01 / RAC-68): NDJSON + JSON-RPC 2.0 wire layer.
//
// The ACP transport is byte-level NDJSON over stdio (zero network). These tests
// pin the properties the client/server rely on: one JSON object per line,
// CRLF tolerance, arbitrary chunk boundaries, per-line DoS bound, first-class
// integer/string/zero ids (the LSP "id": 0 class of bug must not come back) and
// strict rejection of malformed frames.
#include <string>
#include <vector>

#include "acp/AcpProtocol.hpp"
#include "catch_amalgamated.hpp"
#include "security/Limits.hpp"

using namespace npide::acp;

namespace {

JsonRpcId NumberId(long long value) {
    JsonRpcId id;
    id.hasValue = true;
    id.number = value;
    return id;
}

JsonRpcId StringId(std::string value) {
    JsonRpcId id;
    id.hasValue = true;
    id.isString = true;
    id.text = std::move(value);
    return id;
}

}  // namespace

TEST_CASE("ACP frame encodes one compact JSON object per line", "[acp][protocol][v140]") {
    const std::string request =
        encodeRequest(NumberId(7), "initialize", Json{{"protocolVersion", 1}});
    REQUIRE_FALSE(request.empty());
    CHECK(request.back() == '\n');
    // Exactly one line terminator: a single object, no embedded newline.
    CHECK(request.find('\n') == request.size() - 1);
    CHECK(request.find("\n ") == std::string::npos);
    CHECK(request.find("{\n") == std::string::npos);

    const auto parsed = parseLine(request, nullptr);
    REQUIRE(parsed.has_value());
    CHECK(parsed->kind == MessageKind::Request);
    CHECK(parsed->method == "initialize");
    CHECK(parsed->id.hasValue);
    CHECK_FALSE(parsed->id.isString);
    CHECK(parsed->id.number == 7);
    CHECK(parsed->params["protocolVersion"] == 1);

    const auto notification = parseLine(
        encodeNotification("session/update", Json{{"sessionId", "s1"}}), nullptr);
    REQUIRE(notification.has_value());
    CHECK(notification->kind == MessageKind::Notification);
    CHECK_FALSE(notification->id.hasValue);

    const auto response = parseLine(encodeResult(NumberId(0), Json{{"sessionId", "s"}}),
                                    nullptr);
    REQUIRE(response.has_value());
    CHECK(response->kind == MessageKind::Response);
    CHECK(response->result["sessionId"] == "s");

    const auto error = parseLine(encodeError(NumberId(1), kPermissionDenied, "denied"),
                                 nullptr);
    REQUIRE(error.has_value());
    CHECK(error->kind == MessageKind::ErrorResponse);
    CHECK(error->errorCode == kPermissionDenied);
    CHECK(error->errorMessage == "denied");
}

TEST_CASE("ACP ids keep integer 0 and string forms distinct", "[acp][protocol][v140]") {
    // "id": 0 must be a first-class request id (the v1.3.0 LSP bug treated 0 as
    // "no id" and dropped server requests).
    const auto zero = parseLine(
        encodeRequest(NumberId(0), "fs/read_text_file", Json{{"path", "a.cpp"}}), nullptr);
    REQUIRE(zero.has_value());
    CHECK(zero->kind == MessageKind::Request);
    CHECK(zero->id.hasValue);
    CHECK(zero->id.number == 0);
    CHECK(zero->id.Key() == "n:0");

    const auto text = parseLine(encodeRequest(StringId("req-abc"), "session/new"), nullptr);
    REQUIRE(text.has_value());
    CHECK(text->id.isString);
    CHECK(text->id.text == "req-abc");
    CHECK(text->id.Key() == "s:req-abc");
    CHECK(text->id.Key() != zero->id.Key());

    // A response carrying the same string id correlates back.
    const auto correlated =
        parseLine(encodeResult(StringId("req-abc"), Json{{"sessionId", "s"}}), nullptr);
    REQUIRE(correlated.has_value());
    CHECK(correlated->id == text->id);
}

TEST_CASE("ACP malformed frames are rejected instead of half-accepted",
          "[acp][protocol][v140]") {
    std::string error;
    CHECK_FALSE(parseLine("", &error).has_value());
    CHECK_FALSE(parseLine("   ", &error).has_value());
    CHECK_FALSE(parseLine("{not json", &error).has_value());
    CHECK_FALSE(parseLine("[1,2,3]", &error).has_value());
    CHECK_FALSE(parseLine("\"scalar\"", &error).has_value());
    CHECK_FALSE(parseLine("{\"foo\":1}", &error).has_value());
    CHECK_FALSE(parseLine("{\"jsonrpc\":\"1.0\",\"method\":\"x\"}", &error).has_value());
    CHECK_FALSE(parseLine("{\"method\":\"\",\"id\":1}", &error).has_value());
    CHECK_FALSE(parseLine("{\"method\":\"x\",\"id\":true}", &error).has_value());

    // Non-string JSON-RPC method on an otherwise valid object.
    CHECK_FALSE(parseLine("{\"jsonrpc\":\"2.0\",\"method\":42,\"id\":1}", &error).has_value());
    // Error response without a usable error object.
    CHECK_FALSE(parseLine("{\"jsonrpc\":\"2.0\",\"id\":1,\"error\":\"boom\"}", &error)
                    .has_value());
    CHECK_FALSE(error.empty());
}

TEST_CASE("ACP NDJSON framer tolerates arbitrary chunk splits and CRLF",
          "[acp][protocol][v140]") {
    NdjsonFramer framer(4096);
    std::vector<std::string> lines;
    std::string error;

    // Feed the stream one byte at a time: every line must arrive exactly once.
    const std::string stream =
        "{\"jsonrpc\":\"2.0\",\"method\":\"a\",\"id\":1}\r\n"
        "\n"
        "{\"jsonrpc\":\"2.0\",\"method\":\"b\"}\n";
    for (const char ch : stream) {
        REQUIRE(framer.feed(std::string_view(&ch, 1), &lines, &error));
    }
    REQUIRE(lines.size() == 2);
    CHECK(lines[0] == "{\"jsonrpc\":\"2.0\",\"method\":\"a\",\"id\":1}");
    CHECK(lines[1] == "{\"jsonrpc\":\"2.0\",\"method\":\"b\"}");
    CHECK(framer.pendingBytes() == 0);
    CHECK(framer.feed("{\"partial\":", &lines, &error));
    CHECK(lines.size() == 2);
    CHECK(framer.pendingBytes() == 11);
    std::string leftover;
    REQUIRE(framer.finish(&leftover, &error));
    CHECK(leftover == "{\"partial\":");  // truncated: caller discards it
    framer.reset();
    CHECK(framer.pendingBytes() == 0);
}

TEST_CASE("ACP NDJSON framer enforces the configured line limit",
          "[acp][protocol][limit][v140]") {
    // The production limit is wired from security/Limits.hpp.
    CHECK(maxLineBytes() == npide::limits::kAcpMaxLineBytes);
    CHECK(npide::limits::kAcpMaxLineBytes >= 1024u * 1024u);
    CHECK(npide::limits::kAcpMemoryLimitMb >= 512u);
    CHECK(npide::limits::kAcpMaxTerminals > 0);
    CHECK(npide::limits::kAcpCrashCircuitThreshold > 0);

    NdjsonFramer framer(32);
    std::vector<std::string> lines;
    std::string error;
    std::string oversized(33, 'x');
    CHECK_FALSE(framer.feed(oversized, &lines, &error));
    CHECK_FALSE(error.empty());
    CHECK(lines.empty());
    CHECK(framer.pendingBytes() == 0);
    // A newline inside the chunk must not hide the overflow either.
    framer.reset();
    std::string withNewline(64, 'y');
    withNewline.back() = '\n';
    CHECK_FALSE(framer.feed(withNewline, &lines, &error));
    CHECK(lines.empty());
    // Still usable after an overflow (the frame is dropped, not the transport).
    framer.reset();
    CHECK(framer.feed("{\"ok\":1}\n", &lines, &error));
    REQUIRE(lines.size() == 1);
    CHECK(lines.back() == "{\"ok\":1}");
}

TEST_CASE("ACP legacy encodeMessage keeps the stub contract", "[acp][protocol][v140]") {
    CHECK(encodeMessage("{}") == "{}\n");
    CHECK(encodeMessage("{\"a\":1}") == "{\"a\":1}\n");
}

// ---------------------------------------------------------------- v1.4.1 (T2.4)

TEST_CASE("ACP JSON null id is first-class and never collides with integer 0",
          "[acp][protocol][v141]") {
    std::string error;
    const auto nullRequest = parseLine(
        "{\"jsonrpc\":\"2.0\",\"method\":\"fs/read_text_file\",\"id\":null,"
        "\"params\":{}}",
        &error);
    REQUIRE(nullRequest.has_value());
    CHECK(nullRequest->kind == MessageKind::Request);
    CHECK(nullRequest->id.hasValue);
    CHECK(nullRequest->id.isNull);
    CHECK(nullRequest->id.Key() == "z:null");
    CHECK(nullRequest->id.Key() != NumberId(0).Key());

    // Round-trip: a null id is encoded back as JSON null, not 0.
    const std::string encoded = encodeResult(nullRequest->id, Json{{"ok", true}});
    CHECK(encoded.find("\"id\":null") != std::string::npos);
    const auto reparsed = parseLine(encoded, &error);
    REQUIRE(reparsed.has_value());
    CHECK(reparsed->id.hasValue);
    CHECK(reparsed->id.isNull);
    CHECK_FALSE(reparsed->id.isString);

    // "no id member" stays a different state.
    const auto notification = parseLine(
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\"}", &error);
    REQUIRE(notification.has_value());
    CHECK_FALSE(notification->id.hasValue);
    CHECK(notification->id.Key() != nullRequest->id.Key());
}

TEST_CASE("ACP NDJSON framer discards an oversized line up to the next newline",
          "[acp][protocol][limit][v141]") {
    NdjsonFramer framer(32);
    std::vector<std::string> lines;
    std::string error;
    // Part of the too-long line arrives without a terminator -> refused.
    CHECK_FALSE(framer.feed(std::string(40, 'x'), &lines, &error));
    CHECK_FALSE(error.empty());
    // The remaining tail plus a good frame arrives in one chunk: the tail is
    // dropped up to '\n' and the following frame is still delivered.
    CHECK(framer.feed("tail-of-oversized-line\n{\"ok\":2}\n", &lines, &error));
    REQUIRE(lines.size() == 1);
    CHECK(lines.front() == "{\"ok\":2}");
    // A complete oversized line on its own is skipped as a whole.
    lines.clear();
    std::string completeOversized(64, 'y');
    completeOversized.back() = '\n';
    CHECK_FALSE(framer.feed(completeOversized, &lines, &error));
    CHECK(lines.empty());
    lines.clear();
    CHECK(framer.feed("{\"ok\":3}\n", &lines, &error));
    REQUIRE(lines.size() == 1);
    CHECK(lines.front() == "{\"ok\":3}");
}

TEST_CASE("ACP NDJSON framer keeps valid frames after an oversized one in one chunk",
          "[acp][protocol][limit][v141]") {
    NdjsonFramer framer(32);
    std::vector<std::string> lines;
    std::string error;
    std::string chunk(64, 'z');
    chunk.back() = '\n';
    chunk += "{\"ok\":4}\n";
    // The feed reports the limit error but still delivers the following frame.
    CHECK_FALSE(framer.feed(chunk, &lines, &error));
    REQUIRE(lines.size() == 1);
    CHECK(lines.front() == "{\"ok\":4}");
}

TEST_CASE("ACP fs/read line window helper is shared by client and server",
          "[acp][protocol][window][v141]") {
    const std::string text = "line1\nline2\nline3\n";
    CHECK(ApplyLineWindow(text, 0, 0) == text);
    CHECK(ApplyLineWindow(text, 1, 0) == text);
    CHECK(ApplyLineWindow(text, 2, 0) == "line2\nline3\n");
    CHECK(ApplyLineWindow(text, 2, 1) == "line2\n");
    CHECK(ApplyLineWindow(text, 3, 1) == "line3\n");
    CHECK(ApplyLineWindow(text, 4, 1).empty());
    CHECK(ApplyLineWindow(text, 1, 2) == "line1\nline2\n");
    CHECK(ApplyLineWindow("no-newline", 1, 1) == "no-newline");
    CHECK(ApplyLineWindow("no-newline", 2, 1).empty());
}
