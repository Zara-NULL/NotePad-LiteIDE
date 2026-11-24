// SPDX-License-Identifier: MIT
// Self-drawn modal card (v1.1.0 GUI-DLG-05): WS_POPUP window painted with
// Direct2D/DirectWrite, rounded corners, keyboard Tab/Esc/Enter navigation, a
// single-line text input with IME support and red/green diff rows. Fully
// self-contained: it creates its own D2D/DWrite/theme instances unless the host
// window injects its own through setVisuals(). It never depends on MainWindow
// internals and never applies destructive edits itself - the caller keeps the
// single Undo transaction and explicit human confirmation.
#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace npide::ui {

class FontManager;
class ThemeManager;
class ImageAssets;

enum class ModalLineStyle : std::uint8_t {
    Normal = 0,
    Muted,
    Heading,
    Error,
    Success,
    Mono,
    Removal,   // red diff row (Quick Fix preview)
    Addition,  // green diff row
};

struct ModalLine {
    std::string text;
    ModalLineStyle style = ModalLineStyle::Normal;
};

struct ModalButton {
    int id = 0;
    std::string label;
    bool primary = false;      // accent-filled
    bool cancel = false;       // Esc maps here
    bool defaultFocus = false; // explicit human choice; never implied for primary
};

struct ModalCardSpec {
    std::string title;
    std::vector<ModalLine> lines;
    std::vector<ModalButton> buttons;
    bool hasInput = false;
    std::string inputInitial;
    std::string inputPlaceholder;
    std::string footerHint;
    int inputMaxLength = 512;
    float width = 560.0f;
    // Hard cap protecting the UI thread from pathological long content.
    std::size_t maxLines = 400;
};

class ModalCard {
public:
    // Runs the card modally over `owner` and returns the pressed button id
    // (0 / cancelled when closed with Esc or the window close request).
    static int show(HWND owner, const ModalCardSpec& spec);
    // Optional: reuse the host window's font/theme/icon singletons.
    static void setVisuals(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);
    // Text left in the input field by the last card (empty when no input).
    static std::string lastInput();
};

}  // namespace npide::ui
