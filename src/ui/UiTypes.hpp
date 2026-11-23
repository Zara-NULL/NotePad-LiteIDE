// SPDX-License-Identifier: MIT
// Shared UI value types: device-independent geometry (DIPs), colors and small
// hit-testing helpers. All UI layout math happens in DIPs; the D2D render
// target is configured with the monitor DPI so pixels scale automatically.
#pragma once

#include <windows.h>

#include <d2d1.h>
#include <dwrite.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

namespace npide::ui {

struct PointF {
    float x = 0.0f;
    float y = 0.0f;
};

inline PointF operator+(const PointF& a, const PointF& b) { return {a.x + b.x, a.y + b.y}; }
inline PointF operator-(const PointF& a, const PointF& b) { return {a.x - b.x, a.y - b.y}; }

// IMPORTANT: RectF is an {left, top, right, bottom} rectangle, NOT
// {x, y, width, height}. Always prefer one of the named factories below when
// constructing a rectangle from mixed semantics; a bare `RectF{a, b, c, d}`
// aggregate initialiser silently accepts width/height in the last two slots and
// produces a negative-height rectangle (UI-NEW-01 regression class).
struct RectF {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    static RectF FromSize(float width, float height) { return {0.0f, 0.0f, width, height}; }
    // Explicit left/top/right/bottom factory: documents the field order and
    // makes accidental width/height arguments obvious at the call site.
    static RectF FromLTRB(float left, float top, float right, float bottom) {
        return {left, top, right, bottom};
    }
    static RectF FromXYWH(float x, float y, float w, float h) { return {x, y, x + w, y + h}; }

    float width() const { return right - left; }
    float height() const { return bottom - top; }
    bool empty() const { return right <= left || bottom <= top; }
    PointF topLeft() const { return {left, top}; }
    PointF center() const { return {(left + right) * 0.5f, (top + bottom) * 0.5f}; }
    bool contains(PointF p) const {
        return p.x >= left && p.x < right && p.y >= top && p.y < bottom;
    }
    RectF offset(float dx, float dy) const { return {left + dx, top + dy, right + dx, bottom + dy}; }
    RectF inset(float amount) const {
        return {left + amount, top + amount, right - amount, bottom - amount};
    }
    RectF inset(float dl, float dt, float dr, float db) const {
        return {left + dl, top + dt, right - dr, bottom - db};
    }
    RectF inset(float horizontal, float vertical) const {
        return {left + horizontal, top + vertical, right - horizontal, bottom - vertical};
    }
    RectF intersect(const RectF& other) const {
        RectF r{std::max(left, other.left), std::max(top, other.top),
                std::min(right, other.right), std::min(bottom, other.bottom)};
        if (r.right < r.left) r.right = r.left;
        if (r.bottom < r.top) r.bottom = r.top;
        return r;
    }
    bool intersects(const RectF& other) const {
        return left < other.right && other.left < right && top < other.bottom && other.top < bottom;
    }
    bool operator==(const RectF&) const = default;
};

inline D2D1_RECT_F ToD2D(const RectF& r) {
    return D2D1::RectF(r.left, r.top, r.right, r.bottom);
}
inline D2D1_POINT_2F ToD2D(const PointF& p) { return D2D1::Point2F(p.x, p.y); }
inline RectF FromD2D(const D2D1_RECT_F& r) { return {r.left, r.top, r.right, r.bottom}; }

// 0xRRGGBB plus alpha.
inline D2D1_COLOR_F ColorHex(std::uint32_t rgb, float alpha = 1.0f) {
    return D2D1::ColorF(rgb, alpha);
}

inline D2D1_COLOR_F ColorRGBA(std::uint32_t rgba) {
    const float a = static_cast<float>((rgba >> 24) & 0xFFu) / 255.0f;
    const float r = static_cast<float>((rgba >> 16) & 0xFFu) / 255.0f;
    const float g = static_cast<float>((rgba >> 8) & 0xFFu) / 255.0f;
    const float b = static_cast<float>(rgba & 0xFFu) / 255.0f;
    return D2D1::ColorF(r, g, b, a);
}

inline D2D1_COLOR_F WithAlpha(D2D1_COLOR_F color, float alpha) {
    color.a = alpha;
    return color;
}

inline D2D1_COLOR_F MixColor(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t,
                        a.a + (b.a - a.a) * t);
}

inline std::uint32_t ColorKey(D2D1_COLOR_F color) {
    const auto toByte = [](float v) -> std::uint32_t {
        const float clamped = std::clamp(v, 0.0f, 1.0f);
        return static_cast<std::uint32_t>(clamped * 255.0f + 0.5f);
    };
    return (toByte(color.a) << 24) | (toByte(color.r) << 16) | (toByte(color.g) << 8) |
           toByte(color.b);
}

// Colors parsed from "#RRGGBB" / "#AARRGGBB". Returns `fallback` on failure.
D2D1_COLOR_F ParseColor(std::string_view text, D2D1_COLOR_F fallback);

enum class MouseButton : std::uint8_t { Left = 0, Middle = 1, Right = 2 };

// Cursor shapes used by the window chrome / editor.
enum class CursorShape : std::uint8_t {
    Arrow = 0,
    Text,
    Hand,
    SizeWE,
    SizeNS,
    SizeNWSE,
    SizeNESW,
};

struct HitRegion {
    RectF rect;
    int id = 0;
    intptr_t data = 0;
};

}  // namespace npide::ui
