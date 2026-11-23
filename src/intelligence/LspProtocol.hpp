// SPDX-License-Identifier: MIT
// Internal: JSON-RPC 2.0 framing + LSP payload parsing shared by LspClient and
// LspManager (FR-08 / FR-13 / FR-18 / FR-19).
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "intelligence/LspTypes.hpp"
#include "intelligence/Types.hpp"

namespace npide::lsp {

// "Content-Length: N\r\n\r\n" + body (never used with a network socket).
std::string encodeFrame(std::string_view json);

// Incremental Content-Length frame decoder fed by ProcessRunner stdout chunks.
class FrameDecoder {
public:
    void append(std::string_view bytes);
    // Pops one complete message body; returns false when a full frame is not
    // buffered yet. Oversized/invalid frames are discarded with lastError set.
    bool next(std::string& json);
    std::size_t bufferedBytes() const { return buffer_.size(); }
    void reset();
    const std::string& lastError() const { return lastError_; }

private:
    std::string buffer_;
    std::string lastError_;
};

std::string makeRequest(int id, std::string_view method, std::string_view paramsJson);
std::string makeNotification(std::string_view method, std::string_view paramsJson);
std::string makeResultResponse(int id, std::string_view resultJson);
std::string makeErrorResponse(int id, int code, std::string_view message);

enum class MessageKind { Invalid = 0, Response, ErrorResponse, Notification, ServerRequest };

struct Message {
    MessageKind kind = MessageKind::Invalid;
    int id = 0;
    std::string method;
    std::string params;
    std::string result;
    std::string errorMessage;
    std::string raw;
};

Message parseMessage(std::string_view json);

// ---- typed payload parsing ------------------------------------------------
// publishDiagnostics params -> uri + diagnostics (positions stay UTF-16).
int parseDiagnosticsParams(std::string_view params, std::string* uri,
                           std::vector<LspDiagnostic>* diagnostics);

std::vector<LspCompletionEntry> parseCompletionResult(std::string_view resultJson);
std::vector<LspLocation> parseLocations(std::string_view resultJson);
LspHover parseHover(std::string_view resultJson);
SignatureHelp parseSignatureHelp(std::string_view resultJson);

struct ProtocolTextEdit {
    LspRange range;
    std::string newText;
};

struct ProtocolCodeAction {
    std::string title;
    std::string kind;
    bool isPreferred = false;
    std::vector<std::pair<std::string, std::vector<ProtocolTextEdit>>> edits;
};

std::vector<ProtocolCodeAction> parseCodeActions(std::string_view resultJson);

// `tokenTypes` comes from the server's semanticTokensProvider legend.
std::vector<LspSemanticToken> parseSemanticTokens(std::string_view resultJson,
                                                  const std::vector<std::string>& tokenTypes);

// Reads semanticTokensProvider.legend.tokenTypes out of an initialize result.
std::vector<std::string> parseSemanticTokenLegend(std::string_view initializeResultJson);

}  // namespace npide::lsp
