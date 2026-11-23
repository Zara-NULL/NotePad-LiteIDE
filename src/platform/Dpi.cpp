// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - Per-Monitor V2 DPI helpers (UI-04 / NFR-06).
#include "platform/Dpi.hpp"

#include <windows.h>

#include <cmath>

namespace npide::dpi {

namespace {

int FallbackSystemDpi() {
    const HDC screen = ::GetDC(nullptr);
    if (screen == nullptr) {
        return 96;
    }
    const int dpi = ::GetDeviceCaps(screen, LOGPIXELSX);
    ::ReleaseDC(nullptr, screen);
    return dpi > 0 ? dpi : 96;
}

}  // namespace

bool enablePerMonitorV2() {
    // The app manifest already declares PerMonitorV2; calling the API keeps
    // the guarantee for tests and for hosts that started without a manifest.
    if (::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE) {
        return true;
    }
    // ERROR_ACCESS_DENIED means awareness was already set (e.g. by the
    // manifest); report success when the effective mode is per-monitor.
    const DPI_AWARENESS_CONTEXT context = ::GetThreadDpiAwarenessContext();
    return ::GetAwarenessFromDpiAwarenessContext(context) == DPI_AWARENESS_PER_MONITOR_AWARE;
}

int systemDpi() {
    const UINT dpi = ::GetDpiForSystem();
    return dpi > 0 ? static_cast<int>(dpi) : FallbackSystemDpi();
}

int dpiForWindowScale(HWND window) {
    if (window != nullptr) {
        const UINT dpi = ::GetDpiForWindow(window);
        if (dpi > 0) {
            return static_cast<int>(dpi);
        }
    }
    return systemDpi();
}

double scaleForWindow(HWND window) {
    const int dpi = dpiForWindowScale(window);
    return static_cast<double>(dpi) / 96.0;
}

int percentForWindow(HWND window) {
    const double scale = scaleForWindow(window);
    const int percent = static_cast<int>(std::lround(scale * 100.0));
    return percent > 0 ? percent : 100;
}

int scalePixels(HWND window, int pixelsAt96Dpi) {
    return ::MulDiv(pixelsAt96Dpi, dpiForWindowScale(window), 96);
}

}  // namespace npide::dpi
