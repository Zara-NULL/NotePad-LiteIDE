// SPDX-License-Identifier: MIT
// IMM32 composition bridge for the custom editor viewport (UI-05 / CON-08).
// The UI layer owns the HWND; this helper only talks to Imm32.
#pragma once

#include <windows.h>

#include <cstddef>
#include <optional>
#include <string>

namespace npide {

struct CompositionState {
    bool active = false;
    std::wstring text;
    std::size_t caretInComposition = 0;  // UTF-16 offset inside text
};

class ImeBridge {
public:
    ImeBridge() = default;
    ~ImeBridge();

    ImeBridge(const ImeBridge&) = delete;
    ImeBridge& operator=(const ImeBridge&) = delete;

    void attach(HWND window);
    void detach();

    void onStartComposition();
    void onComposition(WPARAM wParam, LPARAM lParam);
    void onEndComposition();
    void cancel();

    bool composing() const { return state_.active; }
    const CompositionState& state() const { return state_; }
    std::wstring compositionText() const { return state_.text; }

    // Positions the composition window next to the caret (client coordinates).
    void setCompositionWindow(POINT clientCaret, int lineHeightPx);
    void setCompositionFont(const wchar_t* familyName, int pointSize);
    void setCandidateWindow(POINT clientCaret);

private:
    HWND window_ = nullptr;
    CompositionState state_;
};

}  // namespace npide
