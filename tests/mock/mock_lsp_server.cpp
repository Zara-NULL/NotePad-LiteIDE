// SPDX-License-Identifier: MIT
// Mock LSP server used by the LspClient / LspManager end-to-end unit tests
// (task-8 / AC-10 / RSK-05). It speaks strict JSON-RPC 2.0 over anonymous
// stdio pipes with LSP Content-Length framing, implements the protocol subset
// the editor needs and can inject crash / slow / malformed behaviour so the
// client's circuit breaker and framing robustness can be verified on hosts
// without clangd / lua-language-server.
//
// Usage (all optional):
//   --crash-after=N    exit(1) right after answering the Nth client request
//   --slow-ms=N        delay every outgoing response by N milliseconds
//   --pid-file=PATH    write the current PID to PATH at startup (test cleanup)
//   --inject-bad-frame after the first didOpen reply, emit an oversized
//                      Content-Length header without a body
//   --self-test        run in-memory framing/JSON self checks and exit 0
//
// This program is test-only: it never opens a network socket and only talks to
// the parent process over stdin/stdout.
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr const char* kSelfTestOk = "mock_lsp_server self-test ok\n";
constexpr std::size_t kMaxMessageBytes = 64u * 1024u * 1024u;

struct Options {
    int crashAfter = 0;
    int slowMs = 0;
    bool injectBadFrame = false;
    bool selfTest = false;
    std::string pidFile;
};

// --------------------------------------------------------------- text helpers
std::wstring Utf8ToWide(std::string_view text) {
    if (text.empty()) return {};
    const int length = ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                             nullptr, 0);
    if (length <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

std::string WideToUtf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int length = ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                             nullptr, 0, nullptr, nullptr);
    if (length <= 0) return {};
    std::string narrow(static_cast<std::size_t>(length), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), narrow.data(), length,
                          nullptr, nullptr);
    return narrow;
}

bool EqualsAsciiIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

// --------------------------------------------------------------- frame output
std::string EncodeFrame(std::string_view json) {
    std::string frame = "Content-Length: ";
    frame += std::to_string(json.size());
    frame += "\r\n\r\n";
    frame.append(json);
    return frame;
}

bool WriteAll(HANDLE handle, std::string_view bytes) {
    std::size_t written = 0;
    while (written < bytes.size()) {
        DWORD chunk = 0;
        const DWORD request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - written, 1u << 20));
        if (::WriteFile(handle, bytes.data() + written, request, &chunk, nullptr) == 0 || chunk == 0) {
            return false;
        }
        written += chunk;
    }
    return true;
}

bool WriteFrame(HANDLE handle, std::string_view json) { return WriteAll(handle, EncodeFrame(json)); }

// ----------------------------------------------------------------- frame input
bool ReadLine(HANDLE handle, std::string& line) {
    line.clear();
    for (;;) {
        char c = '\0';
        DWORD read = 0;
        if (::ReadFile(handle, &c, 1, &read, nullptr) == 0 || read == 0) return false;
        if (c == '\n') {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            return true;
        }
        line.push_back(c);
        if (line.size() > 16 * 1024) return false;  // malformed header line
    }
}

bool ParseSize(std::string_view text, std::size_t* value) {
    text = std::string_view(text.data(), text.size());
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    if (text.empty()) return false;
    std::size_t result = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') break;
        const std::size_t digit = static_cast<std::size_t>(c - '0');
        if (result > (kMaxMessageBytes * 16) / 10) return false;
        result = result * 10 + digit;
    }
    if (result == 0) return false;
    *value = result;
    return true;
}

bool ReadFrame(HANDLE handle, std::string& body) {
    std::size_t contentLength = 0;
    bool sawLength = false;
    for (;;) {
        std::string line;
        if (!ReadLine(handle, line)) return false;
        if (line.empty()) {
            if (!sawLength) continue;
            break;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string_view name = std::string_view(line).substr(0, colon);
        if (!EqualsAsciiIgnoreCase(name, "content-length")) continue;
        std::size_t parsed = 0;
        if (!ParseSize(std::string_view(line).substr(colon + 1), &parsed)) return false;
        contentLength = parsed;
        sawLength = true;
    }
    if (!sawLength || contentLength > kMaxMessageBytes) return false;
    body.assign(contentLength, '\0');
    std::size_t received = 0;
    while (received < contentLength) {
        DWORD chunk = 0;
        const DWORD request =
            static_cast<DWORD>(std::min<std::size_t>(contentLength - received, 1u << 20));
        if (::ReadFile(handle, body.data() + received, request, &chunk, nullptr) == 0 || chunk == 0) {
            return false;
        }
        received += chunk;
    }
    return true;
}

// ----------------------------------------------------------- minimal JSON view
// The mock server only needs a few scalar fields out of the requests it
// receives; a tiny scanner keeps the executable dependency free (nlohmann/json
// is not part of the target's link line).
std::string JsonEscape(std::string_view text) {
    std::string escaped;
    escaped.reserve(text.size() + 8);
    for (const char c : text) {
        switch (c) {
            case '"':
                escaped += "\\\"";
                break;
            case '\\':
                escaped += "\\\\";
                break;
            case '\n':
                escaped += "\\n";
                break;
            case '\r':
                escaped += "\\r";
                break;
            case '\t':
                escaped += "\\t";
                break;
            default:
                escaped.push_back(c);
                break;
        }
    }
    return escaped;
}

bool FindKey(std::string_view json, std::string_view key, std::size_t* valueOffset) {
    const std::string needle = "\"" + std::string(key) + "\"";
    const std::size_t found = json.find(needle);
    if (found == std::string_view::npos) return false;
    const std::size_t colon = json.find(':', found + needle.size());
    if (colon == std::string_view::npos) return false;
    std::size_t cursor = colon + 1;
    while (cursor < json.size() && (json[cursor] == ' ' || json[cursor] == '\t')) ++cursor;
    if (cursor >= json.size()) return false;
    *valueOffset = cursor;
    return true;
}

std::string ExtractString(std::string_view json, std::string_view key) {
    std::size_t offset = 0;
    if (!FindKey(json, key, &offset)) return {};
    if (json[offset] != '"') return {};
    std::string value;
    for (std::size_t i = offset + 1; i < json.size(); ++i) {
        const char c = json[i];
        if (c == '"') break;
        if (c == '\\' && i + 1 < json.size()) {
            ++i;
            switch (json[i]) {
                case 'n':
                    value.push_back('\n');
                    break;
                case 'r':
                    value.push_back('\r');
                    break;
                case 't':
                    value.push_back('\t');
                    break;
                default:
                    value.push_back(json[i]);
                    break;
            }
            continue;
        }
        value.push_back(c);
    }
    return value;
}

bool ExtractNumber(std::string_view json, std::string_view key, long long* value) {
    std::size_t offset = 0;
    if (!FindKey(json, key, &offset)) return false;
    bool negative = false;
    if (json[offset] == '-') {
        negative = true;
        ++offset;
    }
    long long result = 0;
    bool sawDigit = false;
    while (offset < json.size() && json[offset] >= '0' && json[offset] <= '9') {
        result = result * 10 + (json[offset] - '0');
        sawDigit = true;
        ++offset;
    }
    if (!sawDigit) return false;
    *value = negative ? -result : result;
    return true;
}

// Client request id (-1 for notifications / responses that carry no id).
long long ExtractRequestId(std::string_view json) {
    long long id = -1;
    if (ExtractNumber(json, "id", &id)) return id;
    return -1;
}

bool ExtractPosition(std::string_view json, std::size_t* line, std::size_t* character) {
    const std::size_t position = json.find("\"position\"");
    if (position == std::string_view::npos) return false;
    const std::string_view rest = json.substr(position);
    long long l = 0;
    long long c = 0;
    if (!ExtractNumber(rest, "line", &l)) return false;
    if (!ExtractNumber(rest, "character", &c)) return false;
    *line = static_cast<std::size_t>(l);
    *character = static_cast<std::size_t>(c);
    return true;
}

// ------------------------------------------------------------- message builders
std::string ResultMessage(long long id, std::string_view resultJson) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"result\":" +
           std::string(resultJson) + "}";
}

std::string ErrorMessage(long long id, int code, std::string_view message) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"error\":{\"code\":" +
           std::to_string(code) + ",\"message\":\"" + JsonEscape(message) + "\"}}";
}

std::string NotificationMessage(std::string_view method, std::string_view paramsJson) {
    return "{\"jsonrpc\":\"2.0\",\"method\":\"" + std::string(method) + "\",\"params\":" +
           std::string(paramsJson) + "}";
}

std::string RequestMessage(long long id, std::string_view method, std::string_view paramsJson) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"method\":\"" +
           std::string(method) + "\",\"params\":" + std::string(paramsJson) + "}";
}

std::string InitializeResult() {
    return R"JSON({
        "capabilities": {
            "textDocumentSync": 1,
            "completionProvider": {"triggerCharacters": [".", ":"]},
            "definitionProvider": true,
            "hoverProvider": true,
            "signatureHelpProvider": {"triggerCharacters": ["("]},
            "codeActionProvider": true,
            "semanticTokensProvider": {
                "legend": {
                    "tokenTypes": ["function", "variable", "keyword"],
                    "tokenModifiers": ["declaration"]
                },
                "full": true
            }
        },
        "serverInfo": {"name": "npide-mock-lsp", "version": "1.0.0"}
    })JSON";
}

std::string DiagnosticsParams(std::string_view uri, int variant) {
    std::string firstMessage = variant == 0 ? "missing ';'" : "after change";
    std::string firstSeverity = variant == 0 ? "1" : "1";
    std::string diagnostics =
        "[{\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":3}},"
        "\"severity\":" + firstSeverity + ",\"message\":\"" + JsonEscape(firstMessage) +
        "\",\"source\":\"mock-lsp\",\"code\":\"mock-1001\"},"
        "{\"range\":{\"start\":{\"line\":1,\"character\":2},\"end\":{\"line\":1,\"character\":6}},"
        "\"severity\":2,\"message\":\"unused variable\",\"source\":\"mock-lsp\",\"code\":\"mock-2001\"}]";
    return "{\"uri\":\"" + JsonEscape(uri) + "\",\"diagnostics\":" + diagnostics + "}";
}

std::string CompletionResult(std::size_t line, std::size_t character, bool hasPosition) {
    std::string detail = hasPosition
                             ? "pos=" + std::to_string(line) + ":" + std::to_string(character)
                             : std::string("int compute(int)");
    return "[{\"label\":\"compute\",\"kind\":3,\"detail\":\"int compute(int)\",\"insertText\":\"compute\"},"
           "{\"label\":\"compute_pos\",\"kind\":6,\"detail\":\"" +
           JsonEscape(detail) + "\",\"insertText\":\"compute_pos\"},"
           "{\"label\":\"value\",\"kind\":6,\"detail\":\"int value\"}]";
}

std::string DefinitionResult(std::string_view uri) {
    return "[{\"uri\":\"" + JsonEscape(uri) +
           "\",\"range\":{\"start\":{\"line\":3,\"character\":4},\"end\":{\"line\":3,\"character\":11}}}]";
}

std::string HoverResult() {
    return R"({"contents":{"kind":"markdown","value":"**compute** returns int"},"range":{"start":{"line":0,"character":0},"end":{"line":0,"character":7}}})";
}

std::string SemanticTokensResult() { return R"({"data":[0,0,3,0,0,1,4,5,1,0]})"; }

std::string CodeActionResult(std::string_view uri) {
    return "[{\"title\":\"Fix it\",\"kind\":\"quickfix\",\"isPreferred\":true,\"edit\":{\"changes\":{\"" +
           JsonEscape(uri) +
           "\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":3}},"
           "\"newText\":\"fixed\"}]}}}]";
}

std::string SignatureHelpResult() {
    return R"JSON({"signatures":[{"label":"int compute(int value)","documentation":"mock doc"}],"activeSignature":0,"activeParameter":0})JSON";
}

// ----------------------------------------------------------------------- misc
void WritePidFile(const std::string& path) {
    if (path.empty()) return;
    const std::wstring wide = Utf8ToWide(path);
    if (wide.empty()) return;
    HANDLE file = ::CreateFileW(wide.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    const std::string text = std::to_string(::GetCurrentProcessId());
    DWORD written = 0;
    ::WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    ::CloseHandle(file);
}

bool ParseIntArgument(std::string_view text, int* value) {
    if (text.empty()) return false;
    int result = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        result = result * 10 + (c - '0');
    }
    *value = result;
    return true;
}

Options ParseOptions(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument(argv[i]);
        const auto valueOf = [&](std::string_view prefix) {
            return argument.size() > prefix.size() ? argument.substr(prefix.size()) : std::string_view();
        };
        if (argument == "--self-test") {
            options.selfTest = true;
        } else if (argument.rfind("--crash-after=", 0) == 0) {
            ParseIntArgument(valueOf("--crash-after="), &options.crashAfter);
        } else if (argument.rfind("--slow-ms=", 0) == 0) {
            ParseIntArgument(valueOf("--slow-ms="), &options.slowMs);
        } else if (argument.rfind("--pid-file=", 0) == 0) {
            options.pidFile = std::string(valueOf("--pid-file="));
        } else if (argument == "--inject-bad-frame") {
            options.injectBadFrame = true;
        }
    }
    return options;
}

bool SelfTest() {
    // 1. Frame encoding is strict LSP framing.
    const std::string body = R"({"jsonrpc":"2.0","id":7,"method":"textDocument/hover"})";
    const std::string frame = EncodeFrame(body);
    if (frame.find("Content-Length: " + std::to_string(body.size()) + "\r\n\r\n") != 0) return false;
    if (frame.substr(frame.size() - body.size()) != body) return false;
    // 2. Minimal JSON extraction used by the request dispatcher.
    if (ExtractString(body, "method") != "textDocument/hover") return false;
    long long id = 0;
    if (!ExtractNumber(body, "id", &id) || id != 7) return false;
    const std::string json = R"({"position":{"line":2,"character":13},"text":"ok"})";
    std::size_t line = 0;
    std::size_t character = 0;
    if (!ExtractPosition(json, &line, &character) || line != 2 || character != 13) return false;
    if (ExtractString(json, "text") != "ok") return false;
    // 3. Response builders produce valid framing envelope bytes.
    const std::string response = ResultMessage(1, "true");
    if (response.find("\"id\":1") == std::string::npos) return false;
    if (response.find("\"result\":true") == std::string::npos) return false;
    const std::string escaped = JsonEscape("a\"b\\c");
    if (escaped != "a\\\"b\\\\c") return false;
    return true;
}

// -------------------------------------------------------------------- dispatch
class MockServer {
public:
    MockServer(HANDLE input, HANDLE output, Options options)
        : input_(input), output_(output), options_(std::move(options)) {}

    int Run() {
        WritePidFile(options_.pidFile);
        std::string body;
        while (ReadFrame(input_, body)) {
            if (!HandleMessage(body)) return 0;
        }
        return 0;
    }

private:
    void Delay() const {
        if (options_.slowMs > 0) ::Sleep(static_cast<DWORD>(options_.slowMs));
    }

    bool Send(std::string_view json) {
        Delay();
        return WriteFrame(output_, json);
    }

    bool SendResponse(long long id, std::string_view resultJson) {
        return Send(ResultMessage(id, resultJson));
    }

    // Returns false when the server should exit normally.
    bool HandleMessage(std::string_view body) {
        const std::string method = ExtractString(body, "method");
        const long long id = ExtractRequestId(body);
        if (method.empty()) {
            // Response to one of our own server->client requests: nothing to do.
            if (id >= 0) return true;
            return true;
        }
        if (id < 0) {
            // Notification from the client.
            if (method == "initialized") return HandleInitialized();
            if (method == "textDocument/didOpen") return HandleDidOpen(body);
            if (method == "textDocument/didChange") return HandleDidChange(body);
            if (method == "textDocument/didClose") return true;
            if (method == "textDocument/didSave") return true;
            if (method == "workspace/didChangeConfiguration") return true;
            if (method == "exit") return false;
            return true;
        }

        ++requestCount_;
        bool keepRunning = true;
        if (method == "initialize") {
            keepRunning = SendResponse(id, InitializeResult());
        } else if (method == "shutdown") {
            keepRunning = SendResponse(id, "null");
        } else if (method == "textDocument/completion") {
            std::size_t line = 0;
            std::size_t character = 0;
            const bool hasPosition = ExtractPosition(body, &line, &character);
            keepRunning = SendResponse(id, CompletionResult(line, character, hasPosition));
        } else if (method == "textDocument/definition") {
            keepRunning = SendResponse(id, DefinitionResult(LastDocumentUri()));
        } else if (method == "textDocument/hover") {
            keepRunning = SendResponse(id, HoverResult());
        } else if (method == "textDocument/semanticTokens/full") {
            keepRunning = SendResponse(id, SemanticTokensResult());
        } else if (method == "textDocument/codeAction") {
            keepRunning = SendResponse(id, CodeActionResult(LastDocumentUri()));
        } else if (method == "textDocument/signatureHelp") {
            keepRunning = SendResponse(id, SignatureHelpResult());
        } else {
            keepRunning = Send(ErrorMessage(id, -32601, "mock: method not implemented"));
        }
        if (!keepRunning) return false;
        if (options_.crashAfter > 0 && requestCount_ >= options_.crashAfter) {
            // Simulated hard crash: no shutdown, no flush beyond already-written
            // frames (each response is written directly to the pipe).
            ::_exit(1);
        }
        return true;
    }

    bool HandleInitialized() {
        // Server -> client request (workspace/configuration) plus a log
        // notification: exercises the client's server-request responder.
        bool ok = Send(RequestMessage(9001, "workspace/configuration",
                                      R"({"items":[{"section":"mock"}]})"));
        ok = Send(NotificationMessage("window/logMessage",
                                      R"({"type":3,"message":"mock server ready"})")) && ok;
        return ok;
    }

    bool HandleDidOpen(std::string_view body) {
        const std::string uri = ExtractString(body, "uri");
        lastDocumentUri_ = uri;
        if (!Send(NotificationMessage("textDocument/publishDiagnostics",
                                      DiagnosticsParams(uri, 0)))) {
            return false;
        }
        if (options_.injectBadFrame && !injectedBadFrame_) {
            injectedBadFrame_ = true;
            // Oversized Content-Length with no body: the client must discard the
            // header and stay alive for subsequent valid frames.
            static const std::string kBadHeader = "Content-Length: 999999999\r\n\r\n";
            if (!WriteAll(output_, kBadHeader)) return false;
        }
        return true;
    }

    bool HandleDidChange(std::string_view body) {
        const std::string uri = ExtractString(body, "uri");
        return Send(NotificationMessage("textDocument/publishDiagnostics",
                                        DiagnosticsParams(uri, 1)));
    }

    std::string LastDocumentUri() const {
        return lastDocumentUri_.empty() ? std::string("file:///mock.cpp") : lastDocumentUri_;
    }

    HANDLE input_ = nullptr;
    HANDLE output_ = nullptr;
    Options options_;
    int requestCount_ = 0;
    bool injectedBadFrame_ = false;
    std::string lastDocumentUri_;
};

int RunMock(int argc, char** argv) {
    const Options options = ParseOptions(argc, argv);
    if (options.selfTest) {
        if (!SelfTest()) {
            std::fputs("mock_lsp_server self-test FAILED\n", stderr);
            return 1;
        }
        std::fputs(kSelfTestOk, stdout);
        std::fflush(stdout);
        return 0;
    }
    MockServer server(::GetStdHandle(STD_INPUT_HANDLE), ::GetStdHandle(STD_OUTPUT_HANDLE), options);
    return server.Run();
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    return RunMock(argc, argv);
}
