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
//   --scenario permission
//       sends session/request_permission and reports the host outcome
//   --scenario terminal-rounds
//       six create/output/wait_for_exit/release rounds (RAC-75: > 4 rounds must
//       not exhaust the terminal limit)
//   --scenario read-window
//       sends fs/read_text_file with line=2 limit=1 and echoes the window
//   --scenario exit-now
//       exits with code 1 immediately (crash-circuit test)
//
// `--self-test` runs pure protocol assertions (framing/ids/limits) and exits 0.
// The agent speaks NDJSON on stdin/stdout and never uses the network.
#include <windows.h>

#include <io.h>
#include <fcntl.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "acp/AcpProtocol.hpp"
#include "core/Encoding.hpp"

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
    std::string terminalExe;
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
    std::string text;        // result.content
    std::string terminalId;  // result.terminalId
    std::string output;      // result.output
    std::string outcome;     // result.outcome.outcome
    long long exitCode = 0;  // result.exitCode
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
    if (!response->result.is_object()) return result;
    if (response->result.contains("content") && response->result["content"].is_string()) {
        result.text = response->result["content"].get<std::string>();
    }
    if (response->result.contains("terminalId") &&
        response->result["terminalId"].is_string()) {
        result.terminalId = response->result["terminalId"].get<std::string>();
    }
    if (response->result.contains("output") && response->result["output"].is_string()) {
        result.output = response->result["output"].get<std::string>();
    }
    if (response->result.contains("exitCode") &&
        response->result["exitCode"].is_number_integer()) {
        result.exitCode = response->result["exitCode"].get<long long>();
    }
    if (response->result.contains("outcome") && response->result["outcome"].is_object()) {
        const Json& outcome = response->result["outcome"];
        if (outcome.contains("outcome") && outcome["outcome"].is_string()) {
            result.outcome = outcome["outcome"].get<std::string>();
        }
    }
    return result;
}

void SendUpdateText(const std::string& text) {
    SendUpdate(Json{{"sessionId", "mock-session-1"},
                    {"update", Json{{"sessionUpdate", "agent_message_chunk"},
                                    {"content", Json{{"type", "text"}, {"text", text}}}}}});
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
    // v1.4.2 (ACP-R11-02 / BR-99): five chunks so a configured
    // maxSessionUpdates can be proven to truncate the stream for real.
    if (state.scenario == "stream-many") {
        for (int index = 0; index < 5; ++index) {
            SendUpdateText("chunk-" + std::to_string(index));
        }
        return;
    }
    // v1.4.2 (ACP-R11-01 / BR-94): report the child environment so the test can
    // assert the per-profile overrides / forbidden-key shielding.
    if (state.scenario == "env-echo") {
        const auto readEnv = [](const char* name) -> std::string {
            // v1.4.2: avoid the MSVC C4996 getenv deprecation (warnings are errors
            // in the Release/ASan gate); `_dupenv_s` copies into an owned buffer.
            char* value = nullptr;
            std::size_t length = 0;
            if (_dupenv_s(&value, &length, name) != 0 || value == nullptr) {
                return std::string("<unset>");
            }
            std::string result(value);
            free(value);
            return result;
        };
        const std::string path = readEnv("PATH");
        SendUpdateText("env:ELECTRON_RUN_AS_NODE=" + readEnv("ELECTRON_RUN_AS_NODE") +
                       ";env:NPIDE_PARENT_MARKER=" + readEnv("NPIDE_PARENT_MARKER") +
                       ";path-evil:" + (path == "C:\\evil" ? "1" : "0"));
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
    if (state.scenario == "permission") {
        ReverseResult permission = SendReverseRequest(
            state, "session/request_permission",
            Json{{"sessionId", "mock-session-1"},
                 {"toolCall", Json{{"title", "Apply edit"}, {"toolCallId", "tc-1"}}},
                 {"options", Json::array({Json{{"optionId", "allow_once"},
                                               {"name", "Allow"},
                                               {"kind", "allow_once"}},
                                          Json{{"optionId", "reject_once"},
                                               {"name", "Reject"},
                                               {"kind", "reject_once"}}})}});
        std::string summary = "permission:no-response";
        if (permission.responseReceived) {
            if (permission.isError) {
                summary = "permission:error:" + std::to_string(permission.errorCode);
            } else {
                summary = "permission:" +
                          (permission.outcome.empty() ? std::string("empty")
                                                      : permission.outcome);
            }
        }
        SendUpdateText(summary);
        return;
    }
    if (state.scenario == "terminal-rounds") {
        // RAC-75: release must decrement the live count, so six sequential
        // rounds work even though kAcpMaxTerminals is four.
        std::string firstOutput;
        std::string summary = "terminal-rounds:ok:0";
        int accepted = 0;
        for (int round = 0; round < 6; ++round) {
            ReverseResult created = SendReverseRequest(
                state, "terminal/create",
                Json{{"command", state.terminalExe.empty()
                                     ? std::string("npide_mock_acp_agent.exe")
                                     : state.terminalExe},
                     {"args", Json::array({"round-" + std::to_string(round)})},
                     {"cwd", "."}, {"outputByteLimit", 4096},
                     {"sessionId", "mock-session-1"}});
            if (!created.responseReceived || created.isError ||
                created.terminalId.empty()) {
                summary = "terminal-rounds:create-failed:" + std::to_string(round) + ":" +
                          std::to_string(created.errorCode);
                SendUpdateText(summary);
                return;
            }
            const Json idParams = Json{{"terminalId", created.terminalId},
                                       {"sessionId", "mock-session-1"}};
            ReverseResult output = SendReverseRequest(state, "terminal/output", idParams);
            ReverseResult exited = SendReverseRequest(state, "terminal/wait_for_exit", idParams);
            ReverseResult released = SendReverseRequest(state, "terminal/release", idParams);
            if (!output.responseReceived || output.isError || !exited.responseReceived ||
                exited.isError || !released.responseReceived || released.isError) {
                summary = "terminal-rounds:round-failed:" + std::to_string(round);
                SendUpdateText(summary);
                return;
            }
            if (round == 0) firstOutput = output.output;
            ++accepted;
        }
        summary = "terminal-rounds:ok:" + std::to_string(accepted) + ":" + firstOutput;
        SendUpdateText(summary);
        return;
    }
    if (state.scenario == "read-window") {
        ReverseResult read = SendReverseRequest(
            state, "fs/read_text_file",
            Json{{"path", state.path}, {"line", 2}, {"limit", 1},
                 {"sessionId", "mock-session-1"}});
        std::string summary = "window:no-response";
        if (read.responseReceived) {
            summary = read.isError ? ("window:error:" + std::to_string(read.errorCode))
                                   : ("window:" + read.text);
        }
        SendUpdateText(summary);
        return;
    }
    // handshake scenario: no streaming, just the final result.
}

int RunAgent(int argc, wchar_t** argv) {
    AgentState state;
    for (int i = 1; i < argc; ++i) {
        // v1.4.1: main() receives the CRT's ANSI conversion and mangles
        // non-ASCII paths; wmain + WideToUtf8 keeps UTF-8 arguments intact.
        const std::string argument = npide::WideToUtf8(argv[i]);
        const bool hasNext = i + 1 < argc;
        const auto nextValue = [argv, &i]() { return npide::WideToUtf8(argv[++i]); };
        if (argument == "--scenario" && hasNext) {
            state.scenario = nextValue();
        } else if (argument == "--workspace" && hasNext) {
            state.workspace = nextValue();
        } else if (argument == "--path" && hasNext) {
            state.path = nextValue();
        } else if (argument == "--content" && hasNext) {
            state.content = nextValue();
        } else if (argument == "--terminal-exe" && hasNext) {
            state.terminalExe = nextValue();
        }
    }
    // Crash-circuit test: die immediately with an abnormal exit code.
    if (state.scenario == "exit-now") return 1;
    // v1.4.2 (ACP-R11-01 / SR-27): an EPERM failure with a diagnostic stderr
    // line (the exact class of failure the UI used to hide).
    if (state.scenario == "exit-eprem") {
        std::fputs(
            "Error: EPERM: operation not permitted, open "
            "'C:\\Users\\tester\\.dsh\\profiles\\acp\\cordis.yml'\n",
            stderr);
        std::fputs("    at Object.openSync (node:fs:562:3)\n", stderr);
        std::fflush(stderr);
        return 1;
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
                // v1.4.2 (ACP-R11-02 / BR-99): the client must retain agentInfo
                // and configOptions instead of dropping them.
                WriteFrame(npide::acp::MakeResult(
                    message->id,
                    Json{{"sessionId", "mock-session-1"},
                         {"agentInfo", Json{{"name", "Mock ACP Agent"},
                                            {"version", "1.4.2"}}},
                         {"configOptions",
                          Json::array(
                              {Json{{"id", "model"},
                                    {"name", "Model"},
                                    {"currentValue", "mock-1"},
                                    {"options", Json::array({Json{{"value", "mock-1"},
                                                                  {"name", "Mock One"}},
                                                             Json{{"value", "mock-2"},
                                                                  {"name", "Mock Two"}}})}}})}}));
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
    // v1.4.1 (ACP-R10-03): the tail of the oversized line is discarded up to
    // '\n' and the very next frame is still parsed.
    lines.clear();
    check(framer.feed("tail-of-oversized\n{\"ok\":1}\n", &lines, &error),
          "recovered after over-limit discard");
    check(lines.size() == 1 && lines[0] == "{\"ok\":1}", "frame after oversized line");

    // v1.4.1: JSON-RPC `"id": null` is a distinct first-class id, not integer 0.
    npide::acp::JsonRpcId nullId;
    nullId.hasValue = true;
    nullId.isNull = true;
    const std::string nullLine = npide::acp::encodeResult(nullId, Json{{"ok", true}});
    check(nullLine.find("\"id\":null") != std::string::npos, "null id encoded as JSON null");
    const auto nullParsed = npide::acp::parseLine(nullLine, &error);
    check(nullParsed.has_value() && nullParsed->id.hasValue && nullParsed->id.isNull,
          "null id round-trips");
    check(nullParsed.has_value() && nullParsed->id.Key() != "n:0", "null id never collides with 0");
    const auto nullRequest = npide::acp::parseLine(
        "{\"jsonrpc\":\"2.0\",\"method\":\"x\",\"id\":null}", &error);
    check(nullRequest.has_value() &&
              nullRequest->kind == npide::acp::MessageKind::Request &&
              nullRequest->id.isNull,
          "null id request parsed");

    if (failures == 0) {
        std::fprintf(stderr, "mock_acp_agent self-test OK\n");
    }
    return failures == 0 ? 0 : 1;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    // Binary stdio: the protocol is byte-exact NDJSON, no CRLF translation.
    (void)::_setmode(::_fileno(stdin), _O_BINARY);
    (void)::_setmode(::_fileno(stdout), _O_BINARY);
    for (int i = 1; i < argc; ++i) {
        const std::wstring argument = argv[i];
        if (argument == L"--self-test") return RunSelfTest();
        if (argument == L"--help") {
            std::fprintf(stderr,
                         "npide_mock_acp_agent [--self-test] [--scenario <name>] "
                         "[--workspace <dir>] [--path <rel>] [--content <text>] "
                         "[--terminal-exe <abs>]\n");
            return 0;
        }
    }
    return RunAgent(argc, argv);
}
