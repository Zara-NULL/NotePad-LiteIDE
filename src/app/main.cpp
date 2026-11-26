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
#include <cwchar>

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

// v1.4.0 (SR-22): the ACP server mode is a headless child process. A parse
// error must never open a MessageBoxW (no desktop may exist); write it to
// stderr and exit with the documented error code instead.
void PrintErrorToStderr(const std::string& utf8Text) {
    HANDLE error = ::GetStdHandle(STD_ERROR_HANDLE);
    if (error == nullptr || error == INVALID_HANDLE_VALUE) {
        if (!::AttachConsole(ATTACH_PARENT_PROCESS)) return;
        error = ::GetStdHandle(STD_ERROR_HANDLE);
    }
    if (error == nullptr || error == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    ::WriteFile(error, utf8Text.data(), static_cast<DWORD>(utf8Text.size()), &written, nullptr);
    const char newline = 10;
    ::WriteFile(error, &newline, 1, &written, nullptr);
}

bool HasArgument(int argc, const wchar_t* const* argv, const wchar_t* wanted) {
    for (int index = 1; index < argc; ++index) {
        if (argv[index] != nullptr && std::wcscmp(argv[index], wanted) == 0) return true;
    }
    return false;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    if (argv == nullptr) return 1;
    std::vector<const wchar_t*> arguments(argv, argv + argc);
    // Must be read before LocalFree(): `arguments` holds raw argv pointers.
    const bool acpServerRequested = HasArgument(argc, arguments.data(), L"--acp-server");
    const npide::app::CommandLineOptions options =
        npide::app::CommandLine::parse(argc, arguments.data());
    ::LocalFree(argv);
    if (!options.error.empty()) {
        if (acpServerRequested || options.acpServer || options.acpAttach) {
            // Headless ACP / live-agent attach mode: no GUI dialog is ever allowed.
            PrintErrorToStderr(options.error);
            return 2;
        }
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
