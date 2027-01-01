// Regression tier for src/client/view/modal_host.{hpp,cpp}: the modal-layer
// hosts the TUI's swappable-child modals are built on (MakeModalHost:
// permission prompt, wire confirmation, pickers; MakePluginModalHost: plugin
// views).
//
// The bug this locks out: the first handlers captured the visibility flag BY
// VALUE, latching the startup `false` forever. The modal still rendered
// (ftxui's Modal() reads the flag through a pointer) but the handler gated
// every event on the stale copy -- a permission prompt no key could answer,
// a picker that could not be closed: the "UI froze" class. The decisive
// assertions here therefore flip the flag AFTER the component is built, the
// only ordering that catches latching.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "minimal/client/view/modal_host.hpp"
#include "minimal/testing/client/ftxui_harness.hpp"

#include <stdexcept>
#include <string>
#include <vector>

#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>

using minimal::client::MakeModalHost;
using minimal::testing::RenderFrame;
using minimal::testing::SendEvent;
using ftxui::Modal;

namespace {

// A child that records every event it is offered and always consumes it.
ftxui::Component MakeRecordingChild(std::vector<std::string>& seen) {
    using namespace ftxui;
    auto inner = Renderer([] { return text("modal body"); });
    return CatchEvent(inner, [&seen](const Event& event) {
        seen.push_back(event.input());   // raw bytes: unique per key
        return true;
    });
}

}  // namespace

TEST_CASE("MakeModalHost: events reach the child flipped on AFTER construction",
          "[modal_host][regression]") {
    auto child_slot = std::make_shared<ftxui::Component>();
    bool show = false;
    auto host = MakeModalHost(child_slot, show);

    std::vector<std::string> seen;
    *child_slot = MakeRecordingChild(seen);

    // The latching bug lived exactly here: show flips long after the
    // handler's captures were fixed in place.
    show = true;

    CHECK(SendEvent(host, ftxui::Event::Return));
    CHECK(SendEvent(host, ftxui::Event::Escape));
    REQUIRE(seen.size() == 2);
    CHECK(seen[0] == ftxui::Event::Return.input());
    CHECK(seen[1] == ftxui::Event::Escape.input());
}

TEST_CASE("MakeModalHost: hidden host swallows nothing and forwards nothing",
          "[modal_host]") {
    auto child_slot = std::make_shared<ftxui::Component>();
    bool show = false;
    auto host = MakeModalHost(child_slot, show);

    std::vector<std::string> seen;
    *child_slot = MakeRecordingChild(seen);

    CHECK_FALSE(SendEvent(host, ftxui::Event::Return));
    CHECK(seen.empty());
}

TEST_CASE("MakeModalHost: child slot swapped after construction is the one that runs",
          "[modal_host]") {
    auto child_slot = std::make_shared<ftxui::Component>();
    bool show = false;
    auto host = MakeModalHost(child_slot, show);

    std::vector<std::string> seen;
    *child_slot = MakeRecordingChild(seen);
    show = true;

    // Rebuild the inner modal in place, the way a new request_id does.
    std::vector<std::string> second_seen;
    *child_slot = MakeRecordingChild(second_seen);

    CHECK(SendEvent(host, ftxui::Event::ArrowDown));
    REQUIRE(second_seen.size() == 1);
    CHECK(seen.empty());
}

TEST_CASE("MakeModalHost: reachable through ftxui::Modal(), the actual call site",
          "[modal_host][regression]") {
    // RunTui never calls host->OnEvent() directly -- it hands the host to
    // ftxui::Modal(), which routes keyboard events through a Container::Tab
    // gated on Focused(). A host built from a bare Renderer (the shape this
    // file had before) never registers its swapped-in child as a real ftxui
    // child, so Focusable()/ActiveChild() see nothing, Focused() comes back
    // false the instant the modal opens, and the Container silently drops
    // every keystroke -- Escape included, no key can close it. Only a test
    // that goes through Modal() the way app.cpp does can catch that; SendEvent
    // straight on the host (the other cases here) bypasses the gate entirely
    // and stays green even when this is broken.
    auto child_slot = std::make_shared<ftxui::Component>();
    bool show = false;
    auto host = MakeModalHost(child_slot, show);

    auto main = ftxui::Renderer([] { return ftxui::text("main"); });
    auto modal = Modal(main, host, &show);

    std::vector<std::string> seen;
    *child_slot = MakeRecordingChild(seen);
    show = true;

    CHECK(SendEvent(modal, ftxui::Event::Escape));
    REQUIRE(seen.size() == 1);
    CHECK(seen[0] == ftxui::Event::Escape.input());
}

TEST_CASE("MakeModalHost: render mirrors the child slot", "[modal_host]") {
    auto child_slot = std::make_shared<ftxui::Component>();
    bool show = false;
    auto host = MakeModalHost(child_slot, show);

    // Empty slot renders nothing (no stray text for Modal() to stack).
    CHECK(RenderFrame(host).find("modal body") == std::string::npos);

    std::vector<std::string> seen;
    *child_slot = MakeRecordingChild(seen);
    CHECK_THAT(RenderFrame(host), Catch::Matchers::ContainsSubstring("modal body"));
}

TEST_CASE("MakePluginModalHost: keys reach the plugin through ftxui::Modal()",
          "[modal_host][regression]") {
    // The /mcp freeze: the plugin layer was a plain Renderer+CatchEvent, so
    // once it opened Modal()'s Container saw nothing focusable and dropped
    // every key -- the filter, Escape, even ctrl+q.
    auto child_slot = std::make_shared<ftxui::Component>();
    bool show = false;
    int closes = 0;
    auto host = minimal::client::MakePluginModalHost(child_slot, show, [&] {
        ++closes;
        show = false;
    });
    auto main = ftxui::Renderer([] { return ftxui::text("main"); });
    auto modal = Modal(main, host, &show);

    std::vector<std::string> seen;
    *child_slot = MakeRecordingChild(seen);
    show = true;

    CHECK(SendEvent(modal, ftxui::Event::Character("a")));
    REQUIRE(seen == std::vector<std::string>{"a"});

    // Escape is the host's: it closes, and the plugin never sees it.
    CHECK(SendEvent(modal, ftxui::Event::Escape));
    CHECK(closes == 1);
    CHECK_FALSE(show);
    CHECK(seen.size() == 1);
}

TEST_CASE("MakePluginModalHost: a throwing plugin is contained", "[modal_host]") {
    auto child_slot = std::make_shared<ftxui::Component>();
    bool show = true;
    auto host = minimal::client::MakePluginModalHost(child_slot, show, [] {});
    *child_slot = ftxui::CatchEvent(
        ftxui::Renderer([]() -> ftxui::Element { throw std::runtime_error("render"); }),
        [](const ftxui::Event&) -> bool { throw std::runtime_error("event"); });

    CHECK(SendEvent(host, ftxui::Event::Character("x")));   // consumed, not fatal
    CHECK(RenderFrame(host).find("render") == std::string::npos);
}

TEST_CASE("MakePluginModalHost: a view whose render threw is not drawn again",
          "[modal_host]") {
    // It was asked every frame, and drew FTXUI's "Not implemented component"
    // (its re-entry latch stays set after a throw).
    auto child_slot = std::make_shared<ftxui::Component>();
    bool show = true;
    int closes = 0;
    auto host = minimal::client::MakePluginModalHost(child_slot, show, [&] { ++closes; });
    int renders = 0;
    *child_slot = ftxui::Renderer([&]() -> ftxui::Element {
        ++renders;
        throw std::runtime_error("render");
    });
    std::string frame;
    for (int i = 0; i < 10; ++i) frame = RenderFrame(host);
    CHECK(renders == 1);
    CHECK(frame.find("cannot draw") != std::string::npos);
    CHECK(frame.find("Not implemented") == std::string::npos);
    // It takes no key it is not seen acting on; Escape closes it, as said.
    CHECK(SendEvent(host, ftxui::Event::Character("x")));
    CHECK(closes == 0);
    CHECK(SendEvent(host, ftxui::Event::Escape));
    CHECK(closes == 1);

    // Another view in the slot is asked afresh.
    *child_slot = ftxui::Renderer([] { return ftxui::text("fresh"); });
    CHECK(RenderFrame(host).find("fresh") != std::string::npos);
}

TEST_CASE("MakePluginModalHost: a WantsEscape that throws is contained; Escape still closes",
          "[modal_host]") {
    struct Claiming final : ftxui::ComponentBase, minimal::client::EscapeAware {
        bool WantsEscape() const override { throw std::runtime_error("wants"); }
    };
    auto child_slot = std::make_shared<ftxui::Component>();
    bool show = true;
    int closes = 0;
    auto host = minimal::client::MakePluginModalHost(child_slot, show, [&] { ++closes; });
    *child_slot = ftxui::Make<Claiming>();
    CHECK_NOTHROW(SendEvent(host, ftxui::Event::Escape));
    CHECK(closes == 1);
}

TEST_CASE("MakeFailClosedModal: a prompt that throws answers no once, and the TUI lives",
          "[modal_host]") {
    // A permission, confirmation or plugin prompt modal is a plugin's
    // component; only its Make() was contained. A throw from its render or
    // event handling escaped MakeModalHost into the ftxui loop and ended the
    // TUI, against the documented "a throw answers deny".
    int faults = 0;
    auto child_slot = std::make_shared<ftxui::Component>();
    bool show = true;
    auto host = MakeModalHost(child_slot, show);
    *child_slot = minimal::client::MakeFailClosedModal(
        ftxui::CatchEvent(ftxui::Renderer([] { return ftxui::text("question"); }),
                          [](const ftxui::Event&) -> bool { throw std::runtime_error("event"); }),
        [&faults] { ++faults; });
    REQUIRE(*child_slot != nullptr);
    CHECK_THAT(RenderFrame(host), Catch::Matchers::ContainsSubstring("question"));

    CHECK_NOTHROW(SendEvent(host, ftxui::Event::Character("y")));
    CHECK(faults == 1);
    // Faulted: nothing drawn, nothing more answered.
    CHECK(RenderFrame(host).find("question") == std::string::npos);
    CHECK_NOTHROW(SendEvent(host, ftxui::Event::Character("y")));
    CHECK(faults == 1);

    int render_faults = 0;
    auto throws_on_render = minimal::client::MakeFailClosedModal(
        ftxui::Renderer([]() -> ftxui::Element { throw std::runtime_error("render"); }),
        [&render_faults] { ++render_faults; });
    CHECK_NOTHROW(RenderFrame(throws_on_render));
    CHECK(render_faults == 1);

    CHECK(minimal::client::MakeFailClosedModal(nullptr, [] {}) == nullptr);
}

TEST_CASE("a modal's border does not join a line drawn under it", "[modal_host]") {
    // The chat's divider ran into the export and permission modals'
    // borders: ftxui merged the two lines, drawing "┤ ... ├".
    using namespace ftxui;
    bool show = true;
    auto child = std::make_shared<Component>(
        Renderer([] { return text("modal body") | border; }));
    auto host = MakeModalHost(child, show);
    auto base = Renderer([] {
        return vbox({filler(), separator(), filler()});
    });
    const auto frame = RenderFrame(Modal(base, host, &show), 40, 5);
    CHECK(frame.find("modal body") != std::string::npos);
    CHECK(frame.find("┤") == std::string::npos);
    CHECK(frame.find("├") == std::string::npos);

    // Drawn without the host, the same layout does merge: the case above
    // is the one that broke.
    auto bare = Renderer([] { return text("modal body") | border; });
    const auto merged = RenderFrame(Modal(base, bare, &show), 40, 5);
    CHECK(merged.find("┤") != std::string::npos);

    // The modal's own separator still meets its sides (the pickers draw
    // rows that way).
    auto ruled = std::make_shared<Component>(Renderer(
        [] { return window(text("pick"), vbox({text("a"), separator(), text("b")})); }));
    auto ruled_host = MakeModalHost(ruled, show);
    const auto inside = RenderFrame(Modal(Renderer([] { return text(""); }), ruled_host, &show), 40, 7);
    INFO(inside);
    CHECK(inside.find("├") != std::string::npos);
    CHECK(inside.find("┤") != std::string::npos);
}
