// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01): scripted mock ACP agent.
//
// The real coding agents named by the requirements (Claude Code / Gemini CLI /
// Codex) are not installed on the build host, so AcpClient is validated
// end-to-end against this deterministic script instead:
//
//   npide_mock_acp_agent --scenario handshake
//       initialize -> session/new -> session/prompt -> end_turn
//   --scenario stream
//       streams several session/update notifications before the prompt result
//   --scenario read-buffer
//       sends fs/read_text_file for --path and echoes the returned content
//       through session/update (proves the client serves the *unsaved* buffer)
//   --scenario write-permission
//       sends fs/write_text_file and reports whether the client approved
//   --scenario terminal-untrusted
//       sends terminal/create with an escaping cwd and reports the rejection
//
// `--self-test` runs pure protocol assertions (framing/ids/limits) and exits 0.
// The agent speaks NDJSON on stdin/stdout and never uses the network.
#include <windows.h>

#include <io.h>
#include <fcntl.h>

#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "acp/AcpProtocol.hpp"

namespace {

using npide::acp::Json;

void WriteFrame(const Json& frame) {
    const std::string line = npide::acp::encodeFrame(frame);
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fflush(stdout);
}

std::string ReadLine() {
    std::string line;
    if (!std::getline(std::cin, line)) return {};
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return line;
}

std::optional<npide::acp::JsonRpcMessage> ReadMessage() {
    for (;;) {
        const std::string line = ReadLine();
        if (line.empty()) {
            if (std::cin.eof()) return std::nullopt;
            continue;  // blank line
        }
        std::string error;
        const auto message = npide::acp::parseLine(line, &error);
        if (message.has_value()) return message;
    }
}

// Waits for the reply to `id` while ignoring unrelated notifications.
std::optional<npide::acp::JsonRpcMessage> WaitForResponse(long long requestId) {
    for (;;) {
        const auto message = ReadMessage();
        if (!message.has_value()) return std::nullopt;
        if ((message->kind == npide::acp::MessageKind::Response ||
             message->kind == npide::acp::MessageKind::ErrorResponse) &&
            !message->id.isString && message->id.number == requestId) {
            return message;
        }
    }
}

struct AgentState {
    long long nextRequestId = 5000;
    std::string scenario = "handshake";
    std::string workspace;
    std::string path;
    std::string content = "mock agent content";
};

void SendUpdate(const Json& params) {
    WriteFrame(npide::acp::MakeNotification("session/update", params));
}

// Sends one reverse request and returns the response (or hasError/errorCode).
struct ReverseResult {
    bool responseReceived = false;
    bool isError = false;
    int errorCode = 0;
    std::string errorMessage;
    std::string text;
};

ReverseResult SendReverseRequest(AgentState& state, std::string_view method, Json params) {
    ReverseResult result;
    const long long requestId = state.nextRequestId++;
    npide::acp::JsonRpcId id;
    id.hasValue = true;
    id.number = requestId;
    WriteFrame(npide::acp::MakeRequest(id, method, params));
    const auto response = WaitForResponse(requestId);
    if (!response.has_value()) return result;
    result.responseReceived = true;
    if (response->kind == npide::acp::MessageKind::ErrorResponse) {
        result.isError = true;
        result.errorCode = response->errorCode;
        result.errorMessage = response->errorMessage;
        return result;
    }
    if (response->result.is_object() && response->result.contains("content") &&
        response->result["content"].is_string()) {
        result.text = response->result["content"].get<std::string>();
    }
    return result;
}

void HandlePrompt(AgentState& state) {
    if (state.scenario == "stream") {
        for (const char* chunk : {"Mock ", "agent ", "reply"}) {
            SendUpdate(Json{{"sessionId", "mock-session-1"},
                            {"update", Json{{"sessionUpdate", "agent_message_chunk"},
                                            {"content", Json{{"type", "text"},
                                                             {"text", chunk}}}}}});
        }
        return;
    }
    if (state.scenario == "read-buffer") {
        ReverseResult read = SendReverseRequest(
            state, "fs/read_text_file",
            Json{{"path", state.path}, {"sessionId", "mock-session-1"}});
        std::string summary;
        if (!read.responseReceived) {
            summary = "no-response";
        } else if (read.isError) {
            summary = "error:" + std::to_string(read.errorCode) + ":" + read.errorMessage;
        } else {
            summary = "buffer:" + read.text;
        }
        SendUpdate(Json{{"sessionId", "mock-session-1"},
                        {"update", Json{{"sessionUpdate", "agent_message_chunk"},
                                        {"content", Json{{"type", "text"}, {"text", summary}}}}}});
        return;
    }
    if (state.scenario == "write-permission") {
        ReverseResult write = SendReverseRequest(
            state, "fs/write_text_file",
            Json{{"path", state.path}, {"content", state.content},
                 {"sessionId", "mock-session-1"}});
        std::string summary;
        if (!write.responseReceived) {
            summary = "write:no-response";
        } else if (write.isError) {
            summary = "write:denied:" + std::to_string(write.errorCode);
        } else {
            summary = "write:accepted";
        }
        SendUpdate(Json{{"sessionId", "mock-session-1"},
                        {"update", Json{{"sessionUpdate", "agent_message_chunk"},
                                        {"content", Json{{"type", "text"}, {"text", summary}}}}}});
        return;
    }
    if (state.scenario == "terminal-untrusted") {
        ReverseResult terminal = SendReverseRequest(
            state, "terminal/create",
            Json{{"command", Json::array({"cmd.exe", "/c", "echo hi"})},
                 {"cwd", "..\\.."}, {"sessionId", "mock-session-1"}});
        std::string summary;
        if (!terminal.responseReceived) {
            summary = "terminal:no-response";
        } else if (terminal.isError) {
            summary = "terminal:denied:" + std::to_string(terminal.errorCode);
        } else {
            summary = "terminal:accepted";
        }
        SendUpdate(Json{{"sessionId", "mock-session-1"},
                        {"update", Json{{"sessionUpdate", "agent_message_chunk"},
                                        {"content", Json{{"type", "text"}, {"text", summary}}}}}});
        return;
    }
    // handshake scenario: no streaming, just the final result.
}

int RunAgent(int argc, char** argv) {
    AgentState state;
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument = argv[i];
        const bool hasNext = i + 1 < argc;
        if (argument == "--scenario" && hasNext) {
            state.scenario = argv[++i];
        } else if (argument == "--workspace" && hasNext) {
            state.workspace = argv[++i];
        } else if (argument == "--path" && hasNext) {
            state.path = argv[++i];
        } else if (argument == "--content" && hasNext) {
            state.content = argv[++i];
        }
    }
    for (;;) {
        const auto message = ReadMessage();
        if (!message.has_value()) break;
        if (message->kind == npide::acp::MessageKind::Request) {
            const std::string& method = message->method;
            if (method == "initialize") {
                WriteFrame(npide::acp::MakeResult(
                    message->id,
                    Json{{"protocolVersion", 1},
                         {"agentCapabilities",
                          Json{{"loadSession", false},
                               {"promptCapabilities", Json{{"image", false},
                                                           {"audio", false},
                                                           {"embeddedContext", false}}}}},
                         {"authMethods", Json::array()},
                         {"_meta", Json{{"agent", "npide_mock_acp_agent"}}}}));
            } else if (method == "session/new") {
                WriteFrame(npide::acp::MakeResult(
                    message->id, Json{{"sessionId", "mock-session-1"}}));
            } else if (method == "session/prompt") {
                HandlePrompt(state);
                WriteFrame(npide::acp::MakeResult(
                    message->id, Json{{"stopReason", "end_turn"}}));
            } else if (method == "session/cancel") {
                WriteFrame(npide::acp::MakeResult(message->id, Json{{"cancelled", true}}));
            } else {
                WriteFrame(npide::acp::MakeError(
                    message->id, npide::acp::kMethodNotFound,
                    "mock agent does not implement " + method));
            }
        } else if (message->kind == npide::acp::MessageKind::Notification) {
            // session/cancel from the client is a notification; ignore.
        }
    }
    return 0;
}

// ---------------------------------------------------------------- self test

int RunSelfTest() {
    int failures = 0;
    const auto check = [&failures](bool condition, const char* what) {
        if (!condition) {
            std::fprintf(stderr, "mock_acp_agent self-test FAILED: %s\n", what);
            ++failures;
        }
    };

    // Integer, string and zero ids round-trip through the wire codec.
    npide::acp::JsonRpcId zeroId;
    zeroId.hasValue = true;
    zeroId.number = 0;
    const std::string requestLine =
        npide::acp::encodeRequest(zeroId, "initialize", Json{{"protocolVersion", 1}});
    check(!requestLine.empty() && requestLine.back() == '\n', "frame terminator");
    check(requestLine.find('\n') == requestLine.size() - 1, "single-line framing");
    std::string error;
    const auto request = npide::acp::parseLine(requestLine, &error);
    check(request.has_value(), "request parses");
    check(request && request->kind == npide::acp::MessageKind::Request, "request kind");
    check(request && request->id.hasValue && request->id.number == 0, "id 0 preserved");

    npide::acp::JsonRpcId stringId;
    stringId.hasValue = true;
    stringId.isString = true;
    stringId.text = "abc";
    const auto stringParsed =
        npide::acp::parseLine(npide::acp::encodeRequest(stringId, "session/new"), &error);
    check(stringParsed.has_value() && stringParsed->id.isString &&
              stringParsed->id.text == "abc",
          "string id round-trips");

    const auto notification =
        npide::acp::parseLine(npide::acp::encodeNotification("session/update", Json{{"a", 1}}),
                              &error);
    check(notification.has_value() &&
              notification->kind == npide::acp::MessageKind::Notification,
          "notification has no id");

    const auto resultParsed =
        npide::acp::parseLine(npide::acp::encodeResult(zeroId, Json{{"ok", true}}), &error);
    check(resultParsed.has_value() &&
              resultParsed->kind == npide::acp::MessageKind::Response,
          "response parses");
    const auto errorParsed = npide::acp::parseLine(
        npide::acp::encodeError(zeroId, -32000, "denied"), &error);
    check(errorParsed.has_value() &&
              errorParsed->kind == npide::acp::MessageKind::ErrorResponse &&
              errorParsed->errorCode == -32000 && errorParsed->errorMessage == "denied",
          "error response parses");

    // Malformed payloads are rejected, never half-accepted.
    check(!npide::acp::parseLine("{not json", &error).has_value(), "malformed JSON rejected");
    check(!npide::acp::parseLine("[1,2,3]", &error).has_value(), "non-object rejected");
    check(!npide::acp::parseLine("{\"jsonrpc\":\"1.0\",\"method\":\"x\"}", &error).has_value(),
          "jsonrpc 1.0 rejected");
    check(!npide::acp::parseLine("{\"foo\":1}", &error).has_value(), "unknown object rejected");

    // Framer: split chunk boundaries, CRLF tolerance, over-limit rejection.
    npide::acp::NdjsonFramer framer(64);
    std::vector<std::string> lines;
    check(framer.feed("{\"jsonrpc\":\"2.0\",\"me", &lines, &error), "partial feed");
    check(lines.empty(), "no line before terminator");
    check(framer.feed("thod\":\"x\",\"id\":1}\r\n", &lines, &error), "second feed");
    check(lines.size() == 1 && lines[0] == "{\"jsonrpc\":\"2.0\",\"method\":\"x\",\"id\":1}",
          "CRLF line stripped");
    lines.clear();
    check(framer.feed("{}\n{}\n", &lines, &error), "two frames");
    check(lines.size() == 2, "two complete lines");
    lines.clear();
    std::string oversized(200, 'x');
    check(!framer.feed(oversized, &lines, &error), "over-limit rejected");

    if (failures == 0) {
        std::fprintf(stderr, "mock_acp_agent self-test OK\n");
    }
    return failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    // Binary stdio: the protocol is byte-exact NDJSON, no CRLF translation.
    (void)::_setmode(::_fileno(stdin), _O_BINARY);
    (void)::_setmode(::_fileno(stdout), _O_BINARY);
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--self-test") == 0) return RunSelfTest();
        if (std::strcmp(argv[i], "--help") == 0) {
            std::fprintf(stderr,
                         "npide_mock_acp_agent [--self-test] [--scenario <name>] "
                         "[--workspace <dir>] [--path <rel>] [--content <text>]\n");
            return 0;
        }
    }
    return RunAgent(argc, argv);
}
