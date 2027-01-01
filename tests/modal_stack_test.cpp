// ModalStack: the TUI's modal layer order and flags, in one place.

#include <catch2/catch_test_macros.hpp>

#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>

#include "minimal/testing/client/ftxui_harness.hpp"
#include "minimal/client/view/modal_reveal_gate.hpp"
#include "minimal/client/view/modal_stack.hpp"
#include "minimal/client/ui_policy.hpp"

using minimal::client::ModalId;
using minimal::client::ModalStack;

namespace {
ftxui::Component Label(const std::string& text) {
    return ftxui::Renderer([text] { return ftxui::text(text); });
}
}  // namespace

TEST_CASE("modal stack: AnyOpen reflects every flag", "[modal_stack]") {
    ModalStack stack;
    CHECK_FALSE(stack.AnyOpen());
    stack.Flag(ModalId::kQuitConfirm) = true;
    CHECK(stack.AnyOpen());
    CHECK(stack.Open(ModalId::kQuitConfirm));
    stack.Flag(ModalId::kQuitConfirm) = false;
    CHECK_FALSE(stack.AnyOpen());
}

TEST_CASE("modal stack: the permission prompt draws above everything else",
          "[modal_stack]") {
    ModalStack stack;
    stack.Set(ModalId::kPluginModal, Label("plugin-modal"));
    stack.Set(ModalId::kQuitConfirm, Label("quit-confirm"));
    stack.Set(ModalId::kPermission, Label("permission-prompt"));
    auto tree = stack.Build(Label("frame"));

    stack.Flag(ModalId::kPluginModal) = true;
    stack.Flag(ModalId::kPermission) = true;
    const auto frame = minimal::testing::RenderFrame(tree);
    // Modal() centers the topmost layer over the rest; the permission prompt
    // must be visible while the lower plugin modal is also flagged.
    CHECK(frame.find("permission-prompt") != std::string::npos);
    // Events route to the topmost open layer only.
    stack.Flag(ModalId::kPermission) = false;
    CHECK(minimal::testing::RenderFrame(tree).find("plugin-modal") != std::string::npos);
}

TEST_CASE("modal reveal gate: a modal waits for typing to settle, then stays shown",
          "[modal_stack][type_ahead]") {
    using Clock = minimal::client::ModalRevealGate::Clock;
    using minimal::client::kModalRevealSettle;
    minimal::client::ModalRevealGate gate;
    const auto t0 = Clock::now();
    std::string revealed_for;

    SECTION("nobody typing: shown at once") {
        CHECK_FALSE(gate.last_key().has_value());
        CHECK_FALSE(gate.HoldUntil(revealed_for, "r1", t0).has_value());
        CHECK(revealed_for == "r1");
    }

    SECTION("nobody typing, the clock near its epoch: shown at once") {
        // The last key was the clock's epoch: a process whose steady clock
        // started recently held its first modal though nobody typed.
        CHECK_FALSE(gate.HoldUntil(revealed_for, "r1", Clock::time_point{} + std::chrono::milliseconds(1)).has_value());
    }

    SECTION("typing: held until the keys stop, then shown for good") {
        gate.NoteKeystroke(t0);
        CHECK(gate.last_key() == std::optional<Clock::time_point>(t0));   // HostUi::LastKeyAt
        const auto hold = gate.HoldUntil(revealed_for, "r1", t0 + std::chrono::milliseconds(10));
        REQUIRE(hold.has_value());
        CHECK(*hold == t0 + kModalRevealSettle);
        CHECK(revealed_for.empty());

        gate.NoteKeystroke(t0 + std::chrono::milliseconds(500));   // still typing
        CHECK(gate.HoldUntil(revealed_for, "r1", t0 + kModalRevealSettle).has_value());

        const auto settled = t0 + std::chrono::milliseconds(500) + kModalRevealSettle;
        CHECK_FALSE(gate.HoldUntil(revealed_for, "r1", settled).has_value());
        // Keys into the shown modal are answers: it does not hide again.
        gate.NoteKeystroke(settled);
        CHECK_FALSE(gate.HoldUntil(revealed_for, "r1", settled).has_value());
        // A NEW request is held again.
        CHECK(gate.HoldUntil(revealed_for, "r2", settled).has_value());
    }
}
