// SPDX-License-Identifier: MIT
// v1.3.0 T2.5 (XREF-R8-01 / BR-64 / RAC-57): head-less regression for the three
// shared pure helpers behind the fix:
//   * ScanSignatureContext(): innermost unclosed '(' + top-level ',' count, so
//     typing ',' advances activeParameter (comma / nested call / string cases);
//   * IsMemberAccessContext(): `.` / `::` / C-C++-Rust `->` detection;
//   * NavigationHistoryPush/Back/Forward: exact A -> B -> C round trips, first
//     Alt+Left reacts, forward branch truncation and the 100-entry cap.
#include <windows.h>

#include <string>
#include <utility>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/Types.hpp"
#include "ui/EditorViewport.hpp"

namespace {

using npide::Position;
using npide::Size;
using npide::ui::IsMemberAccessContext;
using npide::ui::NavigationHistoryBack;
using npide::ui::NavigationHistoryForward;
using npide::ui::NavigationHistoryPush;
using npide::ui::ScanSignatureContext;
using npide::ui::SignatureScan;

std::string CalleeOf(const SignatureScan& scan, std::string_view text) {
    if (!scan.found) return {};
    return std::string(text.substr(scan.calleeStart, scan.calleeEnd - scan.calleeStart));
}

using History = std::vector<std::pair<std::string, Position>>;

}  // namespace

TEST_CASE("Signature scan finds the innermost unclosed call after a comma",
          "[ui][xref][signature][v130]") {
    {
        const std::string text = "foo(a,";
        const SignatureScan scan = ScanSignatureContext(text, text.size());
        REQUIRE(scan.found);
        CHECK(CalleeOf(scan, text) == "foo");
        CHECK(scan.openParen == 3);
        CHECK(scan.activeParameter == 1);
    }
    {
        const std::string text = "foo(a, b";
        const SignatureScan scan = ScanSignatureContext(text, text.size());
        REQUIRE(scan.found);
        CHECK(scan.activeParameter == 1);
    }
    {
        const std::string text = "foo(a, b, ";
        const SignatureScan scan = ScanSignatureContext(text, text.size());
        REQUIRE(scan.found);
        CHECK(scan.activeParameter == 2);
    }
    {
        // Right after the opening parenthesis the first parameter is active.
        const std::string text = "foo(";
        const SignatureScan scan = ScanSignatureContext(text, text.size());
        REQUIRE(scan.found);
        CHECK(scan.activeParameter == 0);
    }
    {
        // Nested call: the innermost unclosed '(' wins.
        const std::string text = "g(f(x, ";
        const SignatureScan scan = ScanSignatureContext(text, text.size());
        REQUIRE(scan.found);
        CHECK(CalleeOf(scan, text) == "f");
        CHECK(scan.activeParameter == 1);
    }
    {
        // Nested call already closed: the outer frame and its comma count win.
        const std::string text = "g(f(x, y), z";
        const SignatureScan scan = ScanSignatureContext(text, text.size());
        REQUIRE(scan.found);
        CHECK(CalleeOf(scan, text) == "g");
        CHECK(scan.activeParameter == 1);
    }
    {
        // Variadic middle argument keeps counting.
        const std::string text = "g(f(x, y), z, ";
        const SignatureScan scan = ScanSignatureContext(text, text.size());
        REQUIRE(scan.found);
        CHECK(scan.activeParameter == 2);
    }
    {
        // A comma inside a string literal must not advance the parameter.
        const std::string text = "foo(\"a,b\", ";
        const SignatureScan scan = ScanSignatureContext(text, text.size());
        REQUIRE(scan.found);
        CHECK(scan.activeParameter == 1);
    }
    {
        // ...and a comma inside a block comment neither.
        const std::string text = "foo(/*,*/a, ";
        const SignatureScan scan = ScanSignatureContext(text, text.size());
        REQUIRE(scan.found);
        CHECK(scan.activeParameter == 1);
    }
    {
        // Member call: the callee is still the last identifier before '('.
        const std::string text = "obj.method(a, b";
        const SignatureScan scan = ScanSignatureContext(text, text.size());
        REQUIRE(scan.found);
        CHECK(CalleeOf(scan, text) == "method");
        CHECK(scan.activeParameter == 1);
    }
    {
        // Multi-line call.
        const std::string text = "foo(\n  a,\n  b";
        const SignatureScan scan = ScanSignatureContext(text, text.size());
        REQUIRE(scan.found);
        CHECK(scan.activeParameter == 1);
    }
}

TEST_CASE("Signature scan ignores text that is not inside a call",
          "[ui][xref][signature][v130]") {
    const std::string closedCall = "foo(a)";
    CHECK_FALSE(ScanSignatureContext(closedCall, closedCall.size()).found);
    const std::string noCall = "int x = 42;";
    CHECK_FALSE(ScanSignatureContext(noCall, noCall.size()).found);
    const std::string beforeOpen = "foo";
    CHECK_FALSE(ScanSignatureContext(beforeOpen, beforeOpen.size()).found);
    CHECK_FALSE(ScanSignatureContext("", 0).found);
    CHECK_FALSE(ScanSignatureContext("(", 0).found);  // caret at offset 0
}

TEST_CASE("Member-access context recognises '.', '::' and '->'",
          "[ui][xref][member][v130]") {
    CHECK(IsMemberAccessContext("ptr->", 5));
    CHECK(IsMemberAccessContext("obj.method.", 11));
    CHECK(IsMemberAccessContext("Ns::", 4));
    CHECK(IsMemberAccessContext("a->b->", 6));
    CHECK_FALSE(IsMemberAccessContext("value", 5));
    CHECK_FALSE(IsMemberAccessContext("a - >", 5));  // spaced operator is not access
    CHECK_FALSE(IsMemberAccessContext("x", 0));
    CHECK_FALSE(IsMemberAccessContext("x", 9));  // past end of text
    CHECK_FALSE(IsMemberAccessContext("", 0));
}

TEST_CASE("Navigation history round-trips A -> B -> C with a reacting first press",
          "[ui][xref][navigation][v130]") {
    History history;
    std::size_t index = 0;
    const Position a{1, 0};
    const Position b{10, 2};
    const Position c{20, 4};

    // Jump A -> B: the host pushes the source before and the destination after.
    CHECK(NavigationHistoryPush(history, index, "a.cpp", a));
    CHECK_FALSE(NavigationHistoryPush(history, index, "a.cpp", a));  // duplicate
    CHECK(NavigationHistoryPush(history, index, "b.cpp", b));
    REQUIRE(history.size() == 2);
    CHECK(index == 1);

    // The first Alt+Left must react (this was blocked by the old `index == 0`).
    auto back = NavigationHistoryBack(history, index);
    REQUIRE(back.has_value());
    CHECK(back->first == "a.cpp");
    CHECK(back->second == a);
    CHECK(index == 0);
    CHECK_FALSE(NavigationHistoryBack(history, index).has_value());

    // Alt+Right returns to the exact destination.
    auto forward = NavigationHistoryForward(history, index);
    REQUIRE(forward.has_value());
    CHECK(forward->first == "b.cpp");
    CHECK(forward->second == b);
    CHECK(index == 1);
    CHECK_FALSE(NavigationHistoryForward(history, index).has_value());

    // Jump B -> C (same double-entry pattern).
    CHECK_FALSE(NavigationHistoryPush(history, index, "b.cpp", b));  // source == current
    CHECK(NavigationHistoryPush(history, index, "c.cpp", c));
    REQUIRE(history.size() == 3);
    CHECK(index == 2);

    // Back: C -> B -> A, never skipping B.
    back = NavigationHistoryBack(history, index);
    REQUIRE(back.has_value());
    CHECK(back->first == "b.cpp");
    CHECK(back->second == b);
    back = NavigationHistoryBack(history, index);
    REQUIRE(back.has_value());
    CHECK(back->first == "a.cpp");
    CHECK(index == 0);
    // Forward: A -> B -> C, C is not lost.
    forward = NavigationHistoryForward(history, index);
    REQUIRE(forward.has_value());
    CHECK(forward->first == "b.cpp");
    forward = NavigationHistoryForward(history, index);
    REQUIRE(forward.has_value());
    CHECK(forward->first == "c.cpp");
    CHECK(index == 2);

    // A new jump from the middle truncates the forward branch.
    REQUIRE(NavigationHistoryBack(history, index).has_value());  // index 1 == B
    CHECK(index == 1);
    CHECK(NavigationHistoryPush(history, index, "d.cpp", Position{30, 6}));
    REQUIRE(history.size() == 3);
    CHECK(history[2].first == "d.cpp");
    CHECK(index == 2);
    CHECK_FALSE(NavigationHistoryForward(history, index).has_value());
}

TEST_CASE("Navigation history caps its size and keeps the newest entries",
          "[ui][xref][navigation][v130]") {
    History history;
    std::size_t index = 0;
    for (int i = 0; i < 120; ++i) {
        NavigationHistoryPush(history, index, "f" + std::to_string(i) + ".cpp",
                              Position{static_cast<Size>(i), 0});
    }
    CHECK(history.size() == 100);
    CHECK(index == 99);
    CHECK(history.back().first == "f119.cpp");
}
