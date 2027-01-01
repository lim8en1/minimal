// Pure tier for the client's units of work (unit_index.hpp): the member
// index fed by launch events, listings and the status watch, its bound, and
// the navigation rules over a unit's rows. No server, no clock.

#include <map>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "minimal/client/unit_index.hpp"

using minimal::client::MemberMove;
using minimal::client::MemberMoveTarget;
using minimal::client::MemberRow;
using minimal::client::MemberState;
using minimal::client::ShouldFollow;
using minimal::client::UnitIndex;
namespace v1 = minimal::v1;

namespace {

// Each launch's generation, as the server numbers them: a new launch is a
// new one; an end ends the session's latest (LatestLaunch).
std::map<std::string, std::uint64_t>& Launches() {
    static std::map<std::string, std::uint64_t> launches;
    return launches;
}

std::uint64_t LatestLaunch(const std::string& id) {
    const auto it = Launches().find(id);
    return it == Launches().end() ? 0 : it->second;
}

v1::SessionLaunchedEvent Launched(const std::string& id, const std::string& by,
                                  const std::string& root, int depth,
                                  const std::string& title = "") {
    static std::uint64_t generations = 0;
    v1::SessionLaunchedEvent evt;
    evt.set_generation(Launches()[id] = ++generations);
    evt.set_session_id(id);
    evt.set_launched_by_session_id(by);
    evt.set_root_session_id(root);
    evt.set_depth(depth);
    evt.set_title(title);
    evt.set_owned(true);
    return evt;
}

v1::SessionStatus Status(const std::string& id, const std::string& by, const std::string& root,
                         int depth, v1::SessionLiveState state, const std::string& group = "") {
    v1::SessionStatus status;
    status.set_session_id(id);
    status.set_launched_by_session_id(by);
    status.set_root_session_id(root);
    status.set_depth(depth);
    status.set_live_state(state);
    status.set_group_id(group);
    return status;
}

std::vector<std::string> Ids(const std::vector<const minimal::client::MemberStatus*>& rows) {
    std::vector<std::string> out;
    for (const auto* row : rows) out.push_back(row->session_id);
    return out;
}

MemberRow Row(const std::string& id, const std::string& by = "") {
    MemberRow row;
    row.session_id = id;
    row.launched_by = by;
    return row;
}

}  // namespace

TEST_CASE("UnitIndex: launches build the tree in launch order, once per session",
          "[unit_index]") {
    UnitIndex index;
    index.OnLaunched(Launched("a", "root", "root", 1, "explore"));
    index.OnLaunched(Launched("b", "root", "root", 1));
    index.OnLaunched(Launched("a1", "a", "root", 2));
    // Announced again (a continue): one row.
    index.OnLaunched(Launched("a", "root", "root", 1, "a later title"));
    CHECK(index.size() == 3);
    CHECK(Ids(index.Subtree("root")) == std::vector<std::string>{"a", "a1", "b"});
    CHECK(Ids(index.Subtree("a")) == std::vector<std::string>{"a1"});
    CHECK(index.Find("a")->title == "explore");   // the first title stands
    CHECK(index.Find("a")->state == MemberState::kRunning);
    CHECK(index.IsWithin("a1", "root"));
    CHECK(index.IsWithin("a1", "a1"));
    CHECK_FALSE(index.IsWithin("b", "a"));
    CHECK_FALSE(index.IsWithin("stranger", "root"));
}

TEST_CASE("UnitIndex: a task's end marks done, failed or gone; a continue clears it",
          "[unit_index]") {
    UnitIndex index;
    index.OnLaunched(Launched("ok", "root", "root", 1));
    index.OnLaunched(Launched("bad", "root", "root", 1));
    index.OnLaunched(Launched("gone", "root", "root", 1));
    const auto end = [&](const std::string& id, v1::StopReason reason, bool session_ended) {
        v1::SessionLaunchEndedEvent evt;
        evt.set_session_id(id);
        evt.set_generation(LatestLaunch(id));
        evt.set_stop_reason(reason);
        evt.set_session_ended(session_ended);
        index.OnLaunchEnded(evt);
    };
    end("ok", v1::STOP_REASON_END_TURN, false);
    end("bad", v1::STOP_REASON_MAX_TOKENS, false);
    end("gone", v1::STOP_REASON_UNSPECIFIED, true);   // ended with no task: not a failure
    end("never-announced", v1::STOP_REASON_END_TURN, false);
    CHECK(index.Find("ok")->state == MemberState::kDone);
    CHECK_FALSE(index.Find("ok")->failed);
    CHECK(index.Find("bad")->failed);
    CHECK(index.Find("gone")->state == MemberState::kGone);
    CHECK_FALSE(index.Find("gone")->failed);
    CHECK(index.Find("never-announced") == nullptr);
    index.OnLaunched(Launched("bad", "root", "root", 1));   // continued
    CHECK_FALSE(index.Find("bad")->failed);
}

TEST_CASE("UnitIndex: a launch's copies from several streams, in any order, never undo its end",
          "[unit_index][regression]") {
    // A launch is announced on every owning ancestor's stream, and those
    // interleave as they will: a late copy of its start set an ended member
    // running again, and a copy of its task's end undid the session's.
    UnitIndex index;
    const auto end_of = [](const v1::SessionLaunchedEvent& launch, v1::StopReason reason,
                           bool session_ended) {
        v1::SessionLaunchEndedEvent evt;
        evt.set_session_id(launch.session_id());
        evt.set_generation(launch.generation());
        evt.set_stop_reason(reason);
        evt.set_session_ended(session_ended);
        return evt;
    };
    const auto first = Launched("a", "root", "root", 1);
    const auto task_end = end_of(first, v1::STOP_REASON_MAX_TOKENS, false);
    CHECK(index.OnLaunched(first));
    CHECK(index.OnLaunchEnded(task_end));
    CHECK_FALSE(index.OnLaunched(first));   // the other stream's copy
    CHECK(index.Find("a")->state == MemberState::kDone);
    CHECK(index.Find("a")->failed);
    // The session's end supersedes its task's; the task said how it went.
    CHECK(index.OnLaunchEnded(end_of(first, v1::STOP_REASON_UNSPECIFIED, true)));
    CHECK_FALSE(index.OnLaunchEnded(task_end));
    CHECK(index.Find("a")->state == MemberState::kGone);
    CHECK(index.Find("a")->failed);

    // A continue is a new launch; the old one's copies are old news.
    const auto second = Launched("a", "root", "root", 1);
    CHECK(index.OnLaunched(second));
    CHECK_FALSE(index.OnLaunched(first));
    CHECK_FALSE(index.OnLaunchEnded(task_end));
    CHECK(index.Find("a")->state == MemberState::kRunning);
    CHECK_FALSE(index.Find("a")->failed);

    // An end that outran its start across streams: the start is old news.
    const auto third = Launched("a", "root", "root", 1);
    CHECK(index.OnLaunchEnded(end_of(third, v1::STOP_REASON_END_TURN, false)));
    CHECK_FALSE(index.OnLaunched(third));
    CHECK(index.Find("a")->state == MemberState::kDone);
    CHECK_FALSE(index.Find("a")->failed);

    // The session's end before its task's: gone, and failed as the task says.
    const auto fourth = Launched("a", "root", "root", 1);
    CHECK(index.OnLaunched(fourth));
    CHECK(index.OnLaunchEnded(end_of(fourth, v1::STOP_REASON_UNSPECIFIED, true)));
    CHECK(index.OnLaunchEnded(end_of(fourth, v1::STOP_REASON_MAX_TOKENS, false)));
    CHECK(index.Find("a")->state == MemberState::kGone);
    CHECK(index.Find("a")->failed);

    // Ends before any start (a stream that joined after it, the start still
    // on another): the member arrives ended, not running.
    const auto late = Launched("b", "root", "root", 1);
    CHECK_FALSE(index.OnLaunchEnded(end_of(late, v1::STOP_REASON_MAX_TOKENS, false)));
    CHECK_FALSE(index.OnLaunchEnded(end_of(late, v1::STOP_REASON_MAX_TOKENS, false)));
    CHECK(index.Find("b") == nullptr);
    CHECK_FALSE(index.OnLaunched(late));
    REQUIRE(index.Find("b") != nullptr);
    CHECK(index.Find("b")->state == MemberState::kDone);
    CHECK(index.Find("b")->failed);
    CHECK(index.Find("b")->launched_by == "root");
    // An older launch's early end says nothing of a newer launch.
    const auto stale = Launched("c", "root", "root", 1);
    const auto fresh = Launched("c", "root", "root", 1);
    CHECK_FALSE(index.OnLaunchEnded(end_of(stale, v1::STOP_REASON_END_TURN, true)));
    CHECK(index.OnLaunched(fresh));
    CHECK(index.Find("c")->state == MemberState::kRunning);
}

TEST_CASE("UnitIndex: a watch status replaces the row; removed drops it", "[unit_index]") {
    UnitIndex index;
    index.OnLaunched(Launched("a", "root", "root", 1, "explore"));
    index.OnWatchStatus(Status("a", "root", "root", 1, v1::SESSION_LIVE_STATE_WAITING));
    CHECK(index.Find("a")->state == MemberState::kWaiting);
    CHECK(index.Find("a")->title == "explore");   // an unnamed status keeps the label
    // A member no stream of ours announced (launched under one we hold no
    // stream to) arrives from the watch alone.
    index.OnWatchStatus(Status("deep", "a", "root", 2, v1::SESSION_LIVE_STATE_RUNNING));
    CHECK(Ids(index.Subtree("root")) == std::vector<std::string>{"a", "deep"});
    v1::SessionStatus removed;
    removed.set_session_id("deep");
    removed.set_removed(true);
    index.OnWatchStatus(removed);
    CHECK(index.Find("deep") == nullptr);
}

TEST_CASE("UnitIndex: a snapshot marks what it leaves out gone, except what a truncated one did",
          "[unit_index]") {
    UnitIndex index;
    index.OnLaunched(Launched("stale", "root", "root", 1));
    index.OnLaunched(Launched("other-unit", "top2", "top2", 1));
    v1::SessionStatusSnapshot snapshot;
    *snapshot.add_members() = Status("fresh", "root", "root", 1, v1::SESSION_LIVE_STATE_IDLE);
    snapshot.set_truncated(true);
    const std::uint64_t stale_heard = index.Find("stale")->heard;
    index.OnWatchSnapshot("root", "", snapshot);
    CHECK(index.Find("stale") != nullptr);   // truncated: arrives when it next changes
    CHECK(index.Find("fresh") != nullptr);
    CHECK(index.Find("stale")->state == MemberState::kRunning);
    CHECK(index.Find("stale")->heard == stale_heard);   // left as it was
    snapshot.set_truncated(false);
    const std::uint64_t before_full = index.Stamp();
    index.OnWatchSnapshot("root", "", snapshot);
    CHECK(index.Find("stale")->heard > before_full);    // the snapshot's word, now
    // Not live any more, yet a member still: its row is stored (a removal
    // is a status of its own).
    REQUIRE(index.Find("stale") != nullptr);
    CHECK(index.Find("stale")->state == MemberState::kGone);
    CHECK(Ids(index.Subtree("root")) == std::vector<std::string>{"stale", "fresh"});
    CHECK(index.Find("fresh")->state == MemberState::kIdle);
    CHECK(index.Find("other-unit") != nullptr);   // another scope: untouched

    // A group's scope is its members and the sessions under them.
    v1::SessionStatusSnapshot group;
    *group.add_members() = Status("m1", "", "", 0, v1::SESSION_LIVE_STATE_RUNNING, "g");
    *group.add_members() = Status("m1-child", "m1", "m1", 1, v1::SESSION_LIVE_STATE_IDLE, "g");
    index.OnWatchSnapshot("", "g", group);
    index.OnWatchStatus(Status("m2", "", "", 0, v1::SESSION_LIVE_STATE_RUNNING, "g"));
    CHECK(Ids(index.GroupMembers("g")) == std::vector<std::string>{"m1", "m2"});
    CHECK(index.GroupOf("m1-child") == "g");
    v1::SessionStatusSnapshot shrunk;
    *shrunk.add_members() = Status("m2", "", "", 0, v1::SESSION_LIVE_STATE_IDLE, "g");
    index.OnWatchSnapshot("", "g", shrunk);
    CHECK(Ids(index.GroupMembers("g")) == std::vector<std::string>{"m1", "m2"});
    CHECK(index.Find("m1")->state == MemberState::kGone);
    CHECK(index.Find("m1-child")->state == MemberState::kGone);
    CHECK(index.Find("m2")->state == MemberState::kIdle);
}

TEST_CASE("UnitIndex: a stored group's members survive the watch's empty first snapshot",
          "[unit_index]") {
    // A group opened from the store after a server restart: the listing says
    // who its members are, and the watch -- live only -- knows none of them.
    UnitIndex index;
    for (const std::string id : {"m1", "m2"}) {
        v1::SessionSummary row;
        row.set_session_id(id);
        row.set_group_id("g");
        row.set_live_state(v1::SESSION_LIVE_STATE_NOT_LIVE);
        index.OnListed(row, index.Stamp());
    }
    const std::uint64_t before = index.Stamp();   // a listing asked for now...
    index.OnWatchSnapshot("", "g", v1::SessionStatusSnapshot{});
    CHECK(Ids(index.GroupMembers("g")) == std::vector<std::string>{"m1", "m2"});
    CHECK(index.Find("m1")->state == MemberState::kGone);
    CHECK(index.Find("m1")->heard > before);
    // ...answered after the snapshot said m1 is not live: the older word.
    v1::SessionSummary late;
    late.set_session_id("m1");
    late.set_group_id("g");
    late.set_live_state(v1::SESSION_LIVE_STATE_RUNNING);
    index.OnListed(late, before);
    CHECK(index.Find("m1")->state == MemberState::kGone);
}

TEST_CASE("UnitIndex: a launch under a group's member is in the member's group",
          "[unit_index]") {
    UnitIndex index;
    index.OnWatchStatus(Status("m1", "", "", 0, v1::SESSION_LIVE_STATE_RUNNING, "g"));
    index.OnLaunched(Launched("sub", "m1", "m1", 1));
    CHECK(index.Find("sub")->group_id == "g");
    CHECK(index.GroupOf("sub") == "g");
    CHECK(index.GroupOf("stranger").empty());
}

TEST_CASE("UnitIndex: a listing row says where a stored session sits", "[unit_index]") {
    UnitIndex index;
    v1::SessionSummary row;
    row.set_session_id("child");
    row.set_launched_by_session_id("root");
    row.set_root_session_id("root");
    row.set_depth(1);
    row.set_name("stored child");
    row.set_live_state(v1::SESSION_LIVE_STATE_NOT_LIVE);
    row.mutable_outcome()->set_failure("the tool gave up");
    index.OnListed(row, index.Stamp());
    CHECK(index.Find("child")->state == MemberState::kGone);
    CHECK(index.Find("child")->failed);
    CHECK(index.Find("child")->title == "stored child");
    CHECK_FALSE(index.Find("child")->run);
    // A run its launcher's process started: launched, yet its own unit's top.
    v1::SessionSummary run;
    run.set_session_id("run");
    run.set_launched_by_session_id("root");
    run.set_is_live(true);
    index.OnListed(run, index.Stamp());
    CHECK(index.Find("run")->run);
    CHECK(index.Find("run")->state == MemberState::kIdle);
}

TEST_CASE("UnitIndex: bounded -- an ended member is evicted before a live one, oldest first",
          "[unit_index]") {
    UnitIndex index(/*capacity=*/3);
    index.OnLaunched(Launched("live-old", "root", "root", 1));
    index.OnLaunched(Launched("ended-old", "root", "root", 1));
    index.OnLaunched(Launched("ended-new", "root", "root", 1));
    for (const char* id : {"ended-old", "ended-new"}) {
        v1::SessionLaunchEndedEvent evt;
        evt.set_session_id(id);
        evt.set_generation(LatestLaunch(id));
        evt.set_stop_reason(v1::STOP_REASON_END_TURN);
        index.OnLaunchEnded(evt);
    }
    index.OnLaunched(Launched("new", "root", "root", 1));
    CHECK(index.size() == 3);
    CHECK(index.Find("ended-old") == nullptr);
    CHECK(index.Find("live-old") != nullptr);
    CHECK(index.Find("ended-new") != nullptr);
    // The other ended one next; then, nothing ended left, the oldest live
    // one. Never more than the bound.
    index.OnLaunched(Launched("newer", "root", "root", 1));
    index.OnLaunched(Launched("newest", "root", "root", 1));
    CHECK(index.size() == 3);
    CHECK(index.Find("newest") != nullptr);
}

TEST_CASE("UnitIndex: bounded -- a launcher outlasts what it launched", "[unit_index]") {
    // The ended launcher was the oldest ended row and went first, leaving
    // its live child held, counted, and out of the unit's tree.
    UnitIndex index(/*capacity=*/3);
    index.OnLaunched(Launched("mid", "root", "root", 1));
    index.OnLaunched(Launched("leaf", "mid", "root", 2));
    index.OnLaunched(Launched("other", "root", "root", 1));
    for (const char* id : {"mid", "other"}) {
        v1::SessionLaunchEndedEvent ended;
        ended.set_session_id(id);
        ended.set_generation(LatestLaunch(id));
        ended.set_stop_reason(v1::STOP_REASON_END_TURN);
        index.OnLaunchEnded(ended);
    }
    index.OnLaunched(Launched("new", "root", "root", 1));
    CHECK(index.size() == 3);
    CHECK(index.Find("other") == nullptr);   // ended, and launched nothing
    REQUIRE(index.Find("mid") != nullptr);
    CHECK(index.Find("leaf") != nullptr);
    CHECK(index.IsWithin("leaf", "root"));
}

TEST_CASE("UnitIndex: a launch-link cycle does not hang the tree walk", "[unit_index]") {
    UnitIndex index;
    index.OnLaunched(Launched("x", "y", "root", 1));
    index.OnLaunched(Launched("y", "x", "root", 1));
    CHECK(index.Subtree("x").size() == 1);
    CHECK_FALSE(index.IsWithin("x", "root"));
}

TEST_CASE("MemberMoveTarget: up, down, to the root, and sibling steps that wrap",
          "[unit_index][navigation]") {
    // root
    //  ├ a
    //  │ └ a1
    //  ├ b
    //  └ c
    const std::vector<MemberRow> rows = {Row("root"), Row("a", "root"), Row("a1", "a"),
                                         Row("b", "root"), Row("c", "root")};
    // Rows come in launch order; the tree lists siblings newest first, and
    // the steps go the way the tree reads: next is the row below.
    CHECK(MemberMoveTarget(rows, "a1", MemberMove::kLauncher) == "a");
    CHECK(MemberMoveTarget(rows, "root", MemberMove::kLauncher).empty());
    CHECK(MemberMoveTarget(rows, "root", MemberMove::kFirstChild) == "c");   // the top one
    CHECK(MemberMoveTarget(rows, "a", MemberMove::kFirstChild) == "a1");
    CHECK(MemberMoveTarget(rows, "b", MemberMove::kFirstChild).empty());
    CHECK(MemberMoveTarget(rows, "a1", MemberMove::kRoot) == "root");
    CHECK(MemberMoveTarget(rows, "root", MemberMove::kRoot).empty());   // already there
    CHECK(MemberMoveTarget(rows, "c", MemberMove::kNextSibling) == "b");
    CHECK(MemberMoveTarget(rows, "a", MemberMove::kNextSibling) == "c");   // wraps
    CHECK(MemberMoveTarget(rows, "a", MemberMove::kPreviousSibling) == "b");
    CHECK(MemberMoveTarget(rows, "a1", MemberMove::kNextSibling).empty());   // an only child
    CHECK(MemberMoveTarget(rows, "stranger", MemberMove::kRoot).empty());
}

TEST_CASE("MemberMoveTarget: siblings step in the tree's order -- waiting, running, idle, done",
          "[unit_index][navigation]") {
    std::vector<MemberRow> rows = {Row("root"), Row("done", "root"), Row("waits", "root"),
                                   Row("idle", "root"), Row("runs", "root"), Row("gone", "root")};
    rows[1].state = MemberState::kDone;
    rows[2].state = MemberState::kWaiting;
    rows[3].state = MemberState::kIdle;
    rows[4].state = MemberState::kRunning;
    rows[5].state = MemberState::kGone;
    CHECK(MemberMoveTarget(rows, "root", MemberMove::kFirstChild) == "waits");
    CHECK(MemberMoveTarget(rows, "waits", MemberMove::kNextSibling) == "runs");
    CHECK(MemberMoveTarget(rows, "runs", MemberMove::kNextSibling) == "idle");
    CHECK(MemberMoveTarget(rows, "idle", MemberMove::kNextSibling) == "done");
    CHECK(MemberMoveTarget(rows, "done", MemberMove::kNextSibling) == "gone");
    CHECK(MemberMoveTarget(rows, "waits", MemberMove::kPreviousSibling) == "gone");   // wraps
}

TEST_CASE("MemberMoveTarget: within a rank, the tree's keys -- launched, then last activity",
          "[unit_index][navigation]") {
    // The tree lists live siblings newest launched first and stored ones by
    // last activity; the order this client first heard of them is neither.
    std::vector<MemberRow> rows = {Row("root"), Row("old", "root"), Row("new", "root"),
                                   Row("mid", "root"), Row("fresh", "root"),
                                   Row("s-busy", "root"), Row("s-quiet", "root")};
    rows[1].created_at_unix_ms = 10;
    rows[2].created_at_unix_ms = 30;
    rows[3].created_at_unix_ms = 20;   // heard after "new", launched before it
    // "fresh": no listing has named it -- just launched, so newest.
    for (std::size_t i = 1; i <= 4; ++i) rows[i].state = MemberState::kRunning;
    rows[5].state = MemberState::kGone;
    rows[5].created_at_unix_ms = 1;
    rows[5].updated_at_unix_ms = 90;   // the stored: last activity, not launch
    rows[6].state = MemberState::kGone;
    rows[6].created_at_unix_ms = 2;
    rows[6].updated_at_unix_ms = 50;
    CHECK(MemberMoveTarget(rows, "root", MemberMove::kFirstChild) == "fresh");
    CHECK(MemberMoveTarget(rows, "fresh", MemberMove::kNextSibling) == "new");
    CHECK(MemberMoveTarget(rows, "new", MemberMove::kNextSibling) == "mid");
    CHECK(MemberMoveTarget(rows, "mid", MemberMove::kNextSibling) == "old");
    CHECK(MemberMoveTarget(rows, "old", MemberMove::kNextSibling) == "s-busy");
    CHECK(MemberMoveTarget(rows, "s-busy", MemberMove::kNextSibling) == "s-quiet");

    // A row naming itself as its launcher is a top, not its own child.
    const std::vector<MemberRow> loop = {Row("self", "self"), Row("kid", "self")};
    CHECK(MemberMoveTarget(loop, "self", MemberMove::kFirstChild) == "kid");
    CHECK(MemberMoveTarget(loop, "self", MemberMove::kLauncher).empty());
}

TEST_CASE("MemberMoveTarget: a group's members are siblings; a pop-out's root has no launcher",
          "[unit_index][navigation]") {
    // Two group members (no launcher), one with a child.
    const std::vector<MemberRow> group = {Row("m1"), Row("m1a", "m1"), Row("m2")};
    CHECK(MemberMoveTarget(group, "m1", MemberMove::kNextSibling) == "m2");
    CHECK(MemberMoveTarget(group, "m1a", MemberMove::kRoot) == "m1");
    CHECK(MemberMoveTarget(group, "m1", MemberMove::kLauncher).empty());
    // A popped-out member: its launcher is outside the tab's rows.
    const std::vector<MemberRow> popped = {Row("a", "root"), Row("a1", "a")};
    CHECK(MemberMoveTarget(popped, "a", MemberMove::kLauncher).empty());
    CHECK(MemberMoveTarget(popped, "a1", MemberMove::kRoot) == "a");
}

TEST_CASE("MemberPathOf: the unit's root first, the member last, titles as known",
          "[unit_index][navigation]") {
    std::vector<MemberRow> rows = {Row("root"), Row("a", "root"), Row("a1", "a"), Row("b", "root")};
    rows[0].title = "auth-refactor";
    rows[1].title = "  explore-api\nTASK - find every caller\nDONE - when listed";   // a task
    const auto path = minimal::client::MemberPathOf(rows, "a1");
    REQUIRE(path.size() == 3);
    CHECK(path[0].session_id == "root");
    CHECK(path[0].title == "auth-refactor");
    CHECK(path[1].title == "explore-api");   // its first line, as a label
    CHECK(path[2].session_id == "a1");
    CHECK(path[2].title.empty());   // not named yet
    // The root alone; not a member at all.
    CHECK(minimal::client::MemberPathOf(rows, "root").size() == 1);
    CHECK(minimal::client::MemberPathOf(rows, "stranger").empty());
    // A popped-out member tops its tab: its launcher is outside the rows.
    const std::vector<MemberRow> popped = {Row("a", "root"), Row("a1", "a")};
    const auto from_popped = minimal::client::MemberPathOf(popped, "a1");
    REQUIRE(from_popped.size() == 2);
    CHECK(from_popped.front().session_id == "a");
    // A malformed chain (a cycle) ends at the first member seen twice, in a
    // unit larger than the cycle too.
    const std::vector<MemberRow> cycle = {Row("root"), Row("x", "y"), Row("y", "x"), Row("z", "z")};
    const auto looped = minimal::client::MemberPathOf(cycle, "x");
    REQUIRE(looped.size() == 2);
    CHECK(looped[0].session_id == "y");
    CHECK(looped[1].session_id == "x");
    CHECK(minimal::client::MemberPathOf(cycle, "z").size() == 1);   // launched itself
    // A title is a label: no control character reaches it.
    std::vector<MemberRow> escaped = {Row("root")};
    escaped[0].title = "evil\x1b]0;pwned\x07 name";
    const auto clean = minimal::client::MemberPathOf(escaped, "root");
    REQUIRE(clean.size() == 1);
    CHECK(clean[0].title.find('\x1b') == std::string::npos);
    CHECK(clean[0].title.find('\x07') == std::string::npos);
}

TEST_CASE("ShouldFollow: only on, only from the launcher, only over an empty prompt",
          "[unit_index][follow]") {
    CHECK(ShouldFollow(true, true, true));
    CHECK_FALSE(ShouldFollow(false, true, true));
    CHECK_FALSE(ShouldFollow(true, false, true));
    CHECK_FALSE(ShouldFollow(true, true, false));
}

TEST_CASE("UnitIndex: a listing asked for before newer word of a member does not undo it",
          "[unit_index]") {
    UnitIndex index;
    v1::SessionSummary row;
    row.set_session_id("a");
    row.set_launched_by_session_id("root");
    row.set_root_session_id("root");
    row.set_depth(1);
    row.set_live_state(v1::SESSION_LIVE_STATE_RUNNING);
    // Asked for, then the member ended (a launch-ended event), then the page
    // arrived: the end stands.
    const auto stamp = index.Stamp();
    index.OnLaunched(Launched("a", "root", "root", 1));
    v1::SessionLaunchEndedEvent ended;
    ended.set_session_id("a");
    ended.set_generation(LatestLaunch("a"));
    ended.set_stop_reason(v1::STOP_REASON_END_TURN);
    index.OnLaunchEnded(ended);
    index.OnListed(row, stamp);
    CHECK(index.Find("a")->state == MemberState::kDone);
    // A listing asked for after it is the news.
    index.OnListed(row, index.Stamp());
    CHECK(index.Find("a")->state == MemberState::kRunning);
    // A live member's stored failure is its last turn's, not this one's.
    row.mutable_outcome()->set_failure("earlier");
    index.OnListed(row, index.Stamp());
    CHECK_FALSE(index.Find("a")->failed);
}

TEST_CASE("UnitIndex: an older listing landing after a newer one does not undo it",
          "[unit_index]") {
    // A row first learned from a listing was never heard, so any listing
    // passed the stamp check -- an older overlapping page overwrote it.
    UnitIndex index;
    const auto older = index.Stamp();
    index.OnLaunched(Launched("other", "root", "root", 1));   // live news between
    const auto newer = index.Stamp();
    REQUIRE(newer > older);
    v1::SessionSummary row;
    row.set_session_id("a");
    row.set_launched_by_session_id("root");
    row.set_root_session_id("root");
    row.set_depth(1);
    row.set_live_state(v1::SESSION_LIVE_STATE_ENDED);
    index.OnListed(row, newer);
    row.set_live_state(v1::SESSION_LIVE_STATE_RUNNING);
    index.OnListed(row, older);
    CHECK(index.Find("a")->state == MemberState::kDone);
}

TEST_CASE("UnitIndex: an older listing landing late does not revert a newer one's title",
          "[unit_index]") {
    UnitIndex index;
    const auto older = index.Stamp();
    index.OnLaunched(Launched("other", "root", "root", 1));   // live news between
    const auto newer = index.Stamp();
    REQUIRE(newer > older);
    v1::SessionSummary row;
    row.set_session_id("a");
    row.set_launched_by_session_id("root");
    row.set_root_session_id("root");
    row.set_depth(1);
    row.set_name("renamed");
    row.set_updated_at_unix_ms(2000);
    index.OnListed(row, newer);
    row.set_name("first name");
    row.set_updated_at_unix_ms(1000);
    index.OnListed(row, older);
    CHECK(index.Find("a")->title == "renamed");
    CHECK(index.Find("a")->updated_at_unix_ms == 2000);
}

TEST_CASE("UnitIndex: a session's end is not undone by its launch's late task end",
          "[unit_index]") {
    UnitIndex index;
    index.OnLaunched(Launched("a", "root", "root", 1));
    index.OnEnded("a");
    REQUIRE(index.Find("a")->state == MemberState::kGone);
    v1::SessionLaunchEndedEvent task_end;
    task_end.set_session_id("a");
    task_end.set_generation(LatestLaunch("a"));
    task_end.set_stop_reason(v1::STOP_REASON_END_TURN);
    index.OnLaunchEnded(task_end);
    CHECK(index.Find("a")->state == MemberState::kGone);
}

TEST_CASE("UnitIndex: a listing asked for before a watch rename does not revert it",
          "[unit_index][regression]") {
    UnitIndex index;
    const auto asked = index.Stamp();
    auto status = Status("a", "root", "root", 1, v1::SESSION_LIVE_STATE_IDLE);
    status.set_name("renamed");
    index.OnWatchStatus(status);
    v1::SessionSummary row;
    row.set_session_id("a");
    row.set_launched_by_session_id("root");
    row.set_root_session_id("root");
    row.set_depth(1);
    row.set_name("first name");
    index.OnListed(row, asked);
    CHECK(index.Find("a")->title == "renamed");
}

TEST_CASE("UnitIndex: an ended session stays gone past a launch end of an unseen generation",
          "[unit_index][regression]") {
    // A listed row knows no launch generation: a task end with one reset the
    // session's end as a newer launch's, and the row read kDone.
    UnitIndex index;
    v1::SessionSummary row;
    row.set_session_id("a");
    row.set_launched_by_session_id("root");
    row.set_root_session_id("root");
    row.set_depth(1);
    row.set_is_live(true);
    index.OnListed(row, index.Stamp());
    index.OnEnded("a");
    v1::SessionLaunchEndedEvent task_end;
    task_end.set_session_id("a");
    task_end.set_generation(5);
    task_end.set_stop_reason(v1::STOP_REASON_END_TURN);
    index.OnLaunchEnded(task_end);
    CHECK(index.Find("a")->state == MemberState::kGone);
}

TEST_CASE("UnitIndex: a run group's member is the group's work, not a stray run",
          "[unit_index]") {
    UnitIndex index;
    v1::SessionSummary member;
    member.set_session_id("m");
    member.set_launched_by_session_id("runner");
    member.set_group_id("g");
    member.set_is_live(true);
    index.OnListed(member, index.Stamp());
    CHECK_FALSE(index.Find("m")->run);
    CHECK(index.GroupMembers("g").size() == 1);
}
