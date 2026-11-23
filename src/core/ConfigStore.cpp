// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - application configuration store (Q-04 / SB-O05 / NFR-08).
#include "core/ConfigStore.hpp"

#include <windows.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "core/AtomicWriteInternal.hpp"
#include "core/Encoding.hpp"
#include "core/MappedFileLoader.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"

namespace npide {

namespace {

std::filesystem::path EnvironmentPath(const wchar_t* name) {
    const DWORD required = ::GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) {
        return {};
    }
    std::wstring buffer(static_cast<std::size_t>(required), L'\0');
    const DWORD written = ::GetEnvironmentVariableW(name, buffer.data(), required);
    if (written == 0 || written >= required) {
        return {};
    }
    buffer.resize(static_cast<std::size_t>(written));
    return std::filesystem::path(buffer);
}

std::filesystem::path RoamingAppDataDirectory() {
    std::filesystem::path path = EnvironmentPath(L"APPDATA");
    if (!path.empty()) {
        return path;
    }
    const std::filesystem::path profile = EnvironmentPath(L"USERPROFILE");
    if (!profile.empty()) {
        return profile / L"AppData" / L"Roaming";
    }
    return std::filesystem::temp_directory_path();
}

std::filesystem::path LocalAppDataDirectory() {
    std::filesystem::path path = EnvironmentPath(L"LOCALAPPDATA");
    if (!path.empty()) {
        return path;
    }
    const std::filesystem::path profile = EnvironmentPath(L"USERPROFILE");
    if (!profile.empty()) {
        return profile / L"AppData" / L"Local";
    }
    return std::filesystem::temp_directory_path();
}

std::filesystem::path ExecutableDirectory() {
    std::wstring buffer(32768, L'\0');
    const DWORD written =
        ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (written == 0 || written >= buffer.size()) {
        return std::filesystem::current_path();
    }
    buffer.resize(static_cast<std::size_t>(written));
    return std::filesystem::path(buffer).parent_path();
}

bool WriteConfigFile(const std::filesystem::path& target, const nlohmann::json& root,
                     std::string* error) {
    std::string text;
    try {
        text = root.dump(2);
    } catch (const std::exception& exception) {
        if (error != nullptr) {
            *error = std::string("cannot serialise config: ") + exception.what();
        }
        return false;
    }
    text.push_back('\n');
    return detail::AtomicWriteFileLocal(target, text, error);
}

const nlohmann::json* FindNode(const nlohmann::json& root, std::string_view dottedKey) {
    const nlohmann::json* node = &root;
    for (const std::string_view part : str::Split(dottedKey, '.')) {
        if (!node->is_object()) {
            return nullptr;
        }
        const auto iterator = node->find(std::string(part));
        if (iterator == node->end()) {
            return nullptr;
        }
        node = &(*iterator);
    }
    return node;
}

nlohmann::json& EnsureNode(nlohmann::json& root, std::string_view dottedKey) {
    nlohmann::json* node = &root;
    const std::vector<std::string_view> parts = str::Split(dottedKey, '.');
    for (const std::string_view part : parts) {
        if (!node->is_object()) {
            *node = nlohmann::json::object();
        }
        node = &(*node)[std::string(part)];
    }
    return *node;
}

int ClampToInt(long long value) {
    if (value < static_cast<long long>(std::numeric_limits<int>::min())) {
        return std::numeric_limits<int>::min();
    }
    if (value > static_cast<long long>(std::numeric_limits<int>::max())) {
        return std::numeric_limits<int>::max();
    }
    return static_cast<int>(value);
}

}  // namespace

namespace {

constexpr const wchar_t* kAppDirectoryName = L"NotePad-LiteIDE";

AppPaths BuildPaths(const std::filesystem::path& exeDirectory,
                    const std::filesystem::path& baseDirectory,
                    const std::filesystem::path& localDirectory, bool portable) {
    AppPaths paths;
    paths.exeDir = exeDirectory;
    paths.baseDir = baseDirectory;
    paths.localDir = localDirectory;
    paths.portable = portable;
    paths.configFile = paths.baseDir / L"config.json";
    paths.trustFile = paths.baseDir / L"trust.json";
    paths.sessionDir = paths.localDir / L"session";
    paths.draftDir = paths.localDir / L"drafts";
    paths.cacheDir = paths.localDir / L"cache";
    paths.buildCacheDir = paths.cacheDir / L"build";
    paths.emptySandboxDir = paths.localDir / L"EmptySandbox";
    paths.toolchainCacheFile = paths.cacheDir / L"toolchain-cache.json";
    paths.themesDir = paths.exeDir / L"themes";
    return paths;
}

// Creates + deletes a tiny probe file so an existing but ACL-restricted
// directory is detected (create_directories succeeds for read-only dirs).
bool IsDirectoryWritable(const std::filesystem::path& directory) {
    if (directory.empty()) {
        return false;
    }
    const std::filesystem::path probe = directory / L".npide-write-probe.tmp";
    const HANDLE handle = ::CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY,
                                        nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    ::CloseHandle(handle);
    ::DeleteFileW(probe.c_str());
    return true;
}

// Full startup check: directories exist AND both data roots are writable.
bool EnsureUsableLayout(const AppPaths& paths, std::string* error) {
    std::string detail;
    if (!paths.ensureDirectories(&detail)) {
        if (error != nullptr) {
            *error = std::move(detail);
        }
        return false;
    }
    if (!IsDirectoryWritable(paths.baseDir)) {
        if (error != nullptr) {
            *error = "config directory is not writable: " +
                     WideToUtf8(paths.baseDir.native());
        }
        return false;
    }
    if (!paths.localDir.empty() && paths.localDir != paths.baseDir &&
        !IsDirectoryWritable(paths.localDir)) {
        if (error != nullptr) {
            *error = "local data directory is not writable: " +
                     WideToUtf8(paths.localDir.native());
        }
        return false;
    }
    return true;
}

}  // namespace

AppPaths AppPaths::resolve(const std::filesystem::path& exeDirectory) {
    std::error_code error;
    const std::filesystem::path base =
        exeDirectory.empty() ? ExecutableDirectory() : exeDirectory;
    std::filesystem::path directory = std::filesystem::absolute(base, error);
    if (error || directory.empty()) {
        directory = base;
    }
    std::error_code flagError;
    const bool portable =
        std::filesystem::exists(directory / L"portable.flag", flagError) && !flagError;
    if (portable) {
        return BuildPaths(directory, directory / L"userdata", directory / L"userdata", true);
    }
    return BuildPaths(directory, RoamingAppDataDirectory() / kAppDirectoryName,
                      LocalAppDataDirectory() / kAppDirectoryName, false);
}

AppPaths AppPaths::resolveWithFallback(const std::filesystem::path& exeDirectory,
                                       std::string* usedFallbackReason, bool forcePortable) {
    if (usedFallbackReason != nullptr) {
        usedFallbackReason->clear();
    }
    const AppPaths standard = AppPaths::resolve(exeDirectory);

    if (forcePortable) {
        // CLI --portable (BR-19): use exeDir/userdata even when portable.flag is
        // absent. This takes precedence over the flag / AppData detection.
        const AppPaths forced = BuildPaths(standard.exeDir, standard.exeDir / L"userdata",
                                           standard.exeDir / L"userdata", true);
        std::string forcedError;
        if (EnsureUsableLayout(forced, &forcedError)) {
            if (usedFallbackReason != nullptr) {
                *usedFallbackReason = "cli-forced-portable";
            }
            return forced;
        }
        // Forced portable is not writable: degrade to %TEMP%, never AppData.
        std::error_code tempError;
        const std::filesystem::path tempRoot = std::filesystem::temp_directory_path(tempError);
        if (!tempError && !tempRoot.empty()) {
            const std::filesystem::path processDirectory =
                tempRoot / (std::wstring(kAppDirectoryName) + L"-" +
                            std::to_wstring(::GetCurrentProcessId()));
            const AppPaths tempLayout =
                BuildPaths(standard.exeDir, processDirectory, processDirectory, false);
            std::string tempLayoutError;
            if (EnsureUsableLayout(tempLayout, &tempLayoutError)) {
                if (usedFallbackReason != nullptr) {
                    *usedFallbackReason = "cli-forced-portable->temp";
                }
                return tempLayout;
            }
        }
        if (usedFallbackReason != nullptr) {
            *usedFallbackReason = "cli-forced-portable->failed";
        }
        return standard;
    }

    std::string primaryError;
    if (EnsureUsableLayout(standard, &primaryError)) {
        return standard;
    }
    const std::string failedRoot =
        standard.portable ? "portable-userdata-denied" : "roaming-appdata-denied";

    // Fallback 1: portable ./userdata next to the executable (user writable).
    const AppPaths portableLayout =
        BuildPaths(standard.exeDir, standard.exeDir / L"userdata",
                   standard.exeDir / L"userdata", true);
    std::string portableError;
    if (EnsureUsableLayout(portableLayout, &portableError)) {
        if (usedFallbackReason != nullptr) {
            *usedFallbackReason = failedRoot + "->portable";
        }
        return portableLayout;
    }

    // Fallback 2: per-process directory below %TEMP%.
    std::error_code tempError;
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path(tempError);
    if (!tempError && !tempRoot.empty()) {
        const std::filesystem::path processDirectory =
            tempRoot / (std::wstring(kAppDirectoryName) + L"-" +
                        std::to_wstring(::GetCurrentProcessId()));
        const AppPaths tempLayout =
            BuildPaths(standard.exeDir, processDirectory, processDirectory, false);
        std::string tempLayoutError;
        if (EnsureUsableLayout(tempLayout, &tempLayoutError)) {
            if (usedFallbackReason != nullptr) {
                *usedFallbackReason = failedRoot + "->temp";
            }
            return tempLayout;
        }
    }

    // Fallback 3: keep the standard layout; the caller reports the failure.
    if (usedFallbackReason != nullptr) {
        *usedFallbackReason = failedRoot + "->failed";
    }
    return standard;
}
bool AppPaths::ensureDirectories(std::string* error) const {
    const std::filesystem::path directories[] = {baseDir,       localDir,    sessionDir,
                                                 draftDir,      cacheDir,    buildCacheDir,
                                                 emptySandboxDir};
    for (const std::filesystem::path& directory : directories) {
        if (directory.empty()) {
            continue;
        }
        std::error_code createError;
        std::filesystem::create_directories(directory, createError);
        if (createError) {
            if (error != nullptr) {
                const std::string pathText = WideToUtf8(directory.native());
                std::string detailText;
                if (createError.category() == std::system_category()) {
                    detailText = detail::Win32ErrorMessage(
                        static_cast<unsigned long>(createError.value()));
                } else {
                    detailText = str::Format("%s (code %d)", createError.message().c_str(),
                                             createError.value());
                }
                *error = "cannot create directory " + pathText + ": " + detailText;
            }
            return false;
        }
    }
    return true;
}

ConfigStore::ConfigStore(AppPaths paths) : paths_(std::move(paths)) {}

const AppPaths& ConfigStore::paths() const {
    return paths_;
}

bool ConfigStore::load(std::string* error) {
    std::lock_guard<std::mutex> lock(mutex_);
    hadCorruption_ = false;
    corruptBackupPath_.clear();
    std::error_code existsError;
    const bool exists = std::filesystem::exists(paths_.configFile, existsError) && !existsError;
    if (!exists) {
        root_ = nlohmann::json::object();
        dirty_ = false;
        return true;
    }
    std::string bytes;
    std::string readError;
    if (!ReadAllBytes(paths_.configFile, 64u * 1024u * 1024u, &bytes, &readError)) {
        if (error != nullptr) {
            *error = readError;
        }
        return false;
    }
    nlohmann::json parsed = nlohmann::json::parse(bytes, nullptr, /*allow_exceptions=*/false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        // NFR-08: back up the corrupt file, then restore defaults.
        hadCorruption_ = true;
        std::filesystem::path backup = paths_.configFile;
        backup += L".corrupt.bak";
        std::string backupError;
        if (detail::AtomicWriteFileLocal(backup, bytes, &backupError)) {
            corruptBackupPath_ = backup;
        } else {
            corruptBackupPath_ = backup;
        }
        root_ = nlohmann::json::object();
        dirty_ = true;
        if (error != nullptr) {
            *error = "config file is corrupt; defaults restored and a backup was written to " +
                     path::PathToUtf8(backup);
        }
        return true;
    }
    root_ = std::move(parsed);
    dirty_ = false;
    return true;
}

bool ConfigStore::save(std::string* error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!paths_.ensureDirectories(error)) {
        return false;
    }
    if (!WriteConfigFile(paths_.configFile, root_, error)) {
        return false;
    }
    dirty_ = false;
    return true;
}

bool ConfigStore::saveIfDirty(std::string* error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!dirty_) {
        return true;
    }
    if (!paths_.ensureDirectories(error)) {
        return false;
    }
    if (!WriteConfigFile(paths_.configFile, root_, error)) {
        return false;
    }
    dirty_ = false;
    return true;
}

bool ConfigStore::configFileExists() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::error_code error;
    return std::filesystem::exists(paths_.configFile, error) && !error;
}

bool ConfigStore::saveIfMissing(std::string* error) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::error_code existsError;
    if (std::filesystem::exists(paths_.configFile, existsError) && !existsError) {
        return true;  // never overwrite an existing user configuration
    }
    if (!paths_.ensureDirectories(error)) {
        return false;
    }
    if (!WriteConfigFile(paths_.configFile, root_, error)) {
        return false;
    }
    dirty_ = false;
    return true;
}

std::vector<std::string> ConfigStore::recentFiles() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> files;
    int maximum = 15;
    const nlohmann::json* maxNode = FindNode(root_, "app.recentFilesMax");
    if (maxNode != nullptr) {
        if (maxNode->is_number_integer()) {
            try {
                const long long value = maxNode->get<long long>();
                if (value >= 1 && value <= 1000) {
                    maximum = static_cast<int>(value);
                }
            } catch (const std::exception&) {
            }
        } else if (maxNode->is_number_float()) {
            const double value = maxNode->get<double>();
            if (value >= 1.0 && value <= 1000.0) {
                maximum = static_cast<int>(value);
            }
        }
    }
    const nlohmann::json* list = FindNode(root_, "recentFiles");
    if (list == nullptr || !list->is_array()) {
        return files;
    }
    for (const nlohmann::json& entry : *list) {
        if (!entry.is_string()) {
            continue;  // numbers / null / objects are malformed and skipped
        }
        const std::string candidate = entry.get<std::string>();
        if (candidate.empty()) {
            continue;
        }
        bool duplicate = false;
        for (const std::string& existing : files) {
            if (existing == candidate) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        files.push_back(candidate);
        if (static_cast<int>(files.size()) >= maximum) {
            break;
        }
    }
    return files;
}
nlohmann::json& ConfigStore::root() noexcept {
    return root_;
}

const nlohmann::json& ConfigStore::root() const noexcept {
    return root_;
}

int ConfigStore::getInt(std::string_view key, int fallback) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const nlohmann::json* node = FindNode(root_, key);
    if (node == nullptr) {
        return fallback;
    }
    if (node->is_number_integer()) {
        try {
            return ClampToInt(node->get<long long>());
        } catch (const std::exception&) {
            return fallback;
        }
    }
    if (node->is_number_float()) {
        const double value = node->get<double>();
        if (!std::isfinite(value)) {
            return fallback;
        }
        return ClampToInt(static_cast<long long>(std::llround(value)));
    }
    if (node->is_boolean()) {
        return node->get<bool>() ? 1 : 0;
    }
    if (node->is_string()) {
        long long parsed = 0;
        if (str::ParseInt(node->get_ref<const std::string&>(), parsed)) {
            return ClampToInt(parsed);
        }
    }
    return fallback;
}

bool ConfigStore::getBool(std::string_view key, bool fallback) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const nlohmann::json* node = FindNode(root_, key);
    if (node == nullptr) {
        return fallback;
    }
    if (node->is_boolean()) {
        return node->get<bool>();
    }
    if (node->is_number()) {
        return node->get<double>() != 0.0;
    }
    if (node->is_string()) {
        const std::string lowered = str::ToLowerAscii(str::Trim(node->get_ref<const std::string&>()));
        if (lowered == "true" || lowered == "1" || lowered == "yes" || lowered == "on") {
            return true;
        }
        if (lowered == "false" || lowered == "0" || lowered == "no" || lowered == "off") {
            return false;
        }
    }
    return fallback;
}

double ConfigStore::getDouble(std::string_view key, double fallback) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const nlohmann::json* node = FindNode(root_, key);
    if (node == nullptr) {
        return fallback;
    }
    if (node->is_number()) {
        return node->get<double>();
    }
    if (node->is_string()) {
        const std::string trimmed = str::TrimCopy(node->get_ref<const std::string&>());
        if (trimmed.empty()) {
            return fallback;
        }
        double value = 0.0;
        const auto result =
            std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
        if (result.ec == std::errc() && result.ptr == trimmed.data() + trimmed.size() &&
            std::isfinite(value)) {
            return value;
        }
    }
    if (node->is_boolean()) {
        return node->get<bool>() ? 1.0 : 0.0;
    }
    return fallback;
}

std::string ConfigStore::getString(std::string_view key, std::string_view fallback) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const nlohmann::json* node = FindNode(root_, key);
    if (node == nullptr) {
        return std::string(fallback);
    }
    if (node->is_string()) {
        return node->get_ref<const std::string&>();
    }
    if (node->is_boolean()) {
        return node->get<bool>() ? "true" : "false";
    }
    if (node->is_number_integer()) {
        return std::to_string(node->get<long long>());
    }
    if (node->is_number_float()) {
        return std::to_string(node->get<double>());
    }
    return std::string(fallback);
}

void ConfigStore::setInt(std::string_view key, int value) {
    std::lock_guard<std::mutex> lock(mutex_);
    EnsureNode(root_, key) = value;
    dirty_ = true;
}

void ConfigStore::setBool(std::string_view key, bool value) {
    std::lock_guard<std::mutex> lock(mutex_);
    EnsureNode(root_, key) = value;
    dirty_ = true;
}

void ConfigStore::setDouble(std::string_view key, double value) {
    std::lock_guard<std::mutex> lock(mutex_);
    EnsureNode(root_, key) = value;
    dirty_ = true;
}

void ConfigStore::setString(std::string_view key, std::string_view value) {
    std::lock_guard<std::mutex> lock(mutex_);
    EnsureNode(root_, key) = std::string(value);
    dirty_ = true;
}

bool ConfigStore::dirty() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return dirty_;
}

void ConfigStore::markDirty() {
    std::lock_guard<std::mutex> lock(mutex_);
    dirty_ = true;
}

bool ConfigStore::hadCorruption() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return hadCorruption_;
}

std::filesystem::path ConfigStore::corruptBackupPath() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return corruptBackupPath_;
}

}  // namespace npide
