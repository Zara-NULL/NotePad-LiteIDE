// SPDX-License-Identifier: MIT
// Concurrent multi-source toolchain discovery + snapshot persistence
// (FR-23 / FR-24 / W5.1-W5.4). The three prober families run on std::async
// workers so the whole first-run scan stays well below the 1.5 s budget.
#include "toolchain/ToolchainProber.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <cwctype>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "core/ConfigStore.hpp"
#include "platform/KnownFolders.hpp"
#include "security/Limits.hpp"
#include "toolchain/MsvcProber.hpp"
#include "toolchain/ProbeUtil.hpp"
#include "toolchain/ToolchainCache.hpp"
#include "toolchain/ToolchainTypes.hpp"

namespace npide {

namespace {

std::string iso8601Now() {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
    if (gmtime_s(&utc, &now) != 0) {
        return std::string();
    }
    char buffer[32]{};
    const std::size_t written =
        std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return std::string(buffer, written);
}

std::string detectHostArch() {
    SYSTEM_INFO info{};
    GetNativeSystemInfo(&info);
    switch (info.wProcessorArchitecture) {
        case PROCESSOR_ARCHITECTURE_AMD64:
            return "x64";
        case PROCESSOR_ARCHITECTURE_ARM64:
            return "arm64";
        case PROCESSOR_ARCHITECTURE_INTEL:
            return "x86";
        default:
            return "unknown";
    }
}

int kindRank(ToolchainKind kind) {
    switch (kind) {
        case ToolchainKind::Msvc:
            return 0;
        case ToolchainKind::ClangCl:
            return 1;
        case ToolchainKind::Clang:
            return 2;
        case ToolchainKind::MinGw:
            return 3;
        case ToolchainKind::Gcc:
            return 4;
        case ToolchainKind::Lua:
            return 5;
        case ToolchainKind::LuaJit:
            return 6;
        case ToolchainKind::Luac:
            return 7;
        case ToolchainKind::LuaRocks:
            return 8;
        case ToolchainKind::LuaLanguageServer:
            return 9;
        case ToolchainKind::Clangd:
            return 10;
        case ToolchainKind::CMake:
            return 11;
        case ToolchainKind::Ninja:
            return 12;
        case ToolchainKind::MSBuild:
            return 13;
        case ToolchainKind::Make:
            return 14;
        case ToolchainKind::Ccache:
            return 15;
        case ToolchainKind::Sccache:
            return 16;
        case ToolchainKind::LldLink:
            return 17;
        case ToolchainKind::Rustc:
            return 18;
        case ToolchainKind::Cargo:
            return 19;
        case ToolchainKind::Go:
            return 20;
        case ToolchainKind::Dotnet:
            return 21;
        case ToolchainKind::Node:
            return 22;
        case ToolchainKind::Javac:
            return 23;
        case ToolchainKind::Python:
            return 24;
        case ToolchainKind::RustAnalyzer:
            return 25;
        case ToolchainKind::Unknown:
            break;
    }
    return 99;
}

int archRank(TargetArch arch) {
    switch (arch) {
        case TargetArch::X64:
            return 0;
        case TargetArch::X86:
            return 1;
        case TargetArch::Arm64:
            return 2;
        case TargetArch::Unknown:
            break;
    }
    return 3;
}

std::filesystem::path primaryExecutable(const ToolchainInfo& info) {
    if (!info.tools.empty()) {
        return info.tools.begin()->second;
    }
    return info.binDirectory;
}

std::string dedupeKey(const ToolchainInfo& info) {
    const std::string pathText = probe::lowerAscii(probe::narrow(primaryExecutable(info).wstring()));
    return std::string(ToString(info.kind)) + "|" + pathText + "|" + info.version + "|" +
           ToString(info.arch);
}

struct ProbeCollector {
    std::vector<ToolchainInfo> toolchains;
    std::vector<std::string> warnings;
};

ProbeCollector runAllProbers(const AppPaths& paths,
                             const std::shared_ptr<ToolchainTrustPolicy>& policy) {
    auto msvc = std::async(std::launch::async, [&paths, &policy]() {
        ProbeCollector collector;
        ToolchainProber::probeMsvc(&collector.toolchains, &collector.warnings, *policy, paths);
        return collector;
    });
    auto clangGcc = std::async(std::launch::async, [&paths, &policy]() {
        ProbeCollector collector;
        ToolchainProber::probeClangAndGcc(&collector.toolchains, &collector.warnings, *policy,
                                          paths);
        return collector;
    });
    auto buildTools = std::async(std::launch::async, [&paths, &policy]() {
        ProbeCollector collector;
        ToolchainProber::probeBuildTools(&collector.toolchains, &collector.warnings, *policy,
                                         paths);
        return collector;
    });
    ProbeCollector merged;
    for (auto* future : {&msvc, &clangGcc, &buildTools}) {
        ProbeCollector partial = future->get();
        merged.toolchains.insert(merged.toolchains.end(),
                                 std::make_move_iterator(partial.toolchains.begin()),
                                 std::make_move_iterator(partial.toolchains.end()));
        merged.warnings.insert(merged.warnings.end(),
                               std::make_move_iterator(partial.warnings.begin()),
                               std::make_move_iterator(partial.warnings.end()));
    }
    return merged;
}

}  // namespace

struct ToolchainProber::Impl {
    struct Core {
        AppPaths paths;
        std::shared_ptr<ToolchainTrustPolicy> policy;
        ThreadPool* pool = nullptr;
        mutable std::mutex mutex;
        std::shared_ptr<const ToolchainSnapshot> snapshot;
        std::atomic<bool> probing{false};
    };
    std::shared_ptr<Core> core;
};

ToolchainProber::ToolchainProber(AppPaths paths,
                                 std::shared_ptr<ToolchainTrustPolicy> trustPolicy,
                                 ThreadPool& pool)
    : impl_(std::make_unique<Impl>()) {
    impl_->core = std::make_shared<Impl::Core>();
    impl_->core->paths = std::move(paths);
    impl_->core->policy = std::move(trustPolicy);
    impl_->core->pool = &pool;
}

ToolchainProber::~ToolchainProber() = default;

void ToolchainProber::probeAsync(DoneCallback done) {
    const std::shared_ptr<Impl::Core> core = impl_->core;
    bool expected = false;
    if (!core->probing.compare_exchange_strong(expected, true)) {
        // A probe is already running: report the current state instead of
        // stacking a second full scan. Stay on a pool thread for the callback.
        if (core->pool != nullptr && done) {
            core->pool->post([core, done]() {
                ProbeReport report;
                {
                    std::lock_guard<std::mutex> lock(core->mutex);
                    if (core->snapshot) {
                        report.snapshot = *core->snapshot;
                    }
                }
                done(report);
            });
        } else if (done) {
            ProbeReport report;
            {
                std::lock_guard<std::mutex> lock(core->mutex);
                if (core->snapshot) {
                    report.snapshot = *core->snapshot;
                }
            }
            done(report);
        }
        return;
    }
    if (core->pool == nullptr) {
        core->probing.store(false);
        if (done) {
            done(ProbeReport{});
        }
        return;
    }
    core->pool->post([core, done]() {
        const auto began = std::chrono::steady_clock::now();
        ProbeReport report;
        if (!core->policy) {
            report.warnings.push_back("信任策略不可用，跳过嗅探");
            core->probing.store(false);
            if (done) {
                done(report);
            }
            return;
        }
        // SB-C01 L1 regression fix: register the vswhere-verified VS/BuildTools
        // install roots (and the registry Windows Kits root) with the shared trust
        // policy once, before any candidate is classified. The security layer no
        // longer trusts VSINSTALLDIR/WindowsSdkDir/exeDir, so this registration is
        // what promotes a custom install path (e.g. D:\VS2026\VS2026) back to L1.
        registerOfficialInstallRoots(*core->policy, core->paths, nullptr);
        ProbeCollector collected = runAllProbers(core->paths, core->policy);
        ToolchainSnapshot snapshot;
        snapshot.createdAt = iso8601Now();
        snapshot.hostArch = detectHostArch();
        snapshot.osVersion = sys::osVersionString();
        snapshot.toolchains = normalize(std::move(collected.toolchains));
        snapshot.schemaVersion = "1";
        report.warnings = std::move(collected.warnings);
        report.snapshot = snapshot;
        const auto finished = std::chrono::steady_clock::now();
        report.elapsedMs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(finished - began).count());
        if (report.elapsedMs > 1500) {
            report.warnings.push_back("全量嗅探耗时 " + std::to_string(report.elapsedMs) +
                                      "ms 超过 1.5s 目标");
        }
        const auto shared = std::make_shared<const ToolchainSnapshot>(std::move(snapshot));
        {
            std::lock_guard<std::mutex> lock(core->mutex);
            core->snapshot = shared;
        }
        ToolchainCache cache(core->paths);
        std::string saveError;
        if (!cache.save(*shared, &saveError)) {
            report.warnings.push_back("工具链快照写入缓存失败: " + saveError);
        }
        core->probing.store(false);
        if (done) {
            done(report);
        }
    });
}

std::shared_ptr<const ToolchainSnapshot> ToolchainProber::loadCached() {
    const std::shared_ptr<Impl::Core> core = impl_->core;
    ToolchainCache cache(core->paths);
    std::string error;
    CacheValidation validation;
    const auto began = std::chrono::steady_clock::now();
    std::optional<ToolchainSnapshot> loaded = cache.load(&error, &validation);
    const auto finished = std::chrono::steady_clock::now();
    const std::uint64_t micros = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(finished - began).count());
    cache.setLastLoadMicroseconds(micros);
    if (!loaded.has_value() || !validation.valid) {
        return nullptr;
    }
    auto snapshot = std::make_shared<const ToolchainSnapshot>(std::move(*loaded));
    {
        std::lock_guard<std::mutex> lock(core->mutex);
        core->snapshot = snapshot;
    }
    return snapshot;
}

std::shared_ptr<const ToolchainSnapshot> ToolchainProber::snapshot() const {
    const std::shared_ptr<Impl::Core> core = impl_->core;
    std::lock_guard<std::mutex> lock(core->mutex);
    return core->snapshot;
}

bool ToolchainProber::probing() const {
    const std::shared_ptr<Impl::Core> core = impl_->core;
    return core->probing.load();
}

void ToolchainProber::probeMsvc(std::vector<ToolchainInfo>* out,
                                std::vector<std::string>* warnings,
                                const ToolchainTrustPolicy& policy, const AppPaths& paths) {
    MsvcProber::probe(out, warnings, policy, paths);
}

std::vector<ToolchainInfo> ToolchainProber::normalize(std::vector<ToolchainInfo> toolchains) {
    std::vector<ToolchainInfo> filtered;
    filtered.reserve(toolchains.size());
    std::vector<std::string> seen;
    seen.reserve(toolchains.size());
    for (ToolchainInfo& info : toolchains) {
        if (!info.valid || info.kind == ToolchainKind::Unknown || info.name.empty()) {
            continue;
        }
        const std::string key = dedupeKey(info);
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) {
            continue;
        }
        seen.push_back(key);
        if (info.id.empty()) {
            info.id = std::string(ToString(info.kind)) + "-" + info.version + "-" +
                      ToString(info.arch);
        }
        filtered.push_back(std::move(info));
    }
    std::sort(filtered.begin(), filtered.end(), [](const ToolchainInfo& a, const ToolchainInfo& b) {
        const int rankA = kindRank(a.kind);
        const int rankB = kindRank(b.kind);
        if (rankA != rankB) {
            return rankA < rankB;
        }
        const int archA = archRank(a.arch);
        const int archB = archRank(b.arch);
        if (archA != archB) {
            return archA < archB;
        }
        const std::vector<long long> versionA = probe::parseVersionComponents(a.version);
        const std::vector<long long> versionB = probe::parseVersionComponents(b.version);
        const std::size_t count = std::max(versionA.size(), versionB.size());
        for (std::size_t i = 0; i < count; ++i) {
            const long long left = i < versionA.size() ? versionA[i] : 0;
            const long long right = i < versionB.size() ? versionB[i] : 0;
            if (left != right) {
                return left > right;
            }
        }
        return a.id < b.id;
    });
    return filtered;
}

}  // namespace npide
