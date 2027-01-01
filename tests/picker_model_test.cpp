// Pure-logic tier for the session picker's row-building (T8): index and
// filter math over a value type app.cpp already fetches, extracted the same
// way keybinding_dispatch_test.cpp covers RunTui's global-keybinding math --
// no FTXUI, no AppState, no network.

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

#include "minimal/client/sdk/group_rows.hpp"
#include "session_rows.hpp"

using minimal::session_view::BuildPickerRows;
using minimal::session_view::PickerRow;
using minimal::session_view::PickerSort;

namespace {

minimal::v1::SessionSummary Session(std::string id, std::string name, std::string project_root,
                                    int64_t updated_at_unix_ms, int32_t message_count = 1) {
    minimal::v1::SessionSummary s;
    s.set_session_id(std::move(id));
    s.set_name(std::move(name));
    s.set_project_root(std::move(project_root));
    s.set_updated_at_unix_ms(updated_at_unix_ms);
    s.set_message_count(message_count);
    return s;
}

}  // namespace

TEST_CASE("picker rows: the synthetic new-session row is always first") {
    const std::vector<minimal::v1::SessionSummary> sessions = {
        Session("s1", "alpha", "/proj", 100)};

    const auto rows = BuildPickerRows(sessions, "", PickerSort::kRecent);
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].session_id.empty());
    CHECK(rows[0].label == "+ new session");
    CHECK(rows[1].session_id == "s1");
}

TEST_CASE("picker rows: labels are aligned columns with a live dot and a relative age") {
    constexpr int64_t kNow = 1'700'000'000'000;
    auto live = Session("s1", "alpha", "/p", kNow - 2 * 3'600'000, 12);
    live.set_is_live(true);
    const std::vector<minimal::v1::SessionSummary> sessions = {
        live, Session("s2", "a much longer name", "/p", kNow - 30'000, 3)};

    const auto rows = BuildPickerRows(sessions, "", PickerSort::kRecent, kNow);
    REQUIRE(rows.size() == 3);
    // Newest first: s2 (30s ago), then s1 (2h ago).
    CHECK(rows[1].label == "  a much longer name     3 msgs  just now");
    CHECK(rows[2].label == "● alpha                 12 msgs  2h ago");
}

TEST_CASE("RelativeAge buckets by minute, hour and day, then falls back to a date") {
    using minimal::session_view::RelativeAge;
    constexpr int64_t kNow = 1'700'000'000'000;
    CHECK(RelativeAge(kNow - 5'000, kNow) == "just now");
    CHECK(RelativeAge(kNow - 5 * 60'000, kNow) == "5m ago");
    CHECK(RelativeAge(kNow - 3 * 3'600'000, kNow) == "3h ago");
    CHECK(RelativeAge(kNow - 2 * 86'400'000LL, kNow) == "2d ago");
    CHECK(RelativeAge(kNow - 30 * 86'400'000LL, kNow).size() == 10);   // YYYY-MM-DD
    CHECK(RelativeAge(0, kNow).empty());
}

TEST_CASE("picker rows: new-session row survives a filter that matches nothing") {
    const std::vector<minimal::v1::SessionSummary> sessions = {
        Session("s1", "alpha", "/proj", 100)};

    const auto rows = BuildPickerRows(sessions, "zzz-does-not-match", PickerSort::kRecent);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].session_id.empty());
}

TEST_CASE("picker rows: filter matches name, id, or project_root case-insensitively") {
    const std::vector<minimal::v1::SessionSummary> sessions = {
        Session("s1", "Fix The Bug", "/home/user/proj-a", 100),
        Session("s2", "unrelated", "/home/user/proj-b", 90),
        Session("s3", "also unrelated", "/home/user/other", 80),
    };

    SECTION("matches on name") {
        const auto rows = BuildPickerRows(sessions, "the bug", PickerSort::kRecent);
        REQUIRE(rows.size() == 2);   // new-session row + s1
        CHECK(rows[1].session_id == "s1");
    }
    SECTION("matches on session id") {
        const auto rows = BuildPickerRows(sessions, "S2", PickerSort::kRecent);
        REQUIRE(rows.size() == 2);
        CHECK(rows[1].session_id == "s2");
    }
    SECTION("matches on project_root") {
        const auto rows = BuildPickerRows(sessions, "proj-", PickerSort::kRecent);
        REQUIRE(rows.size() == 3);   // new-session row + s1 + s2, not s3
        CHECK(rows[1].session_id == "s1");
        CHECK(rows[2].session_id == "s2");
    }
}

TEST_CASE("picker rows: kRecent sorts newest updated_at first") {
    const std::vector<minimal::v1::SessionSummary> sessions = {
        Session("old", "old", "/p", 10),
        Session("newest", "newest", "/p", 30),
        Session("mid", "mid", "/p", 20),
    };

    const auto rows = BuildPickerRows(sessions, "", PickerSort::kRecent);
    REQUIRE(rows.size() == 4);
    CHECK(rows[1].session_id == "newest");
    CHECK(rows[2].session_id == "mid");
    CHECK(rows[3].session_id == "old");
}

TEST_CASE("picker rows: kName sorts case-insensitively, ties broken by session id") {
    const std::vector<minimal::v1::SessionSummary> sessions = {
        Session("z-tie", "Same", "/p", 10),
        Session("a-tie", "same", "/p", 20),
        Session("mid", "Bravo", "/p", 15),
    };

    const auto rows = BuildPickerRows(sessions, "", PickerSort::kName);
    REQUIRE(rows.size() == 4);
    CHECK(rows[1].session_id == "mid");      // "Bravo" < "same"
    CHECK(rows[2].session_id == "a-tie");    // tie on name, "a-tie" < "z-tie"
    CHECK(rows[3].session_id == "z-tie");
}

TEST_CASE("picker rows: sorting is a display transform -- it does not mutate caller order, "
         "and repeated calls over the same input are stable") {
    const std::vector<minimal::v1::SessionSummary> sessions = {
        Session("a", "a", "/p", 10), Session("b", "b", "/p", 20)};

    const auto first = BuildPickerRows(sessions, "", PickerSort::kName);
    // The caller's vector (what "load more" derives its cursor from) is
    // unchanged regardless of what sort was requested.
    CHECK(sessions[0].session_id() == "a");
    CHECK(sessions[1].session_id() == "b");

    const auto second = BuildPickerRows(sessions, "", PickerSort::kName);
    REQUIRE(first.size() == second.size());
    for (std::size_t i = 0; i < first.size(); ++i) {
        CHECK(first[i].session_id == second[i].session_id);
    }
}

TEST_CASE("picker rows: an empty session list still offers the new-session row") {
    const auto rows = BuildPickerRows({}, "", PickerSort::kRecent);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].session_id.empty());
}

TEST_CASE("picker rows: a retention badge, a children count and a part-of label",
          "[session_view][retention]") {
    constexpr int64_t kNow = 1'700'000'000'000;
    constexpr int64_t kDay = 24 * 3'600'000;
    auto runs = Session("s1", "launcher", "/p", kNow - 1000);
    runs.set_expires_at_unix_ms(kNow + 5 * kDay + 1000);
    runs.set_child_count(3);
    auto scratch = Session("s2", "scratch", "/p", kNow - 2000);
    scratch.set_expires_at_unix_ms(kNow - 2000);
    auto unknown = Session("s3", "odd", "/p", kNow - 3000);
    unknown.set_retention_unknown(true);
    auto member = Session("s4", "node b", "/b", kNow - 4000);
    member.set_group_name("review");
    member.set_group_project_root("/repos/a");
    const auto rows =
        BuildPickerRows({runs, scratch, unknown, member}, "", PickerSort::kRecent, kNow);
    REQUIRE(rows.size() == 5);
    CHECK(rows[1].label.find("· 5d  · +3") != std::string::npos);
    CHECK(rows[2].label.find("· end") != std::string::npos);
    CHECK(rows[3].label.find("· ?") != std::string::npos);
    CHECK(rows[4].label.find("· part of review (a)") != std::string::npos);
    // A kept session carries none of it.
    const auto plain = BuildPickerRows({Session("k", "kept", "/p", kNow)}, "", PickerSort::kRecent,
                                       kNow);
    CHECK(plain[1].label.find("·") == std::string::npos);
}

TEST_CASE("picker rows: a group row unfolds to its members",
          "[session_view][groups]") {
    constexpr int64_t kNow = 1'700'000'000'000;
    minimal::session_view::PickerGroups groups;
    minimal::v1::GroupSummary group;
    group.set_group_id("01GROUP");
    group.set_name("review-main");
    group.set_last_activity_unix_ms(kNow);  // ties with s1: the group first
    group.set_member_count(22);
    group.set_failed_count(1);
    group.set_status("partial");
    group.set_output_path("report.md");
    groups.groups.push_back(group);
    groups.project_root = "/p";
    auto member = Session("m1", "planner", "/p", kNow - 1000);
    member.set_message_count(12);
    auto far = Session("m2", "node", "/other/repo", kNow - 2000);
    groups.members["01GROUP"] = {member, far};

    auto rows = BuildPickerRows({Session("s1", "mine", "/p", kNow)}, "", PickerSort::kRecent, kNow,
                                groups);
    REQUIRE(rows.size() == 3);
    CHECK(rows[1].session_id == "group:01GROUP");
    CHECK(rows[1].label == "▸ review-main · 22 sessions · 1 failed · partial · report.md");
    CHECK(rows[2].session_id == "s1");

    groups.expanded.insert("01GROUP");
    rows = BuildPickerRows({Session("s1", "mine", "/p", kNow)}, "", PickerSort::kRecent, kNow,
                           groups);
    REQUIRE(rows.size() == 5);
    CHECK(rows[1].label.rfind("▾ ", 0) == 0);
    CHECK(rows[2].session_id == "m1");
    CHECK(rows[2].label.rfind("    ", 0) == 0);
    // A member says how long it is, as every session row does.
    CHECK(rows[2].label.find("  12 msgs  ") != std::string::npos);
    CHECK(rows[3].session_id == "m2");
    CHECK(rows[3].label.find(" msgs  ") != std::string::npos);
    CHECK(rows[3].label.find("· repo") != std::string::npos);  // another project's member
    // A filter keeps a group whose member matches.
    rows = BuildPickerRows({}, "planner", PickerSort::kRecent, kNow, groups);
    REQUIRE(rows.size() == 4);
    CHECK(rows[1].session_id == "group:01GROUP");
}

namespace {

minimal::v1::GroupSummary ActiveGroup(std::string id, std::string name, int64_t last_activity) {
    minimal::v1::GroupSummary group;
    group.set_group_id(std::move(id));
    group.set_name(std::move(name));
    group.set_member_count(1);
    group.set_status("ok");
    group.set_last_activity_unix_ms(last_activity);
    return group;
}

std::vector<std::string> RowIds(const std::vector<PickerRow>& rows) {
    std::vector<std::string> ids;
    for (const auto& row : rows) ids.push_back(row.session_id);
    return ids;
}

}  // namespace

TEST_CASE("picker rows: groups stand among the sessions by their last activity",
          "[session_view][groups][regression]") {
    // A stale group above today's sessions pushed them down the list.
    constexpr int64_t kNow = 1'700'000'000'000;
    minimal::session_view::PickerGroups groups;
    groups.groups = {ActiveGroup("01FRESH", "fresh", kNow - 1000),
                     ActiveGroup("01STALE", "stale", kNow - 9000)};
    const std::vector<minimal::v1::SessionSummary> sessions = {
        Session("today", "today", "/p", kNow), Session("older", "older", "/p", kNow - 5000),
        Session("oldest", "oldest", "/p", kNow - 10000)};

    auto rows = BuildPickerRows(sessions, "", PickerSort::kRecent, kNow, groups);
    CHECK(RowIds(rows) == std::vector<std::string>{"", "today", "group:01FRESH", "older",
                                                   "group:01STALE", "oldest"});

    // An unfolded group's members stay right under its row.
    groups.expanded.insert("01STALE");
    groups.members["01STALE"] = {Session("m1", "member", "/p", kNow - 9000)};
    rows = BuildPickerRows(sessions, "", PickerSort::kRecent, kNow, groups);
    CHECK(RowIds(rows) == std::vector<std::string>{"", "today", "group:01FRESH", "older",
                                                   "group:01STALE", "m1", "oldest"});

    // Older than every session loaded: after them (its page is not in yet).
    groups.groups.push_back(ActiveGroup("01ANCIENT", "ancient", kNow - 20000));
    rows = BuildPickerRows(sessions, "", PickerSort::kRecent, kNow, groups);
    CHECK(rows.back().session_id == "group:01ANCIENT");

    // The filter still picks groups and sessions alike, in the same order.
    rows = BuildPickerRows(sessions, "old", PickerSort::kRecent, kNow, groups);
    CHECK(RowIds(rows) == std::vector<std::string>{"", "older", "oldest"});
    rows = BuildPickerRows(sessions, "st", PickerSort::kRecent, kNow, groups);
    CHECK(RowIds(rows) == std::vector<std::string>{"", "group:01STALE", "m1", "oldest"});
}

TEST_CASE("picker rows: the name sort places groups by their label",
          "[session_view][groups]") {
    constexpr int64_t kNow = 1'700'000'000'000;
    minimal::session_view::PickerGroups groups;
    auto titled = ActiveGroup("01T", "zz-name", kNow);
    titled.set_title("Beta run");  // the label shown is what sorts
    groups.groups = {ActiveGroup("01D", "Delta", kNow), titled,
                     ActiveGroup("01C", "delta", kNow)};  // one label: by id
    const std::vector<minimal::v1::SessionSummary> sessions = {
        Session("c", "charlie", "/p", kNow), Session("a", "alpha", "/p", kNow - 1),
        Session("e", "echo", "/p", kNow - 2)};

    const auto rows = BuildPickerRows(sessions, "", PickerSort::kName, kNow, groups);
    CHECK(RowIds(rows) ==
          std::vector<std::string>{"", "a", "group:01T", "c", "group:01C", "group:01D", "e"});
}

TEST_CASE("picker rows: a group shows its title, else its name; the filter matches both",
          "[session_view][groups]") {
    constexpr int64_t kNow = 1'700'000'000'000;
    minimal::session_view::PickerGroups groups;
    minimal::v1::GroupSummary group;
    group.set_group_id("01GROUP");
    group.set_name("review-main");
    group.set_title("Review of main\x1b[31m");
    group.set_member_count(2);
    group.set_status("ok");
    groups.groups.push_back(group);
    groups.project_root = "/p";

    auto rows = BuildPickerRows({}, "", PickerSort::kRecent, kNow, groups);
    REQUIRE(rows.size() == 2);
    CHECK(rows[1].label == "▸ Review of main[31m · 2 sessions · ok");
    // Typed by its name, found by it still.
    rows = BuildPickerRows({}, "review-main", PickerSort::kRecent, kNow, groups);
    REQUIRE(rows.size() == 2);
    rows = BuildPickerRows({}, "of main", PickerSort::kRecent, kNow, groups);
    REQUIRE(rows.size() == 2);

    // No title: the name, as before titles existed.
    groups.groups[0].clear_title();
    rows = BuildPickerRows({}, "", PickerSort::kRecent, kNow, groups);
    CHECK(rows[1].label == "▸ review-main · 2 sessions · ok");

    // A member listed in another project names its group by title too.
    auto member = Session("s4", "node b", "/b", kNow - 4000);
    member.set_group_name("review");
    member.set_group_title("Review of main");
    member.set_group_project_root("/repos/a");
    rows = BuildPickerRows({member}, "", PickerSort::kRecent, kNow);
    REQUIRE(rows.size() == 2);
    CHECK(rows[1].label.find("· part of Review of main (a)") != std::string::npos);
}

TEST_CASE("picker rows: server strings are made safe, a listed member is not listed twice",
          "[session_view][groups]") {
    constexpr int64_t kNow = 1'700'000'000'000;
    minimal::session_view::PickerGroups groups;
    minimal::v1::GroupSummary group;
    group.set_group_id("01G");
    group.set_name("review");
    group.set_member_count(1);
    group.set_status("ok\x1b[31m");
    group.set_last_activity_unix_ms(kNow);
    groups.groups.push_back(group);
    groups.project_root = "/p";
    groups.expanded.insert("01G");
    auto member = Session("m1", "node", "/other\x1b/repo\n", kNow - 1000);
    groups.members["01G"] = {member};

    // m1 also came back on the top-level page (another project's member in an
    // all-projects listing): shown once, under its group.
    auto rows = BuildPickerRows({member, Session("s1", "mine", "/", kNow)}, "",
                                PickerSort::kRecent, kNow, groups);
    REQUIRE(rows.size() == 4);
    CHECK(rows[1].label.find('\x1b') == std::string::npos);
    CHECK(rows[2].session_id == "m1");
    CHECK(rows[2].label.find('\x1b') == std::string::npos);
    CHECK(rows[2].label.find('\n') == std::string::npos);
    CHECK(rows[3].session_id == "s1");
    // Another project's session in an all-projects listing names its dir;
    // "/" names itself rather than nothing.
    CHECK(rows[3].label.find("· /") != std::string::npos);
}

TEST_CASE("picker rows: badge boundaries", "[session_view][retention]") {
    constexpr int64_t kNow = 1'700'000'000'000;
    auto row = Session("s", "x", "/p", kNow - 1000);
    using minimal::session_view::RetentionBadge;
    row.set_expires_at_unix_ms(kNow + 30 * 60'000);
    CHECK(RetentionBadge(row, kNow) == "30m");
    row.set_expires_at_unix_ms(kNow + 10'000);
    CHECK(RetentionBadge(row, kNow) == "1m");  // never "0m"
    row.set_expires_at_unix_ms(kNow - 1);
    CHECK(RetentionBadge(row, kNow) == "due");
    row.set_expires_at_unix_ms(kNow + 26 * 3'600'000LL);
    CHECK(RetentionBadge(row, kNow) == "1d");
    row.set_pruned_at_unix_ms(kNow);
    CHECK(RetentionBadge(row, kNow) == "rec");
}

TEST_CASE("picker rows: a fresh 7-day class reads 7d, not 6d", "[session_view][retention]") {
    constexpr int64_t kNow = 1'700'000'000'000;
    auto row = Session("s", "x", "/p", kNow - 1000);
    row.set_expires_at_unix_ms(kNow - 1000 + 7 * 86'400'000LL);
    CHECK(minimal::session_view::RetentionBadge(row, kNow) == "7d");
}

namespace {

// A local wall-clock time as Unix ms: the start label is local, so the test
// builds its instants the same way and holds in any zone.
int64_t LocalMs(int year, int month, int day, int hour, int minute) {
    std::tm local{};
    local.tm_year = year - 1900;
    local.tm_mon = month - 1;
    local.tm_mday = day;
    local.tm_hour = hour;
    local.tm_min = minute;
    local.tm_isdst = -1;
    return static_cast<int64_t>(std::mktime(&local)) * 1000;
}

minimal::v1::GroupSummary Group(std::string id, std::string title, int64_t created_unix_ms) {
    minimal::v1::GroupSummary group;
    group.set_group_id(std::move(id));
    group.set_name("review");
    group.set_title(std::move(title));
    group.set_member_count(3);
    group.set_status("ok");
    group.set_created_at_unix_ms(created_unix_ms);
    return group;
}

}  // namespace

TEST_CASE("group rows: the start time is a clock time today, a date otherwise",
          "[session_view][groups]") {
    using minimal::client::GroupStartedLabel;
    const int64_t now = LocalMs(2026, 12, 28, 18, 5);
    CHECK(GroupStartedLabel(LocalMs(2026, 12, 28, 13, 42), now) == "13:42");
    CHECK(GroupStartedLabel(LocalMs(2026, 12, 28, 0, 1), now) == "00:01");
    CHECK(GroupStartedLabel(LocalMs(2026, 12, 27, 23, 59), now) == "2026-12-27");
    // The same day of another year is not today.
    CHECK(GroupStartedLabel(LocalMs(2025, 12, 28, 13, 42), now) == "2025-12-28");
    CHECK(GroupStartedLabel(0, now).empty());  // a server that sends none

    minimal::session_view::PickerGroups groups;
    groups.groups.push_back(Group("01AAAAAAAAAAAAAAAAAAAA7K2Q", "Fix the bug",
                                  LocalMs(2026, 12, 28, 13, 42)));
    groups.groups.push_back(Group("01BBBBBBBBBBBBBBBBBBBBZZ01", "Plan it",
                                  LocalMs(2026, 12, 20, 9, 0)));
    const auto rows = BuildPickerRows({}, "", PickerSort::kRecent, now, groups);
    REQUIRE(rows.size() == 3);
    CHECK(rows[1].label == "▸ 13:42 · Fix the bug · 3 sessions · ok");
    CHECK(rows[2].label == "▸ 2026-12-20 · Plan it · 3 sessions · ok");
}

TEST_CASE("group rows: groups shown under one label carry their id's tag",
          "[session_view][groups]") {
    const int64_t now = LocalMs(2026, 12, 28, 18, 5);
    const int64_t started = LocalMs(2026, 12, 28, 13, 42);
    minimal::session_view::PickerGroups groups;
    groups.groups.push_back(Group("01AAAAAAAAAAAAAAAAAAAA7K2Q", "Review the changes", started));
    groups.groups.push_back(Group("01BBBBBBBBBBBBBBBBBBBBZZ01", "Review the changes", started));
    groups.groups.push_back(Group("01CCCCCCCCCCCCCCCCCCCCQQQQ", "Plan it", started));

    auto rows = BuildPickerRows({}, "", PickerSort::kRecent, now, groups);
    REQUIRE(rows.size() == 4);
    CHECK(rows[1].label == "▸ 13:42 · #7k2q Review the changes · 3 sessions · ok");
    CHECK(rows[2].label == "▸ 13:42 · #zz01 Review the changes · 3 sessions · ok");
    CHECK(rows[3].label == "▸ 13:42 · Plan it · 3 sessions · ok");  // unique: no tag

    // Visible rows decide: a filter that leaves one of the pair untags it.
    rows = BuildPickerRows({}, "7K2Q", PickerSort::kRecent, now, groups);
    REQUIRE(rows.size() == 2);
    CHECK(rows[1].label == "▸ 13:42 · Review the changes · 3 sessions · ok");

    // An untitled group's label is its name: two projects' "review" clash too.
    groups.groups[2].clear_title();
    groups.groups[0].set_title("");
    rows = BuildPickerRows({}, "", PickerSort::kRecent, now, groups);
    REQUIRE(rows.size() == 4);
    CHECK(rows[1].label == "▸ 13:42 · #7k2q review · 3 sessions · ok");
    CHECK(rows[2].label == "▸ 13:42 · Review the changes · 3 sessions · ok");
    CHECK(rows[3].label == "▸ 13:42 · #qqqq review · 3 sessions · ok");

    CHECK(minimal::client::GroupIdTag("ab") == "#ab");  // shorter than a tag: all of it
}

TEST_CASE("group rows: a running group with nothing live reads unfinished",
          "[session_view][groups]") {
    using minimal::client::GroupDisplayStatus;
    CHECK(GroupDisplayStatus("running", 0) == "unfinished");
    CHECK(GroupDisplayStatus("running", 2) == "running");
    CHECK(GroupDisplayStatus("ok", 0) == "ok");
    CHECK(GroupDisplayStatus("done", 0) == "done");
    CHECK(GroupDisplayStatus("partial", 1) == "partial");

    minimal::session_view::PickerGroups groups;
    auto group = Group("01AAAAAAAAAAAAAAAAAAAA7K2Q", "Fix the bug", 0);
    group.set_status("running");
    groups.groups.push_back(group);
    auto rows = BuildPickerRows({}, "", PickerSort::kRecent, 1'700'000'000'000, groups);
    REQUIRE(rows.size() == 2);
    CHECK(rows[1].label == "▸ Fix the bug · 3 sessions · unfinished");
    groups.groups[0].set_live_count(1);
    rows = BuildPickerRows({}, "", PickerSort::kRecent, 1'700'000'000'000, groups);
    CHECK(rows[1].label == "▸ Fix the bug · 3 sessions · 1 live · running");
}

TEST_CASE("group rows: another project's group says whose, as its sessions do",
          "[session_view][groups]") {
    constexpr int64_t kNow = 1'700'000'000'000;
    minimal::session_view::PickerGroups groups;
    groups.project_root = "/p";
    minimal::v1::GroupSummary here;
    here.set_group_id("01HERE");
    here.set_name("local");
    here.set_project_root("/p");
    minimal::v1::GroupSummary there;
    there.set_group_id("01THERE");
    there.set_name("remote");
    there.set_project_root("/other/repo");
    groups.groups = {here, there};
    const auto rows = BuildPickerRows({}, "", PickerSort::kRecent, kNow, groups);
    REQUIRE(rows.size() == 3);
    for (const auto& row : rows) {
        if (row.session_id == "group:01HERE") CHECK_FALSE(row.label.ends_with("  · p"));
        if (row.session_id == "group:01THERE") CHECK(row.label.ends_with("  · repo"));
    }
}
