// SPDX-License-Identifier: MIT
// v1.1.1 T3.2 (RAC-29 / FUNC-R5-03) regression: the DirectComposition decision
// helper must give NPIDE_RENDERER priority over the experimentalMica setting.
//
// PENDING (blocked on src): MainWindow::ShouldRequestComposition is currently
// declared in the *private* section of src/ui/MainWindow.hpp even though the
// comment says "public for unit tests". This file is kept as .cpp.pending until
// ui-app moves the declaration; renaming it to .cpp enables the case (the
// test/ui glob only compiles *.cpp).
#include "catch_amalgamated.hpp"
#include "ui/MainWindow.hpp"

TEST_CASE("MainWindow::ShouldRequestComposition honors env override priority",
          "[ui][composition][v111]") {
    using npide::ui::MainWindow;

    // No environment override: the experimental Mica setting decides.
    CHECK(MainWindow::ShouldRequestComposition(true, nullptr));
    CHECK_FALSE(MainWindow::ShouldRequestComposition(false, nullptr));
    // ... including an explicitly empty override.
    CHECK(MainWindow::ShouldRequestComposition(true, L""));
    CHECK_FALSE(MainWindow::ShouldRequestComposition(false, L""));

    // NPIDE_RENDERER override wins in both directions.
    CHECK(MainWindow::ShouldRequestComposition(false, L"composition"));
    CHECK_FALSE(MainWindow::ShouldRequestComposition(true, L"hwnd"));

    // Environment values are case-insensitive (Win32 convention).
    CHECK(MainWindow::ShouldRequestComposition(false, L"COMPOSITION"));
    CHECK(MainWindow::ShouldRequestComposition(false, L"Composition"));
    CHECK_FALSE(MainWindow::ShouldRequestComposition(true, L"HWND"));
    CHECK_FALSE(MainWindow::ShouldRequestComposition(true, L"Hwnd"));

    // Unknown override values fall back to the setting instead of disabling it.
    CHECK(MainWindow::ShouldRequestComposition(true, L"auto"));
    CHECK_FALSE(MainWindow::ShouldRequestComposition(false, L"auto"));
}
