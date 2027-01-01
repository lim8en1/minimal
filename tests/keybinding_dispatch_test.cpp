// Pure-logic tier for the TUI's global-keybinding tab-set computations
// (src/client/keybinding_dispatch.{hpp,cpp}). No AppState, no FTXUI, no
// server -- these are (tabs, ...) -> result functions over the same value
// type app.cpp already snapshots every frame (AppState::TabSnapshot), which
// is the whole point of the extraction: RunTui itself has no test surface,
// but the index/scan math it dispatches through does now.
//
// Two of these cases are regression tests for real bugs: NextAttentionTab
// used to scan from a fixed index instead of the focused tab (it could jump
// backwards, or land back on the tab that was Waiting -- a visible no-op
// exactly when Waiting is the reason someone pressed the key).

#include <algorithm>
#include <memory>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>
#include <ftxui/dom/elements.hpp>

#include "minimal/client/keybinding_dispatch.hpp"
#include "minimal/client/keybindings.hpp"
#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/state.hpp"
#include "minimal/client/view/tab_activity.hpp"

using minimal::client::AnyWorkInFlight;
using minimal::client::AppState;
using minimal::client::CloseAsk;
using minimal::client::CloseAskFor;
using minimal::client::ClosePluginModal;
using minimal::client::CyclePanelFocus;
using minimal::client::FocusPanelOnClose;
using minimal::client::FocusPanelOnOpen;
using minimal::client::NeedsAttention;
using minimal::client::Keybindings;
using minimal::client::MemberRow;
using minimal::client::MemberState;
using minimal::client::NextMemberWhere;
using minimal::client::NextTab;
using minimal::client::ResolvedKeymap;
using minimal::client::SessionStateKind;
using minimal::client::TabBusyForInterrupt;
using minimal::client::UnitKind;

namespace {

AppState::TabSnapshot Tab(std::string id, SessionStateKind state = SessionStateKind::Idle,
                          bool turn_in_flight = false) {
    AppState::TabSnapshot tab;
    // The dispatch functions key on the TAB id (the UI's handle, valid for
    // sessionless tabs too), not the session id.
    tab.tab_id = std::move(id);
    tab.state = state;
    tab.turn_in_flight = turn_in_flight;
    return tab;
}

MemberRow Member(std::string id, std::string launched_by = "",
                 MemberState state = MemberState::kIdle, bool failed = false) {
    MemberRow row;
    row.session_id = std::move(id);
    row.launched_by = std::move(launched_by);
    row.state = state;
    row.failed = failed;
    return row;
}

// A tab showing `shown` of a unit made of `members`.
AppState::TabSnapshot UnitTab(std::string id, std::vector<MemberRow> members, std::string shown) {
    AppState::TabSnapshot tab = Tab(std::move(id));
    tab.members = std::move(members);
    tab.session_id = std::move(shown);
    return tab;
}

}  // namespace

TEST_CASE("NextTab cycles every tab and wraps; from nothing it starts at an edge",
          "[keybinding_dispatch]") {
    const std::vector<AppState::TabSnapshot> tabs = {Tab("a"), Tab("b"), Tab("c")};
    CHECK(NextTab(tabs, "a", /*forward=*/true) == "b");
    CHECK(NextTab(tabs, "c", /*forward=*/true) == "a");    // wraps
    CHECK(NextTab(tabs, "a", /*forward=*/false) == "c");   // wraps back
    CHECK(NextTab(tabs, "", /*forward=*/true) == "a");
    CHECK(NextTab(tabs, "gone", /*forward=*/false) == "c");
    CHECK(NextTab({}, "", true).empty());
}

TEST_CASE("NextMemberWhere starts scanning AFTER the shown member, across units",
          "[keybinding_dispatch][regression]") {
    // The attention jump's old bug, kept fixed for members: the scan must
    // start just after where the user is, never at a fixed index, and cross
    // into the next tab's unit.
    // jump.attention's own predicate: waiting, or raised by a plugin.
    const auto waiting = [](const MemberRow& row) { return NeedsAttention(row); };
    const std::vector<AppState::TabSnapshot> tabs = {
        UnitTab("t1",
                {Member("r1"), Member("a", "r1", MemberState::kWaiting), Member("b", "r1"),
                 Member("c", "r1", MemberState::kWaiting)},
                "b"),
        UnitTab("t2", {Member("r2"), Member("d", "r2", MemberState::kWaiting)}, "r2"),
    };
    // Showing b: c is next in this unit (not a, which is behind).
    auto next = NextMemberWhere(tabs, "t1", waiting);
    REQUIRE(next);
    CHECK(next->tab_id == "t1");
    CHECK(next->session_id == "c");
    // From the second tab's root: its own d, then around to t1's a.
    next = NextMemberWhere(tabs, "t2", waiting);
    REQUIRE(next);
    CHECK(next->session_id == "d");
    auto at_d = tabs;
    at_d[1].session_id = "d";
    next = NextMemberWhere(at_d, "t2", waiting);
    REQUIRE(next);
    CHECK(next->tab_id == "t1");
    CHECK(next->session_id == "a");
}

TEST_CASE("NextMemberWhere: a plugin's raise is attention as a waiting member is",
          "[keybinding_dispatch]") {
    auto raised = Member("p", "r1");
    raised.raised = true;
    const std::vector<AppState::TabSnapshot> tabs = {UnitTab("t1", {Member("r1"), raised}, "r1")};
    const auto next = NextMemberWhere(
        tabs, "t1", [](const MemberRow& row) { return NeedsAttention(row); });
    REQUIRE(next);
    CHECK(next->session_id == "p");
}

TEST_CASE("a member's plugin raise reaches the views listing the unit", "[keybinding_dispatch]") {
    // TabActivity::attention said a tab had one; no UnitMember said which.
    auto raised = Member("p", "r1");
    raised.raised = true;
    CHECK(minimal::client::UnitMemberOf(raised).raised);
    CHECK_FALSE(minimal::client::UnitMemberOf(Member("q", "r1")).raised);
}

TEST_CASE("NextMemberWhere answers nothing when the shown member is the only match",
          "[keybinding_dispatch]") {
    const auto failed = [](const MemberRow& row) { return row.failed; };
    const std::vector<AppState::TabSnapshot> tabs = {
        UnitTab("t1", {Member("r1"), Member("x", "r1", MemberState::kDone, /*failed=*/true)}, "x"),
    };
    CHECK_FALSE(NextMemberWhere(tabs, "t1", failed));
    // Shown elsewhere, it is found; with nothing focused too.
    const auto unfocused = NextMemberWhere(tabs, "", failed);
    REQUIRE(unfocused);
    CHECK(unfocused->session_id == "x");
    auto at_root = tabs;
    at_root[0].session_id = "r1";
    const auto from_root = NextMemberWhere(at_root, "t1", failed);
    REQUIRE(from_root);
    CHECK(from_root->session_id == "x");
    CHECK_FALSE(NextMemberWhere({}, "", failed));
}

TEST_CASE("AnyWorkInFlight is true iff a named tab is Thinking, Working, or Waiting",
         "[keybinding_dispatch]") {
    const std::vector<AppState::TabSnapshot> tabs = {
        Tab("idle", SessionStateKind::Idle),
        Tab("thinking", SessionStateKind::Thinking),
        Tab("working", SessionStateKind::Working),
        Tab("waiting", SessionStateKind::Waiting),
        Tab("done", SessionStateKind::Done),
        Tab("error", SessionStateKind::Error),
    };

    CHECK_FALSE(AnyWorkInFlight(tabs, {"idle"}));
    CHECK(AnyWorkInFlight(tabs, {"thinking"}));
    CHECK(AnyWorkInFlight(tabs, {"working"}));
    CHECK(AnyWorkInFlight(tabs, {"waiting"}));
    CHECK_FALSE(AnyWorkInFlight(tabs, {"done"}));
    CHECK_FALSE(AnyWorkInFlight(tabs, {"error"}));
    // Any ONE busy id in the set is enough.
    CHECK(AnyWorkInFlight(tabs, {"idle", "done", "working"}));
    CHECK_FALSE(AnyWorkInFlight(tabs, {}));
    CHECK_FALSE(AnyWorkInFlight(tabs, {"no-such-id"}));

    // A tab whose shown member idles while a run in its unit works: busy.
    auto unit = Tab("unit", SessionStateKind::Idle);
    unit.unit_busy = true;
    CHECK(AnyWorkInFlight({unit}, {"unit"}));
}

// Regression (the ESC-interrupt probe): the busy verdict used to be the
// display state alone. A turn silent between message stops -- the local-model
// providers stretch that window into minutes -- read as Idle, so ESC did
// nothing and ctrl+c hit the idle-quit path and killed the app the user was
// trying to interrupt. turn_in_flight now outranks the display state.
TEST_CASE("TabBusyForInterrupt: turn_in_flight outranks the display state",
          "[keybinding_dispatch][interrupt]") {
    // The busy display states are busy regardless of the flag.
    CHECK(TabBusyForInterrupt(false, SessionStateKind::Thinking));
    CHECK(TabBusyForInterrupt(false, SessionStateKind::Working));
    CHECK(TabBusyForInterrupt(false, SessionStateKind::Waiting));

    // Idle + flag armed: the silent-provider window. The case that killed
    // the old probe.
    CHECK(TabBusyForInterrupt(true, SessionStateKind::Idle));

    // Done/Error display with the flag standing: the ensure-session window
    // (a submit the server has not acked with any wire event yet).
    CHECK(TabBusyForInterrupt(true, SessionStateKind::Done));
    CHECK(TabBusyForInterrupt(true, SessionStateKind::Error));

    // Genuinely idle: nothing to cancel -- ctrl+c may quit.
    CHECK_FALSE(TabBusyForInterrupt(false, SessionStateKind::Idle));
    CHECK_FALSE(TabBusyForInterrupt(false, SessionStateKind::Done));
    CHECK_FALSE(TabBusyForInterrupt(false, SessionStateKind::Error));
}

TEST_CASE("AnyWorkInFlight counts a silent in-flight turn, so closing its tab confirms",
          "[keybinding_dispatch][interrupt]") {
    // Idle display, flag armed: the old check saw nothing in flight and the
    // close (or quit) went through without a confirmation, terminating a
    // live turn.
    const std::vector<AppState::TabSnapshot> tabs = {
        Tab("silent", SessionStateKind::Idle, /*turn_in_flight=*/true),
        Tab("idle", SessionStateKind::Idle),
    };
    CHECK(AnyWorkInFlight(tabs, {"silent"}));
    CHECK_FALSE(AnyWorkInFlight(tabs, {"idle"}));
}

TEST_CASE("NextMemberWhere: a member shown here is not the answer in another tab listing it",
          "[keybinding_dispatch]") {
    // A popped-out member sits in its unit's tab and its own: jumping from one
    // to the other showed the same chat, and the next press jumped back.
    const auto failed = [](const MemberRow& row) { return row.failed; };
    const auto x = Member("x", "r1", MemberState::kDone, /*failed=*/true);
    const std::vector<AppState::TabSnapshot> tabs = {
        UnitTab("unit", {Member("r1"), x}, "x"),
        UnitTab("own", {x}, "x"),
    };
    CHECK_FALSE(NextMemberWhere(tabs, "unit", failed));
    CHECK_FALSE(NextMemberWhere(tabs, "own", failed));
}

TEST_CASE("CloseAskFor: a watched unit may be left running, never stopped",
          "[keybinding_dispatch][close]") {
    // "stop all" sent TERMINATE to a session another client drives.
    auto watched = Tab("w");
    watched.unit_busy = true;
    watched.watching = true;
    CHECK(CloseAskFor(watched) == CloseAsk::kDetachOnly);
}

TEST_CASE("IsCtrlC: the reserved key in every encoding a terminal sends it in",
          "[keybinding_dispatch]") {
    CHECK(minimal::client::IsCtrlC(ftxui::Event::CtrlC));
    CHECK(minimal::client::IsCtrlC(ftxui::Event::Special("\x1b[99;5u")));       // kitty
    CHECK(minimal::client::IsCtrlC(ftxui::Event::Special("\x1b[27;5;99~")));    // modifyOtherKeys
    CHECK_FALSE(minimal::client::IsCtrlC(ftxui::Event::Character("c")));
    CHECK_FALSE(minimal::client::IsCtrlC(ftxui::Event::CtrlD));
}

TEST_CASE("CloseAskFor: an idle unit closes; a busy one asks what its kind may do",
          "[keybinding_dispatch][close]") {
    auto session = Tab("s");
    CHECK(CloseAskFor(session) == CloseAsk::kNone);
    session.unit_busy = true;
    CHECK(CloseAskFor(session) == CloseAsk::kStopOrDetach);

    // A run group is never this tab's to stop: detach or cancel.
    auto group = Tab("g");
    group.unit_kind = UnitKind::kGroup;
    group.unit_busy = true;
    CHECK(CloseAskFor(group) == CloseAsk::kDetachOnly);

    // A popped-out member drops only its own view: no question.
    auto popped = Tab("p");
    popped.popped_out = true;
    popped.unit_busy = true;
    CHECK(CloseAskFor(popped) == CloseAsk::kNone);
}

// --- NextPermissionRunMode (permission.cycle) -------------------------------

TEST_CASE("NextPermissionRunMode walks the cycle and treats unknown as normal",
          "[keybinding_dispatch][permission]") {
    using minimal::client::NextPermissionRunMode;
    namespace v1 = minimal::v1;

    CHECK(NextPermissionRunMode("normal") == v1::PERMISSION_RUN_MODE_BYPASS);
    CHECK(NextPermissionRunMode("bypass") == v1::PERMISSION_RUN_MODE_ALLOW_ONLY);
    CHECK(NextPermissionRunMode("allow-only") == v1::PERMISSION_RUN_MODE_NORMAL);
    // Unknown/absent counts as normal -- the server default a fresh session
    // starts on (see the header; the status bar renders absent as nothing).
    CHECK(NextPermissionRunMode("") == v1::PERMISSION_RUN_MODE_BYPASS);
    CHECK(NextPermissionRunMode("garbage") == v1::PERMISSION_RUN_MODE_BYPASS);
}

// --- ResolvedKeymap ---------------------------------------------------------
//
// Built once from a Keybindings document; the point of the parsed form is
// that Matches() is a hash lookup plus a small vector compare, not a
// re-derivation of the whole action->events pipeline per call (see the
// header for the per-event cost this replaces in app.cpp's with_keys).

TEST_CASE("ResolvedKeymap matches an event to the action it's bound to",
         "[keybinding_dispatch][keymap]") {
    const auto keys = Keybindings::Parse(R"({"tab.next": "ctrl+n"})");
    const auto keymap = ResolvedKeymap::Build(keys);

    CHECK(keymap.Matches("tab.next", ftxui::Event::CtrlN));
    CHECK_FALSE(keymap.Matches("tab.next", ftxui::Event::CtrlP));
    // A different action name matches nothing, even for the bound key --
    // Matches() is keyed by ACTION, not by "any binding to this key".
    CHECK_FALSE(keymap.Matches("tab.previous", ftxui::Event::CtrlN));
}

TEST_CASE("ResolvedKeymap: an action never bound matches nothing", "[keybinding_dispatch][keymap]") {
    const auto keys = Keybindings::Parse(R"({"tab.next": "ctrl+n"})");
    const auto keymap = ResolvedKeymap::Build(keys);

    CHECK_FALSE(keymap.Matches("no.such.action", ftxui::Event::CtrlN));
}

TEST_CASE("ResolvedKeymap: an action bound to \"\" is unbound, not a failed mapping",
          "[keybinding_dispatch][keymap]") {
    // The user emptied the binding on purpose; the startup warning used to
    // report it as "no key mapping for 'tab.next' -> ''".
    const auto keys = Keybindings::Parse(R"({"tab.next": "", "tab.previous": ""})");
    const auto keymap = ResolvedKeymap::Build(keys);

    CHECK(keymap.Unmapped().empty());
    for (const auto& event : minimal::client::ParseKeySpec("alt+down")) {
        CHECK_FALSE(keymap.Matches("tab.next", event));
    }
}

TEST_CASE("ResolvedKeymap: an unparseable key spec is reported by Unmapped(), matches nothing",
         "[keybinding_dispatch][keymap]") {
    // "ctrl+alt+tab" has no single well-defined terminal encoding
    // (key_event_parser.cpp's own documented gap) -- ParseKeySpec returns
    // empty for it, which Build() records rather than silently dropping.
    const auto keys = Keybindings::Parse(R"({"weird.action": "ctrl+alt+tab"})");
    const auto keymap = ResolvedKeymap::Build(keys);

    CHECK_FALSE(keymap.Matches("weird.action", ftxui::Event::Tab));
    REQUIRE(keymap.Unmapped().size() == 1);
    CHECK(keymap.Unmapped()[0].first == "weird.action");
    CHECK(keymap.Unmapped()[0].second == "ctrl+alt+tab");
}

TEST_CASE("ResolvedKeymap: a key spec with multiple candidate encodings matches any of them",
         "[keybinding_dispatch][keymap]") {
    // alt+g has three candidate encodings (ESC g, kitty, modifyOtherKeys);
    // Build() must retain all of them, not just the first.
    const auto keys = Keybindings::Parse(R"({"member.previous": "alt+g"})");
    const auto keymap = ResolvedKeymap::Build(keys);

    CHECK(keymap.Matches("member.previous", ftxui::Event::Special("\x1b" "g")));
    CHECK(keymap.Matches("member.previous", ftxui::Event::Special("\x1b[103;3u")));
    CHECK(keymap.Matches("member.previous", ftxui::Event::Special("\x1b[27;3;103~")));
}

TEST_CASE("ResolvedKeymap: every core default binds to something", "[keybinding_dispatch][keymap]") {
    // Keybindings::Load's fallback (no keybindings.json) is DefaultBindings().
    // Every core action must round-trip through ParseKeySpec -- an unmapped
    // core default is a bug in the parser or the default table, not a
    // user-config problem.
    const auto keys = Keybindings::Load("/nonexistent/minimal-default-keys");
    REQUIRE(keys.all().size() > 20);
    const auto keymap = ResolvedKeymap::Build(keys);
    CHECK(keymap.Unmapped().empty());
    for (const auto& [action, key] : keys.all()) {
        INFO(action << " = " << key);
        CHECK(Keybindings::IsCoreAction(action));
        CHECK(keymap.Matches(action, minimal::client::ParseKeySpec(key).at(0)));
    }
}

// --- Panel focus rules (keybinding_dispatch.hpp) -----------------------------
//
// PluginViewEntry holds a `const View*`; the tests need only a spec(), so a
// one-stub view stands in (the same shape client_plugins_test.cpp uses).

namespace {

namespace plugins = minimal::client::plugins;

class PanelStubView final : public plugins::View {
public:
    explicit PanelStubView(std::string id,
                           plugins::ViewPlacement placement = plugins::ViewPlacement::Panel)
        : spec_{std::move(id), "", placement, ""} {}
    const plugins::ViewSpec& spec() const override { return spec_; }
    ftxui::Component component() override { return nullptr; }

private:
    plugins::ViewSpec spec_;
};

plugins::PluginViewEntry Panel(const std::string& id, bool visible = false) {
    static std::vector<std::unique_ptr<plugins::View>> store;
    store.push_back(std::make_unique<PanelStubView>(id));
    return plugins::PluginViewEntry{store.back().get(), nullptr, visible, false, id, {}};
}

// A side view (ViewPlacement::Side): the panel rules, in the side column.
plugins::PluginViewEntry SideEntry(const std::string& id, bool visible = false) {
    static std::vector<std::unique_ptr<plugins::View>> store;
    store.push_back(std::make_unique<PanelStubView>(id, plugins::ViewPlacement::Side));
    return plugins::PluginViewEntry{store.back().get(), nullptr, visible, false, id, {}};
}

class ModalStubView final : public plugins::View {
public:
    explicit ModalStubView(std::string id, std::string role = {})
        : spec_{std::move(id), "", plugins::ViewPlacement::Modal, "", std::move(role)} {}
    const plugins::ViewSpec& spec() const override { return spec_; }
    ftxui::Component component() override { return nullptr; }

private:
    plugins::ViewSpec spec_;
};

// component left null: ClosePluginModal only needs to reassign the slot to
// whatever entry.component is, and null is a perfectly good sentinel for
// checking that the reassignment happened, without this file pulling in a
// real render component (see the file header: no FTXUI event loop here).
plugins::PluginViewEntry ModalEntry(const std::string& id, bool visible = false) {
    static std::vector<std::unique_ptr<plugins::View>> store;
    store.push_back(std::make_unique<ModalStubView>(id));
    return plugins::PluginViewEntry{store.back().get(), nullptr, visible, false, id, {}};
}

}  // namespace

TEST_CASE("FocusPanelOnOpen: the opened panel takes focus, others lose it",
          "[keybinding_dispatch][panel_focus]") {
    std::vector<plugins::PluginViewEntry> views;
    views.push_back(Panel("a"));
    views.push_back(Panel("b"));

    FocusPanelOnOpen(views, views[0]);
    CHECK(views[0].focused);
    CHECK_FALSE(views[1].focused);

    FocusPanelOnOpen(views, views[1]);
    CHECK(views[1].focused);
    CHECK_FALSE(views[0].focused);
}

TEST_CASE("FocusPanelOnClose: closing the focused panel gives the keyboard back to the prompt",
          "[keybinding_dispatch][panel_focus]") {
    std::vector<plugins::PluginViewEntry> views;
    views.push_back(Panel("a"));
    views.push_back(Panel("b"));
    views[0].visible = true;
    views[1].visible = true;
    views[1].focused = true;

    // A focused panel holds every key: handing focus to one the user did not
    // pick would swallow their typing.
    FocusPanelOnClose(views[1]);
    CHECK_FALSE(views[1].focused);
    CHECK_FALSE(views[0].focused);

    // Closing an UNFOCUSED panel changes nothing.
    views[1].focused = true;
    FocusPanelOnClose(views[0]);
    CHECK(views[1].focused);
}

TEST_CASE("CyclePanelFocus moves among visible panels and the prompt, and wraps",
          "[keybinding_dispatch][panel_focus]") {
    std::vector<plugins::PluginViewEntry> views;
    views.push_back(Panel("a"));
    views.push_back(Panel("b"));
    views.push_back(Panel("c"));
    views[0].visible = true;
    views[1].visible = true;
    views[2].visible = true;
    const auto focused = [&]() -> std::string {
        for (const auto& view : views) {
            if (view.focused) return view.surface_id;
        }
        return "prompt";
    };

    // From the prompt: next lands on the first, prev on the last.
    CyclePanelFocus(views, /*forward=*/true);
    CHECK(focused() == "a");
    CyclePanelFocus(views, true);
    CHECK(focused() == "b");
    CyclePanelFocus(views, true);
    CHECK(focused() == "c");
    CyclePanelFocus(views, true);
    CHECK(focused() == "prompt");   // past the last: the prompt's turn
    CyclePanelFocus(views, false);
    CHECK(focused() == "c");
    CyclePanelFocus(views, false);
    CHECK(focused() == "b");

    for (auto& view : views) view.focused = false;
    CyclePanelFocus(views, false);
    CHECK(focused() == "c");        // prev from the prompt: the LAST panel

    // Invisible panels never take focus, however they are flagged.
    views[2].visible = false;
    for (auto& view : views) view.focused = false;
    views[1].focused = true;
    CyclePanelFocus(views, true);
    CHECK(focused() == "prompt");
    CHECK_FALSE(views[2].focused);

    // A single visible panel toggles with the prompt.
    views[0].visible = false;
    CyclePanelFocus(views, true);
    CHECK(focused() == "b");
    CyclePanelFocus(views, true);
    CHECK(focused() == "prompt");
}

TEST_CASE("CyclePanelFocus with no visible panels is a quiet no-op",
          "[keybinding_dispatch][panel_focus]") {
    std::vector<plugins::PluginViewEntry> views;
    views.push_back(Panel("a"));  // not visible
    CyclePanelFocus(views, true);
    CHECK_FALSE(views[0].focused);
}

TEST_CASE("CyclePanelFocus includes the side view, first: it is leftmost on screen",
          "[keybinding_dispatch][panel_focus][side]") {
    std::vector<plugins::PluginViewEntry> views;
    views.push_back(Panel("panel", /*visible=*/true));
    views.push_back(SideEntry("side", /*visible=*/true));
    const auto focused = [&]() -> std::string {
        for (const auto& view : views) {
            if (view.focused) return view.surface_id;
        }
        return "prompt";
    };

    CyclePanelFocus(views, /*forward=*/true);
    CHECK(focused() == "side");
    CyclePanelFocus(views, true);
    CHECK(focused() == "panel");
    CyclePanelFocus(views, true);
    CHECK(focused() == "prompt");
    CyclePanelFocus(views, false);
    CHECK(focused() == "panel");
    CyclePanelFocus(views, false);
    CHECK(focused() == "side");

    // A side view alone toggles with the prompt; a hidden one is no stop.
    views[0].visible = false;
    for (auto& view : views) view.focused = false;
    CyclePanelFocus(views, true);
    CHECK(focused() == "side");
    CyclePanelFocus(views, true);
    CHECK(focused() == "prompt");
    views[1].visible = false;
    CyclePanelFocus(views, true);
    CHECK(focused() == "prompt");
}

TEST_CASE("showing a side view hides the other side view, and takes the keyboard when asked",
          "[keybinding_dispatch][panel_focus][side]") {
    std::vector<plugins::PluginViewEntry> views;
    views.push_back(SideEntry("tree"));
    views.push_back(SideEntry("checklist"));
    views.push_back(Panel("panel", /*visible=*/true));
    ftxui::Component slot;
    bool show_modal = false;

    minimal::client::ShowPluginView(views, views[0], slot, show_modal);
    CHECK(views[0].visible);
    CHECK(views[0].focused);

    // The column holds one: the other side view goes, its focus with it;
    // panels stay.
    minimal::client::ShowPluginView(views, views[1], slot, show_modal, /*take_focus=*/false);
    CHECK(views[1].visible);
    CHECK_FALSE(views[1].focused);
    CHECK_FALSE(views[0].visible);
    CHECK_FALSE(views[0].focused);   // the keyboard is back at the prompt
    CHECK(views[2].visible);
    CHECK_FALSE(show_modal);
}

TEST_CASE("a view's key: hidden shows and focuses, visible focuses, focused closes",
          "[keybinding_dispatch][panel_focus][side]") {
    // Per view, side and bottom alike, with several visible: the key acts on
    // its own view only, and moves the keyboard rather than closing a view
    // the user is not on.
    std::vector<plugins::PluginViewEntry> views;
    views.push_back(SideEntry("tree"));
    views.push_back(Panel("tools"));
    views.push_back(Panel("tasks", /*visible=*/true));
    for (auto& view : views) view.drawn = view.visible;
    ftxui::Component slot;
    bool show_modal = false;
    auto& tree = views[0];
    auto& tools = views[1];
    auto& tasks = views[2];
    const auto press = [&](plugins::PluginViewEntry& entry) {
        minimal::client::PressViewKey(views, entry, slot, show_modal);
        for (auto& view : views) view.drawn = view.visible;   // the next frame
    };
    const auto focused = [&]() -> std::string {
        for (const auto& view : views) {
            if (view.focused) return view.surface_id;
        }
        return "prompt";
    };

    // Hidden: shown and focused.
    press(tools);
    CHECK(tools.visible);
    CHECK(focused() == "tools");
    CHECK(tasks.visible);
    // Visible, the keyboard on another panel: focus moves, nothing closes.
    press(tasks);
    CHECK(focused() == "tasks");
    CHECK(tools.visible);
    CHECK(tasks.visible);
    // Focused: closed, the keyboard to the prompt -- not to another panel.
    press(tasks);
    CHECK_FALSE(tasks.visible);
    CHECK(focused() == "prompt");
    CHECK(tools.visible);

    // A side view opened on its own (the member tree), the keyboard at the
    // prompt: its key focuses it, a second press closes it.
    tree.visible = true;
    tree.drawn = true;
    press(tree);
    CHECK(tree.visible);
    CHECK(focused() == "tree");
    // From the side view to a visible panel and back.
    press(tools);
    CHECK(focused() == "tools");
    CHECK(tree.visible);
    press(tree);
    CHECK(focused() == "tree");
    press(tree);
    CHECK_FALSE(tree.visible);
    CHECK(focused() == "prompt");
    CHECK(tools.visible);

    // The narrow terminal's overlay: open but drawn only while focused. Put
    // away (the keyboard went back to the prompt), it counts as hidden: its
    // key brings it back focused; pressed again, it closes.
    tree.visible = true;
    tree.drawn = false;
    minimal::client::PressViewKey(views, tree, slot, show_modal);
    CHECK(tree.visible);
    CHECK(focused() == "tree");
    tree.drawn = true;   // drawn while it has the keyboard
    minimal::client::PressViewKey(views, tree, slot, show_modal);
    CHECK_FALSE(tree.visible);
    CHECK(focused() == "prompt");
    // Focused but not yet drawn (the frame between): focused wins, it closes.
    tree.visible = true;
    tree.focused = true;
    tree.drawn = false;
    minimal::client::PressViewKey(views, tree, slot, show_modal);
    CHECK_FALSE(tree.visible);
    CHECK_FALSE(show_modal);
}

TEST_CASE("view requests: a side view takes the panel requests",
          "[keybinding_dispatch][view_requests][side]") {
    using Op = plugins::ViewRequest::Op;
    std::vector<plugins::PluginViewEntry> views{SideEntry("side")};
    ftxui::Component slot;
    bool show_modal = false;

    CHECK(minimal::client::ApplyViewRequest(views, {Op::kSetPanelVisible, "side", true}, slot,
                                            show_modal));
    CHECK(views[0].visible);
    CHECK_FALSE(views[0].focused);
    CHECK(minimal::client::ApplyViewRequest(views, {Op::kFocusPanel, "side"}, slot, show_modal));
    CHECK(views[0].focused);
    CHECK(minimal::client::ApplyViewRequest(views, {Op::kClose, "side"}, slot, show_modal));
    CHECK_FALSE(views[0].visible);
    CHECK_FALSE(views[0].focused);
    CHECK_FALSE(show_modal);
}

// --- ClosePluginModal (keybinding_dispatch.hpp) ------------------------------
//
// FTXUI's Modal() gives the shown modal exclusive input (a Container::Tab
// routes every event to it alone while its show flag is true), so
// HandleGlobalKey's own toggle keybinding -- "main" in Modal()'s terms -- can
// never run again to close a plugin modal once it is up. app.cpp wires
// Escape to this function directly, ahead of forwarding the event to the
// plugin, as a close that never depends on plugin cooperation. These tests
// cover the pure logic; driving an actual Escape keypress through the real
// composed Modal() stack (RunTui itself has no test surface) is not covered
// here.

TEST_CASE("ClosePluginModal closes the shown modal, mirroring the toggle-off exactly, "
          "and leaves panels untouched",
          "[keybinding_dispatch][plugin_modal]") {
    std::vector<plugins::PluginViewEntry> views;
    views.push_back(Panel("panel.a", /*visible=*/true));
    views.push_back(ModalEntry("fixture.modal", /*visible=*/true));

    auto slot = std::make_shared<ftxui::Component>();
    bool show_modal = true;

    CHECK(ClosePluginModal(views, slot, show_modal));
    CHECK_FALSE(views[1].visible);
    CHECK_FALSE(show_modal);
    CHECK(views[0].visible);   // an unrelated visible PANEL is untouched

    // Idempotent: nothing Modal left showing, so a second call is a no-op.
    CHECK_FALSE(ClosePluginModal(views, slot, show_modal));
}

TEST_CASE("ClosePluginModal with nothing shown is a quiet no-op",
          "[keybinding_dispatch][plugin_modal]") {
    std::vector<plugins::PluginViewEntry> views;
    views.push_back(ModalEntry("fixture.modal", /*visible=*/false));
    auto slot = std::make_shared<ftxui::Component>();
    bool show_modal = false;

    CHECK_FALSE(ClosePluginModal(views, slot, show_modal));
    CHECK_FALSE(show_modal);
}

// --- HostUi view requests (ApplyViewRequest) ---------------------------------

TEST_CASE("view requests: show, focus and hide panels; open and close a modal",
          "[keybinding_dispatch][view_requests]") {
    using Op = plugins::ViewRequest::Op;
    std::vector<plugins::PluginViewEntry> views{Panel("p1"), Panel("p2"), ModalEntry("m1")};
    // A modal entry needs a component to open; the stubs return none, so give it one.
    views[2].component = ftxui::Renderer([] { return ftxui::text("m1"); });
    ftxui::Component slot;
    bool show_modal = false;

    CHECK(minimal::client::ApplyViewRequest(views, {Op::kShow, "p1"}, slot, show_modal));
    CHECK(views[0].visible);
    CHECK(views[0].focused);
    // A plugin showing its own panel does not take the keyboard.
    CHECK(minimal::client::ApplyViewRequest(views, {Op::kSetPanelVisible, "p2", true}, slot, show_modal));
    CHECK(views[1].visible);
    CHECK_FALSE(views[1].focused);
    CHECK(views[0].focused);
    CHECK(minimal::client::ApplyViewRequest(views, {Op::kFocusPanel, "p2"}, slot, show_modal));
    CHECK(views[1].focused);
    CHECK_FALSE(views[0].focused);
    // ShowView on a panel already showing focuses it too, as documented.
    CHECK(minimal::client::ApplyViewRequest(views, {Op::kShow, "p1"}, slot, show_modal));
    CHECK(views[0].focused);
    CHECK_FALSE(views[1].focused);
    CHECK(minimal::client::ApplyViewRequest(views, {Op::kFocusPanel, "p2"}, slot, show_modal));
    CHECK(minimal::client::ApplyViewRequest(views, {Op::kSetPanelVisible, "p2", false}, slot, show_modal));
    CHECK_FALSE(views[1].visible);
    CHECK_FALSE(views[1].focused);   // the keyboard goes back to the prompt
    CHECK_FALSE(views[0].focused);

    CHECK(minimal::client::ApplyViewRequest(views, {Op::kShow, "m1"}, slot, show_modal));
    CHECK(show_modal);
    CHECK(slot == views[2].component);
    CHECK(minimal::client::ApplyViewRequest(views, {Op::kClose, "m1"}, slot, show_modal));
    CHECK_FALSE(show_modal);

    // No-ops: unknown id, panel-only ops on a modal, focusing a hidden panel.
    CHECK_FALSE(minimal::client::ApplyViewRequest(views, {Op::kShow, "nope"}, slot, show_modal));
    CHECK_FALSE(minimal::client::ApplyViewRequest(views, {Op::kSetPanelVisible, "m1", true}, slot, show_modal));
    CHECK_FALSE(minimal::client::ApplyViewRequest(views, {Op::kFocusPanel, "p2"}, slot, show_modal));
}

TEST_CASE("view requests: a server hint naming a role reaches the view that fills it, aliased or not",
          "[keybinding_dispatch][view_requests][names]") {
    // The session picker fills the "sessions" role; client-plugins.json
    // renamed its surface. The server's /sessions hint names the role.
    using Op = plugins::ViewRequest::Op;
    static std::vector<std::unique_ptr<plugins::View>> store;
    store.push_back(std::make_unique<ModalStubView>("sessions", "sessions"));
    std::vector<plugins::PluginViewEntry> views{
        plugins::PluginViewEntry{store.back().get(), nullptr, false, false, "my-sessions", {}}};
    views[0].component = ftxui::Renderer([] { return ftxui::text("sessions"); });
    ftxui::Component slot;
    bool show_modal = false;
    CHECK(minimal::client::ApplyViewRequest(views, {Op::kShow, "sessions"}, slot, show_modal));
    CHECK(show_modal);
    CHECK(minimal::client::ApplyViewRequest(views, {Op::kClose, "my-sessions"}, slot, show_modal));
    CHECK_FALSE(show_modal);
}

TEST_CASE("view requests: a modal that cannot open reports no change, and the next view of "
          "the role still answers",
          "[keybinding_dispatch][view_requests]") {
    using Op = plugins::ViewRequest::Op;
    static std::vector<std::unique_ptr<plugins::View>> store;
    store.push_back(std::make_unique<ModalStubView>("broken", "pick"));
    store.push_back(std::make_unique<ModalStubView>("working", "pick"));
    std::vector<plugins::PluginViewEntry> views{
        plugins::PluginViewEntry{store[store.size() - 2].get(), nullptr, false, false, "broken", {}}};
    ftxui::Component slot;
    bool show_modal = false;
    // No component: refused, and said so -- a true here left a message
    // waiting on a picker that never opened.
    CHECK_FALSE(minimal::client::ShowPluginView(views, views[0], slot, show_modal));
    CHECK_FALSE(minimal::client::ApplyViewRequest(views, {Op::kShow, "pick"}, slot, show_modal));
    CHECK_FALSE(show_modal);

    views.push_back(
        plugins::PluginViewEntry{store.back().get(), nullptr, false, false, "working", {}});
    views[1].component = ftxui::Renderer([] { return ftxui::text("working"); });
    CHECK(minimal::client::ApplyViewRequest(views, {Op::kShow, "pick"}, slot, show_modal));
    CHECK(show_modal);
    CHECK(slot == views[1].component);
}

TEST_CASE("view requests: an aliased view answers to its surface, and to its own plugin by id",
          "[keybinding_dispatch][view_requests][names]") {
    // Two plugins' views share the canonical id "files"; client-plugins.json
    // aliased b's to "files2". A surface request (a server view hint) picks by
    // surface; each plugin's OWN request picks its own view by canonical id.
    using Op = plugins::ViewRequest::Op;
    std::vector<plugins::PluginViewEntry> views{Panel("files"), Panel("files")};
    views[0].plugin = "a";
    views[1].plugin = "b";
    views[1].surface_id = "files2";
    ftxui::Component slot;
    bool show_modal = false;

    CHECK(minimal::client::ApplyViewRequest(views, {Op::kShow, "files2"}, slot, show_modal));
    CHECK_FALSE(views[0].visible);
    CHECK(views[1].visible);

    plugins::ViewRequest own{Op::kSetPanelVisible, "files", false, "b"};
    CHECK(minimal::client::ApplyViewRequest(views, own, slot, show_modal));
    CHECK_FALSE(views[1].visible);
    CHECK_FALSE(views[0].visible);  // a's view, same canonical id, untouched

    own.plugin = "a";
    own.visible = true;
    CHECK(minimal::client::ApplyViewRequest(views, own, slot, show_modal));
    CHECK(views[0].visible);
}

TEST_CASE("a slot's fixed key taken by a dispatching binding is warned once, others not",
          "[keybinding_dispatch]") {
    using minimal::client::FixedKeyShadowWarnings;
    using minimal::client::Keybindings;
    namespace plugins = minimal::client::plugins;
    // member.previous on alt+left: a file that put it where group.previous's
    // old default sat. "old.view" names nothing that runs, so it takes nothing.
    Keybindings keys = Keybindings::Parse(
        R"({"member.previous": "alt+left", "old.view": "ctrl+left"})");
    keys.ApplyDefaults();
    // A running view's default, added after the slots': still checked.
    REQUIRE(keys.EnsureDefault("my.view", "ctrl+right"));
    // Two spellings of one key: said once per (binding, slot action).
    const std::vector<plugins::DeclaredAction> actions{
        {"prompt.word_left", "alt+b", "", {"alt+left", "option+left", "ctrl+left"}},
        {"prompt.word_right", "alt+f", "", {"ctrl+right"}},
    };
    const auto dispatches = [](const std::string& action) {
        return Keybindings::IsCoreAction(action) || action == "my.view";
    };
    const auto lines = FixedKeyShadowWarnings(keys, "prompt editor", actions, dispatches);
    REQUIRE(lines.size() == 2);
    CHECK(lines[0] ==
          "'alt+left' bound to 'member.previous' takes alt+left before the prompt editor's "
          "'prompt.word_left' sees it -- rebind 'member.previous' in keybindings.json to get it "
          "back");
    CHECK(lines[1].find("'my.view'") != std::string::npos);
    CHECK(lines[1].find("'prompt.word_right'") != std::string::npos);

    // Nothing dispatching on a fixed key: nothing said.
    const auto none = [](const std::string&) { return false; };
    CHECK(FixedKeyShadowWarnings(keys, "prompt editor", actions, none).empty());

    // An action that takes its key only when it has something to act on is
    // said as that: the editor still gets the key the rest of the time.
    Keybindings conditional = Keybindings::Parse(R"({"notice.dismiss": "alt+left"})");
    conditional.ApplyDefaults();
    const auto taken = FixedKeyShadowWarnings(conditional, "prompt editor", actions, dispatches);
    CHECK(std::any_of(taken.begin(), taken.end(), [](const std::string& line) {
        return line.find("'notice.dismiss' takes alt+left before the prompt editor's "
                         "'prompt.word_left' sees it whenever it has something to act on") !=
               std::string::npos;
    }));
}

TEST_CASE("a pointer over a drawn side view never reaches the chat under it",
          "[keybinding_dispatch][side]") {
    // On a narrow terminal the side view is drawn over the chat. A wheel or
    // click it declined fell through to the chat and scrolled or clicked the
    // row underneath.
    AppState app(nullptr);
    const auto keys = minimal::client::Keybindings::Load("/nonexistent/minimal-default-keys");
    const auto keymap = minimal::client::ResolvedKeymap::Build(keys);
    bool show_plugin_modal = false;
    std::vector<plugins::PluginViewEntry> views{SideEntry("tree", /*visible=*/true)};
    auto& side = views.front();
    int offered = 0;
    side.component = ftxui::CatchEvent(ftxui::Renderer([] { return ftxui::text("tree"); }),
                                       [&offered](const ftxui::Event&) {
                                           ++offered;
                                           return false;   // declines everything
                                       });
    side.drawn = true;
    side.box = ftxui::Box{0, 19, 0, 9};
    std::shared_ptr<ftxui::Component> modal_child;
    const std::string focused = "tab-1";
    int chat = 0;
    minimal::client::KeyContext ctx{
        app, keymap, focused, focused, show_plugin_modal, views, modal_child,
        [] {}, [] {}, [] {}, [] {},
        [](const std::string&) {},
        [](const std::string&, minimal::client::CloseAsk) {},
        {}, nullptr,
        [&chat](const std::string&, const ftxui::Event&) {
            ++chat;
            return true;
        },
        [](const ftxui::Event&) { return false; }, nullptr, nullptr};
    const auto wheel_at = [](int x, int y) {
        ftxui::Mouse mouse;
        mouse.button = ftxui::Mouse::WheelDown;
        mouse.motion = ftxui::Mouse::Pressed;
        mouse.x = x;
        mouse.y = y;
        return ftxui::Event::Mouse("", mouse);
    };

    CHECK(minimal::client::HandleGlobalKey(ctx, wheel_at(5, 5)));   // over the side view
    CHECK(offered == 1);
    CHECK(chat == 0);
    CHECK(minimal::client::HandleGlobalKey(ctx, wheel_at(40, 5)));   // beside it: the chat's
    CHECK(chat == 1);
}
