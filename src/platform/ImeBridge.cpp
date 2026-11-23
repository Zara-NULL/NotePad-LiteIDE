// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - IMM32 composition bridge for the custom editor viewport
// (UI-05 / CON-08).
#include "platform/ImeBridge.hpp"

#include <windows.h>
#include <imm.h>

#include <cstddef>
#include <string>
#include <utility>

namespace npide {

namespace {

// Returns the composition string of the given GCS_* type; empty on failure.
std::wstring ReadCompositionString(HIMC context, DWORD kind) {
    const LONG byteLength = ::ImmGetCompositionStringW(context, kind, nullptr, 0);
    if (byteLength <= 0) {
        return {};
    }
    std::wstring buffer(static_cast<std::size_t>(byteLength) / sizeof(wchar_t), L'\0');
    const LONG copied = ::ImmGetCompositionStringW(context, kind, buffer.data(), byteLength);
    if (copied <= 0) {
        return {};
    }
    buffer.resize(static_cast<std::size_t>(copied) / sizeof(wchar_t));
    return buffer;
}

}  // namespace

ImeBridge::~ImeBridge() {
    detach();
}

void ImeBridge::attach(HWND window) {
    if (window_ == window) {
        return;
    }
    detach();
    window_ = window;
}

void ImeBridge::detach() {
    window_ = nullptr;
    state_ = CompositionState{};
}

void ImeBridge::onStartComposition() {
    state_.active = true;
    state_.text.clear();
    state_.caretInComposition = 0;
}

void ImeBridge::onComposition(WPARAM wParam, LPARAM lParam) {
    (void)lParam;
    if (window_ == nullptr) {
        return;
    }
    HIMC context = ::ImmGetContext(window_);
    if (context == nullptr) {
        return;
    }
    if ((wParam & GCS_RESULTSTR) != 0) {
        std::wstring result = ReadCompositionString(context, GCS_RESULTSTR);
        state_.text = std::move(result);
        state_.active = false;
        state_.caretInComposition = state_.text.size();
    } else if ((wParam & GCS_COMPSTR) != 0) {
        std::wstring composition = ReadCompositionString(context, GCS_COMPSTR);
        if (!composition.empty() && state_.text == composition) {
            // Unchanged composition; still absorb cursor updates below.
        } else {
            state_.text = std::move(composition);
        }
        state_.active = true;
    }
    if ((wParam & GCS_CURSORPOS) != 0) {
        const LONG cursor = ::ImmGetCompositionStringW(context, GCS_CURSORPOS, nullptr, 0);
        if (cursor >= 0) {
            state_.caretInComposition = static_cast<std::size_t>(cursor);
        }
    }
    ::ImmReleaseContext(window_, context);
}

void ImeBridge::onEndComposition() {
    state_.active = false;
    state_.text.clear();
    state_.caretInComposition = 0;
}

void ImeBridge::cancel() {
    state_.active = false;
    state_.text.clear();
    state_.caretInComposition = 0;
    if (window_ == nullptr) {
        return;
    }
    HIMC context = ::ImmGetContext(window_);
    if (context == nullptr) {
        return;
    }
    ::ImmNotifyIME(context, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
    ::ImmReleaseContext(window_, context);
}

void ImeBridge::setCompositionWindow(POINT clientCaret, int lineHeightPx) {
    if (window_ == nullptr) {
        return;
    }
    HIMC context = ::ImmGetContext(window_);
    if (context == nullptr) {
        return;
    }
    COMPOSITIONFORM form{};
    form.dwStyle = CFS_POINT;
    form.ptCurrentPos = clientCaret;
    if (lineHeightPx > 0) {
        form.rcArea.top = clientCaret.y;
        form.rcArea.bottom = clientCaret.y + lineHeightPx;
        form.rcArea.left = clientCaret.x;
        form.rcArea.right = clientCaret.x + lineHeightPx;
    }
    ::ImmSetCompositionWindow(context, &form);
    ::ImmReleaseContext(window_, context);
}

void ImeBridge::setCompositionFont(const wchar_t* familyName, int pointSize) {
    if (window_ == nullptr || familyName == nullptr) {
        return;
    }
    HIMC context = ::ImmGetContext(window_);
    if (context == nullptr) {
        return;
    }
    LOGFONTW font{};
    const HDC screen = ::GetDC(nullptr);
    const int dpi = screen != nullptr ? ::GetDeviceCaps(screen, LOGPIXELSY) : 96;
    if (screen != nullptr) {
        ::ReleaseDC(nullptr, screen);
    }
    font.lfHeight = -::MulDiv(pointSize > 0 ? pointSize : 10, dpi > 0 ? dpi : 96, 72);
    font.lfWeight = FW_NORMAL;
    font.lfCharSet = DEFAULT_CHARSET;
    font.lfQuality = CLEARTYPE_QUALITY;
    std::size_t index = 0;
    while (familyName[index] != L'\0' && index + 1 < LF_FACESIZE) {
        font.lfFaceName[index] = familyName[index];
        ++index;
    }
    font.lfFaceName[index] = L'\0';
    ::ImmSetCompositionFontW(context, &font);
    ::ImmReleaseContext(window_, context);
}

void ImeBridge::setCandidateWindow(POINT clientCaret) {
    if (window_ == nullptr) {
        return;
    }
    HIMC context = ::ImmGetContext(window_);
    if (context == nullptr) {
        return;
    }
    CANDIDATEFORM form{};
    form.dwIndex = 0;
    form.dwStyle = CFS_CANDIDATEPOS;
    form.ptCurrentPos = clientCaret;
    ::ImmSetCandidateWindow(context, &form);
    ::ImmReleaseContext(window_, context);
}

}  // namespace npide
