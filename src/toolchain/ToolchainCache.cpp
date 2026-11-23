// SPDX-License-Identifier: MIT
// Toolchain snapshot + MSVC environment snapshot persistence
// (FR-24 / SB-C07). Snapshot files are written atomically and every load
// re-validates the recorded executable fingerprints with one cheap
// GetFileAttributesExW call per tool (< 0.5 ms each).
#include "core/ConfigStore.hpp"  // must precede ToolchainCache.hpp (AppPaths is a member)
#include "toolchain/ToolchainCache.hpp"

#include <windows.h>

#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/ConfigStore.hpp"
#include "platform/AtomicFileWriter.hpp"
#include "toolchain/ProbeUtil.hpp"

namespace npide {

namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t kMaxCacheFileBytes = 64ull * 1024 * 1024;
constexpr const char* kEnvironmentFileName = "toolchain-env.json";
constexpr int kSchemaVersion = 1;

std::mutex& fileMutex() {
    static std::mutex mutex;
    return mutex;
}

std::string pathToUtf8(const fs::path& path) {
    return probe::narrow(path.wstring());
}

fs::path pathFromUtf8(const std::string& text) {
    return fs::path(probe::widen(text));
}

std::string familyToken(CompilerFamily family) {
    switch (family) {
        case CompilerFamily::Msvc:
            return "msvc";
        case CompilerFamily::Clang:
            return "clang";
        case CompilerFamily::Gcc:
            return "gcc";
        case CompilerFamily::Lua:
            return "lua";
        case CompilerFamily::None:
            break;
    }
    return "none";
}

CompilerFamily familyFromToken(std::string_view token) {
    if (token == "msvc") {
        return CompilerFamily::Msvc;
    }
    if (token == "clang") {
        return CompilerFamily::Clang;
    }
    if (token == "gcc") {
        return CompilerFamily::Gcc;
    }
    if (token == "lua") {
        return CompilerFamily::Lua;
    }
    return CompilerFamily::None;
}

std::string stringField(const nlohmann::json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) {
        return std::string();
    }
    return it->get<std::string>();
}

bool boolField(const nlohmann::json& object, const char* key, bool fallback) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_boolean()) {
        return fallback;
    }
    return it->get<bool>();
}

std::vector<fs::path> readPathArray(const nlohmann::json& object, const char* key) {
    std::vector<fs::path> paths;
    const auto it = object.find(key);
    if (it == object.end() || !it->is_array()) {
        return paths;
    }
    for (const nlohmann::json& element : *it) {
        if (element.is_string()) {
            paths.push_back(pathFromUtf8(element.get<std::string>()));
        }
    }
    return paths;
}

std::vector<std::string> readStringArray(const nlohmann::json& object, const char* key) {
    std::vector<std::string> values;
    const auto it = object.find(key);
    if (it == object.end() || !it->is_array()) {
        return values;
    }
    for (const nlohmann::json& element : *it) {
        if (element.is_string()) {
            values.push_back(element.get<std::string>());
        }
    }
    return values;
}

nlohmann::json writePathArray(const std::vector<fs::path>& paths) {
    nlohmann::json array = nlohmann::json::array();
    for (const fs::path& path : paths) {
        array.push_back(pathToUtf8(path));
    }
    return array;
}

nlohmann::json writeStringArray(const std::vector<std::string>& values) {
    nlohmann::json array = nlohmann::json::array();
    for (const std::string& value : values) {
        array.push_back(value);
    }
    return array;
}

nlohmann::json toolchainToJson(const ToolchainInfo& info) {
    nlohmann::json object = nlohmann::json::object();
    object["id"] = info.id;
    object["name"] = info.name;
    object["kind"] = ToString(info.kind);
    object["family"] = familyToken(info.family);
    object["trust"] = static_cast<int>(info.trust);
    object["trustReason"] = info.trustReason;
    object["version"] = info.version;
    object["arch"] = ToString(info.arch);
    object["root"] = pathToUtf8(info.root);
    object["binDirectory"] = pathToUtf8(info.binDirectory);
    nlohmann::json tools = nlohmann::json::array();
    for (const auto& [kind, path] : info.tools) {
        nlohmann::json tool = nlohmann::json::object();
        tool["kind"] = ToString(kind);
        tool["path"] = pathToUtf8(path);
        tools.push_back(std::move(tool));
    }
    object["tools"] = std::move(tools);
    object["includeDirectories"] = writePathArray(info.includeDirectories);
    object["libraryDirectories"] = writePathArray(info.libraryDirectories);
    object["libPathDirectories"] = writePathArray(info.libPathDirectories);
    object["preprocessorDefines"] = writeStringArray(info.preprocessorDefines);
    object["standardVersion"] = info.standardVersion;
    object["installSource"] = info.installSource;
    object["fingerprint"] = info.fingerprint;
    object["valid"] = info.valid;
    object["environmentCached"] = info.environmentCached;
    object["notes"] = info.notes;
    object["manuallyApproved"] = info.manuallyApproved;
    return object;
}

ToolchainInfo toolchainFromJson(const nlohmann::json& object) {
    ToolchainInfo info;
    info.id = stringField(object, "id");
    info.name = stringField(object, "name");
    info.kind = ToolchainKindFromToken(stringField(object, "kind"));
    info.family = familyFromToken(stringField(object, "family"));
    info.trust = static_cast<TrustLevel>(object.value("trust", 2));
    info.trustReason = stringField(object, "trustReason");
    info.version = stringField(object, "version");
    const std::string archToken = stringField(object, "arch");
    if (archToken == "x86") {
        info.arch = TargetArch::X86;
    } else if (archToken == "x64") {
        info.arch = TargetArch::X64;
    } else if (archToken == "arm64") {
        info.arch = TargetArch::Arm64;
    }
    info.root = pathFromUtf8(stringField(object, "root"));
    info.binDirectory = pathFromUtf8(stringField(object, "binDirectory"));
    const auto toolsIt = object.find("tools");
    if (toolsIt != object.end() && toolsIt->is_array()) {
        for (const nlohmann::json& tool : *toolsIt) {
            if (!tool.is_object()) {
                continue;
            }
            const ToolchainKind kind = ToolchainKindFromToken(stringField(tool, "kind"));
            const fs::path path = pathFromUtf8(stringField(tool, "path"));
            if (kind != ToolchainKind::Unknown && !path.empty()) {
                info.tools[kind] = path;
            }
        }
    }
    info.includeDirectories = readPathArray(object, "includeDirectories");
    info.libraryDirectories = readPathArray(object, "libraryDirectories");
    info.libPathDirectories = readPathArray(object, "libPathDirectories");
    info.preprocessorDefines = readStringArray(object, "preprocessorDefines");
    info.standardVersion = stringField(object, "standardVersion");
    info.installSource = stringField(object, "installSource");
    info.fingerprint = stringField(object, "fingerprint");
    info.valid = boolField(object, "valid", true);
    info.environmentCached = boolField(object, "environmentCached", false);
    info.notes = stringField(object, "notes");
    info.manuallyApproved = boolField(object, "manuallyApproved", false);
    return info;
}

nlohmann::json snapshotToJson(const ToolchainSnapshot& snapshot) {
    nlohmann::json object = nlohmann::json::object();
    object["schemaVersion"] = snapshot.schemaVersion;
    object["createdAt"] = snapshot.createdAt;
    object["hostArch"] = snapshot.hostArch;
    object["osVersion"] = snapshot.osVersion;
    nlohmann::json toolchains = nlohmann::json::array();
    for (const ToolchainInfo& info : snapshot.toolchains) {
        toolchains.push_back(toolchainToJson(info));
    }
    object["toolchains"] = std::move(toolchains);
    return object;
}

std::optional<ToolchainSnapshot> snapshotFromJson(const nlohmann::json& object) {
    if (!object.is_object()) {
        return std::nullopt;
    }
    ToolchainSnapshot snapshot;
    snapshot.schemaVersion = stringField(object, "schemaVersion");
    snapshot.createdAt = stringField(object, "createdAt");
    snapshot.hostArch = stringField(object, "hostArch");
    snapshot.osVersion = stringField(object, "osVersion");
    const auto it = object.find("toolchains");
    if (it == object.end() || !it->is_array()) {
        return std::nullopt;
    }
    for (const nlohmann::json& element : *it) {
        if (!element.is_object()) {
            continue;
        }
        snapshot.toolchains.push_back(toolchainFromJson(element));
    }
    if (snapshot.schemaVersion.empty()) {
        snapshot.schemaVersion = "1";
    }
    return snapshot;
}

bool readJsonFile(const fs::path& path, nlohmann::json* document, std::string* error) {
    std::string bytes;
    std::string readError;
    if (!readAllBytes(path, &bytes, &readError, kMaxCacheFileBytes)) {
        if (error != nullptr) {
            *error = readError;
        }
        return false;
    }
    nlohmann::json parsed = nlohmann::json::parse(bytes, nullptr, false);
    if (parsed.is_discarded()) {
        if (error != nullptr) {
            *error = "JSON 解析失败";
        }
        return false;
    }
    *document = std::move(parsed);
    return true;
}

fs::path primaryExecutablePath(const ToolchainInfo& info) {
    if (!info.tools.empty()) {
        return info.tools.begin()->second;
    }
    return info.binDirectory;
}

struct QuickFileInfo {
    bool exists = false;
    std::uint64_t size = 0;
    std::uint64_t lastWrite = 0;
};

QuickFileInfo quickFileInfo(const fs::path& path) {
    QuickFileInfo info;
    if (path.empty()) {
        return info;
    }
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) == 0) {
        return info;
    }
    if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return info;
    }
    ULARGE_INTEGER size{};
    size.LowPart = data.nFileSizeLow;
    size.HighPart = data.nFileSizeHigh;
    ULARGE_INTEGER writeTime{};
    writeTime.LowPart = data.ftLastWriteTime.dwLowDateTime;
    writeTime.HighPart = data.ftLastWriteTime.dwHighDateTime;
    info.exists = true;
    info.size = size.QuadPart;
    info.lastWrite = writeTime.QuadPart;
    return info;
}

}  // namespace

ToolchainCache::ToolchainCache(AppPaths paths) : paths_(std::move(paths)) {}

std::optional<ToolchainSnapshot> ToolchainCache::load(std::string* error,
                                                     CacheValidation* validation) {
    const auto began = std::chrono::steady_clock::now();
    nlohmann::json document;
    std::string readError;
    std::optional<ToolchainSnapshot> snapshot;
    {
        std::lock_guard<std::mutex> lock(fileMutex());
        if (readJsonFile(paths_.toolchainCacheFile, &document, &readError)) {
            snapshot = snapshotFromJson(document);
        }
    }
    const auto finished = std::chrono::steady_clock::now();
    lastLoadMicros_ = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(finished - began).count());
    if (!snapshot.has_value()) {
        if (error != nullptr) {
            *error = readError.empty() ? "工具链快照缺失或格式无效" : readError;
        }
        if (validation != nullptr) {
            validation->valid = false;
            validation->reason = readError.empty() ? "快照缺失" : readError;
        }
        return std::nullopt;
    }
    if (validation != nullptr) {
        *validation = validate(*snapshot);
    }
    return snapshot;
}

bool ToolchainCache::save(const ToolchainSnapshot& snapshot, std::string* error) {
    const fs::path target = paths_.toolchainCacheFile;
    if (target.empty()) {
        if (error != nullptr) {
            *error = "未配置工具链缓存路径";
        }
        return false;
    }
    const fs::path parent = target.parent_path();
    if (!parent.empty()) {
        std::string directoryError;
        if (!ensureDirectory(parent, &directoryError)) {
            if (error != nullptr) {
                *error = "创建缓存目录失败: " + directoryError;
            }
            return false;
        }
    }
    const std::string payload = snapshotToJson(snapshot).dump(2);
    std::lock_guard<std::mutex> lock(fileMutex());
    return atomicWriteFile(target, payload, AtomicWriteOptions{}, error);
}

CacheValidation ToolchainCache::validate(const ToolchainSnapshot& snapshot) {
    CacheValidation result;
    if (snapshot.toolchains.empty()) {
        result.valid = false;
        result.reason = "工具链快照为空";
        return result;
    }
    for (const ToolchainInfo& info : snapshot.toolchains) {
        if (!info.valid) {
            continue;
        }
        if (info.fingerprint.empty()) {
            // Old snapshots without fingerprints cannot be falsified; keep them
            // but require every recorded executable to exist.
            const fs::path primary = primaryExecutablePath(info);
            if (!primary.empty() && !quickFileInfo(primary).exists) {
                result.valid = false;
                result.reason = "工具链可执行文件缺失: " + pathToUtf8(primary);
                return result;
            }
            continue;
        }
        const probe::FingerprintParts parts = probe::parseFingerprint(info.fingerprint);
        if (!parts.ok) {
            result.valid = false;
            result.reason = "工具链指纹格式无效: " + info.id;
            return result;
        }
        const fs::path primary = primaryExecutablePath(info);
        const QuickFileInfo current = quickFileInfo(primary);
        if (!current.exists) {
            result.valid = false;
            result.reason = "工具链可执行文件缺失: " + pathToUtf8(primary);
            return result;
        }
        if (current.size != parts.size || current.lastWrite != parts.lastWrite) {
            result.valid = false;
            result.reason = "工具链已变更（文件指纹不匹配）: " + info.id;
            return result;
        }
    }
    result.valid = true;
    result.reason = "ok";
    return result;
}

bool ToolchainCache::saveEnvironmentSnapshot(const std::string& toolchainId,
                                             const std::map<std::string, std::string>& environment,
                                             const std::string& fingerprint,
                                             std::string* error) {
    if (toolchainId.empty()) {
        if (error != nullptr) {
            *error = "工具链 ID 为空";
        }
        return false;
    }
    const fs::path target = environmentPath();
    if (!target.parent_path().empty()) {
        std::string directoryError;
        if (!ensureDirectory(target.parent_path(), &directoryError)) {
            if (error != nullptr) {
                *error = "创建缓存目录失败: " + directoryError;
            }
            return false;
        }
    }
    std::lock_guard<std::mutex> lock(fileMutex());
    nlohmann::json document = nlohmann::json::object();
    std::string readError;
    if (readJsonFile(target, &document, &readError) == false || !document.is_object()) {
        document = nlohmann::json::object();
    }
    document["schemaVersion"] = kSchemaVersion;
    nlohmann::json& entries = document["entries"];
    if (!entries.is_object()) {
        entries = nlohmann::json::object();
    }
    nlohmann::json variables = nlohmann::json::object();
    for (const auto& [key, value] : environment) {
        variables[key] = value;
    }
    nlohmann::json entry = nlohmann::json::object();
    entry["fingerprint"] = fingerprint;
    entry["variables"] = std::move(variables);
    entries[toolchainId] = std::move(entry);
    return atomicWriteFile(target, document.dump(2), AtomicWriteOptions{}, error);
}

std::optional<std::map<std::string, std::string>> ToolchainCache::loadEnvironmentSnapshot(
    const std::string& toolchainId, const std::string& fingerprint) {
    if (toolchainId.empty()) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(fileMutex());
    nlohmann::json document = nlohmann::json::object();
    std::string readError;
    if (!readJsonFile(environmentPath(), &document, &readError) || !document.is_object()) {
        return std::nullopt;
    }
    const auto entriesIt = document.find("entries");
    if (entriesIt == document.end() || !entriesIt->is_object()) {
        return std::nullopt;
    }
    const auto entryIt = entriesIt->find(toolchainId);
    if (entryIt == entriesIt->end() || !entryIt->is_object()) {
        return std::nullopt;
    }
    if (stringField(*entryIt, "fingerprint") != fingerprint) {
        return std::nullopt;
    }
    const auto variablesIt = entryIt->find("variables");
    if (variablesIt == entryIt->end() || !variablesIt->is_object()) {
        return std::nullopt;
    }
    std::map<std::string, std::string> environment;
    for (const auto& [key, value] : variablesIt->items()) {
        if (value.is_string()) {
            environment[key] = value.get<std::string>();
        }
    }
    if (environment.empty()) {
        return std::nullopt;
    }
    return environment;
}

std::uint64_t ToolchainCache::lastLoadMicroseconds() const {
    return lastLoadMicros_;
}

void ToolchainCache::setLastLoadMicroseconds(std::uint64_t micros) {
    lastLoadMicros_ = micros;
}

std::filesystem::path ToolchainCache::snapshotPath() const {
    return paths_.toolchainCacheFile;
}

std::filesystem::path ToolchainCache::environmentPath() const {
    if (paths_.cacheDir.empty()) {
        return paths_.toolchainCacheFile.parent_path() / kEnvironmentFileName;
    }
    return paths_.cacheDir / kEnvironmentFileName;
}

void ToolchainCache::invalidate() {
    std::lock_guard<std::mutex> lock(fileMutex());
    std::error_code error;
    std::filesystem::remove(paths_.toolchainCacheFile, error);
    lastLoadMicros_ = 0;
}

}  // namespace npide
