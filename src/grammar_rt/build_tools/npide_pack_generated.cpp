// SPDX-License-Identifier: MIT
// v1.4.5 (RAC-106 / SR-38): build-time packer for the embedded generated text.
//
// This tool is NOT part of the shipped executable. cmake/GenerateQueries.cmake
// runs it to turn the generated data that used to live in .rdata as uncompressed
// raw string literals into LZMS-compressed byte bundles plus offset tables:
//
//   * tree-sitter highlight/tags/folds queries (one bundle per kind, one entry
//     per grammar token), emitted as npide_generated_queries.cpp;
//   * the declarative resources/syntaxes/*.syntax.json rule set (one bundle,
//     one entry per language id), emitted as npide_generated_syntax_data.cpp.
//
// The runtime side (src/grammar_rt/EmbeddedTextRuntime.hpp) inflates each bundle
// lazily, once, into a process-lifetime string; callers keep the previous
// std::string_view API, so behaviour is byte-for-byte identical.
//
// Before writing anything the payload is inflated again and compared byte for
// byte with the source bytes, exactly like the v1.3.0 Tree-sitter table dumper:
// a broken compression can never reach the build.
//
// Usage:
//   npide_pack_generated --query-dir <grammars root> --syntax-dir <syntaxes dir>
//                        --out-queries <generated .cpp> --out-syntax <generated .cpp>
//                        --grammar <token>=<grammar dir name> [--grammar ...]
#include <windows.h>
#include <compressapi.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct QueryGrammar {
    std::string token;
    std::string directory;
};

struct BundleEntry {
    std::string key;  // grammar token / language id
    std::size_t offset = 0;
    std::size_t size = 0;
};

constexpr std::size_t kBytesPerLine = 16;

bool readWholeFile(const fs::path& path, std::string* out) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        std::fprintf(stderr, "npide pack: cannot open %s\n", path.string().c_str());
        return false;
    }
    out->assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    return stream.good() || stream.eof();
}

bool writeWholeFile(const fs::path& path, std::string_view bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream) {
        std::fprintf(stderr, "npide pack: cannot write %s\n", path.string().c_str());
        return false;
    }
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    stream.close();
    return static_cast<bool>(stream);
}

// Compresses `payload` with the Windows Compression API (LZMS), growing the
// output buffer when the API reports it is too small. Deterministic for a given
// payload/toolchain, so incremental builds only re-run when the inputs change.
bool compressLzms(std::string_view payload, std::string* packed) {
    COMPRESSOR_HANDLE compressor = nullptr;
    if (::CreateCompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &compressor) == FALSE) {
        std::fprintf(stderr, "npide pack: CreateCompressor failed (error %lu)\n",
                     static_cast<unsigned long>(::GetLastError()));
        return false;
    }
    std::size_t capacity = payload.size() + payload.size() / 4 + 65536;
    std::string buffer;
    for (int attempt = 0; attempt < 4; ++attempt) {
        buffer.resize(capacity);
        SIZE_T written = 0;
        if (::Compress(compressor, payload.data(), payload.size(), buffer.data(), capacity,
                       &written) != FALSE) {
            ::CloseCompressor(compressor);
            buffer.resize(written);
            *packed = std::move(buffer);
            return true;
        }
        if (::GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            std::fprintf(stderr, "npide pack: Compress failed (error %lu)\n",
                         static_cast<unsigned long>(::GetLastError()));
            ::CloseCompressor(compressor);
            return false;
        }
        capacity *= 2;
    }
    ::CloseCompressor(compressor);
    std::fprintf(stderr, "npide pack: Compress could not size its output buffer\n");
    return false;
}

// Same decoder the runtime uses: proves the bytes round-trip before they are
// baked into the executable.
bool verifyRoundTrip(std::string_view payload, std::string_view packed) {
    DECOMPRESSOR_HANDLE decompressor = nullptr;
    if (::CreateDecompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &decompressor) == FALSE) {
        std::fprintf(stderr, "npide pack: CreateDecompressor failed (error %lu)\n",
                     static_cast<unsigned long>(::GetLastError()));
        return false;
    }
    std::string check(payload.size(), '\0');
    SIZE_T written = 0;
    const BOOL ok = ::Decompress(decompressor, packed.data(), packed.size(), check.data(),
                                 check.size(), &written);
    ::CloseDecompressor(decompressor);
    if (ok == FALSE || written != payload.size() || std::memcmp(check.data(), payload.data(),
                                                                payload.size()) != 0) {
        std::fprintf(stderr, "npide pack: compressed round-trip mismatch\n");
        return false;
    }
    return true;
}

std::string escapeCppString(std::string_view text) {
    std::string escaped;
    escaped.reserve(text.size() + 2);
    for (const char ch : text) {
        if (ch == '"' || ch == '\\') {
            escaped.push_back('\\');
            escaped.push_back(ch);
        } else if (static_cast<unsigned char>(ch) < 0x20) {
            escaped.push_back('?');  // never expected for ASCII ids/tokens
        } else {
            escaped.push_back(ch);
        }
    }
    return escaped;
}

void emitByteArray(std::ostringstream& out, const char* symbol, std::string_view bytes) {
    out << "constexpr unsigned char " << symbol << "[] = {";
    if (bytes.empty()) {
        // A zero-length array is not valid C++; the entry tables stay empty too,
        // so the size below (0) is what disables the payload at runtime.
        out << "0};\n";
        return;
    }
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        if (index % kBytesPerLine == 0) out << "\n    ";
        const auto byte = static_cast<unsigned int>(static_cast<unsigned char>(bytes[index]));
        out << "0x";
        const char* digits = "0123456789abcdef";
        out << digits[(byte >> 4) & 0xF] << digits[byte & 0xF] << ", ";
    }
    out << "\n};\n";
}

void appendGrammarArgument(std::string_view value, std::vector<QueryGrammar>* grammars) {
    // cmake passes the NPIDE_QUERY_GRAMMARS list verbatim ("token|grammar-dir");
    // accept "=" as well so the tool stays callable by hand.
    std::size_t separator = value.find('|');
    if (separator == std::string_view::npos) separator = value.find('=');
    if (separator == std::string_view::npos || separator == 0 ||
        separator + 1 >= value.size()) {
        std::fprintf(stderr, "npide pack: bad --grammar argument '%s'\n",
                     std::string(value).c_str());
        std::exit(2);
    }
    grammars->push_back(QueryGrammar{std::string(value.substr(0, separator)),
                                     std::string(value.substr(separator + 1))});
}

const char* capitalizeKind(const std::string& kind) {
    if (kind == "highlights") return "Highlights";
    if (kind == "tags") return "Tags";
    if (kind == "folds") return "Folds";
    return nullptr;
}

// One query kind: concatenate the per-grammar .scm files, compress, emit.
bool emitQueryKind(std::ostringstream& out, const char* kind, const char* capitalized,
                   const fs::path& queryDir, const std::vector<QueryGrammar>& grammars) {
    std::string payload;
    std::vector<BundleEntry> entries;
    for (const QueryGrammar& grammar : grammars) {
        const fs::path file = queryDir / grammar.directory / "queries" / (std::string(kind) + ".scm");
        std::error_code error;
        if (!fs::exists(file, error)) continue;
        std::string content;
        if (!readWholeFile(file, &content)) return false;
        BundleEntry entry;
        entry.key = grammar.token;
        entry.offset = payload.size();
        entry.size = content.size();
        payload.append(content);
        entries.push_back(std::move(entry));
    }
    std::string packed;
    if (!payload.empty()) {
        if (!compressLzms(payload, &packed)) return false;
        if (!verifyRoundTrip(payload, packed)) return false;
    }
    emitByteArray(out, std::string("k").append(capitalized).append("Blob").c_str(), packed);
    out << "constexpr std::size_t k" << capitalized << "BlobSize = sizeof(k" << capitalized
        << "Blob);\n";
    out << "constexpr std::size_t k" << capitalized << "PayloadSize = " << payload.size()
        << ";\n";
    out << "constexpr Entry k" << capitalized << "[] = {\n";
    if (entries.empty()) {
        out << "    {std::string_view{}, 0u, 0u},\n";
    }
    for (const BundleEntry& entry : entries) {
        out << "    {\"" << escapeCppString(entry.key) << "\", " << entry.offset << ", "
            << entry.size << "},\n";
    }
    out << "};\n\n";
    std::printf("npide pack: queries.%-10s entries=%2zu payload=%7zu B compressed=%6zu B\n",
                kind, entries.size(), payload.size(), packed.size());
    return true;
}

std::string stripSyntaxSuffix(const std::string& name) {
    constexpr std::string_view suffix = ".syntax.json";
    if (name.size() > suffix.size() &&
        name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
        return name.substr(0, name.size() - suffix.size());
    }
    return {};
}

}  // namespace

int main(int argc, char** argv) {
    fs::path queryDir;
    fs::path syntaxDir;
    fs::path outQueries;
    fs::path outSyntax;
    std::vector<QueryGrammar> grammars;

    for (int index = 1; index < argc; ++index) {
        const std::string_view arg = argv[index];
        const auto next = [&](std::string* value) -> bool {
            if (index + 1 >= argc) {
                std::fprintf(stderr, "npide pack: missing value for %s\n",
                             std::string(arg).c_str());
                return false;
            }
            *value = argv[++index];
            return true;
        };
        std::string value;
        if (arg == "--query-dir") {
            if (!next(&value)) return 2;
            queryDir = fs::u8path(value);
        } else if (arg == "--syntax-dir") {
            if (!next(&value)) return 2;
            syntaxDir = fs::u8path(value);
        } else if (arg == "--out-queries") {
            if (!next(&value)) return 2;
            outQueries = fs::u8path(value);
        } else if (arg == "--out-syntax") {
            if (!next(&value)) return 2;
            outSyntax = fs::u8path(value);
        } else if (arg == "--grammar") {
            if (!next(&value)) return 2;
            appendGrammarArgument(value, &grammars);
        } else {
            std::fprintf(stderr, "npide pack: unknown argument '%s'\n",
                         std::string(arg).c_str());
            return 2;
        }
    }
    if (queryDir.empty() || syntaxDir.empty() || outQueries.empty() || outSyntax.empty() ||
        grammars.empty()) {
        std::fprintf(stderr,
                     "usage: %s --query-dir DIR --syntax-dir DIR --out-queries FILE "
                     "--out-syntax FILE --grammar token=dir [--grammar ...]\n",
                     argv[0]);
        return 2;
    }

    // ---------------------------------------------------------------- queries
    std::ostringstream queries;
    queries << "// Generated by src/grammar_rt/build_tools/npide_pack_generated.cpp "
               "(cmake/GenerateQueries.cmake) - do not edit.\n";
    queries << "// v1.4.5 (RAC-106 / SR-38): LZMS-compressed bundles, inflated lazily "
               "on first use.\n";
    queries << "#include \"npide_generated_queries.hpp\"\n\n";
    queries << "#include <cstddef>\n";
    queries << "#include <cstdint>\n";
    queries << "#include <string_view>\n\n";
    queries << "#include \"grammar_rt/EmbeddedTextRuntime.hpp\"\n\n";
    queries << "namespace npide::queries {\nnamespace {\n\n";
    queries << "struct Entry {\n";
    queries << "    std::string_view token;\n";
    queries << "    std::uint32_t offset;\n";
    queries << "    std::uint32_t size;\n";
    queries << "};\n\n";
    for (const char* kind : {"highlights", "tags", "folds"}) {
        const char* capitalized = capitalizeKind(kind);
        if (capitalized == nullptr) return 3;
        if (!emitQueryKind(queries, kind, capitalized, queryDir, grammars)) return 4;
    }
    queries << "template <std::size_t Count>\n";
    queries << "std::string_view lookup(const Entry (&entries)[Count], "
               "std::string_view languageToken,\n";
    queries << "                        std::string_view payload) {\n";
    queries << "    if (payload.empty()) return {};\n";
    queries << "    for (const Entry& entry : entries) {\n";
    queries << "        if (entry.token == languageToken) return "
               "payload.substr(entry.offset, entry.size);\n";
    queries << "    }\n";
    queries << "    return {};\n";
    queries << "}\n\n";
    for (const char* kind : {"highlights", "tags", "folds"}) {
        const char* capitalized = capitalizeKind(kind);
        queries << "std::string_view " << kind << "Payload() {\n";
        queries << "    static const npide::embedded::LazyCompressedText bundle(\n";
        queries << "        k" << capitalized << "Blob, k" << capitalized
                << "BlobSize, k" << capitalized << "PayloadSize);\n";
        queries << "    return bundle.view();\n";
        queries << "}\n\n";
    }
    queries << "}  // namespace\n\n";
    for (const char* kind : {"highlights", "tags", "folds"}) {
        const char* capitalized = capitalizeKind(kind);
        queries << "std::string_view " << kind << "(std::string_view languageToken) {\n";
        queries << "    return lookup(k" << capitalized << ", languageToken, " << kind
                << "Payload());\n";
        queries << "}\n\n";
    }
    queries << "}  // namespace npide::queries\n";
    if (!writeWholeFile(outQueries, queries.str())) return 5;

    // ----------------------------------------------------------------- syntax
    std::vector<fs::path> syntaxFiles;
    for (const auto& item : fs::directory_iterator(syntaxDir)) {
        if (!item.is_regular_file()) continue;
        if (stripSyntaxSuffix(item.path().filename().string()).empty()) continue;
        syntaxFiles.push_back(item.path());
    }
    std::sort(syntaxFiles.begin(), syntaxFiles.end(),
              [](const fs::path& a, const fs::path& b) { return a.filename() < b.filename(); });

    std::string syntaxPayload;
    std::vector<BundleEntry> syntaxEntries;
    for (const fs::path& file : syntaxFiles) {
        std::string content;
        if (!readWholeFile(file, &content)) return 6;
        BundleEntry entry;
        entry.key = stripSyntaxSuffix(file.filename().string());
        entry.offset = syntaxPayload.size();
        entry.size = content.size();
        syntaxPayload.append(content);
        syntaxEntries.push_back(std::move(entry));
    }
    std::string syntaxPacked;
    if (!syntaxPayload.empty()) {
        if (!compressLzms(syntaxPayload, &syntaxPacked)) return 7;
        if (!verifyRoundTrip(syntaxPayload, syntaxPacked)) return 7;
    }

    std::ostringstream syntax;
    syntax << "// Generated by src/grammar_rt/build_tools/npide_pack_generated.cpp "
              "(cmake/GenerateQueries.cmake) - do not edit.\n";
    syntax << "// v1.4.5 (RAC-106 / SR-38): LZMS-compressed rule bundle, inflated lazily "
              "on first use.\n";
    syntax << "#include \"npide_generated_syntax.hpp\"\n\n";
    syntax << "#include <cstddef>\n";
    syntax << "#include <cstdint>\n";
    syntax << "#include <string_view>\n\n";
    syntax << "#include \"grammar_rt/EmbeddedTextRuntime.hpp\"\n\n";
    syntax << "namespace npide::syntaxes {\nnamespace {\n\n";
    syntax << "struct RuleEntry {\n";
    syntax << "    std::string_view languageId;\n";
    syntax << "    std::uint32_t offset;\n";
    syntax << "    std::uint32_t size;\n";
    syntax << "};\n\n";
    emitByteArray(syntax, "kSyntaxBlob", syntaxPacked);
    syntax << "constexpr std::size_t kSyntaxBlobSize = sizeof(kSyntaxBlob);\n";
    syntax << "constexpr std::size_t kSyntaxPayloadSize = " << syntaxPayload.size() << ";\n";
    syntax << "constexpr RuleEntry kRuleEntries[] = {\n";
    if (syntaxEntries.empty()) {
        syntax << "    {std::string_view{}, 0u, 0u},\n";
    }
    for (const BundleEntry& entry : syntaxEntries) {
        syntax << "    {\"" << escapeCppString(entry.key) << "\", " << entry.offset << ", "
               << entry.size << "},\n";
    }
    syntax << "};\n\n";
    syntax << "std::string_view syntaxPayload() {\n";
    syntax << "    static const npide::embedded::LazyCompressedText bundle(\n";
    syntax << "        kSyntaxBlob, kSyntaxBlobSize, kSyntaxPayloadSize);\n";
    syntax << "    return bundle.view();\n";
    syntax << "}\n\n";
    syntax << "}  // namespace\n\n";
    syntax << "std::string_view ruleJson(std::string_view languageId) {\n";
    syntax << "    const std::string_view payload = syntaxPayload();\n";
    syntax << "    if (payload.empty()) return {};\n";
    syntax << "    for (const RuleEntry& entry : kRuleEntries) {\n";
    syntax << "        if (entry.languageId == languageId) {\n";
    syntax << "            return payload.substr(entry.offset, entry.size);\n";
    syntax << "        }\n";
    syntax << "    }\n";
    syntax << "    return {};\n";
    syntax << "}\n\n";
    syntax << "}  // namespace npide::syntaxes\n";
    if (!writeWholeFile(outSyntax, syntax.str())) return 8;

    std::printf("npide pack: syntax       entries=%2zu payload=%7zu B compressed=%6zu B\n",
                syntaxEntries.size(), syntaxPayload.size(), syntaxPacked.size());
    return 0;
}
