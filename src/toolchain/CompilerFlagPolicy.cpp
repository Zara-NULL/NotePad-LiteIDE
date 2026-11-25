// SPDX-License-Identifier: MIT
// Per-toolchain compiler/linker command construction (FR-25/FR-26/FR-27).
// MSVC gets /nologo /EHsc /utf-8 + preset warning/standard/optimization flags,
// GCC/Clang get the equivalent -std / -Wall / -O flags; ccache/sccache/lld-link
// are injected only when the prober actually found a trusted copy.
//
// v1.4.0 (BUILD-R9-01 / BR-74 / RAC-67): the v1.3.0 GCC path emitted
// `extraFlags` BEFORE `-o <exe> <source>`, so every `-lfoo` link library was
// passed before the object/translation unit and MinGW failed with
// "undefined reference to ..."). Link items (-l/-L/*.lib/link switches) are now
// classified and emitted after the source (GCC) / after /link (MSVC).
#include "toolchain/CompilerFlagPolicy.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/StringUtil.hpp"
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

// ---- SHA-256 (BUILD-R9-01 preset fingerprint) -----------------------------
constexpr std::uint32_t RotateRight(std::uint32_t value, int bits) {
    return (value >> bits) | (value << (32 - bits));
}

std::string sha256Hex(std::string_view data) {
    static constexpr std::uint32_t kRoundConstants[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
        0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
        0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
        0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
        0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
        0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
    std::uint32_t state[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                              0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    std::vector<std::uint8_t> message(data.begin(), data.end());
    const std::uint64_t bitLength = static_cast<std::uint64_t>(message.size()) * 8u;
    message.push_back(0x80u);
    while (message.size() % 64u != 56u) message.push_back(0u);
    for (int shift = 7; shift >= 0; --shift) {
        message.push_back(static_cast<std::uint8_t>((bitLength >> (shift * 8)) & 0xFFu));
    }
    std::uint32_t schedule[64];
    for (std::size_t offset = 0; offset + 63 < message.size(); offset += 64) {
        for (int index = 0; index < 16; ++index) {
            const std::size_t base = offset + static_cast<std::size_t>(index) * 4;
            schedule[index] = (static_cast<std::uint32_t>(message[base]) << 24) |
                              (static_cast<std::uint32_t>(message[base + 1]) << 16) |
                              (static_cast<std::uint32_t>(message[base + 2]) << 8) |
                              static_cast<std::uint32_t>(message[base + 3]);
        }
        for (int index = 16; index < 64; ++index) {
            const std::uint32_t s0 = RotateRight(schedule[index - 15], 7) ^
                                     RotateRight(schedule[index - 15], 18) ^
                                     (schedule[index - 15] >> 3);
            const std::uint32_t s1 = RotateRight(schedule[index - 2], 17) ^
                                     RotateRight(schedule[index - 2], 19) ^
                                     (schedule[index - 2] >> 10);
            schedule[index] =
                schedule[index - 16] + s0 + schedule[index - 7] + s1;
        }
        std::uint32_t a = state[0];
        std::uint32_t b = state[1];
        std::uint32_t c = state[2];
        std::uint32_t d = state[3];
        std::uint32_t e = state[4];
        std::uint32_t f = state[5];
        std::uint32_t g = state[6];
        std::uint32_t h = state[7];
        for (int index = 0; index < 64; ++index) {
            const std::uint32_t sum1 = RotateRight(e, 6) ^ RotateRight(e, 11) ^ RotateRight(e, 25);
            const std::uint32_t choose = (e & f) ^ ((~e) & g);
            const std::uint32_t temp1 =
                h + sum1 + choose + kRoundConstants[index] + schedule[index];
            const std::uint32_t sum0 = RotateRight(a, 2) ^ RotateRight(a, 13) ^ RotateRight(a, 22);
            const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = sum0 + majority;
            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (const std::uint32_t word : state) {
        for (int shift = 28; shift >= 0; shift -= 4) {
            hex.push_back(kHex[(word >> shift) & 0xFu]);
        }
    }
    return hex;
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

// Strips path components from a user-provided output name so a preset cannot
// escape the build output directory with "..\\..\\" segments.
std::string sanitizeArtifactName(std::string_view name) {
    std::string base = probe::narrow(fs::path(probe::widen(std::string(name))).filename().wstring());
    if (base.empty() || base == "." || base == "..") return std::string();
    std::string sanitized;
    for (const char c : base) {
        const bool unsafe = c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' ||
                            c == '"' || c == '<' || c == '>' || c == '|';
        sanitized.push_back(unsafe ? '_' : c);
    }
    return sanitized;
}

void appendUnique(std::vector<std::string>* args, const std::string& value) {
    if (std::find(args->begin(), args->end(), value) == args->end()) {
        args->push_back(value);
    }
}

// ---- preset flag mapping ---------------------------------------------------
std::string warningFlagsFor(const ToolchainInfo& toolchain, const std::string& level) {
    const bool msvc = isMsvcStyle(toolchain);
    if (level == "W0") return msvc ? "/W0" : "-w";
    if (level == "W3") return msvc ? "/W3" : "-Wall";
    if (level == "Wall") return msvc ? "/Wall" : "-Wall";
    if (level == "Wextra") return msvc ? "/W4" : "-Wextra";
    return msvc ? "/W4" : "-Wall";
}

std::vector<std::string> warningFlagList(const ToolchainInfo& toolchain,
                                         const std::string& level) {
    if (isMsvcStyle(toolchain)) {
        return {warningFlagsFor(toolchain, level)};
    }
    if (level == "W0") return {"-w"};
    if (level == "W3" || level == "Wall") return {"-Wall"};
    // The v1.3.0 GCC/BUILD preset combination is -Wall -Wextra (default W4).
    return {"-Wall", "-Wextra"};
}

std::string optimizationFlagFor(const ToolchainInfo& toolchain, const std::string& optimization) {
    const bool msvc = isMsvcStyle(toolchain);
    if (optimization == "O0" || optimization == "Od") return msvc ? "/Od" : "-O0";
    if (optimization == "O1") return msvc ? "/O1" : "-O1";
    if (optimization == "O3") return msvc ? "/O2" : "-O3";
    if (optimization == "Os") return msvc ? "/Os" : "-Os";
    // v1.4.1 (PRESET-R10-03 / BR-84): MSVC's closest "size over speed" switch is
    // /O1 (minimize size), not /O2 (maximize speed). GCC/Clang keep -Oz.
    if (optimization == "Oz") return msvc ? "/O1" : "-Oz";
    return msvc ? "/O2" : "-O2";
}

std::string standardFlagFor(const ToolchainInfo& toolchain, const BuildPreset& preset,
                            bool cSource) {
    const bool msvc = isMsvcStyle(toolchain);
    if (cSource) {
        if (preset.cStandard == "c11") return msvc ? "/std:c11" : "-std=c11";
        if (preset.cStandard == "c23") return msvc ? "/std:clatest" : "-std=c2x";
        return msvc ? "/std:c17" : "-std=c17";
    }
    if (preset.cppStandard == "c++17") return msvc ? "/std:c++17" : "-std=c++17";
    if (preset.cppStandard == "c++23") return msvc ? "/std:c++latest" : "-std=c++23";
    return msvc ? "/std:c++20" : "-std=c++20";
}

std::string defineFlagFor(const ToolchainInfo& toolchain, const std::string& macro) {
    return (isMsvcStyle(toolchain) ? "/D" : "-D") + macro;
}

std::string includeFlagFor(const ToolchainInfo& toolchain, const std::string& directory) {
    return (isMsvcStyle(toolchain) ? "/I" : "-I") + directory;
}

std::string libraryDirFlagFor(const ToolchainInfo& toolchain, const std::string& directory) {
    return (isMsvcStyle(toolchain) ? "/LIBPATH:" : "-L") + directory;
}

std::string libraryFlagFor(const ToolchainInfo& toolchain, const std::string& library) {
    const bool hasExtension = str::EndsWithI(library, ".lib") || str::EndsWithI(library, ".a") ||
                              str::EndsWithI(library, ".dll");
    const bool pathLike = library.find('\\') != std::string::npos ||
                          library.find('/') != std::string::npos || hasExtension;
    if (pathLike) return library;
    return isMsvcStyle(toolchain) ? library + ".lib" : "-l" + library;
}

// Legacy v1.3.0 extraFlags classification: keeps MSVC /W4 style compile flags
// before the source and moves link libraries after <source> / /link.
std::pair<std::vector<std::string>, std::vector<std::string>> partitionLegacyFlags(
    const std::vector<std::string>& flags) {
    std::vector<std::string> compileFlags;
    std::vector<std::string> linkFlags;
    for (const std::string& flag : flags) {
        if (CompilerFlagPolicy::isLinkerFlag(flag)) {
            linkFlags.push_back(flag);
        } else {
            compileFlags.push_back(flag);
        }
    }
    return {std::move(compileFlags), std::move(linkFlags)};
}

}  // namespace

bool CompilerFlagPolicy::isLinkerFlag(std::string_view token) {
    if (token.size() < 2) return false;
    if (token[0] == '-') {
        if (token[1] == 'l' || token[1] == 'L') return true;  // -lfoo / -Ldir
        if (str::StartsWith(token, "-Wl,")) return true;
        if (str::StartsWith(token, "-Xlinker")) return true;
        if (str::StartsWith(token, "-static")) return true;
        if (str::StartsWith(token, "-shared")) return true;
        if (token == "-mwindows" || token == "-municode") return true;
        return false;
    }
    if (token[0] != '/') {
        return str::EndsWithI(token, ".lib") || str::EndsWithI(token, ".a") ||
               str::EndsWithI(token, ".dll") || str::EndsWithI(token, ".def");
    }
    const std::string_view linkSwitches[] = {
        "/link",       "/LIBPATH:", "/SUBSYSTEM:",        "/MACHINE:",  "/OUT:",
        "/DEBUG",      "/INCREMENTAL", "/OPT:",           "/PDB:",      "/IMPLIB:",
        "/WHOLEARCHIVE", "/NODEFAULTLIB:", "/DEFAULTLIB:", "/ENTRY:",   "/MAP",
        "/DYNAMICBASE", "/NXCOMPAT", "/LARGEADDRESSAWARE", "/MANIFEST", "/LTCG"};
    for (const std::string_view prefix : linkSwitches) {
        if (str::StartsWithI(token, prefix)) return true;
    }
    return false;
}

std::vector<std::string> CompilerFlagPolicy::splitFlags(std::string_view text) {
    return SplitFlagText(text);  // one shared quote-aware implementation (core)
}

std::string CompilerFlagPolicy::joinFlags(const std::vector<std::string>& flags) {
    return JoinFlagText(flags);
}

std::string CompilerFlagPolicy::presetFingerprint(const ToolchainInfo& toolchain,
                                                  const BuildPreset& preset,
                                                  const std::filesystem::path& sourceFile) {
    BuildPreset normalized = preset;
    normalized.Normalize();
    std::string signature = "npide-preset-v1|";
    signature += toolchain.id;
    signature.push_back('|');
    signature += probe::absolutePathString(sourceFile);
    signature.push_back('|');
    signature += normalized.SpecificationText();
    return sha256Hex(signature);
}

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
    const auto [compileExtra, linkExtra] = partitionLegacyFlags(extraFlags);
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
        for (const std::string& flag : compileExtra) {
            appendUnique(&arguments, flag);
        }
        arguments.push_back(source);
        arguments.push_back("/link");
        arguments.push_back("/SUBSYSTEM:CONSOLE");
        // v1.4.0 BUILD-R9-01: link libraries / linker switches MUST follow
        // /link so cl.exe does not treat them as source inputs.
        for (const std::string& flag : linkExtra) {
            appendUnique(&arguments, flag);
        }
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
        for (const std::string& flag : compileExtra) {
            appendUnique(&arguments, flag);
        }
        arguments.push_back("-o");
        arguments.push_back(executable);
        arguments.push_back(source);
        // v1.4.0 BUILD-R9-01: `-lwinmm` etc. must come after the source, else
        // MinGW/GCC reports undefined references.
        for (const std::string& flag : linkExtra) {
            appendUnique(&arguments, flag);
        }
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

CompilePlan CompilerFlagPolicy::singleFileCompilePreset(
    const ToolchainInfo& toolchain, const BuildPreset& presetIn,
    const std::filesystem::path& sourceFile, const std::filesystem::path& defaultOutputDirectory,
    int cpuCount) {
    (void)cpuCount;
    CompilePlan plan;
    BuildPreset preset = presetIn;
    preset.Normalize();
    const fs::path compiler = compilerExecutable(toolchain);
    const fs::path absoluteSource(probe::widen(probe::absolutePathString(sourceFile)));
    plan.presetFingerprint = presetFingerprint(toolchain, preset, sourceFile);
    const std::string hash = plan.presetFingerprint.substr(0, 16);
    const std::string stem = buildArtifactStem(sourceFile, defaultOutputDirectory);
    fs::path outputDirectory = defaultOutputDirectory;
    if (!preset.outputDirectory.empty()) {
        const fs::path configured = probe::widen(preset.outputDirectory);
        outputDirectory = configured.is_relative() ? defaultOutputDirectory / configured
                                                   : configured;
    }
    std::string artifactName = sanitizeArtifactName(preset.outputName);
    if (artifactName.empty()) {
        // Default: per-preset executable name so Debug/Release and custom
        // presets never silently overwrite each other's output.
        artifactName = stem + "-" + sanitizeArtifactName(preset.id);
    }
    if (fs::path(artifactName).extension().empty()) artifactName += ".exe";
    plan.outputFile = outputDirectory / probe::widen(artifactName);
    plan.objectFile =
        outputDirectory / probe::widen(stem + "-" + hash + (isMsvcStyle(toolchain) ? ".obj" : ".o"));
    plan.includeDirectories = toolchain.includeDirectories;
    for (const std::string& directory : preset.includeDirs) {
        plan.includeDirectories.push_back(probe::widen(directory));
    }
    if (compiler.empty()) {
        return plan;
    }
    plan.executable = compiler;
    const std::string source = probe::narrow(absoluteSource.wstring());
    const std::string object = probe::narrow(plan.objectFile.wstring());
    const std::string executable = probe::narrow(plan.outputFile.wstring());
    const bool cSource = isCSource(sourceFile);
    const std::string standard = standardFlagFor(toolchain, preset, cSource);
    std::vector<std::string> arguments;
    const bool msvc = isMsvcStyle(toolchain);
    if (msvc) {
        arguments.push_back("/nologo");
        arguments.push_back("/utf-8");
        arguments.push_back("/EHsc");
        for (const std::string& flag : warningFlagList(toolchain, preset.warningLevel)) {
            arguments.push_back(flag);
        }
        arguments.push_back(standard);
        arguments.push_back("/MP");
        arguments.push_back(optimizationFlagFor(toolchain, preset.optimization));
        if (preset.debugSymbols) arguments.push_back("/Zi");
        for (const std::string& macro : preset.defines) {
            arguments.push_back(defineFlagFor(toolchain, macro));
        }
        for (const std::string& directory : preset.includeDirs) {
            arguments.push_back(includeFlagFor(toolchain, directory));
        }
        for (const std::string& flag : preset.extraCompileFlags) {
            appendUnique(&arguments, flag);
        }
        if (preset.debugSymbols) {
            arguments.push_back("/Fd:" + probe::narrow(
                                             (plan.objectFile.parent_path() /
                                              probe::widen(stem + "-" + hash + ".pdb"))
                                                 .wstring()));
        }
        arguments.push_back("/Fo:" + object);
        arguments.push_back("/Fe:" + executable);
        arguments.push_back(source);
        arguments.push_back("/link");
        arguments.push_back(preset.subsystem == "Windows" ? "/SUBSYSTEM:WINDOWS"
                                                          : "/SUBSYSTEM:CONSOLE");
        for (const std::string& directory : preset.libraryDirs) {
            arguments.push_back(libraryDirFlagFor(toolchain, directory));
        }
        for (const std::string& library : preset.libraries) {
            arguments.push_back(libraryFlagFor(toolchain, library));
        }
        for (const std::string& flag : preset.extraLinkFlags) {
            appendUnique(&arguments, flag);
        }
    } else {
        arguments.push_back(standard);
        for (const std::string& flag : warningFlagList(toolchain, preset.warningLevel)) {
            arguments.push_back(flag);
        }
        arguments.push_back(optimizationFlagFor(toolchain, preset.optimization));
        if (preset.debugSymbols) arguments.push_back("-g");
        for (const std::string& macro : preset.defines) {
            arguments.push_back(defineFlagFor(toolchain, macro));
        }
        for (const fs::path& includeDirectory : toolchain.includeDirectories) {
            arguments.push_back("-I" + probe::narrow(includeDirectory.wstring()));
        }
        for (const std::string& directory : preset.includeDirs) {
            arguments.push_back(includeFlagFor(toolchain, directory));
        }
        if (preset.subsystem == "Windows") arguments.push_back("-mwindows");
        if (isClangStyle(toolchain)) {
            const auto lld = toolchain.tools.find(ToolchainKind::LldLink);
            if (lld != toolchain.tools.end() && probe::isRegularExecutable(lld->second)) {
                arguments.push_back("-fuse-ld=lld");
            }
        }
        for (const std::string& flag : preset.extraCompileFlags) {
            appendUnique(&arguments, flag);
        }
        arguments.push_back("-o");
        arguments.push_back(executable);
        arguments.push_back(source);
        // BUILD-R9-01: libraries + link switches are emitted AFTER <source>.
        for (const std::string& directory : preset.libraryDirs) {
            arguments.push_back(libraryDirFlagFor(toolchain, directory));
        }
        for (const std::string& library : preset.libraries) {
            arguments.push_back(libraryFlagFor(toolchain, library));
        }
        for (const std::string& flag : preset.extraLinkFlags) {
            appendUnique(&arguments, flag);
        }
    }
    if (const std::optional<fs::path> wrapper = cacheWrapper(toolchain); wrapper.has_value()) {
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
