// SPDX-License-Identifier: MIT
// T2.3 / BR-73: window-free regression tests for the LSP diagnostics panel
// model (layout, scroll clamping and hit-testing). No HWND or D2D device is
// created, so this runs in the regular npide_test_ui binary.
#include "catch_amalgamated.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include "ui/LspPanel.hpp"

using namespace npide::ui;

namespace {

std::vector<LspPanelRowModel> MakeRows(std::size_t count) {
    std::vector<LspPanelRowModel> rows;
    rows.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        LspPanelRowModel row;
        row.languageToken = "lang" + std::to_string(index);
        row.stateText = index == 0 ? "就绪" : "失败";
        row.serverPath = "C:/tools/server" + std::to_string(index) + ".exe";
        row.detail = index == 0 ? "" : "未获执行信任";
        row.discovered = true;
        row.circuitOpen = index == 0;
        rows.push_back(std::move(row));
    }
    return rows;
}

}  // namespace

TEST_CASE("LspPanelModel lays the card out inside the editor area",
          "[ui][lsp][panel][model]") {
    LspPanelModel model;
    model.setRows(MakeRows(10));
    const RectF bounds = RectF::FromXYWH(0.0f, 40.0f, 1280.0f, 800.0f);
    model.layout(bounds);

    const RectF& card = model.cardRect();
    REQUIRE_FALSE(card.empty());
    CHECK(card.left >= bounds.left);
    CHECK(card.top >= bounds.top);
    CHECK(card.right <= bounds.right);
    CHECK(card.bottom <= bounds.bottom);
    CHECK_FALSE(model.viewportRect().empty());
    CHECK(model.viewportRect().top > card.top);
    CHECK(model.viewportRect().bottom < card.bottom);
    REQUIRE(model.rowRects().size() == 10);
    REQUIRE(model.pathRects().size() == 10);
    REQUIRE(model.restartRects().size() == 10);
    REQUIRE(model.resetRects().size() == 10);
    // Rows are stacked in order and do not overlap.
    for (std::size_t index = 1; index < model.rowRects().size(); ++index) {
        CHECK(model.rowRects()[index].top >= model.rowRects()[index - 1].bottom);
    }
    // Buttons stay inside their row.
    for (std::size_t index = 0; index < model.rowRects().size(); ++index) {
        CHECK(model.pathRects()[index].left >= model.rowRects()[index].left);
        CHECK(model.pathRects()[index].right <= model.rowRects()[index].right);
        CHECK(model.resetRects()[index].right <= model.rowRects()[index].right);
    }
}

TEST_CASE("LspPanelModel hit-tests buttons and clamps scrolling",
          "[ui][lsp][panel][model]") {
    LspPanelModel model;
    model.setRows(MakeRows(30));
    const RectF bounds = RectF::FromXYWH(0.0f, 40.0f, 900.0f, 560.0f);
    model.layout(bounds);
    REQUIRE(model.maxScroll() > 0.0f);
    CHECK(model.scroll() == 0.0f);

    int rowIndex = -1;
    CHECK(model.hitTest(model.refreshButtonRect().center(),
                        &rowIndex) == LspPanelAction::Refresh);
    CHECK(rowIndex == -1);
    CHECK(model.hitTest(model.closeButtonRect().center(), &rowIndex) == LspPanelAction::Close);

    // The first visible row's own buttons.
    REQUIRE(model.rowVisible(0));
    rowIndex = -1;
    CHECK(model.hitTest(model.pathRects()[0].center(), &rowIndex) ==
          LspPanelAction::SelectPath);
    CHECK(rowIndex == 0);
    rowIndex = -1;
    CHECK(model.hitTest(model.restartRects()[0].center(), &rowIndex) == LspPanelAction::Restart);
    CHECK(rowIndex == 0);
    rowIndex = -1;
    CHECK(model.hitTest(model.resetRects()[0].center(), &rowIndex) ==
          LspPanelAction::ResetCircuit);
    CHECK(rowIndex == 0);

    // Scroll down: the first row is clipped away, its buttons are no longer
    // hittable, and the clamp keeps the scroll within the content.
    model.scrollBy(10000.0f);
    CHECK(model.scroll() == model.maxScroll());
    CHECK_FALSE(model.rowVisible(0));
    CHECK(model.hitTest(model.pathRects()[0].center(), &rowIndex) == LspPanelAction::None);
    // A row near the end is visible and hittable.
    const std::size_t last = model.rows().size() - 1;
    REQUIRE(model.rowVisible(last));
    rowIndex = -1;
    CHECK(model.hitTest(model.restartRects()[last].center(), &rowIndex) ==
          LspPanelAction::Restart);
    CHECK(rowIndex == static_cast<int>(last));

    // Points outside the card are never consumed.
    CHECK(model.hitTest(PointF{bounds.left + 2.0f, bounds.top + 2.0f}, &rowIndex) ==
          LspPanelAction::None);
    CHECK(rowIndex == -1);

    // Scrolling back up re-enables the first row.
    model.scrollBy(-10000.0f);
    CHECK(model.scroll() == 0.0f);
    CHECK(model.rowVisible(0));
}

TEST_CASE("LspPanelModel survives tiny bounds and empty row lists",
          "[ui][lsp][panel][model]") {
    LspPanelModel model;
    const RectF tiny = RectF::FromXYWH(0.0f, 0.0f, 40.0f, 30.0f);
    model.layout(tiny);
    CHECK_FALSE(model.cardRect().empty());
    CHECK(model.rows().empty());
    CHECK(model.maxScroll() == 0.0f);
    int rowIndex = 0;
    CHECK(model.hitTest(model.cardRect().center(), &rowIndex) == LspPanelAction::None);
}
