// The registry's status hub (agent/session_status_hub.hpp) on its own: scope
// filtering, the snapshot-then-changes order, the bounds. Single-threaded --
// every Next() here has its batch ready, so none waits.

#include <chrono>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "minimal/agent/session_status_hub.hpp"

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

    SECTION("a member's child that started without the group is in it through its root") {
        hub->Joined(Member("member-a-child", "member-a", 1));
        CHECK(Ids(Take(*group)) == std::vector<std::string>{"member-a-child"});
    }
    SECTION("a live session added to the group joins the group's watch") {
        hub->Joined(Member("late", ""));
        hub->Joined(Member("late-child", "late", 1));
        CHECK_FALSE(group->Next(0ms).has_value());
        hub->Regrouped({"late"}, "g1");
        CHECK(Ids(Take(*group)) == std::vector<std::string>{"late"});
        hub->Changed("late-child");
        CHECK(Ids(Take(*group)) == std::vector<std::string>{"late-child"});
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

    SECTION("room left: the ended ones follow the live ones") {
        limits.snapshot = 10;
        const auto roomy = agent::SessionStatusHub::Make(limits);
        roomy->Joined(Member("root"));
        roomy->Joined(Member("gone", "root", 1));
        roomy->Joined(Member("here", "root", 1));
        roomy->Left("gone", {});
        auto all = roomy->Open(Unit("root"));
        const auto full = Take(*all);
        CHECK_FALSE(full.truncated);
        CHECK(Ids(full) == std::vector<std::string>{"root", "here", "gone"});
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
        CHECK_FALSE(changes.members[0].ended.has_value());
    }
}
