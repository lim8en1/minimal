// The registry's status hub (agent/session_status_hub.hpp) on its own: scope
// filtering, the snapshot-then-changes order, the bounds. Single-threaded --
// every Next() has its batch ready -- except the two cross-thread cases at the
// end, whose assertions all run on the test's thread.

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "minimal/agent/session_status_hub.hpp"
#include "minimal/common/clock.hpp"

using namespace minimal;
using namespace std::chrono_literals;

namespace {

agent::StatusMember Member(std::string id, std::string root = "", int depth = 0,
                           std::string group = "", std::string project = "/work") {
    agent::StatusMember member;
    member.session_id = std::move(id);
    member.root_session_id = std::move(root);
    member.depth = depth;
    member.group_id = std::move(group);
    member.project_root = std::move(project);
    return member;
}

agent::StatusScope Unit(std::string root) {
    return agent::StatusScope{agent::StatusScope::Kind::kUnit, std::move(root)};
}
agent::StatusScope Group(std::string group) {
    return agent::StatusScope{agent::StatusScope::Kind::kGroup, std::move(group)};
}

std::vector<std::string> Ids(const agent::SessionStatusHub::Batch& batch) {
    std::vector<std::string> ids;
    for (const auto& member : batch.members) ids.push_back(member.session_id);
    return ids;
}

std::set<std::string> IdSet(const agent::SessionStatusHub::Batch& batch) {
    const auto ids = Ids(batch);
    return {ids.begin(), ids.end()};
}

// A batch that must already be there: no wait.
agent::SessionStatusHub::Batch Take(agent::SessionStatusHub::Watch& watch) {
    auto batch = watch.Next(0ms);
    REQUIRE(batch.has_value());
    return *batch;
}

}  // namespace

TEST_CASE("a unit watch holds its root and everything under it; a group watch its members "
          "and theirs, across projects",
          "[status_hub]") {
    const auto hub = agent::SessionStatusHub::Make();
    hub->Joined(Member("root"));
    hub->Joined(Member("child", "root", 1));
    hub->Joined(Member("grandchild", "root", 2, "", "/elsewhere"));
    hub->Joined(Member("other-root"));
    hub->Joined(Member("other-child", "other-root", 1));
    // A group: two members in two projects, one with a child of its own.
    hub->Joined(Member("member-a", "", 0, "g1", "/repo-a"));
    hub->Joined(Member("member-b", "", 0, "g1", "/repo-b"));
    hub->Joined(Member("member-b-child", "member-b", 1, "g1", "/repo-b"));
    hub->Joined(Member("outsider", "", 0, "g2"));

    auto unit = hub->Open(Unit("root"));
    auto group = hub->Open(Group("g1"));
    const auto unit_snapshot = Take(*unit);
    CHECK(unit_snapshot.snapshot);
    CHECK_FALSE(unit_snapshot.resync);
    CHECK(IdSet(unit_snapshot) == std::set<std::string>{"root", "child", "grandchild"});
    CHECK(unit_snapshot.removed.empty());
    const auto group_snapshot = Take(*group);
    CHECK(IdSet(group_snapshot) == std::set<std::string>{"member-a", "member-b", "member-b-child"});

    // Changes reach only the watches whose scope holds the member.
    hub->Changed("other-child");
    hub->Changed("outsider");
    CHECK_FALSE(unit->Next(0ms).has_value());
    CHECK_FALSE(group->Next(0ms).has_value());
    hub->Changed("grandchild");
    hub->Changed("member-b-child");
    CHECK(Ids(Take(*unit)) == std::vector<std::string>{"grandchild"});
    CHECK(Ids(Take(*group)) == std::vector<std::string>{"member-b-child"});

    SECTION("a member's child that started without the group is in it through its top, "
            "and stays when the hub forgets the top") {
        hub->Joined(Member("member-a-child", "member-a", 1));
        CHECK(Ids(Take(*group)) == std::vector<std::string>{"member-a-child"});
        hub->Forgotten({"member-a"});
        CHECK(Take(*group).removed == std::vector<std::string>{"member-a"});
        hub->Changed("member-a-child");
        CHECK(Ids(Take(*group)) == std::vector<std::string>{"member-a-child"});
        auto fresh = hub->Open(Group("g1"));
        CHECK(IdSet(Take(*fresh)) ==
              std::set<std::string>{"member-a-child", "member-b", "member-b-child"});
    }
    SECTION("a live session added to the group joins the group's watch, with what is under it") {
        hub->Joined(Member("late", ""));
        hub->Joined(Member("late-child", "late", 1));
        CHECK_FALSE(group->Next(0ms).has_value());
        hub->Regrouped({"late"}, "g1");
        CHECK(IdSet(Take(*group)) == std::set<std::string>{"late", "late-child"});
        CHECK_FALSE(unit->Next(0ms).has_value());
    }
}

TEST_CASE("a watch's changes follow its snapshot oldest first, each member once",
          "[status_hub]") {
    const auto hub = agent::SessionStatusHub::Make();
    hub->Joined(Member("root"));
    hub->Joined(Member("a", "root", 1));
    auto watch = hub->Open(Unit("root"));
    // A change before the snapshot is taken is in the snapshot, not after it.
    hub->Changed("a");
    const auto snapshot = Take(*watch);
    CHECK(snapshot.snapshot);
    CHECK(IdSet(snapshot) == std::set<std::string>{"root", "a"});
    CHECK_FALSE(watch->Next(0ms).has_value());

    hub->Joined(Member("b", "root", 1));  // joins the scope
    hub->Changed("a");
    hub->Changed("b");                    // already queued: once
    hub->Changed("root");
    hub->Left("a", agent::SessionLabels{"a-name", "main", "Main", "p/m"});  // already queued
    const auto changes = Take(*watch);
    CHECK_FALSE(changes.snapshot);
    CHECK(Ids(changes) == std::vector<std::string>{"b", "a", "root"});
    // A member read when the batch is taken: `a` is ended in it.
    REQUIRE(changes.members[1].ended.has_value());
    CHECK(changes.members[1].ended->labels.name == "a-name");
    CHECK_FALSE(watch->Next(0ms).has_value());

    // Forgotten supersedes a queued change.
    hub->Changed("b");
    hub->Forgotten({"b"});
    const auto removed = Take(*watch);
    CHECK(removed.members.empty());
    CHECK(removed.removed == std::vector<std::string>{"b"});
    CHECK(hub->member_count() == 2);

    // And a member joined again before the watcher took its removal is a
    // member, not a removal.
    hub->Joined(Member("c", "root", 1));
    (void)Take(*watch);
    hub->Forgotten({"c"});
    hub->Joined(Member("c", "root", 1));
    const auto rejoined = Take(*watch);
    CHECK(Ids(rejoined) == std::vector<std::string>{"c"});
    CHECK(rejoined.removed.empty());
}

TEST_CASE("forgetting reaches only the watchers holding the member, and counts against "
          "their bound",
          "[status_hub]") {
    agent::StatusHubLimits limits;
    limits.queue = 2;
    const auto hub = agent::SessionStatusHub::Make(limits);
    hub->Joined(Member("root"));
    for (const char* id : {"a", "b", "c"}) hub->Joined(Member(id, "root", 1));
    hub->Joined(Member("elsewhere"));
    auto watch = hub->Open(Unit("root"));
    auto other = hub->Open(Unit("elsewhere"));
    (void)Take(*watch);
    (void)Take(*other);

    hub->Forgotten({"a", "b"});
    CHECK_FALSE(other->Next(0ms).has_value());
    const auto both = Take(*watch);
    CHECK(both.removed == std::vector<std::string>{"a", "b"});

    hub->Changed("c");
    hub->Changed("root");
    hub->Forgotten({"c"});  // replaces c's change: still two
    const auto two = Take(*watch);
    CHECK(Ids(two) == std::vector<std::string>{"root"});
    CHECK(two.removed == std::vector<std::string>{"c"});

    hub->Joined(Member("d", "root", 1));
    hub->Joined(Member("e", "root", 1));
    hub->Forgotten({"elsewhere"});  // not this watcher's
    hub->Forgotten({"d"});          // one past the bound with e queued: d's change goes,
    hub->Forgotten({"e"});          // e's too -- two removals fit
    const auto removals = Take(*watch);
    CHECK_FALSE(removals.resync);
    CHECK(removals.removed == std::vector<std::string>{"d", "e"});
    hub->Joined(Member("f", "root", 1));
    hub->Joined(Member("g", "root", 1));
    hub->Joined(Member("h", "root", 1));  // the third: past the bound
    const auto resync = Take(*watch);
    CHECK(resync.resync);
    CHECK(resync.removed.empty());
    CHECK(IdSet(resync) == std::set<std::string>{"root", "f", "g", "h"});
    const auto own = Take(*other);  // `elsewhere` was its own
    CHECK(own.members.empty());
    CHECK(own.removed == std::vector<std::string>{"elsewhere"});

    // A removal is what fills the bound too.
    hub->Changed("f");
    hub->Forgotten({"g"});  // one change and one removal: full
    hub->Forgotten({"h"});  // past it
    const auto by_removal = Take(*watch);
    CHECK(by_removal.resync);
    CHECK(by_removal.removed.empty());
    CHECK(IdSet(by_removal) == std::set<std::string>{"root", "f"});
}

TEST_CASE("a snapshot is bounded: live members first, then the most recently ended",
          "[status_hub]") {
    agent::StatusHubLimits limits;
    limits.snapshot = 3;
    const auto hub = agent::SessionStatusHub::Make(limits);
    hub->Joined(Member("root"));
    for (const char* id : {"e1", "e2", "l1", "l2"}) hub->Joined(Member(id, "root", 1));
    hub->Left("e1", {});
    hub->Left("e2", {});

    auto watch = hub->Open(Unit("root"));
    const auto snapshot = Take(*watch);
    CHECK(snapshot.truncated);
    REQUIRE(snapshot.members.size() == 3);
    // The root (depth 0) first, then the live children; no ended one fits.
    CHECK(snapshot.members[0].session_id == "root");
    CHECK(std::set<std::string>{snapshot.members[1].session_id, snapshot.members[2].session_id} ==
          std::set<std::string>{"l1", "l2"});
    for (const auto& member : snapshot.members) CHECK_FALSE(member.ended.has_value());

    SECTION("room left: the ended ones follow the live ones, the most recently ended first") {
        limits.snapshot = 4;
        const auto roomy = agent::SessionStatusHub::Make(limits);
        roomy->Joined(Member("root"));
        for (const char* id : {"first-gone", "then-gone", "last-gone", "here"}) {
            roomy->Joined(Member(id, "root", 1));
        }
        // Each ended on a later millisecond, so their stamps order them.
        for (const char* id : {"first-gone", "then-gone", "last-gone"}) {
            const auto stamp = common::NowMillis();
            while (common::NowMillis() == stamp) std::this_thread::sleep_for(1ms);
            roomy->Left(id, {});
        }
        auto all = roomy->Open(Unit("root"));
        const auto bounded = Take(*all);
        CHECK(bounded.truncated);
        CHECK(Ids(bounded) == std::vector<std::string>{"root", "here", "last-gone", "then-gone"});

        roomy->Forgotten({"first-gone"});  // exactly the bound now
        auto exact = roomy->Open(Unit("root"));
        const auto full = Take(*exact);
        CHECK_FALSE(full.truncated);
        CHECK(full.members.size() == 4);
    }
}

TEST_CASE("a watcher that falls behind is resynced with a fresh snapshot, never grown",
          "[status_hub]") {
    agent::StatusHubLimits limits;
    limits.queue = 2;
    const auto hub = agent::SessionStatusHub::Make(limits);
    hub->Joined(Member("root"));
    for (const char* id : {"a", "b", "c"}) hub->Joined(Member(id, "root", 1));
    auto slow = hub->Open(Unit("root"));
    auto keeping_up = hub->Open(Unit("root"));
    (void)Take(*slow);
    (void)Take(*keeping_up);

    hub->Changed("a");
    hub->Changed("b");
    CHECK(Ids(Take(*keeping_up)) == std::vector<std::string>{"a", "b"});
    hub->Changed("c");  // the third distinct member: past the slow one's bound
    CHECK(Ids(Take(*keeping_up)) == std::vector<std::string>{"c"});
    // More changes while it is behind are covered by the snapshot it is owed.
    hub->Changed("a");
    (void)Take(*keeping_up);

    const auto resync = Take(*slow);
    CHECK(resync.resync);
    CHECK(resync.snapshot);
    CHECK(IdSet(resync) == std::set<std::string>{"root", "a", "b", "c"});
    CHECK_FALSE(slow->Next(0ms).has_value());
    // Back to changes after it.
    hub->Changed("b");
    const auto after = Take(*slow);
    CHECK_FALSE(after.resync);
    CHECK(Ids(after) == std::vector<std::string>{"b"});
}

TEST_CASE("a closed watch leaves the hub; a notifier outliving the hub tells nobody",
          "[status_hub]") {
    auto hub = agent::SessionStatusHub::Make();
    hub->Joined(Member("root"));
    {
        auto watch = hub->Open(Unit("root"));
        CHECK(hub->watcher_count() == 1);
        (void)Take(*watch);
    }
    CHECK(hub->watcher_count() == 0);
    hub->Changed("root");  // nobody to tell

    const auto notify = hub->NotifierFor("root");
    auto watch = hub->Open(Unit("root"));
    (void)Take(*watch);
    notify();
    CHECK(Ids(Take(*watch)) == std::vector<std::string>{"root"});
    // The watch holds the hub; the notifier does not.
    std::weak_ptr<agent::SessionStatusHub> weak = hub;
    hub.reset();
    CHECK_FALSE(weak.expired());
    watch.reset();
    CHECK(weak.expired());
    notify();  // harmless
}

TEST_CASE("ended members age out, but never before a watcher is told they ended",
          "[status_hub]") {
    agent::StatusHubLimits limits;
    limits.ended_retention = 0ms;  // aged out as soon as anything prunes
    const auto hub = agent::SessionStatusHub::Make(limits);
    hub->Joined(Member("root"));
    hub->Joined(Member("a", "root", 1));
    hub->Joined(Member("b", "root", 1));
    hub->Left("a", {});
    CHECK(hub->member_count() == 2);  // nobody watching: gone at once

    auto watch = hub->Open(Unit("root"));
    CHECK(IdSet(Take(*watch)) == std::set<std::string>{"root", "b"});
    hub->Left("b", {});
    hub->Changed("root");  // and a prune with b still owed
    CHECK(hub->member_count() == 2);
    const auto told = Take(*watch);
    REQUIRE(told.members.size() == 2);
    CHECK(told.members[0].session_id == "b");
    CHECK(told.members[0].ended.has_value());
    // Told: the next prune takes it (a snapshot prunes first).
    auto later = hub->Open(Unit("root"));
    CHECK(IdSet(Take(*later)) == std::set<std::string>{"root"});
    CHECK(hub->member_count() == 1);
}

TEST_CASE("a watch opened while a publisher runs misses none of its changes", "[status_hub]") {
    const auto hub = agent::SessionStatusHub::Make();
    hub->Joined(Member("root"));
    constexpr int kMembers = 200;
    std::set<std::string> expected{"root"};
    for (int i = 0; i < kMembers; ++i) expected.insert("m" + std::to_string(i));

    std::promise<void> go;
    std::thread publisher([&hub, ready = go.get_future().share()] {
        ready.wait();
        for (int i = 0; i < kMembers; ++i) {
            hub->Joined(Member("m" + std::to_string(i), "root", 1));
            if (i % 10 == 0) hub->Changed("root");
        }
    });
    // Opened while the publisher may already run: whatever the snapshot
    // misses, the changes after it carry.
    go.set_value();
    auto watch = hub->Open(Unit("root"));
    std::set<std::string> seen;
    bool first = true;
    const auto until = std::chrono::steady_clock::now() + 30s;
    while (seen != expected && std::chrono::steady_clock::now() < until) {
        auto batch = watch->Next(100ms);
        if (!batch) continue;
        CHECK(batch->snapshot == first);
        CHECK_FALSE(batch->resync);
        first = false;
        for (const auto& member : batch->members) seen.insert(member.session_id);
    }
    publisher.join();
    CHECK(seen == expected);
}

TEST_CASE("a watch parked in Next is woken by a change, not by its wait running out",
          "[status_hub]") {
    const auto hub = agent::SessionStatusHub::Make();
    hub->Joined(Member("root"));
    auto watch = hub->Open(Unit("root"));
    (void)Take(*watch);
    // A wait no test outlives: without the wake this hangs, and ctest's
    // timeout is the failure.
    std::optional<agent::SessionStatusHub::Batch> woken;
    std::atomic<bool> parking{false};
    std::thread waiter([&] {
        parking.store(true, std::memory_order_release);
        woken = watch->Next(std::chrono::hours(24));
    });
    while (!parking.load(std::memory_order_acquire)) std::this_thread::yield();
    std::this_thread::sleep_for(20ms);  // most likely parked by now; correct either way
    hub->Changed("root");
    waiter.join();
    REQUIRE(woken.has_value());
    CHECK(Ids(*woken) == std::vector<std::string>{"root"});
}

TEST_CASE("ended members are kept up to the bound, then the longest-ended go", "[status_hub]") {
    agent::StatusHubLimits limits;
    limits.ended = 2;
    const auto hub = agent::SessionStatusHub::Make(limits);
    hub->Joined(Member("root"));
    for (const char* id : {"a", "b", "c"}) hub->Joined(Member(id, "root", 1));
    hub->Left("a", {});
    hub->Left("b", {});
    hub->Left("c", {});
    CHECK(hub->member_count() == 3);  // root, b, c
    auto watch = hub->Open(Unit("root"));
    CHECK(IdSet(Take(*watch)) == std::set<std::string>{"root", "b", "c"});

    SECTION("a resume rejoins an ended member as live") {
        hub->Joined(Member("b", "root", 1));
        const auto changes = Take(*watch);
        REQUIRE(changes.members.size() == 1);
        CHECK(changes.members[0].session_id == "b");
        CHECK_FALSE(changes.members[0].ended.has_value());
    }
    SECTION("a rejoin that names no group keeps the one it held") {
        hub->Joined(Member("x", "root", 1, "g1"));
        hub->Left("x", {});
        hub->Joined(Member("x", "root", 1));
        auto group = hub->Open(Group("g1"));
        CHECK(Ids(Take(*group)) == std::vector<std::string>{"x"});
    }
}
