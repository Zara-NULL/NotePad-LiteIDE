// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - user facing settings persisted through ConfigStore.
#include "core/Settings.hpp"

#include <cstdint>
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "core/ConfigStore.hpp"
#include "core/StringUtil.hpp"
#include "core/Types.hpp"

namespace npide {

// Defined after the anonymous-namespace helpers below (used by the preset
// migration / serialization path).
std::vector<std::string> SplitFlagText(std::string_view text);
std::string JoinFlagText(const std::vector<std::string>& flags);

namespace {

// These helpers only touch the ConfigStore when the stored value actually
// differs from the desired one (SaveTo must not dirty an already-clean config).
void SetIntIfChanged(ConfigStore& config, std::string_view key, int value) {
    const int missingSentinel =
        value == std::numeric_limits<int>::max() ? value - 1 : value + 1;
    if (config.getInt(key, missingSentinel) != value) {
        config.setInt(key, value);
    }
}

void SetBoolIfChanged(ConfigStore& config, std::string_view key, bool value) {
    if (config.getBool(key, !value) != value) {
        config.setBool(key, value);
    }
}

void SetDoubleIfChanged(ConfigStore& config, std::string_view key, double value) {
    const double missingSentinel = std::numeric_limits<double>::quiet_NaN();
    if (!(config.getDouble(key, missingSentinel) == value)) {
        config.setDouble(key, value);
    }
}

// v1.1.0 layout size clamps (GUI-NFR-02): applied on read and on write so an
// out-of-range config never reaches the UI and is normalised on the next save.
constexpr double kSidebarWidthMin = 200.0;
constexpr double kSidebarWidthMax = 460.0;
constexpr double kPanelHeightMin = 110.0;
constexpr double kPanelHeightMax = 2000.0;

float ClampLayoutValue(double value, double fallback, double minimum, double maximum) {
    if (!std::isfinite(value)) {
        value = fallback;
    }
    return static_cast<float>(std::clamp(value, minimum, maximum));
}

float ClampSidebarWidth(double value) {
    return ClampLayoutValue(value, 250.0, kSidebarWidthMin, kSidebarWidthMax);
}

float ClampPanelHeight(double value) {
    return ClampLayoutValue(value, 220.0, kPanelHeightMin, kPanelHeightMax);
}

std::string ReadToolchainActiveId(const ConfigStore& config) {
    const nlohmann::json& root = config.root();
    if (!root.is_object()) {
        return {};
    }
    const auto toolchainIt = root.find("toolchain");
    if (toolchainIt == root.end() || !toolchainIt->is_object()) {
        return {};
    }
    const auto idIt = toolchainIt->find("activeId");
    if (idIt == toolchainIt->end() || !idIt->is_string()) {
        return {};  // malformed type (number/object/null): ignore instead of stringifying
    }
    return idIt->get<std::string>();
}
std::vector<std::string> ReadManualToolchainPaths(const ConfigStore& config) {
    std::vector<std::string> paths;
    const nlohmann::json& root = config.root();
    if (!root.is_object()) {
        return paths;
    }
    const auto toolchainIt = root.find("toolchain");
    if (toolchainIt == root.end() || !toolchainIt->is_object()) {
        return paths;
    }
    const auto listIt = toolchainIt->find("manualPaths");
    if (listIt == toolchainIt->end() || !listIt->is_array()) {
        return paths;
    }
    for (const nlohmann::json& entry : *listIt) {
        if (!entry.is_string()) {
            continue;  // malformed array element: skip instead of throwing
        }
        const std::string value = entry.get<std::string>();
        if (!value.empty()) {
            paths.push_back(value);
        }
    }
    return paths;
}

bool ToolchainManualPathsKeyExists(const ConfigStore& config) {
    const nlohmann::json& root = config.root();
    if (!root.is_object()) {
        return false;
    }
    const auto toolchainIt = root.find("toolchain");
    if (toolchainIt == root.end() || !toolchainIt->is_object()) {
        return false;
    }
    return toolchainIt->find("manualPaths") != toolchainIt->end();
}
void WriteManualToolchainPaths(ConfigStore& config,
                               const std::vector<std::string>& paths) {
    nlohmann::json& root = config.root();
    if (!root.is_object()) {
        root = nlohmann::json::object();
    }
    nlohmann::json& toolchain = root["toolchain"];
    if (!toolchain.is_object()) {
        toolchain = nlohmann::json::object();
    }
    nlohmann::json list = nlohmann::json::array();
    for (const std::string& path : paths) {
        if (!path.empty()) {
            list.push_back(path);
        }
    }
    toolchain["manualPaths"] = std::move(list);
    config.markDirty();
}
void SetStringIfChanged(ConfigStore& config, std::string_view key, std::string_view value) {
    static constexpr std::string_view kMissingSentinel = "\x01npide-missing\x01";
    const std::string_view missing =
        value == kMissingSentinel ? std::string_view{} : kMissingSentinel;
    if (config.getString(key, missing) != value) {
        config.setString(key, value);
    }
}

// ---- v1.3.0 (BR-59) keyboard shortcut persistence -------------------------
// Stored as root["keybindings"] = { "<stable command id>": "<chord>" }. The
// core layer deliberately does not know the command table: it round-trips the
// strings verbatim (including "" = explicitly unbound) and the UI layer
// validates them through CommandController::installOverrides().
constexpr std::size_t kMaxKeybindingEntries = 512;

std::unordered_map<std::string, std::string> ReadKeybindings(const ConfigStore& config) {
    std::unordered_map<std::string, std::string> bindings;
    const nlohmann::json& root = config.root();
    if (!root.is_object()) {
        return bindings;
    }
    const auto keybindingsIt = root.find("keybindings");
    if (keybindingsIt == root.end() || !keybindingsIt->is_object()) {
        return bindings;  // missing / malformed container: keep defaults
    }
    for (auto entry = keybindingsIt->begin(); entry != keybindingsIt->end(); ++entry) {
        if (bindings.size() >= kMaxKeybindingEntries) {
            break;  // pathological config: bound the in-memory map
        }
        // Only string values are accepted; numbers/null/objects are skipped
        // instead of being stringified.
        if (!entry.value().is_string()) {
            continue;
        }
        std::string id = str::TrimCopy(entry.key());
        if (id.empty()) {
            continue;
        }
        std::string chord = str::TrimCopy(entry.value().get<std::string>());
        bindings[std::move(id)] = std::move(chord);
    }
    return bindings;
}

void WriteKeybindings(ConfigStore& config,
                      const std::unordered_map<std::string, std::string>& bindings) {
    nlohmann::json object = nlohmann::json::object();
    // std::map keeps the on-disk key order deterministic.
    std::map<std::string, std::string> ordered(bindings.begin(), bindings.end());
    for (const auto& [id, chord] : ordered) {
        if (id.empty()) {
            continue;
        }
        object[id] = chord;
    }
    nlohmann::json& root = config.root();
    if (!root.is_object()) {
        root = nlohmann::json::object();
    }
    const auto keybindingsIt = root.find("keybindings");
    if (keybindingsIt == root.end()) {
        // First save after upgrading an older config: materialise the schema
        // field once (an already-written empty object is left untouched below).
        root["keybindings"] = std::move(object);
        config.markDirty();
        return;
    }
    if (*keybindingsIt != object) {
        *keybindingsIt = std::move(object);
        config.markDirty();
    }
}

// ---- v1.4.1 (AGENT-R10-01 / BR-87) ACP settings ---------------------------
// v1.4.2 (ACP-R11-01 / SR-27 / BR-94): AcpProfileSettings::IsForbiddenEnvKey /
// SanitizeEnv are defined below, outside this anonymous namespace.
// Persisted as the "acp" object: active profile, saved profiles, permission
// preferences. Tolerant of malformed entries (never throws, bounded lists).
AcpSettings ReadAcpSettings(const ConfigStore& config) {
    AcpSettings settings;
    const nlohmann::json& root = config.root();
    if (!root.is_object()) return settings;
    const auto acpIt = root.find("acp");
    if (acpIt == root.end() || !acpIt->is_object()) return settings;
    const nlohmann::json& acp = *acpIt;
    if (const auto it = acp.find("activeProfileId"); it != acp.end() && it->is_string()) {
        settings.activeProfileId = str::TrimCopy(it->get<std::string>());
    }
    if (const auto it = acp.find("autoDiscover"); it != acp.end() && it->is_boolean()) {
        settings.autoDiscover = it->get<bool>();
    }
    if (const auto it = acp.find("confirmWrite"); it != acp.end() && it->is_boolean()) {
        settings.confirmWrite = it->get<bool>();
    }
    if (const auto it = acp.find("allowTerminal"); it != acp.end() && it->is_boolean()) {
        settings.allowTerminal = it->get<bool>();
    }
    if (const auto it = acp.find("permissionMode"); it != acp.end() && it->is_string()) {
        const std::string mode = it->get<std::string>();
        settings.permissionMode = mode == "readOnly" ? "readOnly" : "ask";
    }
    if (const auto it = acp.find("maxSessionUpdates"); it != acp.end() && it->is_number_integer()) {
        settings.maxSessionUpdates = std::clamp(it->get<int>(), 0, 100000);
    }
    if (const auto it = acp.find("externalAgentApi"); it != acp.end() && it->is_boolean()) {
        settings.externalAgentApi = it->get<bool>();
    }
    const auto savedIt = acp.find("savedProfiles");
    if (savedIt == acp.end() || !savedIt->is_array()) return settings;
    for (const auto& entry : *savedIt) {
        if (!entry.is_object()) continue;
        AcpProfileSettings profile;
        if (const auto it = entry.find("id"); it != entry.end() && it->is_string()) {
            profile.id = str::TrimCopy(it->get<std::string>());
        }
        if (const auto it = entry.find("name"); it != entry.end() && it->is_string()) {
            profile.name = str::TrimCopy(it->get<std::string>());
        }
        if (const auto it = entry.find("program"); it != entry.end() && it->is_string()) {
            profile.program = it->get<std::string>();
        }
        if (const auto it = entry.find("permissionMode"); it != entry.end() && it->is_string()) {
            const std::string mode = it->get<std::string>();
            profile.permissionMode = mode == "readOnly" ? "readOnly" : "ask";
        }
        if (const auto it = entry.find("arguments"); it != entry.end() && it->is_array()) {
            for (const auto& argument : *it) {
                if (!argument.is_string()) continue;
                profile.arguments.push_back(argument.get<std::string>());
                if (profile.arguments.size() >= 32) break;
            }
        }
        // v1.4.2 (BR-94): the persisted env is re-sanitized on every load, so a
        // hand-edited config.json can never smuggle a PATH/COMSPEC override.
        if (const auto it = entry.find("env"); it != entry.end() && it->is_array()) {
            std::vector<std::string> requested;
            requested.reserve(std::min<std::size_t>(it->size(), 64));
            for (const auto& variable : *it) {
                if (!variable.is_string()) continue;
                requested.push_back(variable.get<std::string>());
                if (requested.size() >= 64) break;
            }
            profile.env = AcpProfileSettings::SanitizeEnv(requested);
        }
        if (profile.id.empty() || profile.program.empty()) continue;
        if (profile.name.empty()) profile.name = profile.id;
        settings.savedProfiles.push_back(std::move(profile));
        if (settings.savedProfiles.size() >= 32) break;
    }
    return settings;
}

void WriteAcpSettings(ConfigStore& config, const AcpSettings& settings) {
    nlohmann::json acp = nlohmann::json::object();
    acp["activeProfileId"] = settings.activeProfileId;
    acp["autoDiscover"] = settings.autoDiscover;
    acp["confirmWrite"] = settings.confirmWrite;
    acp["allowTerminal"] = settings.allowTerminal;
    acp["permissionMode"] = settings.permissionMode == "readOnly" ? "readOnly" : "ask";
    acp["maxSessionUpdates"] = settings.maxSessionUpdates;
    acp["externalAgentApi"] = settings.externalAgentApi;
    nlohmann::json saved = nlohmann::json::array();
    for (const AcpProfileSettings& profile : settings.savedProfiles) {
        nlohmann::json entry = nlohmann::json::object();
        entry["id"] = profile.id;
        entry["name"] = profile.name;
        entry["program"] = profile.program;
        entry["arguments"] = profile.arguments;
        entry["permissionMode"] = profile.permissionMode == "readOnly" ? "readOnly" : "ask";
        const std::vector<std::string> env = AcpProfileSettings::SanitizeEnv(profile.env);
        if (!env.empty()) entry["env"] = env;
        saved.push_back(std::move(entry));
    }
    acp["savedProfiles"] = std::move(saved);
    nlohmann::json& root = config.root();
    if (!root.is_object()) root = nlohmann::json::object();
    if (root["acp"] != acp) {
        root["acp"] = std::move(acp);
        config.markDirty();
    }
}

// ---- v1.4.0 (BUILD-R9-01 / BR-74) structured compile presets -------------
// Bounds keep a hand-edited / hostile config.json from materialising unbounded
// preset lists (SB-O05 config hardening); malformed entries are skipped, never
// stringified or thrown on.
constexpr std::size_t kMaxPresetCount = 64;
constexpr std::size_t kMaxPresetListEntries = 256;
constexpr std::size_t kMaxPresetStringLength = 8192;
constexpr std::size_t kMaxPresetNameLength = 120;

std::string TrimToLength(std::string_view text, std::size_t maxLength) {
    std::string value = str::TrimCopy(text);
    if (value.size() > maxLength) value.resize(maxLength);
    return value;
}

std::string CanonicalEnum(std::string_view value, std::initializer_list<std::string_view> allowed,
                          std::string fallback) {
    const std::string trimmed = str::TrimCopy(value);
    for (const std::string_view candidate : allowed) {
        if (str::EqualsI(trimmed, candidate)) {
            return std::string(candidate);
        }
    }
    return fallback;
}

void NormalizeList(std::vector<std::string>* list, bool stripDefinePrefix = false,
                   bool stripLibraryPrefix = false) {
    if (list == nullptr) return;
    std::vector<std::string> normalized;
    normalized.reserve(std::min(list->size(), kMaxPresetListEntries));
    for (std::string& entry : *list) {
        std::string value = TrimToLength(entry, kMaxPresetStringLength);
        if (value.empty()) continue;
        if (stripDefinePrefix) {
            while (value.size() > 1 && value[0] == '-' && (value[1] == 'D' || value[1] == 'd')) {
                value.erase(0, 2);
            }
            while (value.size() > 1 && value[0] == '/' &&
                   (value[1] == 'D' || value[1] == 'd')) {
                value.erase(0, 2);
            }
        }
        if (stripLibraryPrefix && value.size() > 2 && value[0] == '-' &&
            (value[1] == 'l' || value[1] == 'L')) {
            value.erase(0, 2);
        }
        if (value.empty()) continue;
        normalized.push_back(std::move(value));
        if (normalized.size() >= kMaxPresetListEntries) break;
    }
    *list = std::move(normalized);
}

nlohmann::json PresetListJson(const std::vector<std::string>& list) {
    nlohmann::json array = nlohmann::json::array();
    for (const std::string& entry : list) {
        if (!entry.empty()) array.push_back(entry);
    }
    return array;
}

std::string JsonStringField(const nlohmann::json& object, const char* key,
                            std::string_view fallback) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return std::string(fallback);
    return it->get<std::string>();
}

bool JsonBoolField(const nlohmann::json& object, const char* key, bool fallback) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_boolean()) return fallback;
    return it->get<bool>();
}

std::vector<std::string> JsonListField(const nlohmann::json& object, const char* key) {
    std::vector<std::string> values;
    const auto it = object.find(key);
    if (it == object.end() || !it->is_array()) return values;
    for (const nlohmann::json& entry : *it) {
        if (!entry.is_string()) continue;  // malformed element: skip, never stringify
        const std::string value = entry.get<std::string>();
        if (!value.empty()) values.push_back(value);
        if (values.size() >= kMaxPresetListEntries) break;
    }
    return values;
}

std::string UniquePresetId(const std::vector<BuildPreset>& presets, std::string base) {
    base = TrimToLength(base, kMaxPresetNameLength);
    if (base.empty()) base = "preset";
    const auto taken = [&presets](const std::string& candidate) {
        return std::any_of(presets.begin(), presets.end(),
                           [&candidate](const BuildPreset& preset) { return preset.id == candidate; });
    };
    if (!taken(base)) return base;
    for (int suffix = 2; suffix < 1000; ++suffix) {
        const std::string candidate = base + "-" + std::to_string(suffix);
        if (!taken(candidate)) return candidate;
    }
    return base + "-" + std::to_string(presets.size() + 1);
}

bool IsKnownDebugPresetId(const std::vector<BuildPreset>& presets) {
    return std::any_of(presets.begin(), presets.end(),
                       [](const BuildPreset& preset) { return preset.id == "debug"; });
}

// BUILD-R12-01 / BR-103 / RAC-94: a complete MSVC linker switch must be
// matched as a whole token (case-insensitive) BEFORE the generic two-character
// `/I` and `/D` rules. The v1.4.2 order let `/IMPLIB:out.lib` become the include
// directory `MPLIB:out.lib`, `/INCREMENTAL:NO` become `NCREMENTAL:NO`,
// `/DEFAULTLIB:user32.lib`/`/DYNAMICBASE`/lowercase `/debug` become macros, so
// the real linker rules below were dead code and Debug builds received bogus
// `-D`/`-I` compiler arguments instead of linker options.
bool MatchesMsvcLinkSwitch(std::string_view token) {
    // `StartsWithI`, so `/DEBUG` also covers its `:FULL` / `:FASTLINK`
    // variants and every casing (`/debug`, `/Debug`, ...).
    static constexpr std::string_view kPrefixes[] = {
        "/IMPLIB:",      "/INCREMENTAL", "/DEFAULTLIB:", "/NODEFAULTLIB:",
        "/DYNAMICBASE",  "/NXCOMPAT",    "/DEBUG",       "/SUBSYSTEM:",
        "/MACHINE:",     "/OUT:",        "/OPT:",        "/PDB:",
        "/WHOLEARCHIVE", "/ENTRY:",      "/LTCG",        "/LARGEADDRESSAWARE",
        "/MANIFEST",     "/DELAYLOAD:",  "/DEF:",        "/DLL",
        "/INCLUDE:",     "/IGNORE:",     "/IMPORT:",     "/EXPORT:",
        "/MERGE:",       "/STACK:",      "/ALIGN:",      "/BASE:",
        "/HEAP:",        "/ORDER:",      "/VERSION:",    "/SAFESEH",
        "/RELEASE",      "/FIXED",       "/FORCE",       "/VERBOSE",
        "/TLBID:",       "/ERRORREPORT:", "/INFERASANLIBS"};
    for (const std::string_view prefix : kPrefixes) {
        if (str::StartsWithI(token, prefix)) return true;
    }
    return false;
}

// GCC/GNU link-only flags: they must reach `extraLinkFlags` (emitted after the
// source / after /link), never the compiler side.
bool MatchesGnuLinkFlag(std::string_view token) {
    static constexpr std::string_view kPrefixes[] = {"-Wl,", "-Xlinker", "--out", "-static",
                                                     "-shared"};
    for (const std::string_view prefix : kPrefixes) {
        if (str::StartsWithI(token, prefix)) return true;
    }
    return str::EqualsI(token, "-mwindows") || str::EqualsI(token, "-municode");
}

// Folds one v1.3.0 customFlags token into the structured preset. Link items
// (-lfoo, /LIBPATH, -L, *.lib/*.a) become library/link fields so they are
// emitted after the source (the v1.3.0 ordering bug); everything else stays a
// raw compile flag so no user flag is lost during migration.
void AppendLegacyFlag(BuildPreset* preset, const std::string& token) {
    if (preset == nullptr || token.empty()) return;
    const auto append = [](std::vector<std::string>* list, const std::string& value) {
        if (std::find(list->begin(), list->end(), value) == list->end()) {
            list->push_back(value);
        }
    };
    // `/link` is a driver separator, never a stored flag. T2.2 / BUILD-R11-01:
    // the match is case-insensitive and strict, so `/lInK` (and `-LiNk`) are
    // dropped as well. The v1.4.1 code only listed three literal casings and
    // then caught every other casing through the prefix test below.
    // BUILD-R12-01: this exact match runs BEFORE the `-l` library rule, which
    // would otherwise swallow `-link` as the library `ink`.
    if (str::EqualsI(token, "/link") || str::EqualsI(token, "-link")) return;
    // T2.2 / BUILD-R11-01: `/LIBPATH:` is a library SEARCH DIRECTORY, not a raw
    // link switch. It is resolved before any generic single-letter rule so the
    // libraryDirs branch can never become dead code again.
    if (str::StartsWithI(token, "/LIBPATH:")) {
        append(&preset->libraryDirs, token.substr(9));
        return;
    }
    // BUILD-R12-01: generic `/link...` noise that is not exactly `/link` and all
    // complete MSVC/GNU linker switches stay link-only, before the generic
    // `/I` and `/D` prefix rules can claim them.
    if (str::StartsWithI(token, "/link") || MatchesMsvcLinkSwitch(token) ||
        MatchesGnuLinkFlag(token)) {
        append(&preset->extraLinkFlags, token);
        return;
    }
    // v1.4.1 (BR-84): lowercase -lfoo is a library, uppercase -Ldir is a search
    // directory. The v1.4.0 code merged both into `libraries`, making the
    // libraryDirs branch dead code and emitting -l<dir> for -L entries.
    if (token.size() > 2 && token[0] == '-' && token[1] == 'l') {
        append(&preset->libraries, token.substr(2));
        return;
    }
    if (token.size() > 2 && token[0] == '-' && token[1] == 'L') {
        append(&preset->libraryDirs, token.substr(2));
        return;
    }
    if (token.size() > 2 && token[0] == '-' && (token[1] == 'I' || token[1] == 'i')) {
        append(&preset->includeDirs, token.substr(2));
        return;
    }
    if (token.size() > 2 && token[0] == '-' && (token[1] == 'D' || token[1] == 'd')) {
        append(&preset->defines, token.substr(2));
        return;
    }
    if (token.size() > 2 && token[0] == '/' && (token[1] == 'I' || token[1] == 'i')) {
        append(&preset->includeDirs, token.substr(2));
        return;
    }
    // MSVC /D... macro. Every linker switch starting with `/D` (`/DEBUG`,
    // `/DEFAULTLIB:`, `/DELAYLOAD:`, `/DLL`, ...) was already classified above,
    // so the remaining `/D...` token really is a define.
    if (token.size() > 2 && token[0] == '/' && (token[1] == 'D' || token[1] == 'd')) {
        append(&preset->defines, token.substr(2));
        return;
    }
    if (str::EndsWithI(token, ".lib") || str::EndsWithI(token, ".a") ||
        str::EndsWithI(token, ".dll")) {
        append(&preset->libraries, token);
        return;
    }
    append(&preset->extraCompileFlags, token);
}

// Reads "build.presets" / "build.activePresetId", migrating the v1.3.0 flat
// keys ("build.debugPreset" + "build.customFlags") when no structured array is
// present. Always returns at least one preset.
std::vector<BuildPreset> ReadBuildPresets(const ConfigStore& config,
                                          std::string_view toolchainActiveId,
                                          std::string* activePresetIdOut) {
    std::vector<BuildPreset> presets;
    const nlohmann::json& root = config.root();
    const nlohmann::json* build = nullptr;
    if (root.is_object()) {
        const auto buildIt = root.find("build");
        if (buildIt != root.end() && buildIt->is_object()) build = &*buildIt;
    }
    bool sawPresetArray = false;
    if (build != nullptr) {
        const auto presetsIt = build->find("presets");
        if (presetsIt != build->end() && presetsIt->is_array()) {
            sawPresetArray = true;
            for (const nlohmann::json& entry : *presetsIt) {
                if (!entry.is_object()) continue;  // malformed element: skip
                if (presets.size() >= kMaxPresetCount) break;
                BuildPreset preset = BuildPreset::FromJson(entry);
                preset.id = UniquePresetId(presets, preset.id);
                presets.push_back(std::move(preset));
            }
        }
    }
    if (presets.empty()) {
        // Cold start / upgrade path: materialise the two built-in presets and
        // fold the v1.3.0 flat configuration into the matching one so existing
        // users keep their custom flags and Debug/Release choice.
        BuildPreset debugPreset = BuildPreset::MakeDefaultDebug();
        BuildPreset releasePreset = BuildPreset::MakeDefaultRelease();
        if (!toolchainActiveId.empty()) {
            debugPreset.toolchainId = std::string(toolchainActiveId);
            releasePreset.toolchainId = std::string(toolchainActiveId);
        }
        presets.push_back(std::move(debugPreset));
        presets.push_back(std::move(releasePreset));
        bool legacyDebug = true;
        std::string legacyFlags;
        if (build != nullptr) {
            if (const auto it = build->find("debugPreset"); it != build->end() && it->is_boolean()) {
                legacyDebug = it->get<bool>();
            }
            if (const auto it = build->find("customFlags"); it != build->end() && it->is_string()) {
                legacyFlags = it->get<std::string>();
            }
        }
        BuildPreset& target = presets[legacyDebug ? 0 : 1];
        if (!legacyFlags.empty()) {
            for (const std::string& token : SplitFlagText(legacyFlags)) {
                AppendLegacyFlag(&target, token);
            }
            target.Normalize();
        }
        if (activePresetIdOut != nullptr) *activePresetIdOut = target.id;
        return presets;
    }
    (void)sawPresetArray;
    std::string activeId;
    if (build != nullptr) {
        const auto activeIt = build->find("activePresetId");
        if (activeIt != build->end() && activeIt->is_string()) {
            activeId = activeIt->get<std::string>();
        }
    }
    const bool found =
        std::any_of(presets.begin(), presets.end(),
                    [&activeId](const BuildPreset& preset) { return preset.id == activeId; });
    if (!found) {
        // Prefer the built-in debug preset, then the first available preset.
        activeId = IsKnownDebugPresetId(presets) ? std::string("debug") : presets.front().id;
    }
    if (activePresetIdOut != nullptr) *activePresetIdOut = activeId;
    return presets;
}

void WriteBuildPresets(ConfigStore& config, const std::vector<BuildPreset>& presetsIn,
                       const std::string& activeIdIn) {
    std::vector<BuildPreset> presets = presetsIn;
    if (presets.empty()) {
        presets.push_back(BuildPreset::MakeDefaultDebug());
        presets.push_back(BuildPreset::MakeDefaultRelease());
    }
    for (BuildPreset& preset : presets) preset.Normalize();
    nlohmann::json& root = config.root();
    if (!root.is_object()) root = nlohmann::json::object();
    nlohmann::json& build = root["build"];
    if (!build.is_object()) build = nlohmann::json::object();
    bool dirty = false;
    nlohmann::json array = nlohmann::json::array();
    for (const BuildPreset& preset : presets) array.push_back(preset.ToJson());
    const auto presetsIt = build.find("presets");
    if (presetsIt == build.end() || *presetsIt != array) {
        build["presets"] = std::move(array);
        dirty = true;
    }
    std::string activeId = activeIdIn;
    const bool found =
        std::any_of(presets.begin(), presets.end(),
                    [&activeId](const BuildPreset& preset) { return preset.id == activeId; });
    if (!found) activeId = presets.front().id;
    const auto activeIt = build.find("activePresetId");
    if (activeIt == build.end() || !activeIt->is_string() ||
        activeIt->get<std::string>() != activeId) {
        build["activePresetId"] = activeId;
        dirty = true;
    }
    // Completes the v1.3.0 -> v1.4.0 migration atomically on the next save: the
    // legacy keys stay readable for older builds but the structured schema wins.
    const BuildPreset* activePreset = nullptr;
    for (const BuildPreset& preset : presets) {
        if (preset.id == activeId) activePreset = &preset;
    }
    if (build.find("debugPreset") == build.end()) {
        build["debugPreset"] = activePreset != nullptr ? activePreset->debugSymbols : true;
        dirty = true;
    }
    if (build.find("customFlags") == build.end()) {
        build["customFlags"] = activePreset != nullptr
                                   ? JoinFlagText(activePreset->extraCompileFlags)
                                   : std::string();
        dirty = true;
    }
    if (dirty) config.markDirty();
}

}  // namespace

// ---- v1.4.2 (ACP-R11-01 / SR-27 / BR-94) controlled ACP profile env --------
// Defined here (outside the anonymous namespace) because they are static
// members of AcpProfileSettings. The child process must never be able to
// hijack its loader / shell / profile paths through a config.json edit, so
// every security-critical name is refused (defence in depth: AcpClient
// re-applies SanitizeEnv before spawning).
bool AcpProfileSettings::IsForbiddenEnvKey(std::string_view key) {
    if (key.empty()) return true;
    const std::string lower = str::ToLowerAscii(std::string(key));
    static const char* const kForbidden[] = {
        "path",          "pathext",      "systemroot",   "systemdrive",
        "windir",        "comspec",      "os",           "userprofile",
        "homedrive",     "homepath",     "appdata",      "localappdata",
        "temp",          "tmp",          "programdata",  "programfiles",
        "programfiles(x86)", "programw6432", "commonprogramfiles",
        "commonprogramfiles(x86)", "allusersprofile", "public",
        "node_options",  "node_path",    "shell",
    };
    for (const char* forbidden : kForbidden) {
        if (lower == forbidden) return true;
    }
    return false;
}

std::vector<std::string> AcpProfileSettings::SanitizeEnv(
    const std::vector<std::string>& entries) {
    constexpr std::size_t kMaxKeyBytes = 64;
    constexpr std::size_t kMaxValueBytes = 1024;
    std::vector<std::string> sanitized;
    sanitized.reserve(std::min(entries.size(), kMaxAcpEnvEntries));
    for (const std::string& raw : entries) {
        if (sanitized.size() >= kMaxAcpEnvEntries) break;
        const std::size_t equals = raw.find('=');
        if (equals == std::string::npos || equals == 0) continue;
        const std::string_view key(raw.data(), equals);
        const std::string_view value(raw.data() + equals + 1, raw.size() - equals - 1);
        if (key.size() > kMaxKeyBytes || value.size() > kMaxValueBytes) continue;
        bool keyValid = key.front() == '_' ||
                        (key.front() >= 'A' && key.front() <= 'Z') ||
                        (key.front() >= 'a' && key.front() <= 'z');
        for (const char ch : key) {
            const bool ok = ch == '_' || (ch >= 'A' && ch <= 'Z') ||
                            (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
            if (!ok) {
                keyValid = false;
                break;
            }
        }
        if (!keyValid) continue;
        if (value.find('\0') != std::string_view::npos ||
            value.find('\n') != std::string_view::npos ||
            value.find('\r') != std::string_view::npos) {
            continue;
        }
        if (IsForbiddenEnvKey(key)) continue;
        std::string canonical(key);
        canonical.push_back('=');
        canonical.append(value);
        // Last definition wins (a hand-edited duplicate never sends two pairs).
        bool replaced = false;
        for (std::string& existing : sanitized) {
            const std::size_t existingEquals = existing.find('=');
            const std::string_view existingKey(existing.data(), existingEquals);
            if (str::ToLowerAscii(std::string(existingKey)) ==
                str::ToLowerAscii(std::string(key))) {
                existing = std::move(canonical);
                replaced = true;
                break;
            }
        }
        if (!replaced) sanitized.push_back(std::move(canonical));
    }
    return sanitized;
}

// ---- v1.4.0 quote-aware flag tokenizer / serializer (BUILD-R9-01) ---------
std::vector<std::string> SplitFlagText(std::string_view text) {
    std::vector<std::string> tokens;
    std::string current;
    bool tokenStarted = false;
    bool inSingleQuote = false;
    bool inDoubleQuote = false;
    bool escaped = false;
    const auto flush = [&tokens, &current, &tokenStarted]() {
        if (tokenStarted) {
            tokens.push_back(current);
            current.clear();
            tokenStarted = false;
        }
    };
    for (const char ch : text) {
        if (inDoubleQuote) {
            // v1.4.1 (BR-84): JoinFlagText only escapes an embedded `"` (Windows
            // argv keeps backslashes literal), so the unescape must be symmetric:
            // `\"` -> `"` while `\P`/`\S` style Windows paths keep their slashes.
            if (escaped) {
                escaped = false;
                if (ch == '"') {
                    current.push_back('"');
                } else {
                    current.push_back('\\');
                    current.push_back(ch);
                }
                continue;
            }
            if (ch == '\\') {
                escaped = true;
            } else if (ch == '"') {
                inDoubleQuote = false;
            } else {
                current.push_back(ch);
            }
            continue;
        }
        if (inSingleQuote) {
            if (ch == '\'') {
                inSingleQuote = false;
            } else {
                current.push_back(ch);
            }
            continue;
        }
        switch (ch) {
            case '"':
                inDoubleQuote = true;
                tokenStarted = true;
                break;
            case '\'':
                inSingleQuote = true;
                tokenStarted = true;
                break;
            case ' ':
            case '\t':
            case '\r':
            case '\n':
                flush();
                break;
            default:
                current.push_back(ch);
                tokenStarted = true;
                break;
        }
        if (tokens.size() >= kMaxPresetListEntries * 4) break;
    }
    flush();
    return tokens;
}

std::string JoinFlagText(const std::vector<std::string>& flags) {
    std::string text;
    for (const std::string& flag : flags) {
        if (flag.empty()) continue;
        if (!text.empty()) text.push_back(' ');
        const bool needsQuotes =
            flag.find(' ') != std::string::npos || flag.find('\t') != std::string::npos ||
            flag.find('\r') != std::string::npos || flag.find('\n') != std::string::npos;
        if (!needsQuotes) {
            text += flag;
            continue;
        }
        text.push_back('"');
        for (const char ch : flag) {
            if (ch == '"') text += "\\\"";
            else text.push_back(ch);
        }
        text.push_back('"');
    }
    return text;
}

// ---- BuildPreset ----------------------------------------------------------
BuildPreset BuildPreset::MakeDefaultDebug() {
    BuildPreset preset;
    preset.id = "debug";
    preset.name = "Debug";
    preset.optimization = "O0";
    preset.warningLevel = "W4";
    preset.debugSymbols = true;
    // v1.4.1 (BR-84): the single-file build links the static /MT CRT; a legacy
    // `_DEBUG` define turns on the debug CRT declarations and triggers
    // LNK2001 (_malloc_dbg and friends). Debug info comes from /Zi-style flags,
    // never from the _DEBUG macro.
    preset.defines = {};
    preset.subsystem = "Console";
    preset.Normalize();
    return preset;
}

BuildPreset BuildPreset::MakeDefaultRelease() {
    BuildPreset preset;
    preset.id = "release";
    preset.name = "Release";
    preset.optimization = "O2";
    preset.warningLevel = "W4";
    preset.debugSymbols = false;
    preset.defines = {"NDEBUG"};
    preset.subsystem = "Console";
    preset.Normalize();
    return preset;
}

BuildPreset BuildPreset::FromJson(const nlohmann::json& document) {
    BuildPreset preset;
    if (!document.is_object()) {
        preset.Normalize();
        return preset;
    }
    preset.id = TrimToLength(JsonStringField(document, "id", ""), kMaxPresetNameLength);
    preset.name = TrimToLength(JsonStringField(document, "name", ""), kMaxPresetNameLength);
    preset.toolchainId = TrimToLength(JsonStringField(document, "toolchainId", ""),
                                      kMaxPresetNameLength);
    preset.cStandard = JsonStringField(document, "cStandard", preset.cStandard);
    preset.cppStandard = JsonStringField(document, "cppStandard", preset.cppStandard);
    preset.optimization = JsonStringField(document, "optimization", preset.optimization);
    preset.warningLevel = JsonStringField(document, "warningLevel", preset.warningLevel);
    preset.debugSymbols = JsonBoolField(document, "debugSymbols", preset.debugSymbols);
    preset.defines = JsonListField(document, "defines");
    preset.includeDirs = JsonListField(document, "includeDirs");
    preset.libraryDirs = JsonListField(document, "libraryDirs");
    preset.libraries = JsonListField(document, "libraries");
    preset.extraCompileFlags = JsonListField(document, "extraCompileFlags");
    preset.extraLinkFlags = JsonListField(document, "extraLinkFlags");
    preset.outputDirectory =
        TrimToLength(JsonStringField(document, "outputDirectory", ""), kMaxPresetStringLength);
    preset.outputName =
        TrimToLength(JsonStringField(document, "outputName", ""), kMaxPresetNameLength);
    preset.runArguments = JsonListField(document, "runArguments");
    preset.runEnvVars = JsonListField(document, "runEnvVars");
    preset.runWorkingDir =
        TrimToLength(JsonStringField(document, "runWorkingDir", ""), kMaxPresetStringLength);
    preset.subsystem = JsonStringField(document, "subsystem", preset.subsystem);
    preset.Normalize();
    return preset;
}

nlohmann::json BuildPreset::ToJson() const {
    BuildPreset normalized = *this;
    normalized.Normalize();
    nlohmann::json document = nlohmann::json::object();
    document["id"] = normalized.id;
    document["name"] = normalized.name;
    document["toolchainId"] = normalized.toolchainId;
    document["cStandard"] = normalized.cStandard;
    document["cppStandard"] = normalized.cppStandard;
    document["optimization"] = normalized.optimization;
    document["warningLevel"] = normalized.warningLevel;
    document["debugSymbols"] = normalized.debugSymbols;
    document["defines"] = PresetListJson(normalized.defines);
    document["includeDirs"] = PresetListJson(normalized.includeDirs);
    document["libraryDirs"] = PresetListJson(normalized.libraryDirs);
    document["libraries"] = PresetListJson(normalized.libraries);
    document["extraCompileFlags"] = PresetListJson(normalized.extraCompileFlags);
    document["extraLinkFlags"] = PresetListJson(normalized.extraLinkFlags);
    document["outputDirectory"] = normalized.outputDirectory;
    document["outputName"] = normalized.outputName;
    document["runArguments"] = PresetListJson(normalized.runArguments);
    document["runEnvVars"] = PresetListJson(normalized.runEnvVars);
    document["runWorkingDir"] = normalized.runWorkingDir;
    document["subsystem"] = normalized.subsystem;
    return document;
}

void BuildPreset::Normalize() {
    id = TrimToLength(id, kMaxPresetNameLength);
    if (id.empty()) id = name.empty() ? "preset" : TrimToLength(name, kMaxPresetNameLength);
    if (id.empty()) id = "preset";
    name = TrimToLength(name, kMaxPresetNameLength);
    if (name.empty()) name = id;
    toolchainId = TrimToLength(toolchainId, kMaxPresetNameLength);
    cStandard = CanonicalEnum(cStandard, {"c11", "c17", "c23"}, "c17");
    cppStandard = CanonicalEnum(cppStandard, {"c++17", "c++20", "c++23"}, "c++20");
    optimization = CanonicalEnum(optimization, {"O0", "Od", "O1", "O2", "O3", "Os", "Oz"}, "O2");
    warningLevel = CanonicalEnum(warningLevel, {"W0", "W3", "W4", "Wall", "Wextra"}, "W4");
    subsystem = CanonicalEnum(subsystem, {"Console", "Windows"}, "Console");
    NormalizeList(&defines, true, false);
    NormalizeList(&includeDirs, false, false);
    NormalizeList(&libraryDirs, false, false);
    NormalizeList(&libraries, false, true);
    NormalizeList(&extraCompileFlags, false, false);
    NormalizeList(&extraLinkFlags, false, false);
    NormalizeList(&runArguments, false, false);
    NormalizeList(&runEnvVars, false, false);
    outputDirectory = TrimToLength(outputDirectory, kMaxPresetStringLength);
    outputName = TrimToLength(outputName, kMaxPresetNameLength);
    runWorkingDir = TrimToLength(runWorkingDir, kMaxPresetStringLength);
}

std::string BuildPreset::legacyFlagsText() const {
    std::vector<std::string> tokens;
    for (const std::string& define : defines) tokens.push_back("-D" + define);
    for (const std::string& dir : includeDirs) tokens.push_back("-I\"" + dir + "\"");
    for (const std::string& dir : libraryDirs) tokens.push_back("-L\"" + dir + "\"");
    for (const std::string& library : libraries) tokens.push_back("-l" + library);
    tokens.insert(tokens.end(), extraCompileFlags.begin(), extraCompileFlags.end());
    tokens.insert(tokens.end(), extraLinkFlags.begin(), extraLinkFlags.end());
    return JoinFlagText(tokens);
}

std::string BuildPreset::SpecificationText() const {
    BuildPreset normalized = *this;
    normalized.Normalize();
    // '\x1f' separates fields, '\x1e' separates list entries: no user string
    // can smuggle an extra field into the fingerprint.
    const auto appendList = [](std::string* out, const std::vector<std::string>& list) {
        for (std::size_t index = 0; index < list.size(); ++index) {
            if (index != 0) out->push_back('\x1e');
            *out += list[index];
        }
    };
    std::string text;
    const auto appendField = [&text](std::string_view value) {
        text += value;
        text.push_back('\x1f');
    };
    appendField(normalized.id);
    appendField(normalized.toolchainId);
    appendField(normalized.cStandard);
    appendField(normalized.cppStandard);
    appendField(normalized.optimization);
    appendField(normalized.warningLevel);
    appendField(normalized.debugSymbols ? "1" : "0");
    appendList(&text, normalized.defines);
    text.push_back('\x1f');
    appendList(&text, normalized.includeDirs);
    text.push_back('\x1f');
    appendList(&text, normalized.libraryDirs);
    text.push_back('\x1f');
    appendList(&text, normalized.libraries);
    text.push_back('\x1f');
    appendList(&text, normalized.extraCompileFlags);
    text.push_back('\x1f');
    appendList(&text, normalized.extraLinkFlags);
    text.push_back('\x1f');
    appendField(normalized.outputDirectory);
    appendField(normalized.outputName);
    appendList(&text, normalized.runArguments);
    text.push_back('\x1f');
    appendList(&text, normalized.runEnvVars);
    text.push_back('\x1f');
    appendField(normalized.runWorkingDir);
    appendField(normalized.subsystem);
    return text;
}

// ---- AppSettings build-preset accessors -----------------------------------
const BuildPreset* AppSettings::findPreset(std::string_view id) const {
    for (const BuildPreset& preset : presets) {
        if (preset.id == id) return &preset;
    }
    return nullptr;
}

BuildPreset* AppSettings::findPreset(std::string_view id) {
    for (BuildPreset& preset : presets) {
        if (preset.id == id) return &preset;
    }
    return nullptr;
}

const BuildPreset* AppSettings::activePreset() const {
    if (const BuildPreset* preset = findPreset(activePresetId); preset != nullptr) {
        return preset;
    }
    return presets.empty() ? nullptr : &presets.front();
}

BuildPreset* AppSettings::activePreset() {
    if (BuildPreset* preset = findPreset(activePresetId); preset != nullptr) {
        return preset;
    }
    return presets.empty() ? nullptr : &presets.front();
}

std::string AppSettings::effectiveActivePresetId() const {
    const BuildPreset* preset = activePreset();
    return preset == nullptr ? std::string() : preset->id;
}

bool AppSettings::setActivePreset(std::string_view id) {
    const BuildPreset* preset = findPreset(id);
    if (preset == nullptr) return false;
    activePresetId = preset->id;  // only the selection changes, details untouched
    return true;
}

std::string AppSettings::cloneActivePreset(std::string_view newName) {
    const BuildPreset* source = activePreset();
    if (source == nullptr) return {};
    BuildPreset copy = *source;
    copy.id = UniquePresetId(presets, source->id + "-copy");
    copy.name = TrimToLength(newName, kMaxPresetNameLength);
    if (copy.name.empty()) copy.name = source->name + " 副本";
    copy.Normalize();
    presets.push_back(std::move(copy));
    activePresetId = presets.back().id;
    return activePresetId;
}

bool AppSettings::removePreset(std::string_view id) {
    if (presets.size() <= 1) return false;  // always keep one usable preset
    const auto it = std::find_if(presets.begin(), presets.end(),
                                 [id](const BuildPreset& preset) { return preset.id == id; });
    if (it == presets.end()) return false;
    const bool wasActive = (it->id == activePresetId);
    presets.erase(it);
    if (wasActive || findPreset(activePresetId) == nullptr) {
        activePresetId = presets.front().id;
    }
    return true;
}

bool AppSettings::renamePreset(std::string_view id, std::string_view newName) {
    BuildPreset* preset = findPreset(id);
    if (preset == nullptr) return false;
    const std::string name = TrimToLength(newName, kMaxPresetNameLength);
    if (name.empty() || name == preset->name) return false;
    preset->name = name;
    return true;
}

void AppSettings::applyLegacyCustomFlags(std::string_view flags) {
    if (presets.empty()) {
        presets.push_back(BuildPreset::MakeDefaultDebug());
        presets.push_back(BuildPreset::MakeDefaultRelease());
        activePresetId = presets.front().id;
    }
    BuildPreset* preset = activePreset();
    if (preset == nullptr) return;
    for (const std::string& token : SplitFlagText(flags)) {
        AppendLegacyFlag(preset, token);
    }
    preset->Normalize();
}

std::string AppSettings::activePresetFlagsText() const {
    const BuildPreset* preset = activePreset();
    if (preset == nullptr) return {};
    return JoinFlagText(preset->extraCompileFlags);
}

const char* ToString(ThemeMode mode) {
    switch (mode) {
        case ThemeMode::System:
            return "system";
        case ThemeMode::Light:
            return "light";
        case ThemeMode::Dark:
            return "dark";
    }
    return "system";
}

ThemeMode ThemeModeFromName(std::string_view name) {
    const std::string lowered = str::ToLowerAscii(str::Trim(name));
    if (lowered == "light") {
        return ThemeMode::Light;
    }
    if (lowered == "dark") {
        return ThemeMode::Dark;
    }
    return ThemeMode::System;
}

AppSettings AppSettings::FromConfig(const ConfigStore& config) {
    AppSettings settings;
    const EditorSettings& defaults = settings.editor;

    settings.theme = ThemeModeFromName(config.getString("appearance.theme", "system"));
    settings.codeTheme = config.getString("appearance.codeTheme", settings.codeTheme);
    settings.toolchainActiveId = ReadToolchainActiveId(config);
    settings.manualToolchainPaths = ReadManualToolchainPaths(config);
    settings.keybindings = ReadKeybindings(config);
    settings.acp = ReadAcpSettings(config);
    // v1.4.0 (BR-74): structured presets + active id (with the v1.3.0 flat
    // build.debugPreset/build.customFlags migration folded in).
    settings.presets =
        ReadBuildPresets(config, settings.toolchainActiveId, &settings.activePresetId);

    settings.editor.fontFamily = config.getString("editor.fontFamily", defaults.fontFamily);
    settings.editor.fallbackFontFamily =
        config.getString("editor.fallbackFontFamily", defaults.fallbackFontFamily);
    settings.editor.fontSize = static_cast<float>(
        config.getDouble("editor.fontSize", static_cast<double>(defaults.fontSize)));
    settings.editor.wordWrap = config.getBool("editor.wordWrap", defaults.wordWrap);
    settings.editor.tabSize =
        Clamp(config.getInt("editor.tabSize", defaults.tabSize), 1, 16);
    settings.editor.insertSpaces = config.getBool("editor.insertSpaces", defaults.insertSpaces);
    settings.editor.showLineNumbers =
        config.getBool("editor.showLineNumbers", defaults.showLineNumbers);
    settings.editor.showWhitespace =
        config.getBool("editor.showWhitespace", defaults.showWhitespace);
    settings.editor.showIndentGuides =
        config.getBool("editor.showIndentGuides", defaults.showIndentGuides);
    settings.editor.ligatures = config.getBool("editor.ligatures", defaults.ligatures);
    settings.editor.rainbowBrackets =
        config.getBool("editor.rainbowBrackets", defaults.rainbowBrackets);
    settings.editor.highlightCurrentLine =
        config.getBool("editor.highlightCurrentLine", defaults.highlightCurrentLine);
    settings.editor.autoCloseBrackets =
        config.getBool("editor.autoCloseBrackets", defaults.autoCloseBrackets);
    settings.editor.smartIndent = config.getBool("editor.smartIndent", defaults.smartIndent);
    settings.editor.trimTrailingWhitespaceOnSave =
        config.getBool("editor.trimTrailingWhitespaceOnSave",
                       defaults.trimTrailingWhitespaceOnSave);
    settings.editor.highlightMatchingBrackets =
        config.getBool("editor.highlightMatchingBrackets", defaults.highlightMatchingBrackets);
    settings.editor.smoothScrolling =
        config.getBool("editor.smoothScrolling", defaults.smoothScrolling);
    settings.editor.scrollSensitivity =
        config.getDouble("editor.scrollSensitivity", defaults.scrollSensitivity);

    settings.restoreSession = config.getBool("app.restoreSession", settings.restoreSession);
    settings.showBreadcrumb = config.getBool("app.showBreadcrumb", settings.showBreadcrumb);
    settings.showStatusBar = config.getBool("app.showStatusBar", settings.showStatusBar);
    settings.showFileTree = config.getBool("app.showFileTree", settings.showFileTree);
    settings.autoDetectProject =
        config.getBool("app.autoDetectProject", settings.autoDetectProject);
    settings.enableLsp = config.getBool("app.enableLsp", settings.enableLsp);
    settings.enableWorkspaceIndex =
        config.getBool("app.enableWorkspaceIndex", settings.enableWorkspaceIndex);
    settings.confirmExitWithUnsaved =
        config.getBool("app.confirmExitWithUnsaved", settings.confirmExitWithUnsaved);
    settings.uiScalePercent = Clamp(config.getInt("app.uiScalePercent", 100), 50, 400);
    settings.defaultEncoding = config.getString("app.defaultEncoding", settings.defaultEncoding);
    settings.defaultLineEnding =
        config.getString("app.defaultLineEnding", settings.defaultLineEnding);
    settings.recentFilesMax = Clamp(config.getInt("app.recentFilesMax", 15), 1, 1000);
    settings.sidebarWidth =
        ClampSidebarWidth(config.getDouble("layout.sidebarWidth", settings.sidebarWidth));
    settings.panelHeight =
        ClampPanelHeight(config.getDouble("layout.panelHeight", settings.panelHeight));
    settings.overlayScrollbars =
        config.getBool("editor.overlayScrollbars", settings.overlayScrollbars);
    settings.experimentalMica =
        config.getBool("appearance.experimentalMica", settings.experimentalMica);
    return settings;
}

void AppSettings::SaveTo(ConfigStore& config) const {
    SetStringIfChanged(config, "appearance.theme", ToString(theme));
    SetStringIfChanged(config, "appearance.codeTheme", codeTheme);

    SetStringIfChanged(config, "editor.fontFamily", editor.fontFamily);
    SetStringIfChanged(config, "editor.fallbackFontFamily", editor.fallbackFontFamily);
    SetDoubleIfChanged(config, "editor.fontSize", static_cast<double>(editor.fontSize));
    SetBoolIfChanged(config, "editor.wordWrap", editor.wordWrap);
    SetIntIfChanged(config, "editor.tabSize", editor.tabSize);
    SetBoolIfChanged(config, "editor.insertSpaces", editor.insertSpaces);
    SetBoolIfChanged(config, "editor.showLineNumbers", editor.showLineNumbers);
    SetBoolIfChanged(config, "editor.showWhitespace", editor.showWhitespace);
    SetBoolIfChanged(config, "editor.showIndentGuides", editor.showIndentGuides);
    SetBoolIfChanged(config, "editor.ligatures", editor.ligatures);
    SetBoolIfChanged(config, "editor.rainbowBrackets", editor.rainbowBrackets);
    SetBoolIfChanged(config, "editor.highlightCurrentLine", editor.highlightCurrentLine);
    SetBoolIfChanged(config, "editor.autoCloseBrackets", editor.autoCloseBrackets);
    SetBoolIfChanged(config, "editor.smartIndent", editor.smartIndent);
    SetBoolIfChanged(config, "editor.trimTrailingWhitespaceOnSave",
                     editor.trimTrailingWhitespaceOnSave);
    SetBoolIfChanged(config, "editor.highlightMatchingBrackets",
                     editor.highlightMatchingBrackets);
    SetBoolIfChanged(config, "editor.smoothScrolling", editor.smoothScrolling);
    SetDoubleIfChanged(config, "editor.scrollSensitivity", editor.scrollSensitivity);

    SetBoolIfChanged(config, "app.restoreSession", restoreSession);
    SetBoolIfChanged(config, "app.showBreadcrumb", showBreadcrumb);
    SetBoolIfChanged(config, "app.showStatusBar", showStatusBar);
    SetBoolIfChanged(config, "app.showFileTree", showFileTree);
    SetBoolIfChanged(config, "app.autoDetectProject", autoDetectProject);
    SetBoolIfChanged(config, "app.enableLsp", enableLsp);
    SetBoolIfChanged(config, "app.enableWorkspaceIndex", enableWorkspaceIndex);
    SetBoolIfChanged(config, "app.confirmExitWithUnsaved", confirmExitWithUnsaved);
    SetIntIfChanged(config, "app.uiScalePercent", uiScalePercent);
    SetStringIfChanged(config, "app.defaultEncoding", defaultEncoding);
    SetStringIfChanged(config, "app.defaultLineEnding", defaultLineEnding);
    SetIntIfChanged(config, "app.recentFilesMax", recentFilesMax);
    SetStringIfChanged(config, "toolchain.activeId", toolchainActiveId);
    if (!ToolchainManualPathsKeyExists(config) ||
        ReadManualToolchainPaths(config) != manualToolchainPaths) {
        WriteManualToolchainPaths(config, manualToolchainPaths);
    }
    WriteKeybindings(config, keybindings);
    WriteAcpSettings(config, acp);
    // v1.4.0 (BR-74): presets are persisted atomically under "build.presets" +
    // "build.activePresetId"; the legacy flat keys are completed once so an
    // older build can still read a meaningful Debug/Release choice.
    WriteBuildPresets(config, presets, activePresetId);
    SetDoubleIfChanged(config, "layout.sidebarWidth",
                       static_cast<double>(ClampSidebarWidth(sidebarWidth)));
    SetDoubleIfChanged(config, "layout.panelHeight",
                       static_cast<double>(ClampPanelHeight(panelHeight)));
    SetBoolIfChanged(config, "editor.overlayScrollbars", overlayScrollbars);
    SetBoolIfChanged(config, "appearance.experimentalMica", experimentalMica);
}

bool AppSettings::materializeConfig(ConfigStore& config, std::string* error) {
    if (error != nullptr) {
        error->clear();
    }
    if (config.configFileExists()) {
        return true;  // never overwrite an existing user config on cold start
    }
    const AppSettings defaults = AppSettings::FromConfig(config);
    defaults.SaveTo(config);
    nlohmann::json& root = config.root();
    if (root.is_object() && !root.contains("recentFiles")) {
        root["recentFiles"] = nlohmann::json::array();
        config.markDirty();
    }
    return config.save(error);
}
}  // namespace npide
