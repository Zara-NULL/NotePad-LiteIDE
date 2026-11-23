// SPDX-License-Identifier: MIT
// wWinMain: command line parse, single instance routing, App lifecycle.
#include <windows.h>

#include <shellapi.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#include "core/Encoding.hpp"

#include <cstring>

#include "app/App.hpp"
#include "app/CommandLine.hpp"

#pragma comment(lib, "shell32.lib")


namespace {

// Script-friendly stdout output (no dialogs). Works with an attached parent
// console or a redirected pipe.
void PrintToStdout(const std::string& utf8Text) {
    HANDLE output = ::GetStdHandle(STD_OUTPUT_HANDLE);
    if (output == nullptr || output == INVALID_HANDLE_VALUE) {
        if (!::AttachConsole(ATTACH_PARENT_PROCESS)) return;
        output = ::GetStdHandle(STD_OUTPUT_HANDLE);
    }
    if (output == nullptr || output == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    ::WriteFile(output, utf8Text.data(), static_cast<DWORD>(utf8Text.size()), &written, nullptr);
    const char newline = 10;
    ::WriteFile(output, &newline, 1, &written, nullptr);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    if (argv == nullptr) return 1;
    std::vector<const wchar_t*> arguments(argv, argv + argc);
    const npide::app::CommandLineOptions options =
        npide::app::CommandLine::parse(argc, arguments.data());
    ::LocalFree(argv);
    if (!options.error.empty()) {
        const std::wstring message = npide::Utf8ToWide(options.error);
        ::MessageBoxW(nullptr, message.c_str(), L"NotePad-LiteIDE", MB_ICONERROR);
        return 2;
    }
    if (options.printVersion) {
        PrintToStdout(npide::app::CommandLine::versionText());
        return 0;
    }
    if (options.printHelp) {
        PrintToStdout(npide::app::CommandLine::usage());
        return 0;
    }
    if (options.showHelp) {
        const std::wstring usage = npide::Utf8ToWide(npide::app::CommandLine::usage());
        if (::AttachConsole(ATTACH_PARENT_PROCESS)) {
            HANDLE output = ::GetStdHandle(STD_OUTPUT_HANDLE);
            if (output != nullptr && output != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                const int length = ::WideCharToMultiByte(CP_UTF8, 0, usage.c_str(),
                                                         static_cast<int>(usage.size()), nullptr, 0,
                                                         nullptr, nullptr);
                std::string utf8(static_cast<std::size_t>(std::max(0, length)), '\0');
                if (length > 0) {
                    ::WideCharToMultiByte(CP_UTF8, 0, usage.c_str(),
                                          static_cast<int>(usage.size()), utf8.data(), length,
                                          nullptr, nullptr);
                }
                ::WriteFile(output, utf8.data(), static_cast<DWORD>(utf8.size()), &written,
                            nullptr);
            }
            ::FreeConsole();
        } else {
            ::MessageBoxW(nullptr, usage.c_str(), L"NotePad-LiteIDE 帮助", MB_ICONINFORMATION);
        }
        return 0;
    }
    if (options.showVersion) {
        const std::wstring version = npide::Utf8ToWide(npide::app::CommandLine::versionText());
        ::MessageBoxW(nullptr, version.c_str(), L"NotePad-LiteIDE", MB_ICONINFORMATION);
        return 0;
    }
    npide::app::App app;
    return app.run(instance, options, showCommand);
}
