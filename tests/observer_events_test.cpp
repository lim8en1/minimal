// Plugin observers (observer_events.hpp): the events derived from successive
// tab tables, and their contained delivery.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "minimal/client/plugins/observer_events.hpp"
#include "minimal/client/state.hpp"
#include "minimal/client/ui_policy.hpp"

using minimal::client::AppState;
using minimal::client::SessionState;
namespace plugins = minimal::client::plugins;
using Kind = plugins::ObserverEvent::Kind;

namespace {

AppState::TabSnapshot Tab(std::string tab_id, std::string session_id, bool focused = false) {
    AppState::TabSnapshot snap;
    snap.tab_id = std::move(tab_id);
    snap.view_id = "view-" + session_id;   // one view per session, as AppState's slots
    snap.session_id = std::move(session_id);
    snap.display_name = "name";
    snap.is_focused = focused;
    return snap;
}

std::vector<Kind> Kinds(const std::vector<plugins::ObserverEvent>& events) {
    std::vector<Kind> out;
    for (const auto& event : events) out.push_back(event.kind);
    return out;
}

// Records every call as "<event>:<tab_id>".
class Recorder final : public plugins::Observer {
public:
    explicit Recorder(std::vector<std::string>& log) : log_(log) {}
    void OnTabOpened(const plugins::TabInfo& tab) override { log_.push_back("open:" + tab.tab_id); }
    void OnTabClosed(const plugins::TabInfo& tab) override { log_.push_back("close:" + tab.tab_id); }
    void OnFocusChanged(const plugins::TabInfo& tab) override {
        log_.push_back("focus:" + tab.tab_id);
    }

private:
    std::vector<std::string>& log_;
};

class Thrower final : public plugins::Observer {
public:
    explicit Thrower(int& calls) : calls_(calls) {}
    void OnFocusChanged(const plugins::TabInfo&) override {
        ++calls_;
        throw std::runtime_error("boom");
    }

private:
    int& calls_;
};

// Throws on focus changes until told to stop, every other event fine.
class Flaky final : public plugins::Observer {
public:
    Flaky(bool& failing, int& calls) : failing_(failing), calls_(calls) {}
    void OnFocusChanged(const plugins::TabInfo&) override {
        ++calls_;
        if (failing_) throw std::runtime_error("transient");
    }

private:
    bool& failing_;
    int& calls_;
};

}  // namespace

TEST_CASE("observer events: open, focus, close, in order", "[observer_events]") {
    plugins::ObserverEventDeriver deriver;
    CHECK(deriver.Derive({}).empty());   // nothing open, nothing focused: quiet

    auto events = deriver.Derive({Tab("t1", "", /*focused=*/true), Tab("t2", "s2")});
    CHECK(Kinds(events) == std::vector<Kind>{Kind::TabOpened, Kind::TabOpened,
                                             Kind::SessionMetadata, Kind::FocusChanged});
    CHECK(events.back().tab.tab_id == "t1");

    // Unchanged table: no events.
    CHECK(deriver.Derive({Tab("t1", "", true), Tab("t2", "s2")}).empty());

    // The focused tab gets its session: a focus change (same tab, new session).
    events = deriver.Derive({Tab("t1", "s1", true), Tab("t2", "s2")});
    CHECK(Kinds(events) == std::vector<Kind>{Kind::SessionMetadata, Kind::FocusChanged});
    CHECK(events.back().tab.session_id == "s1");

    // t1 closes, focus moves to t2.
    events = deriver.Derive({Tab("t2", "s2", true)});
    CHECK(Kinds(events) == std::vector<Kind>{Kind::TabClosed, Kind::FocusChanged});
    CHECK(events.front().tab.session_id == "s1");   // as last seen
    CHECK(events.back().tab.tab_id == "t2");
}

TEST_CASE("observer events: a turn inside one frame reports both edges", "[observer_events]") {
    plugins::ObserverEventDeriver deriver;
    auto tab = Tab("t1", "s1", true);
    deriver.Derive({tab});

    tab.turns_started = 1;
    tab.turns_ended = 1;
    tab.last_turn_completed = false;
    const auto events = deriver.Derive({tab});
    REQUIRE(Kinds(events) == std::vector<Kind>{Kind::TurnStarted, Kind::TurnCompleted});
    CHECK_FALSE(events.back().completed);

    tab.turns_started = 2;   // the next one starts...
    CHECK(Kinds(deriver.Derive({tab})) == std::vector<Kind>{Kind::TurnStarted});
    tab.turns_ended = 2;     // ...and completes
    tab.last_turn_completed = true;
    const auto done = deriver.Derive({tab});
    REQUIRE(Kinds(done) == std::vector<Kind>{Kind::TurnCompleted});
    CHECK(done.front().completed);
}

TEST_CASE("observer events: showing another member of the unit is a focus change, no turn",
          "[observer_events]") {
    plugins::ObserverEventDeriver deriver;
    auto tab = Tab("t1", "root", true);
    tab.turns_started = 1;
    tab.turns_ended = 1;
    deriver.Derive({tab});
    // The tab now shows a run with three turns behind it: those are not
    // turns of this frame.
    auto member = Tab("t1", "child", true);
    member.turns_started = 3;
    member.turns_ended = 3;
    CHECK(Kinds(deriver.Derive({member})) == std::vector<Kind>{Kind::FocusChanged});
    // Its next turn is.
    member.turns_started = 4;
    CHECK(Kinds(deriver.Derive({member})) == std::vector<Kind>{Kind::TurnStarted});

    // Popped out into a tab of its own: the new tab opens on those turns,
    // it does not replay them.
    auto popped = Tab("t2", "child");
    popped.turns_started = 4;
    popped.turns_ended = 3;
    const auto opened = Kinds(deriver.Derive({member, popped}));
    REQUIRE_FALSE(opened.empty());
    CHECK(opened.front() == Kind::TabOpened);
    for (const auto kind : opened) {
        CHECK(kind != Kind::TurnStarted);
        CHECK(kind != Kind::TurnCompleted);
    }
}

TEST_CASE("observer events: a session shown in two tabs reports each turn once",
          "[observer_events]") {
    plugins::ObserverEventDeriver deriver;
    auto first = Tab("t1", "s1", true);
    auto second = Tab("t2", "s1");
    deriver.Derive({first, second});
    first.turns_started = second.turns_started = 1;
    auto started = Kinds(deriver.Derive({first, second}));
    CHECK(std::count(started.begin(), started.end(), Kind::TurnStarted) == 1);
    first.turns_ended = second.turns_ended = 1;
    auto ended = Kinds(deriver.Derive({first, second}));
    CHECK(std::count(ended.begin(), ended.end(), Kind::TurnCompleted) == 1);
}

TEST_CASE("observer events: a view id shown again for another session starts over",
          "[observer_events]") {
    // Counters kept by view id alone: the second session took the first's
    // count, and its first turn (1 started against 3 seen) went unreported.
    plugins::ObserverEventDeriver deriver;
    auto tab = Tab("t1", "s1", true);
    tab.turns_started = tab.turns_ended = 3;
    deriver.Derive({tab});
    deriver.Derive({});   // closed
    auto again = Tab("t2", "s2", true);
    again.view_id = tab.view_id;   // the same view id, another session
    deriver.Derive({again});
    again.turns_started = 1;
    const auto started = Kinds(deriver.Derive({again}));
    CHECK(std::count(started.begin(), started.end(), Kind::TurnStarted) == 1);
}

TEST_CASE("observer events: a view shown again after no tab showed it replays nothing",
          "[observer_events]") {
    // The slot outlives its tab for a grace; a tab opening on it again was
    // a view forgotten, its past turns replayed as new ones.
    plugins::ObserverEventDeriver deriver;
    auto tab = Tab("t1", "s1", true);
    deriver.Derive({tab});
    tab.turns_started = tab.turns_ended = 2;
    deriver.Derive({tab});
    deriver.Derive({});   // closed; the slot stays
    auto reopened = Tab("t2", "s1", true);
    reopened.turns_started = reopened.turns_ended = 2;
    const auto events = Kinds(deriver.Derive({reopened}));
    CHECK(std::count(events.begin(), events.end(), Kind::TurnStarted) == 0);
    CHECK(std::count(events.begin(), events.end(), Kind::TurnCompleted) == 0);
    CHECK(std::count(events.begin(), events.end(), Kind::TabOpened) == 1);
}

TEST_CASE("observer events: past the bound, the longest-unshown view is the one forgotten",
          "[observer_events]") {
    plugins::ObserverEventDeriver deriver;
    auto oldest = Tab("t-old", "s-old", true);
    oldest.turns_started = oldest.turns_ended = 2;
    deriver.Derive({oldest});
    deriver.Derive({});
    // One more unshown view than the bound keeps, each shown after it.
    for (std::size_t i = 0; i < minimal::client::kObserverUnshownViews; ++i) {
        auto tab = Tab("t" + std::to_string(i), "s" + std::to_string(i), true);
        tab.turns_started = tab.turns_ended = 1;
        deriver.Derive({tab});
        deriver.Derive({});
    }
    const auto turns_started = [](const std::vector<Kind>& kinds) {
        return std::count(kinds.begin(), kinds.end(), Kind::TurnStarted);
    };
    // The newest is kept: reopened, nothing replays.
    auto newest = Tab("t-again", "s" + std::to_string(minimal::client::kObserverUnshownViews - 1), true);
    newest.turns_started = newest.turns_ended = 1;
    CHECK(turns_started(Kinds(deriver.Derive({newest}))) == 0);
    deriver.Derive({});
    // The oldest was forgotten: reopened, it is a view made anew.
    auto again = Tab("t-old-again", "s-old", true);
    again.turns_started = again.turns_ended = 2;
    CHECK(turns_started(Kinds(deriver.Derive({again}))) > 0);
}

TEST_CASE("observer events: metadata reports merged changes only", "[observer_events]") {
    plugins::ObserverEventDeriver deriver;
    auto tab = Tab("t1", "s1", true);
    tab.model = "m1";
    auto events = deriver.Derive({tab});
    REQUIRE(Kinds(events) ==
            std::vector<Kind>{Kind::TabOpened, Kind::SessionMetadata, Kind::FocusChanged});
    CHECK(events[1].metadata.model == "m1");

    tab.model = "m2";
    events = deriver.Derive({tab});
    REQUIRE(Kinds(events) == std::vector<Kind>{Kind::SessionMetadata});
    CHECK(events.front().metadata.model == "m2");
}

TEST_CASE("observer delivery: in order, a thrower is contained and disabled",
          "[observer_events]") {
    plugins::ObserverRegistry registry;
    std::vector<std::string> log;
    int throws = 0;
    registry.Register(std::make_unique<Thrower>(throws));
    registry.Register(std::make_unique<Recorder>(log));
    plugins::ObserverDispatcher dispatcher(registry);

    plugins::ObserverEventDeriver deriver;
    dispatcher.Deliver(deriver.Derive({Tab("t1", "", true), Tab("t2", "")}));
    CHECK(log == std::vector<std::string>{"open:t1", "open:t2", "focus:t1"});

    for (int i = 0; i < 2 * minimal::client::kMaxPluginThrows; ++i) {
        dispatcher.Deliver({{Kind::FocusChanged, {"t2", "", ""}}});
    }
    // Every delivery reached the healthy observer; the thrower stopped being
    // called once disabled.
    CHECK(throws == minimal::client::kMaxPluginThrows);
    CHECK(log.size() == 3 + 2 * minimal::client::kMaxPluginThrows);
}

TEST_CASE("observer delivery: only CONSECUTIVE throws disable", "[observer_events]") {
    // Separated by successful calls, any number of throws is forgiven: the
    // count used to accumulate for the whole session, so a rare transient
    // failure eventually disabled a healthy observer.
    plugins::ObserverRegistry registry;
    bool failing = false;
    int calls = 0;
    registry.Register(std::make_unique<Flaky>(failing, calls));
    plugins::ObserverDispatcher dispatcher(registry);
    const int rounds = 3 * minimal::client::kMaxPluginThrows;
    for (int i = 0; i < rounds; ++i) {
        failing = true;
        dispatcher.Deliver({{Kind::FocusChanged, {"t1", "", ""}}});
        failing = false;
        dispatcher.Deliver({{Kind::FocusChanged, {"t1", "", ""}}});
    }
    CHECK(calls == 2 * rounds);   // never disabled

    // Back to back, they still disable it.
    failing = true;
    for (int i = 0; i < 2 * minimal::client::kMaxPluginThrows; ++i) {
        dispatcher.Deliver({{Kind::FocusChanged, {"t1", "", ""}}});
    }
    CHECK(calls == 2 * rounds + minimal::client::kMaxPluginThrows);
}

TEST_CASE("session turn counters count each edge once", "[observer_events]") {
    SessionState state("s1");
    state.OnChatSubmitted("hi");
    state.OnChatSubmitted("queued");   // still the same turn in flight
    auto snap = state.TakeLightSnapshot(false);
    CHECK(snap.turns_started == 1);
    CHECK(snap.turns_ended == 0);

    state.OnError("dead stream");
    state.OnError("again");   // nothing in flight: no second edge
    snap = state.TakeLightSnapshot(false);
    CHECK(snap.turns_ended == 1);
    CHECK_FALSE(snap.last_turn_completed);

    state.OnChatSubmitted("retry");
    state.OnTurnCompleted({});
    snap = state.TakeLightSnapshot(false);
    CHECK(snap.turns_started == 2);
    CHECK(snap.turns_ended == 2);
    CHECK(snap.last_turn_completed);
}

TEST_CASE("observer events: a unit's size, as it changes -- and a tab opening on several",
          "[observer_events]") {
    using minimal::client::MemberRow;
    const auto member = [](std::string id, bool run = false) {
        MemberRow row;
        row.session_id = std::move(id);
        row.run = run;
        return row;
    };
    plugins::ObserverEventDeriver deriver;
    auto tab = Tab("t1", "root", true);
    tab.members = {member("root")};
    auto events = deriver.Derive({tab});
    // One session is where a tab starts: nothing said.
    CHECK(Kinds(events) == std::vector<Kind>{Kind::TabOpened, Kind::SessionMetadata,
                                             Kind::FocusChanged});

    tab.members.push_back(member("child"));
    events = deriver.Derive({tab});
    REQUIRE(Kinds(events) == std::vector<Kind>{Kind::UnitMembers});
    CHECK(events[0].tab.tab_id == "t1");
    CHECK(events[0].sessions == 2);
    // A run another client started is not the unit's: no change.
    tab.members.push_back(member("bash-run", /*run=*/true));
    CHECK(deriver.Derive({tab}).empty());

    // A tab that opens on a unit of several says so with its opening.
    auto group = Tab("t2", "m1");
    group.members = {member("m1"), member("m2"), member("m3")};
    events = deriver.Derive({tab, group});
    REQUIRE(Kinds(events) ==
            std::vector<Kind>{Kind::TabOpened, Kind::SessionMetadata, Kind::UnitMembers});
    CHECK(events[2].sessions == 3);

    // Delivered as OnUnitMembers.
    struct Counter final : plugins::Observer {
        int last = 0;
        void OnUnitMembers(const plugins::TabInfo&, int sessions) override { last = sessions; }
    };
    plugins::ObserverRegistry registry;
    auto counter = std::make_unique<Counter>();
    Counter* seen = counter.get();
    registry.Register(std::move(counter));
    plugins::ObserverDispatcher dispatcher(registry);
    dispatcher.Deliver(events);
    CHECK(seen->last == 3);
}
