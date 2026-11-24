// SPDX-License-Identifier: MIT
// v1.1.1 T3.2 (RAC-28 / VULN-R5-01 / SR-12) regression: WM_DPICHANGED must be
// translated into a real DPI value plus REAL client pixel dimensions.
//
// The v1.1.0 bug treated the normalised scale (1.5/2.0) as the DPI and the
// suggested-RECT pointer bits as width/height, which could shrink the render
// target to ~1.5% or request a gigantic allocation (CWE-704 / CWE-400).
#include <windows.h>

#include "catch_amalgamated.hpp"
#include "ui/DpiGeometry.hpp"
#include "ui_interaction_support.hpp"

namespace {

using npide::ui::DpiChangedArgs;
using npide::ui::ResolveDpiChanged;
using namespace npide::ui::test;  // NOLINT(google-build-using-namespace) - test-local helpers

RECT ClientRectOf(HWND window) {
    RECT client{};
    ::GetClientRect(window, &client);
    return client;
}

}  // namespace

TEST_CASE("ResolveDpiChanged resolves DPI and real client pixels", "[ui][dpi][v111]") {
    HiddenOwnerWindow owner;
    REQUIRE(owner.valid());

    // ---- 150% (144 DPI) with a stack suggested rect ----------------------
    RECT suggested150{0, 0, 640, 480};
    const LPARAM rectParam150 = reinterpret_cast<LPARAM>(&suggested150);
    const DpiChangedArgs at150 = ResolveDpiChanged(owner.hwnd(), MAKEWPARAM(144, 144),
                                                   rectParam150);
    INFO("dpi=" << at150.dpi << " width=" << at150.width << " height=" << at150.height);
    CHECK(at150.dpi == Catch::Approx(144.0f));
    CHECK(at150.dpi != Catch::Approx(1.5f));

    // Real client pixels after the helper applied the suggested resize: > 0 and
    // far below anything a pointer-bit truncation could produce.
    REQUIRE(at150.width > 0u);
    REQUIRE(at150.width < 10000u);
    REQUIRE(at150.height > 0u);
    REQUIRE(at150.height < 10000u);
    const RECT client150 = ClientRectOf(owner.hwnd());
    CHECK(static_cast<int>(at150.width) == client150.right);
    CHECK(static_cast<int>(at150.height) == client150.bottom);
    // The suggested window is 640x480 physical pixels, so the client area can
    // never exceed it (it is smaller by the frame, never bigger).
    CHECK(at150.width <= 640u);
    CHECK(at150.height <= 480u);

    // ---- 200% (192 DPI) -------------------------------------------------
    RECT suggested200{0, 0, 1280, 960};
    const DpiChangedArgs at200 = ResolveDpiChanged(
        owner.hwnd(), MAKEWPARAM(192, 192), reinterpret_cast<LPARAM>(&suggested200));
    INFO("dpi=" << at200.dpi << " width=" << at200.width << " height=" << at200.height);
    CHECK(at200.dpi == Catch::Approx(192.0f));
    CHECK(at200.dpi != Catch::Approx(2.0f));
    REQUIRE(at200.width > 0u);
    REQUIRE(at200.width < 10000u);
    REQUIRE(at200.height > 0u);
    REQUIRE(at200.height < 10000u);
    const RECT client200 = ClientRectOf(owner.hwnd());
    CHECK(static_cast<int>(at200.width) == client200.right);
    CHECK(static_cast<int>(at200.height) == client200.bottom);
    CHECK(at200.width <= 1280u);
    CHECK(at200.height <= 960u);

    // ---- dpi == 0 falls back to GetDpiForWindow --------------------------
    RECT suggestedFallback{0, 0, 320, 240};
    const UINT windowDpi = ::GetDpiForWindow(owner.hwnd());
    const DpiChangedArgs fallback = ResolveDpiChanged(
        owner.hwnd(), MAKEWPARAM(0, 0), reinterpret_cast<LPARAM>(&suggestedFallback));
    const float expectedFallbackDpi = static_cast<float>(windowDpi == 0 ? 96u : windowDpi);
    INFO("fallback dpi=" << fallback.dpi << " expected=" << expectedFallbackDpi);
    CHECK(fallback.dpi == Catch::Approx(expectedFallbackDpi));
    REQUIRE(fallback.width > 0u);
    REQUIRE(fallback.width < 10000u);
    REQUIRE(fallback.height > 0u);
    REQUIRE(fallback.height < 10000u);

    // ---- null hwnd: no resize, safe 1x1 fallback ------------------------
    const DpiChangedArgs nullWindow =
        ResolveDpiChanged(nullptr, MAKEWPARAM(144, 144), rectParam150);
    CHECK(nullWindow.dpi == Catch::Approx(144.0f));
    CHECK(nullWindow.width == 1u);
    CHECK(nullWindow.height == 1u);

    // Pointer bits supplied as lParam (bogus pointer) must never become sizes.
    const DpiChangedArgs bogusPointer = ResolveDpiChanged(
        nullptr, MAKEWPARAM(144, 144), static_cast<LPARAM>(0x7FFF0000));
    CHECK(bogusPointer.dpi == Catch::Approx(144.0f));
    CHECK(bogusPointer.width == 1u);
    CHECK(bogusPointer.height == 1u);
}
