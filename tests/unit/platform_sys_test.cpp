// SPDX-License-Identifier: MIT
// Unit tests for platform/KnownFolders, RegistryQuery, Dpi and ImeBridge.
#include <windows.h>
#include <imm.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/StringUtil.hpp"
#include "platform/Dpi.hpp"
#include "platform/ImeBridge.hpp"
#include "platform/KnownFolders.hpp"
#include "platform/RegistryQuery.hpp"

using namespace npide;

TEST_CASE("Known folders resolve to usable paths", "[platform][sys][folders]") {
    const std::string localAppData = sys::localAppDataDirectory();
    const std::string roamingAppData = sys::roamingAppDataDirectory();
    const std::string systemRoot = sys::systemRootDirectory();
    const std::string programFiles = sys::programFilesDirectory();
    const std::string programFilesX86 = sys::programFilesX86Directory();
    const std::string temp = sys::tempDirectory();
    const std::string userProfile = sys::userProfileDirectory();
    const std::string desktop = sys::desktopDirectory();
    const std::string downloads = sys::downloadsDirectory();

    CHECK_FALSE(localAppData.empty());
    CHECK_FALSE(roamingAppData.empty());
    CHECK_FALSE(systemRoot.empty());
    CHECK_FALSE(programFiles.empty());
    CHECK_FALSE(programFilesX86.empty());
    CHECK_FALSE(temp.empty());
    CHECK_FALSE(userProfile.empty());
    CHECK_FALSE(desktop.empty());
    CHECK_FALSE(downloads.empty());
    CHECK(std::filesystem::is_directory(std::filesystem::path(systemRoot)));
    CHECK(std::filesystem::is_directory(std::filesystem::path(temp)));
    CHECK(std::filesystem::is_directory(std::filesystem::path(userProfile)));
    CHECK(std::filesystem::is_directory(std::filesystem::path(localAppData)));
    CHECK_FALSE(sys::windowsKitsRoot().empty());
    CHECK_FALSE(sys::vsInstallerRoot().empty());
    CHECK(sys::computerName().size() >= 1);
    CHECK(sys::currentUserName().size() >= 1);
}

TEST_CASE("OS version uses RtlGetVersion and reports Windows 11 correctly",
          "[platform][sys][version]") {
    const std::string version = sys::osVersionString();
    REQUIRE(version != "unknown");
    const std::vector<std::string> parts = str::SplitCopy(version, '.');
    REQUIRE(parts.size() == 3);
    long long major = 0;
    long long minor = 0;
    long long build = 0;
    REQUIRE(str::ParseInt(parts[0], major));
    REQUIRE(str::ParseInt(parts[1], minor));
    REQUIRE(str::ParseInt(parts[2], build));
    CHECK(major >= 6);
    CHECK(minor >= 0);
    CHECK(build >= 1000);
    CHECK(sys::isWindows11() == (major == 10 && build >= 22000));
    CHECK_NOTHROW(sys::isProcessElevated());  // token query must never throw
}

TEST_CASE("Win32 error formatting is UTF-8 readable", "[platform][sys][errors]") {
    const std::string message = sys::formatWin32Error(2);
    CHECK_FALSE(message.empty());
    CHECK(message.find("0x00000002") != std::string::npos);
    const std::string other = sys::formatWin32Error(0xDEADBEEF);
    CHECK(other.find("0xDEADBEEF") != std::string::npos);
}

TEST_CASE("Read-only registry queries", "[platform][sys][registry]") {
    constexpr wchar_t kCurrentVersion[] = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    CHECK(registry::keyExists(HKEY_LOCAL_MACHINE, kCurrentVersion));
    CHECK_FALSE(registry::keyExists(HKEY_LOCAL_MACHINE,
                                    L"SOFTWARE\\NotePad-LiteIDE-Does-Not-Exist"));

    const std::optional<std::string> buildNumber =
        registry::readString(HKEY_LOCAL_MACHINE, kCurrentVersion, L"CurrentBuildNumber");
    REQUIRE(buildNumber.has_value());
    CHECK_FALSE(buildNumber->empty());
    long long build = 0;
    CHECK(str::ParseInt(*buildNumber, build));
    CHECK(build >= 1000);

    const std::optional<std::string> missing =
        registry::readString(HKEY_LOCAL_MACHINE, kCurrentVersion, L"NotePadLiteIDENoValue");
    CHECK_FALSE(missing.has_value());
    CHECK_FALSE(registry::readString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NotePad-LiteIDE-Missing",
                                     L"x")
                    .has_value());

    const std::optional<std::uint32_t> majorVersion =
        registry::readDword(HKEY_LOCAL_MACHINE, kCurrentVersion, L"CurrentMajorVersionNumber");
    if (majorVersion.has_value()) {
        CHECK(*majorVersion >= 6u);
    }
    CHECK_FALSE(registry::readDword(HKEY_LOCAL_MACHINE, kCurrentVersion, L"CurrentBuildNumber")
                    .has_value());  // it is a REG_SZ
    CHECK_FALSE(registry::readQword(HKEY_LOCAL_MACHINE, kCurrentVersion, L"CurrentBuildNumber")
                    .has_value());

    const std::vector<std::wstring> subKeys =
        registry::enumSubKeys(HKEY_LOCAL_MACHINE, kCurrentVersion);
    CHECK_FALSE(subKeys.empty());
    CHECK(registry::enumSubKeys(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NotePad-LiteIDE-Missing")
              .empty());

    const std::string expanded = registry::expandEnvironment("%SystemRoot%\\System32");
    CHECK(str::EqualsI(expanded, sys::systemRootDirectory() + "\\System32"));
    CHECK(registry::expandEnvironment("no variables here") == "no variables here");
    CHECK(registry::expandEnvironment("").empty());
}

TEST_CASE("DPI helpers scale from the system DPI", "[platform][sys][dpi]") {
    CHECK(dpi::enablePerMonitorV2());
    const int system = dpi::systemDpi();
    CHECK(system >= 48);
    CHECK(system <= 960);
    CHECK(dpi::dpiForWindowScale(nullptr) == system);
    CHECK(dpi::scaleForWindow(nullptr) == Catch::Approx(static_cast<double>(system) / 96.0));
    CHECK(dpi::percentForWindow(nullptr) ==
          static_cast<int>(std::lround(static_cast<double>(system) * 100.0 / 96.0)));
    CHECK(dpi::scalePixels(nullptr, 96) == system);
    CHECK(dpi::scalePixels(nullptr, 0) == 0);
}

TEST_CASE("IME bridge is safe without a window and tracks composition state",
          "[platform][sys][ime]") {
    ImeBridge bridge;
    CHECK_FALSE(bridge.composing());
    CHECK(bridge.state().active == false);
    CHECK(bridge.compositionText().empty());

    // No window attached: all IMM calls must be no-ops, never crash.
    bridge.setCompositionWindow(POINT{10, 20}, 18);
    bridge.setCompositionFont(L"Microsoft YaHei UI", 12);
    bridge.setCandidateWindow(POINT{10, 20});
    bridge.onComposition(0, 0);
    bridge.cancel();
    CHECK_FALSE(bridge.composing());

    bridge.attach(nullptr);
    bridge.onStartComposition();
    CHECK(bridge.composing());
    CHECK(bridge.state().active);
    CHECK(bridge.compositionText().empty());
    bridge.onComposition(GCS_COMPSTR | GCS_CURSORPOS, 0);
    bridge.onEndComposition();
    CHECK_FALSE(bridge.composing());
    CHECK(bridge.state().caretInComposition == 0);
    bridge.detach();
    CHECK_FALSE(bridge.composing());

    // A real (hidden) STATIC child window exercises the ImmGetContext path.
    HWND window = ::CreateWindowExW(0, L"STATIC", L"ime", WS_OVERLAPPED, 0, 0, 120, 40, nullptr,
                                    nullptr, ::GetModuleHandleW(nullptr), nullptr);
    if (window != nullptr) {
        bridge.attach(window);
        bridge.onStartComposition();
        CHECK(bridge.composing());
        bridge.setCompositionWindow(POINT{4, 6}, 16);
        bridge.setCompositionFont(L"Consolas", 11);
        bridge.setCandidateWindow(POINT{4, 6});
        bridge.onComposition(0, 0);
        bridge.onEndComposition();
        CHECK_FALSE(bridge.composing());
        bridge.cancel();
        bridge.detach();
        ::DestroyWindow(window);
    }
}
