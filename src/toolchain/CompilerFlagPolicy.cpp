// SPDX-License-Identifier: MIT
// Per-toolchain compiler/linker command construction (FR-25/FR-26/FR-27).
// MSVC gets /nologo /EHsc /utf-8 /W4 /std:c++20 /MP, GCC/Clang get the
// equivalent -std=c++20 -Wall -Wextra flags; ccache/sccache/lld-link are
// injected only when the prober actually found a trusted copy.
#include "toolchain/CompilerFlagPolicy.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <vector>

#include "toolchain/ProbeUtil.hpp"

namespace npide {

namespace {

namespace fs = std::filesystem;

bool isMsvcStyle(const ToolchainInfo& toolchain) {
    return toolchain.kind == ToolchainKind::Msvc || toolchain.kind == ToolchainKind::ClangCl ||
           toolchain.family == CompilerFamily::Msvc;
}

bool isClangStyle(const ToolchainInfo& toolchain) {
    return toolchain.kind == ToolchainKind::Clang || toolchain.kind == ToolchainKind::ClangCl ||
           toolchain.family == CompilerFamily::Clang;
}

bool isCSource(const fs::path& sourceFile) {
    const std::string extension = probe::lowerAscii(probe::narrow(sourceFile.extension().wstring()));
    return extension == ".c";
}

std::string executableNameForKind(ToolchainKind kind) {
    switch (kind) {
        case ToolchainKind::Msvc:
            return "cl.exe";
        case ToolchainKind::Clang:
            return "clang++.exe";
        case ToolchainKind::ClangCl:
            return "clang-cl.exe";
        case ToolchainKind::Gcc:
            return "g++.exe";
        case ToolchainKind::MinGw:
            return "g++.exe";
        default:
            break;
    }
    return std::string();
}

fs::path compilerExecutable(const ToolchainInfo& toolchain) {
    const ToolchainKind preferred[] = {toolchain.kind, ToolchainKind::Msvc, ToolchainKind::Clang,
                                       ToolchainKind::MinGw, ToolchainKind::Gcc};
    for (const ToolchainKind kind : preferred) {
        const auto it = toolchain.tools.find(kind);
        if (it != toolchain.tools.end() && probe::isRegularExecutable(it->second)) {
            return it->second;
        }
    }
    if (!toolchain.binDirectory.empty()) {
        const std::string name = executableNameForKind(toolchain.kind);
        if (!name.empty()) {
            const fs::path fallback = toolchain.binDirectory / probe::widen(name);
            if (probe::isRegularExecutable(fallback)) {
                return fallback;
            }
        }
    }
    return fs::path();
}

std::optional<fs::path> cacheWrapper(const ToolchainInfo& toolchain) {
    const bool msvcStyle = isMsvcStyle(toolchain);
    const std::array<ToolchainKind, 2> preferred =
        msvcStyle ? std::array<ToolchainKind, 2>{ToolchainKind::Sccache, ToolchainKind::Ccache}
                  : std::array<ToolchainKind, 2>{ToolchainKind::Ccache, ToolchainKind::Sccache};
    for (const ToolchainKind kind : preferred) {
        const auto it = toolchain.tools.find(kind);
        if (it != toolchain.tools.end() && probe::isRegularExecutable(it->second)) {
            return it->second;
        }
    }
    return std::nullopt;
}

std::string flagsHash(const ToolchainInfo& toolchain, const fs::path& sourceFile, bool debugBuild,
                      const std::vector<std::string>& extraFlags) {
    std::string signature = toolchain.id + "|" +
                            probe::absolutePathString(sourceFile) + "|" +
                            (debugBuild ? "debug" : "release");
    for (const std::string& flag : extraFlags) {
        signature += "|";
        signature += flag;
    }
    return probe::hex64(probe::fnv1a64(signature));
}

std::string buildArtifactStem(const fs::path& sourceFile, const fs::path& outputDirectory) {
    std::string stem = probe::narrow(sourceFile.stem().wstring());
    if (stem.empty()) {
        stem = "build";
    }
    std::string sanitized;
    for (const char c : stem) {
        const bool unsafe = c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' ||
                            c == '"' || c == '<' || c == '>' || c == '|';
        sanitized.push_back(unsafe ? '_' : c);
    }
    (void)outputDirectory;
    return sanitized;
}

void appendUnique(std::vector<std::string>* args, const std::string& value) {
    if (std::find(args->begin(), args->end(), value) == args->end()) {
        args->push_back(value);
    }
}

}  // namespace

std::string CompilerFlagPolicy::cppStandardFlag(const ToolchainInfo& toolchain) {
    return isMsvcStyle(toolchain) ? "/std:c++20" : "-std=c++20";
}

std::string CompilerFlagPolicy::cStandardFlag(const ToolchainInfo& toolchain) {
    return isMsvcStyle(toolchain) ? "/std:c17" : "-std=c17";
}

std::vector<std::string> CompilerFlagPolicy::parallelismFlags(const ToolchainInfo& toolchain,
                                                              int cpuCount) {
    const int cores = cpuCount > 0 ? cpuCount : 1;
    switch (toolchain.kind) {
        case ToolchainKind::Msvc:
            return {"/MP"};
        case ToolchainKind::MSBuild:
            return {"/m"};
        case ToolchainKind::Ninja:
        case ToolchainKind::Make:
        case ToolchainKind::CMake:
            return {"-j" + std::to_string(cores)};
        default:
            break;
    }
    if (toolchain.family == CompilerFamily::Msvc) {
        return {"/MP"};
    }
    return {};
}

std::vector<std::string> CompilerFlagPolicy::debugPreset(const ToolchainInfo& toolchain) {
    if (isMsvcStyle(toolchain)) {
        // No /RTC1 and no /D_DEBUG: single-file builds link the host toolchain's
        // default static CRT, and _DEBUG would silently switch the defaultlib
        // directives to the debug CRT variant (LNK2001 _malloc_dbg).
        return {"/Od", "/Zi"};
    }
    return {"-g", "-O0", "-D_DEBUG"};
}

std::vector<std::string> CompilerFlagPolicy::releasePreset(const ToolchainInfo& toolchain) {
    if (isMsvcStyle(toolchain)) {
        return {"/O2", "/DNDEBUG"};
    }
    return {"-O2", "-DNDEBUG"};
}

std::vector<std::filesystem::path> CompilerFlagPolicy::systemIncludeFlags(
    const ToolchainInfo& toolchain) {
    return toolchain.includeDirectories;
}

CompilePlan CompilerFlagPolicy::singleFileCompile(const ToolchainInfo& toolchain,
                                                  const std::filesystem::path& sourceFile,
                                                  const std::filesystem::path& outputDirectory,
                                                  bool debugBuild,
                                                  const std::vector<std::string>& extraFlags,
                                                  int cpuCount) {
    (void)cpuCount;
    CompilePlan plan;
    const fs::path compiler = compilerExecutable(toolchain);
    const std::string hash = flagsHash(toolchain, sourceFile, debugBuild, extraFlags);
    const std::string stem = buildArtifactStem(sourceFile, outputDirectory);
    const fs::path absoluteSource(probe::widen(probe::absolutePathString(sourceFile)));
    plan.outputFile = outputDirectory / probe::widen(stem + (debugBuild ? "-debug.exe" : "-release.exe"));
    const std::string objectName = stem + "-" + hash + (isMsvcStyle(toolchain) ? ".obj" : ".o");
    plan.objectFile = outputDirectory / probe::widen(objectName);
    plan.includeDirectories = toolchain.includeDirectories;
    if (compiler.empty()) {
        return plan;
    }
    plan.executable = compiler;
    const std::string source = probe::narrow(absoluteSource.wstring());
    const std::string object = probe::narrow(plan.objectFile.wstring());
    const std::string executable = probe::narrow(plan.outputFile.wstring());
    std::vector<std::string> arguments;
    if (isMsvcStyle(toolchain)) {
        arguments.push_back("/nologo");
        arguments.push_back("/utf-8");
        arguments.push_back("/EHsc");
        arguments.push_back("/W4");
        arguments.push_back(isCSource(sourceFile) ? cStandardFlag(toolchain)
                                                  : cppStandardFlag(toolchain));
        arguments.push_back("/MP");
        for (const std::string& flag : (debugBuild ? debugPreset(toolchain)
                                                   : releasePreset(toolchain))) {
            appendUnique(&arguments, flag);
        }
        if (debugBuild) {
            arguments.push_back("/Fd:" + probe::narrow(
                                             (outputDirectory / probe::widen(stem + "-" + hash + ".pdb"))
                                                 .wstring()));
        }
        arguments.push_back("/Fo:" + object);
        arguments.push_back("/Fe:" + executable);
        for (const std::string& flag : extraFlags) {
            appendUnique(&arguments, flag);
        }
        arguments.push_back(source);
        arguments.push_back("/link");
        arguments.push_back("/SUBSYSTEM:CONSOLE");
    } else {
        arguments.push_back(isCSource(sourceFile) ? cStandardFlag(toolchain)
                                                  : cppStandardFlag(toolchain));
        arguments.push_back("-Wall");
        arguments.push_back("-Wextra");
        for (const std::string& flag : (debugBuild ? debugPreset(toolchain)
                                                   : releasePreset(toolchain))) {
            appendUnique(&arguments, flag);
        }
        if (isClangStyle(toolchain)) {
            const auto lld = toolchain.tools.find(ToolchainKind::LldLink);
            if (lld != toolchain.tools.end() && probe::isRegularExecutable(lld->second)) {
                arguments.push_back("-fuse-ld=lld");
            }
        }
        for (const fs::path& includeDirectory : toolchain.includeDirectories) {
            arguments.push_back("-I" + probe::narrow(includeDirectory.wstring()));
        }
        for (const std::string& flag : extraFlags) {
            appendUnique(&arguments, flag);
        }
        arguments.push_back("-o");
        arguments.push_back(executable);
        arguments.push_back(source);
    }
    if (const std::optional<fs::path> wrapper = cacheWrapper(toolchain); wrapper.has_value()) {
        // ccache / sccache become the executed image; the real compiler path is
        // the first argument (FR-27).
        arguments.insert(arguments.begin(), probe::narrow(compiler.wstring()));
        plan.executable = *wrapper;
    }
    plan.arguments = std::move(arguments);
    return plan;
}

CompilePlan CompilerFlagPolicy::linkExecutable(const ToolchainInfo& toolchain,
                                               const std::filesystem::path& objectFile,
                                               const std::filesystem::path& outputFile,
                                               bool debugBuild) {
    CompilePlan plan;
    plan.objectFile = objectFile;
    plan.outputFile = outputFile;
    const std::string object = probe::narrow(objectFile.wstring());
    const std::string executable = probe::narrow(outputFile.wstring());
    if (isMsvcStyle(toolchain)) {
        const fs::path linker = toolchain.binDirectory / L"link.exe";
        if (probe::isRegularExecutable(linker)) {
            plan.executable = linker;
        } else if (const fs::path compiler = compilerExecutable(toolchain); !compiler.empty()) {
            plan.executable = compiler;
        }
        if (plan.executable.empty()) {
            return plan;
        }
        const bool useClDriver = plan.executable.filename() != L"link.exe";
        if (useClDriver) {
            plan.arguments = {"/nologo", object, "/link", "/SUBSYSTEM:CONSOLE",
                              "/OUT:" + executable};
        } else {
            plan.arguments = {"/nologo", object, "/SUBSYSTEM:CONSOLE", "/OUT:" + executable};
            if (debugBuild) {
                plan.arguments.push_back("/DEBUG");
            }
        }
        return plan;
    }
    const fs::path compiler = compilerExecutable(toolchain);
    if (compiler.empty()) {
        return plan;
    }
    plan.executable = compiler;
    plan.arguments = {object, "-o", executable};
    return plan;
}

}  // namespace npide
