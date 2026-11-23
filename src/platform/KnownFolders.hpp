// SPDX-License-Identifier: MIT
// Known Windows folder resolution (shell32 / SHGetKnownFolderPath).
#pragma once

#include <string>

namespace npide::sys {

std::string localAppDataDirectory();
std::string roamingAppDataDirectory();
std::string programFilesDirectory();
std::string programFilesX86Directory();
std::string systemRootDirectory();
std::string tempDirectory();
std::string userProfileDirectory();
std::string desktopDirectory();
std::string downloadsDirectory();
std::string windowsKitsRoot();
std::string vsInstallerRoot();   // %ProgramFiles(x86)%\Microsoft Visual Studio\Installer
std::string osVersionString();   // e.g. "10.0.26200"
bool isWindows11();
bool isProcessElevated();
std::string computerName();
std::string currentUserName();

// Formats a Win32 error code as UTF-8 "message (0xCODE)".
std::string formatWin32Error(unsigned long errorCode);

}  // namespace npide::sys
