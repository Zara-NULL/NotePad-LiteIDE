// SPDX-License-Identifier: MIT
// In-memory build environment construction (FR-24 / NFR-04 / CON-06).
// Cache hit path must stay < 10 ms; vcvars64.bat is executed at most once per
// toolchain fingerprint, inside an empty sandbox (SB-C03).
#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "toolchain/ToolchainCache.hpp"
#include "toolchain/ToolchainTypes.hpp"

namespace npide {

struct AppPaths;

struct BuildEnvironment {
    std::string toolchainId;
    std::vector<std::pair<std::string, std::string>> variables;  // UTF-8 key/value
    std::string workingDirectory;
    bool fromCache = false;
    std::uint64_t loadMicroseconds = 0;
    std::vector<std::filesystem::path> includeDirectories;

    // Emits the double-NUL terminated UTF-16 block for CreateProcessW.
    std::vector<wchar_t> nativeBlock() const;
    std::optional<std::string> get(std::string_view key) const;
};

class BuildEnvBuilder {
public:
    BuildEnvBuilder(AppPaths paths, ToolchainCache& cache);

    // Builds the environment: cached snapshot when valid, otherwise captures
    // vcvars (L1 only) and persists it. `allowCapture` is false for probe
    // contexts where no vcvars run is allowed.
    BuildEnvironment build(const ToolchainInfo& toolchain, bool allowCapture,
                           std::string* error);

    // Captures the MSVC environment once by running VsDevCmd/vcvars in an
    // isolated empty directory. Returns the variable map.
    std::optional<std::map<std::string, std::string>> captureMsvcEnvironment(
        const ToolchainInfo& toolchain, std::string* error);

    // True when the cached environment is still valid for the toolchain.
    bool environmentCacheValid(const ToolchainInfo& toolchain) const;

    // Baseline environment inherited by toolchain child processes (minimal).
    static std::vector<std::pair<std::string, std::string>> minimalBaseEnvironment();

    // Removes IPC/IDE-provided pollution (e.g. __COMPAT_LAYER) from the map.
    static std::map<std::string, std::string> sanitizeEnvironment(
        std::map<std::string, std::string> environment);

private:
    AppPaths paths_;
    ToolchainCache& cache_;
};

}  // namespace npide
