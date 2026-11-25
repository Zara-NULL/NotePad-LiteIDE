// SPDX-License-Identifier: MIT
// High level F7 / F5 build orchestration (FR-25/26/27, W5.5-W5.6).
// The manager owns toolchain selection, cached-environment injection, the
// rebuild-skip sidecar and the isolated runner; all callbacks are delivered on
// the shared ThreadPool.
#include "core/ConfigStore.hpp"  // must precede BuildManager.hpp (AppPaths is a member)
#include "toolchain/BuildManager.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/ConfigStore.hpp"
#include "core/PathUtil.hpp"
#include "platform/AtomicFileWriter.hpp"
#include "platform/ProcessRunner.hpp"
#include "security/Limits.hpp"
#include "toolchain/CompilerFlagPolicy.hpp"
#include "toolchain/ProbeUtil.hpp"

namespace npide {

namespace {

namespace fs = std::filesystem;

constexpr const char* kSkipBannerSuffix = " (无改动跳过编译，缓存命中)";

struct BuildSession {
    mutable std::mutex mutex;
    BuildState state;
    BuildManager::OutputListener onOutput;
    BuildManager::DiagnosticListener onDiagnostic;
    BuildManager::FinishListener onFinish;
    std::atomic<bool> finished{false};

    void addDiagnostic(const BuildDiagnostic& diagnostic) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (diagnostic.severity == Severity::Error) {
                ++state.errorCount;
            } else if (diagnostic.severity == Severity::Warning) {
                ++state.warningCount;
            }
            state.diagnostics.push_back(diagnostic);
        }
        BuildManager::DiagnosticListener listener;
        {
            std::lock_guard<std::mutex> lock(mutex);
            listener = onDiagnostic;
        }
        if (listener) {
            try {
                listener(diagnostic);
            } catch (...) {
            }
        }
    }

    void emitOutput(std::string_view line, bool isStderr) {
        BuildManager::OutputListener listener;
        {
            std::lock_guard<std::mutex> lock(mutex);
            listener = onOutput;
        }
        if (listener) {
            try {
                listener(line, isStderr);
            } catch (...) {
            }
        }
    }

    void finalize(bool ok, bool cancelled, bool timedOut, int exitCode,
                  std::uint64_t durationMs, const fs::path& executable,
                  const std::string& error) {
        if (finished.exchange(true)) {
            return;
        }
        BuildState snapshotState;
        BuildManager::FinishListener listener;
        {
            std::lock_guard<std::mutex> lock(mutex);
            state.building = false;
            state.lastOk = ok;
            state.cancelled = cancelled;
            state.timedOut = timedOut;
            state.exitCode = exitCode;
            state.durationMs = durationMs;
            if (ok && !executable.empty()) {
                state.outputExecutable = executable;
            }
            if (!error.empty()) {
                state.toolchainBanner += " | ";
                state.toolchainBanner += error;
            }
            snapshotState = state;
            listener = onFinish;
        }
        if (listener) {
            try {
                listener(snapshotState);
            } catch (...) {
            }
        }
    }
};

struct RunState {
    mutable std::mutex mutex;
    BuildManager::RunExitListener onExit;
    std::atomic<bool> delivered{false};
};

fs::path sidecarPathFor(const CompilePlan& plan) {
    fs::path sidecar = plan.objectFile;
    sidecar.replace_extension(".build.json");
    return sidecar;
}

struct QuickStat {
    bool exists = false;
    std::uint64_t size = 0;
    std::uint64_t mtime = 0;
};

QuickStat quickStat(const fs::path& path) {
    QuickStat stat;
    if (path.empty()) {
        return stat;
    }
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) == 0) {
        return stat;
    }
    if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return stat;
    }
    ULARGE_INTEGER size{};
    size.LowPart = data.nFileSizeLow;
    size.HighPart = data.nFileSizeHigh;
    ULARGE_INTEGER writeTime{};
    writeTime.LowPart = data.ftLastWriteTime.dwLowDateTime;
    writeTime.HighPart = data.ftLastWriteTime.dwHighDateTime;
    stat.exists = true;
    stat.size = size.QuadPart;
    stat.mtime = writeTime.QuadPart;
    return stat;
}

bool writeRebuildSidecar(const CompilePlan& plan, const fs::path& source,
                         const BuildTarget& target) {
    const QuickStat sourceStat = quickStat(source);
    if (!sourceStat.exists) {
        return false;
    }
    nlohmann::json document = nlohmann::json::object();
    document["source"] = probe::narrow(source.wstring());
    document["size"] = sourceStat.size;
    document["mtime"] = sourceStat.mtime;
    document["object"] = probe::narrow(plan.objectFile.wstring());
    document["executable"] = probe::narrow(plan.outputFile.wstring());
    document["debug"] = target.hasPreset ? target.preset.debugSymbols : target.debugBuild;
    document["arguments"] = plan.arguments;
    // v1.4.0 (BUILD-R9-01): the complete preset fingerprint is recorded next to
    // the full argument vector, and the produced executable's size/mtime are
    // captured so needsRebuild() can prove the on-disk binary still belongs to
    // this preset (A -> B -> A must never run B's stale artifact).
    document["presetFingerprint"] = plan.presetFingerprint;
    const QuickStat executableStat = quickStat(plan.outputFile);
    if (!executableStat.exists) {
        return false;
    }
    document["executableSize"] = executableStat.size;
    document["executableMtime"] = executableStat.mtime;
    const fs::path parent = plan.objectFile.parent_path();
    std::string error;
    if (!parent.empty() && !ensureDirectory(parent, &error)) {
        return false;
    }
    return atomicWriteFile(sidecarPathFor(plan), document.dump(2), AtomicWriteOptions{}, &error);
}

std::optional<nlohmann::json> readRebuildSidecar(const CompilePlan& plan) {
    std::string bytes;
    std::string error;
    if (!readAllBytes(sidecarPathFor(plan), &bytes, &error, 4u * 1024u * 1024u)) {
        return std::nullopt;
    }
    nlohmann::json document = nlohmann::json::parse(bytes, nullptr, false);
    if (document.is_discarded() || !document.is_object()) {
        return std::nullopt;
    }
    return document;
}

std::string iso8601Now() {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
    if (gmtime_s(&utc, &now) != 0) {
        return std::string("manual");
    }
    char buffer[32]{};
    const std::size_t written = std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return std::string(buffer, written);
}

}  // namespace

struct BuildManager::Impl {
    struct Core {
        AppPaths paths;
        std::shared_ptr<ToolchainCache> cache;
        std::shared_ptr<BuildEnvBuilder> envBuilder;
        ThreadPool* pool = nullptr;
        std::unique_ptr<IsolatedBuildRunner> runner;
        mutable std::mutex mutex;
        std::shared_ptr<const ToolchainSnapshot> snapshot;
        std::shared_ptr<BuildSession> session;
        std::string activeToolchainId;
        bool workspaceTrusted = false;
        int cpuCount = 1;
        std::unique_ptr<ProcessRunner::AsyncJob> runJob;
        std::vector<std::unique_ptr<ProcessRunner::AsyncJob>> retiredRuns;

        const ToolchainInfo* findToolchainLocked(const fs::path& sourceFile,
                                                 std::string* toolchainIdOut) const {
            if (!snapshot) {
                return nullptr;
            }
            if (!activeToolchainId.empty()) {
                if (const ToolchainInfo* explicitChoice = snapshot->findById(activeToolchainId);
                    explicitChoice != nullptr && explicitChoice->valid) {
                    if (toolchainIdOut != nullptr) {
                        *toolchainIdOut = explicitChoice->id;
                    }
                    return explicitChoice;
                }
            }
            if (const ToolchainInfo* preferred =
                    snapshot->defaultForExtension(path::PathToUtf8(sourceFile.extension()));
                preferred != nullptr) {
                if (toolchainIdOut != nullptr) {
                    *toolchainIdOut = preferred->id;
                }
                return preferred;
            }
            for (const ToolchainInfo& info : snapshot->toolchains) {
                if (info.valid && (info.trust != TrustLevel::L3Untrusted || info.manuallyApproved)) {
                    if (toolchainIdOut != nullptr) {
                        *toolchainIdOut = info.id;
                    }
                    return &info;
                }
            }
            return nullptr;
        }

        // Explicit per-build id > active/default selection (FR-25 / FR-28).
        const ToolchainInfo* selectForTargetLocked(const BuildTarget& target) const {
            if (!snapshot) {
                return nullptr;
            }
            // v1.4.0 (BR-74): a preset may pin its own toolchain id; the
            // per-build override still wins.
            std::string explicitId = target.toolchainId;
            if (explicitId.empty() && target.hasPreset) explicitId = target.preset.toolchainId;
            if (!explicitId.empty()) {
                if (const ToolchainInfo* explicitChoice = snapshot->findById(explicitId);
                    explicitChoice != nullptr && explicitChoice->valid) {
                    return explicitChoice;
                }
            }
            return findToolchainLocked(target.sourceFile, nullptr);
        }

        // v1.4.0: single place that maps a BuildTarget (legacy or preset-driven)
        // to the compiler command line. needsRebuild() and startBuild() share it
        // so the recorded sidecar and the validated plan can never diverge.
        CompilePlan makePlan(const ToolchainInfo& toolchain, const BuildTarget& target) const {
            const fs::path outputDirectory = paths.buildCacheDir / probe::widen(toolchain.id);
            if (target.hasPreset) {
                return CompilerFlagPolicy::singleFileCompilePreset(
                    toolchain, target.preset, target.sourceFile, outputDirectory, cpuCount);
            }
            return CompilerFlagPolicy::singleFileCompile(toolchain, target.sourceFile,
                                                         outputDirectory, target.debugBuild,
                                                         target.extraFlags, cpuCount);
        }

        void runExecutableAsync(const fs::path& executable,
                                const std::vector<std::string>& arguments,
                                const std::vector<std::string>& environmentVars,
                                const fs::path& workingDirectory, const std::string& subsystem,
                                RunExitListener onExit, std::string* error) {
            if (!probe::isRegularExecutable(executable)) {
                if (error != nullptr) {
                    *error = "可执行文件不存在: " + probe::narrow(executable.wstring());
                }
                return;
            }
            auto state = std::make_shared<RunState>();
            state->onExit = std::move(onExit);
            ProcessOptions options;
            options.executable = probe::narrow(executable.wstring());
            options.arguments = arguments;
            options.workingDirectory = probe::narrow(
                (workingDirectory.empty() ? executable.parent_path() : workingDirectory).wstring());
            // "Console" programs get their own console; a "Windows" subsystem
            // binary is a GUI process that must not flash a console window.
            options.createNewConsole = subsystem != "Windows";
            options.hideWindow = false;
            options.captureStdout = false;
            options.captureStderr = false;
            options.inheritParentEnvironment = true;
            options.timeoutMs = 0;
            // v1.4.0 (BUILD-R9-01): additional run environment ("KEY=VALUE").
            for (const std::string& entry : environmentVars) {
                const std::size_t equals = entry.find('=');
                if (equals == std::string::npos || equals == 0) continue;
                std::string key = entry.substr(0, equals);
                if (key.find('\0') != std::string::npos || key.find('=') != std::string::npos) {
                    continue;
                }
                options.environment.emplace_back(std::move(key), entry.substr(equals + 1));
            }
            ProcessOutputCallback noOutput;
            ProcessExitCallback onProcessExit = [state](const ProcessResult& result) {
                if (state->delivered.exchange(true)) {
                    return;
                }
                BuildManager::RunExitListener listener;
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    listener = state->onExit;
                }
                if (listener) {
                    try {
                        listener(static_cast<int>(result.exitCode), result.cancelled);
                    } catch (...) {
                    }
                }
            };
            std::unique_ptr<ProcessRunner::AsyncJob> job =
                ProcessRunner::start(options, std::move(noOutput), std::move(onProcessExit), *pool);
            if (!job || !job->valid()) {
                if (error != nullptr) {
                    *error = "CreateProcessW 启动失败";
                }
                return;
            }
            std::lock_guard<std::mutex> lock(mutex);
            if (runJob) {
                retiredRuns.push_back(std::move(runJob));
            }
            runJob = std::move(job);
        }

        // v1.4.0 (BUILD-R9-01 / RAC-67): honours the preset's run arguments,
        // environment, working directory and subsystem (Console/Windows).
        void runBuiltArtifact(const CompilePlan& plan, const BuildTarget& target) {
            std::vector<std::string> arguments;
            std::vector<std::string> environment;
            fs::path workingDirectory;
            std::string subsystem = "Console";
            if (target.hasPreset) {
                arguments = target.preset.runArguments;
                environment = target.preset.runEnvVars;
                subsystem = target.preset.subsystem;
                if (!target.preset.runWorkingDir.empty()) {
                    const fs::path configured = probe::widen(target.preset.runWorkingDir);
                    workingDirectory = configured.is_relative()
                                           ? plan.outputFile.parent_path() / configured
                                           : configured;
                }
            }
            runExecutableAsync(plan.outputFile, arguments, environment, workingDirectory,
                               subsystem, nullptr, nullptr);
        }
    };
    std::shared_ptr<Core> core;
};

BuildManager::BuildManager(AppPaths paths, std::shared_ptr<ToolchainCache> cache,
                           std::shared_ptr<BuildEnvBuilder> envBuilder, ThreadPool& pool)
    : impl_(std::make_unique<Impl>()) {
    impl_->core = std::make_shared<Impl::Core>();
    impl_->core->paths = std::move(paths);
    impl_->core->cache = std::move(cache);
    impl_->core->envBuilder = std::move(envBuilder);
    impl_->core->pool = &pool;
    impl_->core->runner = std::make_unique<IsolatedBuildRunner>(pool);
    const unsigned int cores = std::thread::hardware_concurrency();
    impl_->core->cpuCount = cores == 0 ? 1 : static_cast<int>(cores);
}

BuildManager::~BuildManager() {
    if (impl_ && impl_->core) {
        impl_->core->runner->cancel();
        std::lock_guard<std::mutex> lock(impl_->core->mutex);
        if (impl_->core->runJob) {
            impl_->core->runJob->cancel();
        }
    }
}

void BuildManager::setSnapshot(std::shared_ptr<const ToolchainSnapshot> snapshot) {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    impl_->core->snapshot = std::move(snapshot);
}

std::shared_ptr<const ToolchainSnapshot> BuildManager::snapshot() const {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    return impl_->core->snapshot;
}

void BuildManager::setWorkspaceTrusted(bool trusted) {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    impl_->core->workspaceTrusted = trusted;
}

bool BuildManager::workspaceTrusted() const {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    return impl_->core->workspaceTrusted;
}

void BuildManager::setActiveToolchainId(std::string id) {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    impl_->core->activeToolchainId = std::move(id);
}

std::string BuildManager::activeToolchainId() const {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    return impl_->core->activeToolchainId;
}

const ToolchainInfo* BuildManager::selectToolchain(const std::filesystem::path& sourceFile) const {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    return impl_->core->findToolchainLocked(sourceFile, nullptr);
}

int BuildManager::cpuCount() const {
    return impl_->core->cpuCount;
}

std::filesystem::path BuildManager::buildCacheDirectory() const {
    return impl_->core->paths.buildCacheDir;
}

std::string BuildManager::makeToolchainBanner(const ToolchainInfo& toolchain, bool fromCache,
                                              std::uint64_t loadMicros) {
    const std::uint64_t millis = (loadMicros + 500) / 1000;
    std::string banner = "使用缓存工具链: " + toolchain.name;
    banner += fromCache ? " (缓存直注 " : " (环境直注 ";
    banner += std::to_string(millis);
    banner += "ms";
    const std::vector<std::string> parallel = CompilerFlagPolicy::parallelismFlags(toolchain, 1);
    for (const std::string& flag : parallel) {
        if (flag == "/MP" || flag.rfind("-j", 0) == 0) {
            banner += ", ";
            banner += flag;
            break;
        }
    }
    banner += ")";
    return banner;
}

bool BuildManager::needsRebuild(const BuildTarget& target) const {
    const std::shared_ptr<Impl::Core> core = impl_->core;
    ToolchainInfo toolchain;
    {
        std::lock_guard<std::mutex> lock(core->mutex);
        const ToolchainInfo* selected = core->selectForTargetLocked(target);
        if (selected == nullptr) {
            return true;
        }
        toolchain = *selected;
    }
    const CompilePlan plan = core->makePlan(toolchain, target);
    if (plan.executable.empty() || !probe::isRegularExecutable(plan.outputFile)) {
        return true;
    }
    const std::optional<nlohmann::json> sidecar = readRebuildSidecar(plan);
    if (!sidecar.has_value()) {
        return true;
    }
    // 1. Source unchanged (size + last-write FILETIME).
    const auto sizeIt = sidecar->find("size");
    const auto mtimeIt = sidecar->find("mtime");
    if (sizeIt == sidecar->end() || mtimeIt == sidecar->end() || !sizeIt->is_number_unsigned() ||
        !mtimeIt->is_number_unsigned()) {
        return true;
    }
    const QuickStat sourceStat = quickStat(target.sourceFile);
    if (!sourceStat.exists) {
        return true;
    }
    if (sourceStat.size != sizeIt->get<std::uint64_t>() ||
        sourceStat.mtime != mtimeIt->get<std::uint64_t>()) {
        return true;
    }
    // 2. The exact compiler argument vector must match. This replaces the
    //    v1.3.0 "debug bool only" check that let A -> B -> A reuse A's cache
    //    entry while the executable on disk was B's.
    const auto argumentsIt = sidecar->find("arguments");
    if (argumentsIt == sidecar->end() || !argumentsIt->is_array()) {
        return true;
    }
    const nlohmann::json expectedArguments = plan.arguments;
    if (*argumentsIt != expectedArguments) {
        return true;
    }
    // 3. Preset fingerprints must match verbatim (covers output dir/name,
    //    run-affecting fields and every structured preset attribute).
    if (!plan.presetFingerprint.empty()) {
        const auto fingerprintIt = sidecar->find("presetFingerprint");
        if (fingerprintIt == sidecar->end() || !fingerprintIt->is_string() ||
            fingerprintIt->get<std::string>() != plan.presetFingerprint) {
            return true;
        }
    }
    // 4. The executable on disk must still be the artifact this preset produced
    //    (a different preset may share the output name and overwrite it).
    const auto executableIt = sidecar->find("executable");
    if (executableIt != sidecar->end() && executableIt->is_string() &&
        executableIt->get<std::string>() != probe::narrow(plan.outputFile.wstring())) {
        return true;
    }
    const auto executableSizeIt = sidecar->find("executableSize");
    const auto executableMtimeIt = sidecar->find("executableMtime");
    if (executableSizeIt != sidecar->end() && executableMtimeIt != sidecar->end() &&
        executableSizeIt->is_number_unsigned() && executableMtimeIt->is_number_unsigned()) {
        const QuickStat executableStat = quickStat(plan.outputFile);
        if (!executableStat.exists || executableStat.size != executableSizeIt->get<std::uint64_t>() ||
            executableStat.mtime != executableMtimeIt->get<std::uint64_t>()) {
            return true;
        }
    }
    // 5. Legacy debug-flag compatibility (old sidecars written before v1.4.0).
    if (!target.hasPreset) {
        const std::string expectedDebug = (target.debugBuild ? "1" : "0");
        std::string recordedDebug;
        if (const auto it = sidecar->find("debug"); it != sidecar->end() && it->is_boolean()) {
            recordedDebug = it->get<bool>() ? "1" : "0";
        }
        if (!recordedDebug.empty() && recordedDebug != expectedDebug) {
            return true;
        }
    }
    return false;
}

bool BuildManager::startBuild(const BuildTarget& target, OutputListener onOutput,
                              DiagnosticListener onDiagnostic, FinishListener onFinish,
                              std::string* error) {
    const std::shared_ptr<Impl::Core> core = impl_->core;
    if (target.sourceFile.empty()) {
        if (error != nullptr) {
            *error = "源文件为空";
        }
        return false;
    }
    ToolchainInfo toolchain;
    {
        std::lock_guard<std::mutex> lock(core->mutex);
        if (!core->workspaceTrusted) {
            if (error != nullptr) {
                *error = "工作区未信任：受限模式下禁止自动构建（SB-I01 / RED-07）";
            }
            return false;
        }
        if (!core->snapshot) {
            if (error != nullptr) {
                *error = "工具链快照尚未就绪";
            }
            return false;
        }
        if (core->runner->running()) {
            if (error != nullptr) {
                *error = "已有构建任务正在运行";
            }
            return false;
        }
        const ToolchainInfo* selected = core->selectForTargetLocked(target);
        if (selected == nullptr) {
            if (error != nullptr) {
                *error = "没有可用且受信任的工具链";
            }
            return false;
        }
        // FR-28: an L3 toolchain is executable only after the user's explicit
        // manual approval in the toolchain panel; automatic probing never
        // discovers/executes L3 paths (SB-C01 / RED-04).
        if (!selected->valid ||
            (selected->trust == TrustLevel::L3Untrusted && !selected->manuallyApproved)) {
            if (error != nullptr) {
                *error = "工具链位于 L3 高风险路径且未经人工显式批准，拒绝执行"
                         "（可在工具链面板手动浏览添加并二次确认）";
            }
            return false;
        }
        const bool compilerFamily = selected->kind == ToolchainKind::Msvc ||
                                    selected->kind == ToolchainKind::Clang ||
                                    selected->kind == ToolchainKind::ClangCl ||
                                    selected->kind == ToolchainKind::Gcc ||
                                    selected->kind == ToolchainKind::MinGw;
        if (!compilerFamily) {
            if (error != nullptr) {
                *error = "工具链 " + std::string(ToString(selected->kind)) +
                         " 不支持单文件 C/C++ 编译";
            }
            return false;
        }
        toolchain = *selected;
    }
    const fs::path outputDirectory = core->paths.buildCacheDir / probe::widen(toolchain.id);
    const CompilePlan plan = core->makePlan(toolchain, target);
    // Preset output directories may point outside the toolchain cache (custom
    // outputDirectory); create both parents before launching the compiler.
    std::string directoryError;
    const fs::path outputParent = plan.outputFile.parent_path();
    if (!outputParent.empty() && !ensureDirectory(outputParent, &directoryError)) {
        if (error != nullptr) {
            *error = "创建构建缓存目录失败: " + directoryError;
        }
        return false;
    }
    const fs::path objectParent = plan.objectFile.parent_path();
    if (!objectParent.empty() && objectParent != outputParent &&
        !ensureDirectory(objectParent, &directoryError)) {
        if (error != nullptr) {
            *error = "创建构建缓存目录失败: " + directoryError;
        }
        return false;
    }
    if (plan.executable.empty()) {
        if (error != nullptr) {
            *error = "编译器路径不可用: " + std::string(ToString(toolchain.kind));
        }
        return false;
    }
    auto session = std::make_shared<BuildSession>();
    session->onOutput = std::move(onOutput);
    session->onDiagnostic = std::move(onDiagnostic);
    session->onFinish = std::move(onFinish);
    {
        std::lock_guard<std::mutex> lock(core->mutex);
        core->session = session;
    }
    // FR-27: unchanged source + identical flags + existing executable -> run.
    const bool skipCompile = !target.forceRebuild && !needsRebuild(target);
    if (skipCompile) {
        std::string skipBanner;
        {
            std::lock_guard<std::mutex> lock(session->mutex);
            session->state.building = false;
            session->state.toolchainBanner = makeToolchainBanner(toolchain, true, 0) +
                                             kSkipBannerSuffix;
            session->state.outputExecutable = plan.outputFile;
            skipBanner = session->state.toolchainBanner;
        }
        session->emitOutput(skipBanner, false);
        const auto began = std::chrono::steady_clock::now();
        const std::uint64_t duration = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - began)
                .count());
        session->finalize(true, false, false, 0, duration, plan.outputFile, std::string());
        if (target.runAfterBuild) {
            core->runBuiltArtifact(plan, target);
        }
        return true;
    }
    std::string environmentError;
    const BuildEnvironment environment = core->envBuilder->build(toolchain, true, &environmentError);
    if (environment.variables.empty()) {
        const std::string message =
            environmentError.empty() ? std::string("构建环境构造失败") : environmentError;
        session->finalize(false, false, false, 0, 0, fs::path(), message);
        if (error != nullptr) {
            *error = message;
        }
        return false;
    }
    const std::string banner = makeToolchainBanner(toolchain, environment.fromCache,
                                                   environment.loadMicroseconds);
    {
        std::lock_guard<std::mutex> lock(session->mutex);
        session->state.building = true;
        session->state.toolchainBanner = banner;
        session->state.outputExecutable = plan.outputFile;
    }
    session->emitOutput(banner, false);
    BuildCommand command;
    command.label = "compile " + probe::narrow(target.sourceFile.filename().wstring());
    command.executable = plan.executable;
    command.arguments = plan.arguments;
    command.workingDirectory = outputDirectory;
    command.environment = environment;
    command.timeoutMs = limits::kBuildTimeoutDefaultMs;
    command.memoryLimitMb = limits::kJobMemoryLimitMb;
    command.mergeStderrIntoStdout = false;
    auto parser = std::make_shared<OutputParser>(toolchain.kind);
    const auto began = std::chrono::steady_clock::now();
    IsolatedBuildRunner::LineCallback onLine =
        [session, parser](const BuildOutputLine& line) {
            session->emitOutput(line.text, line.isStderr);
            const std::vector<BuildDiagnostic> diagnostics = parser->parseLine(line.text);
            for (const BuildDiagnostic& diagnostic : diagnostics) {
                session->addDiagnostic(diagnostic);
            }
        };
    IsolatedBuildRunner::FinishCallback onFinishRunner =
        [core, session, plan, target, toolchain, began](const BuildOutcome& outcome) {
            const std::uint64_t duration = outcome.durationMs > 0
                                               ? outcome.durationMs
                                               : static_cast<std::uint64_t>(
                                                     std::chrono::duration_cast<
                                                         std::chrono::milliseconds>(
                                                         std::chrono::steady_clock::now() - began)
                                                         .count());
            const bool ok = outcome.ok && !outcome.cancelled;
            if (ok) {
                writeRebuildSidecar(plan, target.sourceFile, target);
            }
            session->finalize(ok, outcome.cancelled || outcome.timedOut, outcome.timedOut,
                              outcome.exitCode, duration, plan.outputFile, outcome.error);
            if (ok && target.runAfterBuild) {
                core->runBuiltArtifact(plan, target);
            }
        };
    std::string startError;
    if (!core->runner->start(command, std::move(onLine), std::move(onFinishRunner), &startError)) {
        session->finalize(false, false, false, 0, 0, fs::path(), startError);
        if (error != nullptr) {
            *error = startError;
        }
        return false;
    }
    return true;
}

bool BuildManager::runExecutable(const std::filesystem::path& executable, RunExitListener onExit,
                                 std::string* error) {
    return runExecutableWithOptions(executable, {}, {}, std::filesystem::path(), "Console",
                                    std::move(onExit), error);
}

bool BuildManager::runExecutableWithOptions(const std::filesystem::path& executable,
                                            const std::vector<std::string>& arguments,
                                            const std::vector<std::string>& environmentVars,
                                            const std::filesystem::path& workingDirectory,
                                            const std::string& subsystem, RunExitListener onExit,
                                            std::string* error) {
    const std::shared_ptr<Impl::Core> core = impl_->core;
    if (core->pool == nullptr) {
        if (error != nullptr) {
            *error = "线程池不可用";
        }
        return false;
    }
    std::string runError;
    core->runExecutableAsync(executable, arguments, environmentVars, workingDirectory, subsystem,
                             std::move(onExit), &runError);
    if (!runError.empty()) {
        if (error != nullptr) {
            *error = runError;
        }
        return false;
    }
    return true;
}

BuildTarget BuildManager::makePresetTarget(const std::filesystem::path& sourceFile,
                                           const BuildPreset& preset, bool runAfterBuild) {
    BuildTarget target;
    target.sourceFile = sourceFile;
    target.toolchainId = preset.toolchainId;
    target.debugBuild = preset.debugSymbols;
    target.runAfterBuild = runAfterBuild;
    target.hasPreset = true;
    target.preset = preset;
    return target;
}

void BuildManager::cancel() {
    const std::shared_ptr<Impl::Core> core = impl_->core;
    core->runner->cancel();
    ProcessRunner::AsyncJob* job = nullptr;
    {
        std::lock_guard<std::mutex> lock(core->mutex);
        job = core->runJob.get();
    }
    if (job != nullptr) {
        job->cancel();
    }
}

void BuildManager::stopAfter(std::uint32_t graceMs) {
    const std::shared_ptr<Impl::Core> core = impl_->core;
    core->runner->stopAfter(graceMs);
}

bool BuildManager::busy() const {
    const std::shared_ptr<Impl::Core> core = impl_->core;
    if (core->runner->running()) {
        return true;
    }
    std::lock_guard<std::mutex> lock(core->mutex);
    if (!core->session) {
        return false;
    }
    std::lock_guard<std::mutex> sessionLock(core->session->mutex);
    return core->session->state.building;
}

BuildState BuildManager::state() const {
    const std::shared_ptr<Impl::Core> core = impl_->core;
    std::shared_ptr<BuildSession> session;
    {
        std::lock_guard<std::mutex> lock(core->mutex);
        session = core->session;
    }
    if (!session) {
        return BuildState{};
    }
    std::lock_guard<std::mutex> lock(session->mutex);
    return session->state;
}

bool BuildManager::addManualToolchain(const ToolchainInfo& toolchain, std::string* error) {
    const std::shared_ptr<Impl::Core> core = impl_->core;
    if (toolchain.kind == ToolchainKind::Unknown || toolchain.name.empty()) {
        if (error != nullptr) {
            *error = "手动工具链缺少类型或名称";
        }
        return false;
    }
    std::filesystem::path executable;
    bool executableFound = false;
    for (const auto& [kind, path] : toolchain.tools) {
        (void)kind;
        if (!path.empty() && probe::isRegularExecutable(path)) {
            executable = path;
            executableFound = true;
            break;
        }
    }
    const bool binDirectoryFound =
        !toolchain.binDirectory.empty() && probe::directoryExists(toolchain.binDirectory);
    if (!executableFound && !binDirectoryFound) {
        if (error != nullptr) {
            *error = "手动工具链的可执行文件/目录不存在，拒绝注册";
        }
        return false;
    }
    ToolchainInfo manual = toolchain;
    manual.valid = true;
    manual.manuallyApproved = true;
    if (manual.id.empty()) {
        const std::string anchor =
            executableFound ? probe::absolutePathString(executable)
                            : probe::absolutePathString(toolchain.binDirectory);
        manual.id = std::string(ToString(manual.kind)) + "-manual-" +
                    probe::hex64(probe::fnv1a64(anchor));
    }
    if (manual.fingerprint.empty() && executableFound) {
        manual.fingerprint = probe::computeFingerprint(executable);
    }
    std::lock_guard<std::mutex> lock(core->mutex);
    std::shared_ptr<ToolchainSnapshot> updated;
    if (core->snapshot) {
        updated = std::make_shared<ToolchainSnapshot>(*core->snapshot);
    } else {
        updated = std::make_shared<ToolchainSnapshot>();
        updated->createdAt = iso8601Now();
        updated->hostArch = "x64";
    }
    if (updated->createdAt.empty()) {
        updated->createdAt = iso8601Now();
    }
    updated->toolchains.erase(
        std::remove_if(updated->toolchains.begin(), updated->toolchains.end(),
                       [&manual](const ToolchainInfo& existing) { return existing.id == manual.id; }),
        updated->toolchains.end());
    updated->toolchains.push_back(std::move(manual));
    core->snapshot = updated;
    return true;
}

std::vector<ToolchainInfo> BuildManager::manualToolchains() const {
    const std::shared_ptr<Impl::Core> core = impl_->core;
    std::lock_guard<std::mutex> lock(core->mutex);
    std::vector<ToolchainInfo> manual;
    if (!core->snapshot) {
        return manual;
    }
    for (const ToolchainInfo& toolchain : core->snapshot->toolchains) {
        if (toolchain.manuallyApproved) {
            manual.push_back(toolchain);
        }
    }
    return manual;
}

}  // namespace npide
