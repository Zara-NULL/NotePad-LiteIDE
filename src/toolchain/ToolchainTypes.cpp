// SPDX-License-Identifier: MIT
// Toolchain model helpers: kind/arch tokens, snapshot queries and executable
// fingerprints (FR-23 / SB-C07).
#include "toolchain/ToolchainTypes.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <utility>

#include "toolchain/ProbeUtil.hpp"

namespace npide {

namespace {

constexpr std::array<std::pair<std::string_view, ToolchainKind>, 29> kKindTokens{{
    {"unknown", ToolchainKind::Unknown},
    {"msvc", ToolchainKind::Msvc},
    {"clang", ToolchainKind::Clang},
    {"clang-cl", ToolchainKind::ClangCl},
    {"gcc", ToolchainKind::Gcc},
    {"mingw", ToolchainKind::MinGw},
    {"lua", ToolchainKind::Lua},
    {"luajit", ToolchainKind::LuaJit},
    {"luac", ToolchainKind::Luac},
    {"luarocks", ToolchainKind::LuaRocks},
    {"lua-language-server", ToolchainKind::LuaLanguageServer},
    {"clangd", ToolchainKind::Clangd},
    {"cmake", ToolchainKind::CMake},
    {"ninja", ToolchainKind::Ninja},
    {"msbuild", ToolchainKind::MSBuild},
    {"make", ToolchainKind::Make},
    {"ccache", ToolchainKind::Ccache},
    {"sccache", ToolchainKind::Sccache},
    {"lld-link", ToolchainKind::LldLink},
    {"rustc", ToolchainKind::Rustc},
    {"cargo", ToolchainKind::Cargo},
    {"go", ToolchainKind::Go},
    {"dotnet", ToolchainKind::Dotnet},
    {"node", ToolchainKind::Node},
    {"javac", ToolchainKind::Javac},
    {"python", ToolchainKind::Python},
    {"rust-analyzer", ToolchainKind::RustAnalyzer},
    {"msbuild.exe", ToolchainKind::MSBuild},
    {"cl", ToolchainKind::Msvc},
}};

// Extension -> preferred toolchain kinds in descending priority (FR-25).
struct ExtensionPreference {
    std::string_view extension;
    std::array<ToolchainKind, 5> kinds;
};

constexpr std::array<ExtensionPreference, 14> kExtensionPreferences{{
    {"c", {ToolchainKind::Msvc, ToolchainKind::Clang, ToolchainKind::ClangCl,
           ToolchainKind::MinGw, ToolchainKind::Gcc}},
    {"h", {ToolchainKind::Msvc, ToolchainKind::Clang, ToolchainKind::ClangCl,
           ToolchainKind::MinGw, ToolchainKind::Gcc}},
    {"cpp", {ToolchainKind::Msvc, ToolchainKind::Clang, ToolchainKind::ClangCl,
             ToolchainKind::MinGw, ToolchainKind::Gcc}},
    {"hpp", {ToolchainKind::Msvc, ToolchainKind::Clang, ToolchainKind::ClangCl,
             ToolchainKind::MinGw, ToolchainKind::Gcc}},
    {"cc", {ToolchainKind::Msvc, ToolchainKind::Clang, ToolchainKind::ClangCl,
            ToolchainKind::MinGw, ToolchainKind::Gcc}},
    {"cxx", {ToolchainKind::Msvc, ToolchainKind::Clang, ToolchainKind::ClangCl,
             ToolchainKind::MinGw, ToolchainKind::Gcc}},
    {"hxx", {ToolchainKind::Msvc, ToolchainKind::Clang, ToolchainKind::ClangCl,
             ToolchainKind::MinGw, ToolchainKind::Gcc}},
    {"lua", {ToolchainKind::Lua, ToolchainKind::LuaJit, ToolchainKind::Unknown,
             ToolchainKind::Unknown, ToolchainKind::Unknown}},
    {"rs", {ToolchainKind::Rustc, ToolchainKind::Unknown, ToolchainKind::Unknown,
            ToolchainKind::Unknown, ToolchainKind::Unknown}},
    {"go", {ToolchainKind::Go, ToolchainKind::Unknown, ToolchainKind::Unknown,
            ToolchainKind::Unknown, ToolchainKind::Unknown}},
    {"cs", {ToolchainKind::Dotnet, ToolchainKind::Unknown, ToolchainKind::Unknown,
            ToolchainKind::Unknown, ToolchainKind::Unknown}},
    {"java", {ToolchainKind::Javac, ToolchainKind::Unknown, ToolchainKind::Unknown,
              ToolchainKind::Unknown, ToolchainKind::Unknown}},
    {"py", {ToolchainKind::Python, ToolchainKind::Unknown, ToolchainKind::Unknown,
            ToolchainKind::Unknown, ToolchainKind::Unknown}},
    {"cmake", {ToolchainKind::CMake, ToolchainKind::Ninja, ToolchainKind::MSBuild,
               ToolchainKind::Unknown, ToolchainKind::Unknown}},
}};

std::string normalizeExtensionToken(std::string_view extension) {
    std::string token = probe::lowerAscii(extension);
    while (!token.empty() && token.front() == '.') {
        token.erase(token.begin());
    }
    return token;
}

}  // namespace

const char* ToString(ToolchainKind kind) {
    switch (kind) {
        case ToolchainKind::Unknown:
            return "unknown";
        case ToolchainKind::Msvc:
            return "msvc";
        case ToolchainKind::Clang:
            return "clang";
        case ToolchainKind::ClangCl:
            return "clang-cl";
        case ToolchainKind::Gcc:
            return "gcc";
        case ToolchainKind::MinGw:
            return "mingw";
        case ToolchainKind::Lua:
            return "lua";
        case ToolchainKind::LuaJit:
            return "luajit";
        case ToolchainKind::Luac:
            return "luac";
        case ToolchainKind::LuaRocks:
            return "luarocks";
        case ToolchainKind::LuaLanguageServer:
            return "lua-language-server";
        case ToolchainKind::Clangd:
            return "clangd";
        case ToolchainKind::CMake:
            return "cmake";
        case ToolchainKind::Ninja:
            return "ninja";
        case ToolchainKind::MSBuild:
            return "msbuild";
        case ToolchainKind::Make:
            return "make";
        case ToolchainKind::Ccache:
            return "ccache";
        case ToolchainKind::Sccache:
            return "sccache";
        case ToolchainKind::LldLink:
            return "lld-link";
        case ToolchainKind::Rustc:
            return "rustc";
        case ToolchainKind::Cargo:
            return "cargo";
        case ToolchainKind::Go:
            return "go";
        case ToolchainKind::Dotnet:
            return "dotnet";
        case ToolchainKind::Node:
            return "node";
        case ToolchainKind::Javac:
            return "javac";
        case ToolchainKind::Python:
            return "python";
        case ToolchainKind::RustAnalyzer:
            return "rust-analyzer";
    }
    return "unknown";
}

ToolchainKind ToolchainKindFromToken(std::string_view token) {
    const std::string lowered = probe::lowerAscii(probe::trimCopy(token));
    for (const auto& entry : kKindTokens) {
        if (lowered == entry.first) {
            return entry.second;
        }
    }
    return ToolchainKind::Unknown;
}

const char* ToString(TargetArch arch) {
    switch (arch) {
        case TargetArch::X86:
            return "x86";
        case TargetArch::X64:
            return "x64";
        case TargetArch::Arm64:
            return "arm64";
        case TargetArch::Unknown:
            break;
    }
    return "unknown";
}

const ToolchainInfo* ToolchainSnapshot::findById(const std::string& id) const {
    if (id.empty()) {
        return nullptr;
    }
    for (const ToolchainInfo& toolchain : toolchains) {
        if (toolchain.id == id) {
            return &toolchain;
        }
    }
    return nullptr;
}

std::vector<const ToolchainInfo*> ToolchainSnapshot::withKind(ToolchainKind kind) const {
    std::vector<const ToolchainInfo*> matches;
    for (const ToolchainInfo& toolchain : toolchains) {
        if (toolchain.kind == kind) {
            matches.push_back(&toolchain);
        }
    }
    return matches;
}

const ToolchainInfo* ToolchainSnapshot::defaultForExtension(const std::string& extension) const {
    const std::string token = normalizeExtensionToken(extension);
    if (token.empty()) {
        return nullptr;
    }
    for (const ExtensionPreference& preference : kExtensionPreferences) {
        if (preference.extension != token) {
            continue;
        }
        for (const ToolchainKind kind : preference.kinds) {
            if (kind == ToolchainKind::Unknown) {
                continue;
            }
            for (const ToolchainInfo& toolchain : toolchains) {
                if (toolchain.kind == kind && toolchain.valid) {
                    return &toolchain;
                }
            }
        }
        return nullptr;
    }
    return nullptr;
}

std::string computeToolchainFingerprint(const std::filesystem::path& executable) {
    return probe::computeFingerprint(executable);
}

}  // namespace npide
