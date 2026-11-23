// SPDX-License-Identifier: MIT
// Per-Monitor V2 DPI helpers (UI-04).
#pragma once

#include <windows.h>

namespace npide::dpi {

// Must be called once before any window creation (manifest also declares it).
bool enablePerMonitorV2();

int systemDpi();
int dpiForWindowScale(HWND window);
double scaleForWindow(HWND window);   // 1.0 == 96 DPI
int percentForWindow(HWND window);    // 100 / 125 / 150 / 200 ...
int scalePixels(HWND window, int pixelsAt96Dpi);

}  // namespace npide::dpi
