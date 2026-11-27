// SPDX-License-Identifier: MIT
// R2.2 / SR-07: UTF-8 convergence for filesystem paths in the core + platform
// layers. Covers Chinese names, spaces and a Unicode supplementary-plane
// character (𠮷 U+20BB7) through PathToUtf8/PathFromUtf8, AtomicFileWriter,
// ConfigStore and SessionManager. The user's real %APPDATA% is never touched.
#include <windows.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "core/Encoding.hpp"
#include "core/MappedFileLoader.hpp"
#include "core/PathUtil.hpp"
#include "core/SessionManager.hpp"
#include "platform/AtomicFileWriter.hpp"

using namespace npide;

namespace {

std::filesystem::path MakeScratch() {
    std::error_code error;
    const std::filesystem::path root =
        std::filesystem::current_path(error) / "npide-test-unicode-path";
    if (error) {
        return {};
    }
    std::filesystem::remove_all(root, error);
    error.clear();
    std::filesystem::create_directories(root, error);
    return error ? std::filesystem::path{} : root;
}

std::string ReadAll(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

void WriteAll(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

AppPaths MakeChinesePaths(const std::filesystem::path& root) {
    const std::filesystem::path projectRoot = root / Utf8ToWide("测试工程");
    AppPaths paths;
    paths.exeDir = root / Utf8ToWide("程序目录");
    paths.baseDir = projectRoot / Utf8ToWide("配置");
    paths.localDir = projectRoot / Utf8ToWide("本地数据");
    paths.configFile = paths.baseDir / L"config.json";
    paths.trustFile = paths.baseDir / L"trust.json";
    paths.sessionDir = paths.localDir / Utf8ToWide("会话");
    paths.draftDir = paths.localDir / Utf8ToWide("草稿");
    paths.cacheDir = paths.localDir / Utf8ToWide("缓存");
    paths.buildCacheDir = paths.cacheDir / Utf8ToWide("构建");
    paths.emptySandboxDir = paths.localDir / Utf8ToWide("空沙箱");
    paths.toolchainCacheFile = paths.cacheDir / L"toolchain-cache.json";
    paths.themesDir = paths.exeDir / Utf8ToWide("主题");
    return paths;
}

}  // namespace

TEST_CASE("PathToUtf8 and PathFromUtf8 round trip Unicode paths", "[core][path][unicode][sr-07]") {
    const std::vector<std::string> samples = {
        "C:\\plain\\file.cpp",
        "D:\\测试工程\\主程序.cpp",
        "D:\\测试工程\\目录 带空格\\文件.txt",
        "\\\\server\\共享\\项目\\源码.c",
        "C:\\路径\\\xF0\xA0\xAE\xB7\\\xF0\x9F\x98\x80.txt",  // 𠮷 / 😀
    };
    for (const std::string& sample : samples) {
        const std::filesystem::path path = path::PathFromUtf8(sample);
        CHECK(path::PathToUtf8(path) == sample);
        CHECK(path::PathToUtf8(path::PathFromUtf8(path::PathToUtf8(path))) == sample);
    }
    // Empty path round trips to an empty string.
    CHECK(path::PathToUtf8(std::filesystem::path{}).empty());
    CHECK(path::PathFromUtf8("").empty());
}

TEST_CASE("AtomicFileWriter handles Chinese and supplementary-character paths",
          "[platform][atomic][unicode][sr-07]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    const std::filesystem::path directory =
        root / Utf8ToWide("测试工程 含空格") / Utf8ToWide("\xF0\xA0\xAE\xB7");
    std::string error;
    REQUIRE(ensureDirectory(directory, &error));
    CHECK(error.empty());

    const std::filesystem::path target =
        directory / Utf8ToWide("主程序 源码.cpp");
    AtomicWriteOptions options;
    REQUIRE(atomicWriteFile(target, "int main() { return 0; }\n", options, &error));
    CHECK(error.empty());
    CHECK(ReadAll(target) == "int main() { return 0; }\n");
    const std::optional<FileInfo> info = queryFileInfo(target);
    REQUIRE(info.has_value());
    CHECK(info->size == std::string("int main() { return 0; }\n").size());

    REQUIRE(atomicWriteFile(target, "// 中文注释\n", options, &error));
    CHECK(ReadAll(target) == "// 中文注释\n");

    std::string bytes;
    REQUIRE(readAllBytes(target, &bytes, &error, 0));
    CHECK(bytes == "// 中文注释\n");

    // Error text must carry the real UTF-8 path, not a CP_ACP narrow copy.
    const std::filesystem::path blocker = directory / Utf8ToWide("阻塞文件");
    REQUIRE(createEmptyFile(blocker, &error));
    const std::filesystem::path blockedChild = blocker / Utf8ToWide("子目录");
    CHECK_FALSE(ensureDirectory(blockedChild, &error));
    CHECK(error.find("阻塞文件") != std::string::npos);
    CHECK(error.find("cannot create directory") != std::string::npos);

    std::error_code removeError;
    std::filesystem::remove_all(root, removeError);
}

TEST_CASE("ConfigStore persists through Chinese directory paths",
          "[core][storage][unicode][sr-07]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    const AppPaths paths = MakeChinesePaths(root);
    std::string error;
    REQUIRE(paths.ensureDirectories(&error));
    ConfigStore config(paths);
    REQUIRE(config.load(&error));
    config.setString("editor.fontFamily", "微软雅黑");
    config.setInt("editor.fontSize", 16);
    REQUIRE(config.save(&error));
    REQUIRE(std::filesystem::exists(paths.configFile));

    ConfigStore reloaded(paths);
    REQUIRE(reloaded.load(&error));
    CHECK(reloaded.getString("editor.fontFamily", "") == "微软雅黑");
    CHECK(reloaded.getInt("editor.fontSize", 0) == 16);

    // Corrupt-recovery backup path/error must be valid UTF-8 Chinese text.
    WriteAll(paths.configFile, "{ broken json ");
    ConfigStore corrupt(paths);
    REQUIRE(corrupt.load(&error));
    CHECK(corrupt.hadCorruption());
    CHECK(error.find("配置") != std::string::npos);
    REQUIRE(std::filesystem::exists(corrupt.corruptBackupPath()));

    std::error_code removeError;
    std::filesystem::remove_all(root, removeError);
}

TEST_CASE("SessionManager drafts and session state use Unicode paths",
          "[core][storage][unicode][sr-07]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    const AppPaths paths = MakeChinesePaths(root);
    std::string error;
    REQUIRE(paths.ensureDirectories(&error));
    SessionManager manager(paths);

    REQUIRE(manager.writeDraft("unicode-1", "\xE4\xB8\xAD\xE6\x96\x87 draft", &error));
    CHECK(error.empty());
    const std::optional<std::string> draft = manager.readDraft("unicode-1");
    REQUIRE(draft.has_value());
    CHECK(*draft == "\xE4\xB8\xAD\xE6\x96\x87 draft");

    SessionState state;
    state.workspaceRoot = "D:\\测试工程";
    state.lastOpenedFile = "D:\\测试工程\\主程序.cpp";
    SessionTabState tab;
    tab.filePath = state.lastOpenedFile;
    tab.draftId = "unicode-1";
    tab.displayName = "主程序.cpp";
    tab.caret = Position{3, 5};
    tab.anchor = Position{1, 0};
    state.tabs = {tab};
    state.valid = true;
    manager.setState(state);
    REQUIRE(manager.saveSession(&error));

    const std::optional<SessionState> loaded = SessionManager::loadSession(paths, &error);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->tabs.size() == 1);
    CHECK(loaded->workspaceRoot == state.workspaceRoot);
    CHECK(loaded->tabs[0].filePath == state.lastOpenedFile);
    CHECK(loaded->tabs[0].displayName == tab.displayName);
    CHECK(loaded->tabs[0].caret == tab.caret);

    manager.removeDraft("unicode-1");
    CHECK_FALSE(manager.readDraft("unicode-1").has_value());

    std::error_code removeError;
    std::filesystem::remove_all(root, removeError);
}

// v1.4.5 (T1.1 / LIVE-R14-01 / RAC-108): the longest-existing-ancestor
// backtracking must preserve the UTF-8 encoding of Chinese path components while
// appending a not-yet-existing tail to the real physical ancestor.
TEST_CASE("CanonicalExisting appends a missing tail to a Chinese ancestor",
          "[core][path][canonical][unicode]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    std::error_code error;
    const std::filesystem::path chineseDir =
        root / Utf8ToWide("受信工作区/子目录/深层");
    std::filesystem::create_directories(chineseDir, error);
    REQUIRE_FALSE(error);

    const std::filesystem::path missing = chineseDir / Utf8ToWide("新建文件.txt");
    const std::string canonical = path::CanonicalExisting(npide::path::PathToUtf8(missing));
    REQUIRE_FALSE(canonical.empty());
    CHECK(path::IsSamePath(canonical, npide::path::PathToUtf8(missing)));
    CHECK(canonical.find("\xE5\x8F\x97\xE4\xBF\xA1\xE5\xB7\xA5\xE4\xBD\x9C\xE5\x8C\xBA") !=
          std::string::npos);  // 受信工作区 survives round-trip
    CHECK(canonical.find("\xE6\x96\xB0\xE5\xBB\xBA\xE6\x96\x87\xE4\xBB\xB6.txt") !=
          std::string::npos);  // 新建文件.txt

    std::filesystem::remove_all(root, error);
}
