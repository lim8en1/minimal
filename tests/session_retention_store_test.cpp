// Session store v13: launch links, run groups, retention classes, run records.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "minimal/llm/message.hpp"
#include "minimal/session/policy.hpp"
#include "minimal/session/session_database.hpp"
#include "child_links.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using namespace minimal::session;
using minimal::testing::TempDir;

namespace {

llm::Message Text(std::string text) {
    return llm::Message{llm::Role::User, {llm::TextBlock{std::move(text)}}};
}

std::string RawScalar(const std::filesystem::path& path, const std::string& sql) {
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
    std::string out;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            if (const unsigned char* text = sqlite3_column_text(stmt, 0)) {
                out = reinterpret_cast<const char*>(text);
            }
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return out;
}

void RawExec(const std::filesystem::path& path, const std::string& sql) {
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
    REQUIRE(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(db);
}

std::set<std::string> Ids(const std::vector<SessionSummary>& rows) {
    std::set<std::string> ids;
    for (const auto& row : rows) ids.insert(row.session_id);
    return ids;
}

SessionLinks Links(std::string origin, std::optional<std::string> retention_class,
                   std::optional<std::string> launched_by = std::nullopt,
                   std::optional<std::string> group_id = std::nullopt) {
    SessionLinks links;
    links.origin = std::move(origin);
    links.retention_class = std::move(retention_class);
    links.retention_source = "default";
    links.launched_by_session_id = std::move(launched_by);
    links.group_id = std::move(group_id);
    return links;
}

}  // namespace

TEST_CASE("v12 -> v13 keeps every row and message and backfills top-level rows as keep",
          "[session][migrations][retention]") {
    TempDir dir;
    const auto path = dir.path() / "v12.db";
    std::string root_id, child_id;
    {
        // A real v12 database: the default migrations up to 12, written
        // through the store, then stamped 12 (a custom list records the
        // binary's target version, not its own last).
        OpenOptions v12;
        v12.migrations.emplace();
        for (const auto& migration : DefaultMigrations()) {
            if (migration.version <= 12) v12.migrations->push_back(migration);
        }
        // The v13 columns do not exist yet, so the store's own inserts
        // cannot run; rows go in raw.
        { SessionDatabase db(path, v12); }
        RawExec(path, "PRAGMA user_version = 12;");
        root_id = "01ROOT0000000000000000000A";
        child_id = "01CHILD000000000000000000B";
        RawExec(path,
                "INSERT INTO sessions (id, name, project_root, agent_preset, created_at,"
                " updated_at, message_count) VALUES ('" + root_id +
                    "', 'old', '/p', 'build', 1, 5, 2);"
                    "INSERT INTO sessions (id, parent_session_id, project_root, agent_preset,"
                    " created_at, updated_at) VALUES ('" + child_id + "', '" + root_id +
                    "', '/p', 'explore', 2, 3);"
                    "INSERT INTO messages (session_id, seq, role, content_json, created_at)"
                    " VALUES ('" + root_id + "', 0, 'user', '{}', 1), ('" + root_id +
                    "', 1, 'assistant', '{}', 2);");
    }
    REQUIRE(RawScalar(path, "PRAGMA user_version;") == "12");

    SessionDatabase db(path);
    CHECK(RawScalar(path, "PRAGMA user_version;") ==
          std::to_string(SessionDatabase::kSchemaVersion));
    CHECK(RawScalar(path, "SELECT COUNT(*) FROM sessions;") == "2");
    CHECK(RawScalar(path, "SELECT COUNT(*) FROM messages;") == "2");
    const auto root = db.GetSession(root_id);
    REQUIRE(root);
    CHECK(root->name == "old");
    CHECK(root->message_count == 2);
    CHECK(root->retention_class == std::optional<std::string>("keep"));
    CHECK(root->retention_source == "default");
    CHECK_FALSE(root->pruned_at_unix_ms);
    CHECK_FALSE(root->launched_by_session_id);
    CHECK_FALSE(root->group_id);
    CHECK(root->origin.empty());
    CHECK(root->last_stop_reason.empty());
    CHECK(root->last_failure.empty());
    CHECK(root->last_result_json.empty());
    CHECK(root->turn_count == 0);
    CHECK(root->updated_at_unix_ms == 5);  // untouched by the migration
    CHECK(RawScalar(path, "SELECT COUNT(*) FROM groups;") == "0");
    // v17: the child is a launched run of its root, in its unit, with the
    // root's class (inherited).
    const auto child = db.GetSession(child_id);
    REQUIRE(child);
    CHECK(child->launched_by_session_id == std::optional<std::string>(root_id));
    CHECK(child->root_session_id == std::optional<std::string>(root_id));
    CHECK(child->depth == 1);
    CHECK(child->retention_class == std::optional<std::string>("keep"));
    CHECK(child->retention_source == "inherited");
    CHECK(child->origin == "subagent");
    // Nothing is a retention candidate: every row is keep.
    CHECK(db.ListRetentionCandidates().empty());
}

TEST_CASE("the v13 list filters fold launched runs and group members under their own project",
          "[session][listing][retention]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    const auto launcher = db.CreateSession("lead", "/a", "build", std::nullopt,
                                           Links("interactive", "keep"));
    const auto sub = db.CreateSession("", "/a", "explore", std::nullopt,
                                      minimal::testing::ChildOf(launcher.session_id));
    const auto run = db.CreateSession("node", "/a", "node", std::nullopt,
                                      Links("headless", "runs", launcher.session_id));
    // A run launched from /a but working in /b stays listed in /b: its
    // launcher is not in /b's list to fold under.
    const auto far_run = db.CreateSession("far", "/b", "node", std::nullopt,
                                          Links("headless", "runs", launcher.session_id));
    NewGroup new_group;
    new_group.name = "review-main";
    new_group.project_root = "/a";
    const auto group = db.CreateGroup(new_group);
    const auto member = db.CreateSession("planner", "/a", "plan", std::nullopt,
                                         Links("headless", "runs", std::nullopt, group.group_id));
    const auto far_member =
        db.CreateSession("node-b", "/b", "node", std::nullopt,
                         Links("headless", "runs", std::nullopt, group.group_id));

    ListSessionsFilter roots;
    roots.project_root = "/a";
    roots.roots_only = true;
    CHECK(Ids(db.ListSessions(roots)) == std::set<std::string>{launcher.session_id});
    roots.project_root = "/b";
    const auto b_roots = db.ListSessions(roots);
    CHECK(Ids(b_roots) == std::set<std::string>{far_run.session_id, far_member.session_id});
    // The cross-project member carries its group's name and home.
    for (const auto& row : b_roots) {
        if (row.session_id != far_member.session_id) continue;
        CHECK(row.group_name == "review-main");
        CHECK(row.group_project_root == "/a");
    }

    // Without roots_only every row is listed, the child session included.
    ListSessionsFilter all_a;
    all_a.project_root = "/a";
    CHECK(Ids(db.ListSessions(all_a)) == std::set<std::string>{launcher.session_id,
                                                               sub.session_id, run.session_id,
                                                               member.session_id});

    ListSessionsFilter children;
    children.children_of = launcher.session_id;
    CHECK(Ids(db.ListSessions(children)) ==
          std::set<std::string>{sub.session_id, run.session_id, far_run.session_id});

    ListSessionsFilter members;
    members.group_id = group.group_id;
    CHECK(Ids(db.ListSessions(members)) ==
          std::set<std::string>{member.session_id, far_member.session_id});

    // child_count counts every run it launched; launched_count those outside
    // its unit (what a delete takes only when asked).
    for (const auto& row : db.ListSessions(all_a)) {
        if (row.session_id != launcher.session_id) continue;
        CHECK(row.child_count == 3);
        CHECK(row.launched_count == 2);
    }
    CHECK(db.GetSession(launcher.session_id)->child_count == 3);
    CHECK(db.GetSession(launcher.session_id)->launched_count == 2);

    // The detail read walks the whole tree a delete takes: a run the child
    // session launched counts, though launched_count (direct) does not see it.
    const auto nested = db.CreateSession("nested", "/a", "node", std::nullopt,
                                         Links("headless", "runs", sub.session_id));
    const auto tree = db.GetSession(launcher.session_id);
    CHECK(tree->launched_count == 2);
    CHECK(tree->subtree_count == 4);           // sub, run, far_run, nested
    CHECK(tree->subtree_launched_count == 3);  // all but sub: --keep-launched keeps them
    CHECK(static_cast<int>(db.SubtreeIds(launcher.session_id, true).size()) ==
          tree->subtree_count + 1);
    db.DeleteSession(nested.session_id);

    // Run records are hidden unless asked for.
    db.MarkPruned({run.session_id});
    CHECK(Ids(db.ListSessions(children)).count(run.session_id) == 0);
    children.include_pruned = true;
    CHECK(Ids(db.ListSessions(children)).count(run.session_id) == 1);
}

TEST_CASE("a purge marks first, is idempotent, and a half-done one is found again",
          "[session][purge][retention]") {
    TempDir dir;
    const auto path = dir.path() / "s.db";
    std::string root_id, sub_id, run_id;
    {
        SessionDatabase db(path);
        const auto root = db.CreateSession("r", "/p", "build", std::nullopt,
                                           Links("headless", "scratch"));
        const auto sub = db.CreateSession("", "/p", "explore", std::nullopt,
                                          minimal::testing::ChildOf(root.session_id));
        const auto run = db.CreateSession("", "/p", "node", std::nullopt,
                                          Links("headless", "runs", root.session_id));
        root_id = root.session_id;
        sub_id = sub.session_id;
        run_id = run.session_id;
        db.AppendMessage(root_id, Text("hello"));
        db.AppendMessage(sub_id, Text("child"));
        db.AppendMessage(run_id, Text("run"));
        db.RecordOutcome(root_id, "end_turn", "", R"({"ok":true})");

        // Step 1 only: what a crash right after the mark leaves. Each row
        // alone: a child session and a launched run expire on their own.
        const auto marked = db.MarkPruned({root_id, sub_id});
        REQUIRE(marked.size() == 2);
        std::set<std::string> marked_ids;
        for (const auto& target : marked) {
            marked_ids.insert(target.session_id);
            CHECK(target.project_root == "/p");
        }
        CHECK(marked_ids == std::set<std::string>{root_id, sub_id});
        CHECK(db.GetSession(root_id)->pruned_at_unix_ms);
        CHECK(db.GetSession(sub_id)->pruned_at_unix_ms);
        CHECK_FALSE(db.GetSession(run_id)->pruned_at_unix_ms);
        // Marking a root alone marks nothing below it.
        const auto lone = db.CreateSession("", "/p", "build");
        const auto below = db.CreateSession("", "/p", "explore", std::nullopt,
                                            minimal::testing::ChildOf(lone.session_id));
        REQUIRE(db.MarkPruned({lone.session_id}).size() == 1);
        CHECK_FALSE(db.GetSession(below.session_id)->pruned_at_unix_ms);
    }
    SessionDatabase db(path);
    const auto unfinished = db.UnfinishedPurges();
    std::set<std::string> ids;
    for (const auto& target : unfinished) ids.insert(target.session_id);
    CHECK(ids == std::set<std::string>{root_id, sub_id});

    const auto first_mark = db.GetSession(root_id)->pruned_at_unix_ms;
    db.MarkPruned({root_id});  // idempotent: the first mark's time stands
    CHECK(db.GetSession(root_id)->pruned_at_unix_ms == first_mark);
    db.PurgeTranscripts({root_id, sub_id});
    db.PurgeTranscripts({root_id, sub_id});
    CHECK(db.UnfinishedPurges().empty());
    CHECK(db.GetMessagesPage(root_id, std::nullopt, 10).messages.empty());
    CHECK(db.GetSession(root_id)->message_count == 0);
    // The run record survives the transcript.
    const auto record = db.GetSession(root_id);
    CHECK(record->last_stop_reason == "end_turn");
    CHECK(record->last_result_json == R"({"ok":true})");
    CHECK(record->turn_count == 1);
    // The launched run kept its transcript.
    CHECK(db.GetSession(run_id)->message_count == 1);
    // A run record cannot be forked.
    CHECK_THROWS_WITH(db.ForkSession(root_id, "", std::nullopt),
                      Catch::Matchers::ContainsSubstring("pruned"));
}

TEST_CASE("RecordOutcome keeps no result past the run-record cap", "[session][retention]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    const auto row = db.CreateSession("", "/p", "build");
    db.RecordOutcome(row.session_id, "end_turn", "",
                     std::string("\"") + std::string(kRunRecordResultCapBytes, 'x') + "\"");
    const auto stored = db.GetSession(row.session_id);
    CHECK(stored->last_result_json.empty());
    CHECK(stored->turn_count == 1);
    db.RecordOutcome(row.session_id, "end_turn", "the check failed", "");
    CHECK(db.GetSession(row.session_id)->last_failure == "the check failed");
    CHECK(db.GetSession(row.session_id)->turn_count == 2);
}

TEST_CASE("delete cascades over the launch edge, and a launcher-less delete sets the link NULL",
          "[session][delete][retention]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    const auto launcher = db.CreateSession("", "/p", "build");
    const auto run = db.CreateSession("", "/p", "node", std::nullopt,
                                      Links("headless", "runs", launcher.session_id));
    const auto grandchild = db.CreateSession("", "/p", "node", std::nullopt,
                                             Links("headless", "runs", run.session_id));
    db.AppendMessage(grandchild.session_id, Text("deep"));

    // A child session is in the subtree either way; the runs only with
    // include_launched.
    const auto child = db.CreateSession("", "/p", "explore", std::nullopt,
                                        minimal::testing::ChildOf(launcher.session_id));
    CHECK(db.SubtreeIds(launcher.session_id, true).size() == 4);
    CHECK(db.SubtreeIds(launcher.session_id, false) ==
          std::vector<std::string>{launcher.session_id, child.session_id});

    SECTION("include_launched takes the runs, recursively") {
        CHECK(db.DeleteSession(launcher.session_id));
        CHECK_FALSE(db.SessionExists(child.session_id));
        CHECK_FALSE(db.SessionExists(launcher.session_id));
        CHECK_FALSE(db.SessionExists(run.session_id));
        CHECK_FALSE(db.SessionExists(grandchild.session_id));
        CHECK(RawScalar(db.path(), "SELECT COUNT(*) FROM messages;") == "0");
    }
    SECTION("without it the runs stay, unlinked; the child session goes") {
        CHECK(db.DeleteSession(launcher.session_id, /*include_launched=*/false));
        CHECK_FALSE(db.SessionExists(child.session_id));
        const auto kept = db.GetSession(run.session_id);
        REQUIRE(kept);
        CHECK_FALSE(kept->launched_by_session_id);
        CHECK(db.GetSession(grandchild.session_id)->launched_by_session_id ==
              std::optional<std::string>(run.session_id));
    }
}

TEST_CASE("an unknown launch link or group is refused at creation", "[session][retention]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    CHECK_THROWS_WITH(db.CreateSession("", "/p", "build", std::nullopt,
                                       Links("headless", "runs", std::string("01NOPE"))),
                      Catch::Matchers::ContainsSubstring("launching session not found"));
    // Refused, not half-written.
    CHECK(db.ListSessions({}).empty());
    CHECK_THROWS_WITH(
        db.CreateSession("", "/p", "build", std::nullopt,
                         Links("headless", "runs", std::nullopt, std::string("01NOPE"))),
        Catch::Matchers::ContainsSubstring("group not found"));
}

TEST_CASE("groups: a public name per project, a suffix on collision, idempotent by key",
          "[session][groups]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    NewGroup request;
    request.name = "review-main";
    request.project_root = "/a";
    request.tool = "minimal-review";
    bool created = false;
    const auto first = db.CreateGroup(request, &created);
    CHECK(created);
    CHECK(first.name == "review-main");
    CHECK(first.status == "running");

    const auto second = db.CreateGroup(request, &created);
    CHECK(created);
    CHECK(second.group_id != first.group_id);
    CHECK(second.name.size() == std::string("review-main").size() + 1 + kGroupNameSuffixChars);
    CHECK(second.name.rfind("review-main-", 0) == 0);
    std::string expected_suffix = second.group_id.substr(second.group_id.size() - 4);
    std::transform(expected_suffix.begin(), expected_suffix.end(), expected_suffix.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    CHECK(second.name.substr(second.name.size() - 4) == expected_suffix);

    // Another project may hold the same name.
    request.project_root = "/b";
    CHECK(db.CreateGroup(request).name == "review-main");

    // Idempotent by key: the retry gets the same group back.
    request.project_root = "/a";
    request.idempotency_key = "run-42";
    const auto keyed = db.CreateGroup(request, &created);
    CHECK(created);
    const auto again = db.CreateGroup(request, &created);
    CHECK_FALSE(created);
    CHECK(again.group_id == keyed.group_id);

    CHECK(db.FindGroup("/a", "review-main")->group_id == first.group_id);
    CHECK_FALSE(db.FindGroup("/c", "review-main"));
    CHECK(db.ListGroups(std::string("/a"), false).size() == 3);
    CHECK(db.ListGroups(std::nullopt, false).size() == 4);
}

TEST_CASE("groups: finish, retention over every member, and a delete that keeps the record",
          "[session][groups][retention]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    NewGroup request;
    request.name = "nightly";
    request.project_root = "/a";
    const auto group = db.CreateGroup(request);
    const auto ok = db.CreateSession("", "/a", "node", std::nullopt,
                                     Links("headless", "runs", std::nullopt, group.group_id));
    const auto bad = db.CreateSession("", "/b", "node", std::nullopt,
                                      Links("headless", "runs", std::nullopt, group.group_id));
    db.RecordOutcome(bad.session_id, "end_turn", "tests failed", "");

    auto stored = db.GetGroup(group.group_id);
    CHECK(stored->member_count == 2);
    CHECK(stored->failed_count == 1);

    CHECK(db.FinishGroup(group.group_id, "failed", "/a/report.md"));
    CHECK(db.FinishGroup(group.group_id, "failed", ""));  // a restatement keeps the output
    stored = db.GetGroup(group.group_id);
    CHECK(stored->status == "failed");
    CHECK(stored->output_path == "/a/report.md");

    CHECK(db.SetGroupRetention(group.group_id, "scratch"));
    CHECK(db.GetGroup(group.group_id)->retention_class == std::optional<std::string>("scratch"));
    for (const auto& id : {ok.session_id, bad.session_id}) {
        const auto member = db.GetSession(id);
        CHECK(member->retention_class == std::optional<std::string>("scratch"));
        CHECK(member->retention_source == "group");
    }

    CHECK(db.DeleteSessions({ok.session_id, bad.session_id}) == 2);
    CHECK(db.MarkGroupDeleted(group.group_id));
    CHECK(db.ListGroups(std::string("/a"), false).empty());
    const auto record = db.GetGroup(group.group_id);
    REQUIRE(record);
    CHECK(record->deleted_at_unix_ms);
    CHECK(record->member_count == 0);
    CHECK(db.ListGroups(std::string("/a"), true).size() == 1);
}

TEST_CASE("retention: a child takes its root's class at creation, then each changes alone; "
          "forks keep",
          "[session][retention]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    const auto root = db.CreateSession("", "/p", "build", std::nullopt,
                                       Links("interactive", "runs"));
    const auto sub = db.CreateSession("", "/p", "explore", std::nullopt,
                                      minimal::testing::ChildOf(root.session_id));
    CHECK(sub.retention_class == std::optional<std::string>("runs"));
    CHECK(sub.retention_source == "inherited");
    // A grandchild takes the ROOT's class, through its launcher's unit.
    const auto grand = db.CreateSession("", "/p", "explore", std::nullopt,
                                        minimal::testing::ChildOf(sub.session_id));
    CHECK(grand.root_session_id == std::optional<std::string>(root.session_id));
    CHECK(grand.depth == 2);
    CHECK(grand.retention_class == std::optional<std::string>("runs"));

    CHECK(db.SetRetention(root.session_id, "keep", "user"));
    CHECK(db.SetRetention(sub.session_id, "scratch", "user"));
    const auto stored = db.GetSession(root.session_id);
    CHECK(stored->retention_class == std::optional<std::string>("keep"));
    CHECK(stored->retention_source == "user");
    // Neither change reaches the other: no class follows a root any more.
    CHECK(db.GetSession(sub.session_id)->retention_class == std::optional<std::string>("scratch"));
    CHECK(db.GetSession(grand.session_id)->retention_class == std::optional<std::string>("runs"));

    std::set<std::string> candidates;
    for (const auto& candidate : db.ListRetentionCandidates()) {
        candidates.insert(candidate.session_id);
    }
    CHECK(candidates == std::set<std::string>{sub.session_id, grand.session_id});

    const auto fork = db.ForkSession(root.session_id, "", std::nullopt);
    CHECK(fork.retention_class == std::optional<std::string>("keep"));
    const auto stored_fork = db.GetSession(fork.session_id);
    CHECK(stored_fork->origin == "fork");
    CHECK(stored_fork->retention_class == std::optional<std::string>("keep"));
    CHECK(stored_fork->retention_source == "default");
    // A kept fork is never a candidate.
    for (const auto& candidate : db.ListRetentionCandidates()) {
        CHECK(candidate.session_id != fork.session_id);
    }

    // A run record takes no new class.
    db.MarkPruned({root.session_id});
    CHECK_FALSE(db.SetRetention(root.session_id, "runs", "user"));
    CHECK(db.GetSession(root.session_id)->retention_class == std::optional<std::string>("keep"));
}

TEST_CASE("groups: rename keeps the ULID and applies the collision rule", "[session][groups]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    NewGroup request;
    request.name = "minimal-review-2026-12-27";
    request.project_root = "/a";
    const auto group = db.CreateGroup(request);
    request.name = "review-main";
    const auto other = db.CreateGroup(request);

    CHECK(db.RenameGroup(group.group_id, "review-feature") ==
          std::optional<std::string>("review-feature"));
    CHECK(db.GetGroup(group.group_id)->name == "review-feature");
    // Taken by another group in the project: suffixed with THIS group's tail.
    const auto renamed = db.RenameGroup(group.group_id, "review-main");
    REQUIRE(renamed);
    std::string tail = group.group_id.substr(group.group_id.size() - 4);
    std::transform(tail.begin(), tail.end(), tail.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    CHECK(*renamed == "review-main-" + tail);
    CHECK(db.GetGroup(other.group_id)->name == "review-main");
    // Renaming to its own name is a no-op, not a collision with itself.
    CHECK(db.RenameGroup(other.group_id, "review-main") ==
          std::optional<std::string>("review-main"));
    CHECK_FALSE(db.RenameGroup("01NOPE", "x"));
}

TEST_CASE("groups: add joins root sessions after the fact, all or nothing",
          "[session][groups][retention]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    NewGroup request;
    request.name = "review";
    request.project_root = "/a";
    request.retention_class = "runs";
    const auto group = db.CreateGroup(request);
    request.name = "other";
    request.retention_class.reset();
    const auto other = db.CreateGroup(request);

    SessionLinks defaulted = Links("headless", "default");
    SessionLinks flagged = Links("headless", "scratch");
    flagged.retention_source = "flag";
    const auto ended = db.CreateSession("", "/a", "node", std::nullopt, defaulted);
    db.AppendMessage(ended.session_id, Text("done long ago"));
    const auto far = db.CreateSession("", "/b", "node", std::nullopt, flagged);
    const auto sub = db.CreateSession("", "/a", "explore", std::nullopt,
                                      minimal::testing::ChildOf(ended.session_id));
    const auto elsewhere = db.CreateSession("", "/a", "node", std::nullopt,
                                            Links("headless", "runs", std::nullopt, other.group_id));

    SECTION("a mixed batch changes nothing and names every offender") {
        std::vector<std::string> refusals;
        CHECK_FALSE(db.AddToGroup(group.group_id,
                                  {ended.session_id, sub.session_id, elsewhere.session_id,
                                   "01UNKNOWN"},
                                  refusals));
        REQUIRE(refusals.size() == 3);
        CHECK(refusals[0].find(sub.session_id) == 0);
        CHECK(refusals[0].find("child session") != std::string::npos);
        CHECK(refusals[1].find(elsewhere.session_id) == 0);
        CHECK(refusals[1].find("one group") != std::string::npos);
        CHECK(refusals[2].find("01UNKNOWN") == 0);
        CHECK_FALSE(db.GetSession(ended.session_id)->group_id);
    }
    SECTION("ended and cross-project sessions join; a default class adopts the group's") {
        std::vector<std::string> refusals;
        CHECK(db.AddToGroup(group.group_id, {ended.session_id, far.session_id}, refusals));
        CHECK(refusals.empty());
        const auto joined = db.GetSession(ended.session_id);
        CHECK(joined->group_id == std::optional<std::string>(group.group_id));
        CHECK(joined->retention_class == std::optional<std::string>("runs"));
        CHECK(joined->retention_source == "group");
        // An explicit class stays.
        const auto kept = db.GetSession(far.session_id);
        CHECK(kept->group_id == std::optional<std::string>(group.group_id));
        CHECK(kept->retention_class == std::optional<std::string>("scratch"));
        CHECK(kept->retention_source == "flag");
        CHECK(db.GetGroup(group.group_id)->member_count == 2);
        // Again: a no-op, not a refusal.
        CHECK(db.AddToGroup(group.group_id, {ended.session_id}, refusals));
        CHECK(refusals.empty());
    }
    SECTION("a group without a class leaves the member's class alone") {
        std::vector<std::string> refusals;
        CHECK(db.AddToGroup(other.group_id, {ended.session_id}, refusals));
        const auto joined = db.GetSession(ended.session_id);
        CHECK(joined->retention_class == std::optional<std::string>("default"));
        CHECK(joined->retention_source == "default");
    }
}

TEST_CASE("a failed COMMIT in a chunked delete or purge rolls back, leaving the store usable",
          "[session][delete][purge][regression]") {
    // A deferred foreign key that a trigger violates on every message delete:
    // each chunk's statements succeed and its COMMIT fails. Before the fix
    // the failed COMMIT left the transaction open on the shared connection,
    // and every later BEGIN IMMEDIATE failed for the rest of the process.
    TempDir dir;
    const auto path = dir.path() / "s.db";
    SessionDatabase db(path);
    const auto doomed = db.CreateSession("", "/p", "build");
    const auto bystander = db.CreateSession("", "/p", "build");
    db.AppendMessage(doomed.session_id, Text("one"));
    RawExec(path,
            "CREATE TABLE blocker (ref TEXT REFERENCES sessions(id)"
            "  DEFERRABLE INITIALLY DEFERRED);"
            "CREATE TRIGGER block_delete AFTER DELETE ON messages"
            " BEGIN INSERT INTO blocker VALUES ('no-such-session'); END;");

    SECTION("delete") {
        CHECK_THROWS_WITH(db.DeleteSession(doomed.session_id),
                          Catch::Matchers::ContainsSubstring("commit delete chunk"));
    }
    SECTION("purge") {
        db.MarkPruned({doomed.session_id});
        CHECK_THROWS_WITH(db.PurgeTranscripts({doomed.session_id}),
                          Catch::Matchers::ContainsSubstring("commit delete chunk"));
    }
    // The raw connection can take the write lock only if the store released
    // it; then the store's own transactions work again.
    RawExec(path, "DROP TRIGGER block_delete; DROP TABLE blocker;");
    CHECK_NOTHROW(db.AppendMessage(bystander.session_id, Text("still writable")));
    CHECK(db.GetSession(doomed.session_id)->message_count == 1);
    CHECK(db.DeleteSession(doomed.session_id));
}

TEST_CASE("retention candidates: the classes that expire, a group's keep members, nothing else",
          "[session][retention]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    NewGroup request;
    request.name = "batch";
    request.project_root = "/p";
    const auto group = db.CreateGroup(request);
    const auto runs = db.CreateSession("", "/p", "node", std::nullopt,
                                       Links("headless", "runs"));
    const auto kept = db.CreateSession("", "/p", "build", std::nullopt,
                                       Links("interactive", "keep"));
    const auto kept_member = db.CreateSession("", "/p", "node", std::nullopt,
                                              Links("headless", "keep", std::nullopt,
                                                    group.group_id));
    const auto child = db.CreateSession("", "/p", "explore", std::nullopt,
                                        minimal::testing::ChildOf(runs.session_id));
    const auto pruned = db.CreateSession("", "/p", "node", std::nullopt,
                                         Links("headless", "runs"));
    db.AppendMessage(runs.session_id, Text("one"));
    db.MarkPruned({pruned.session_id});

    const auto by_id = [](const std::vector<RetentionCandidate>& list) {
        std::map<std::string, RetentionCandidate> out;
        for (const auto& c : list) out[c.session_id] = c;
        return out;
    };
    const auto candidates = by_id(db.ListRetentionCandidates());
    // runs (expires), its child session (its root's class, on its own
    // clock) and the keep group member (a group goes as a unit) -- never a
    // plain keep row or a run record.
    REQUIRE(candidates.size() == 3);
    REQUIRE(candidates.count(runs.session_id) == 1);
    REQUIRE(candidates.count(child.session_id) == 1);
    CHECK(candidates.at(child.session_id).retention_class == std::optional<std::string>("runs"));
    REQUIRE(candidates.count(kept_member.session_id) == 1);
    const auto& c = candidates.at(runs.session_id);
    CHECK(c.project_root == "/p");
    CHECK(c.agent_preset == "node");
    CHECK(c.retention_class == std::optional<std::string>("runs"));
    CHECK_FALSE(c.group_id);
    CHECK(c.message_count == 1);
    CHECK(c.created_at_unix_ms > 0);
    CHECK(c.updated_at_unix_ms >= c.created_at_unix_ms);
    CHECK(candidates.at(kept_member.session_id).group_id ==
          std::optional<std::string>(group.group_id));
    // The group's status rides the member's row, so the sweeper reads no
    // group per group; a row outside one has none.
    CHECK(candidates.at(kept_member.session_id).group_status ==
          std::optional<std::string>("running"));
    CHECK_FALSE(c.group_status);
    CHECK_FALSE(candidates.at(child.session_id).group_status);
    REQUIRE(db.FinishGroup(group.group_id, "done", ""));
    CHECK(by_id(db.ListRetentionCandidates()).at(kept_member.session_id).group_status ==
          std::optional<std::string>("done"));

    const auto with_keep = by_id(db.ListRetentionCandidates(/*include_keep=*/true));
    CHECK(with_keep.size() == 4);
    CHECK(with_keep.count(kept.session_id) == 1);
    CHECK(with_keep.count(pruned.session_id) == 0);

    // The class clocks in SQL: a row outside a group comes back only when
    // its class is named and its last activity is at or before the mark;
    // a group member comes back regardless.
    const std::int64_t updated = candidates.at(runs.session_id).updated_at_unix_ms;
    const auto not_due = by_id(db.ListRetentionCandidates(
        false, std::map<std::string, std::int64_t>{{"runs", updated - 1}}));
    CHECK(not_due.count(runs.session_id) == 0);
    CHECK(not_due.count(kept_member.session_id) == 1);
    const auto due = by_id(db.ListRetentionCandidates(
        false, std::map<std::string, std::int64_t>{{"runs", updated}}));
    CHECK(due.count(runs.session_id) == 1);
    const auto unnamed = by_id(db.ListRetentionCandidates(
        false, std::map<std::string, std::int64_t>{{"default", updated}}));
    CHECK(unnamed.count(runs.session_id) == 0);
}

TEST_CASE("a half-done purge is found by its rows, discarded ones included",
          "[session][purge][retention][regression]") {
    // message_count tracks the ACTIVE transcript: a run record left holding
    // only a rewound-away tail read as finished, its rows on disk forever.
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    const auto row = db.CreateSession("", "/p", "build", std::nullopt,
                                      Links("headless", "scratch"));
    for (const char* text : {"a", "b", "c"}) db.AppendMessage(row.session_id, Text(text));
    db.SetDiscardedAfter(row.session_id, 0);  // every row discarded
    REQUIRE(db.GetSession(row.session_id)->message_count == 0);
    db.MarkPruned({row.session_id});
    const auto unfinished = db.UnfinishedPurges();
    REQUIRE(unfinished.size() == 1);
    CHECK(unfinished[0].session_id == row.session_id);
    db.PurgeTranscripts({row.session_id});
    CHECK(db.UnfinishedPurges().empty());
    CHECK(RawScalar(db.path(), "SELECT COUNT(*) FROM messages;") == "0");
}

TEST_CASE("roots_only never hides a run whose launcher or group is not listed",
          "[session][listing][retention][regression]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    const auto launcher = db.CreateSession("lead", "/a", "build");
    const auto run = db.CreateSession("node", "/a", "node", std::nullopt,
                                      Links("headless", "runs", launcher.session_id));
    NewGroup request;
    request.name = "gone";
    request.project_root = "/a";
    const auto group = db.CreateGroup(request);
    const auto member = db.CreateSession("m", "/a", "node", std::nullopt,
                                         Links("headless", "runs", std::nullopt, group.group_id));
    ListSessionsFilter roots;
    roots.project_root = "/a";
    roots.roots_only = true;
    CHECK(Ids(db.ListSessions(roots)) == std::set<std::string>{launcher.session_id});

    // The launcher became a (hidden) run record; the group was deleted.
    db.MarkPruned({launcher.session_id});
    db.MarkGroupDeleted(group.group_id);
    CHECK(Ids(db.ListSessions(roots)) ==
          std::set<std::string>{run.session_id, member.session_id});
    // With run records shown, the launcher is listed and the run folds again.
    roots.include_pruned = true;
    CHECK(Ids(db.ListSessions(roots)) ==
          std::set<std::string>{launcher.session_id, member.session_id});
}

TEST_CASE("DeleteSessions counts the listed rows that existed", "[session][delete][regression]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    const auto root = db.CreateSession("", "/p", "build");
    const auto sub = db.CreateSession("", "/p", "explore", std::nullopt,
                                      minimal::testing::ChildOf(root.session_id));
    CHECK(db.DeleteSessions({root.session_id, sub.session_id, "01UNKNOWN"}) == 2);
    CHECK_FALSE(db.SessionExists(sub.session_id));
}

TEST_CASE("a child left behind by its launcher's delete is unlinked, not removed",
          "[session][delete]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    const auto root = db.CreateSession("", "/p", "build");
    const auto sub = db.CreateSession("", "/p", "explore", std::nullopt,
                                      minimal::testing::ChildOf(root.session_id));
    const auto grand = db.CreateSession("", "/p", "explore", std::nullopt,
                                        minimal::testing::ChildOf(sub.session_id));
    REQUIRE(grand.depth == 2);
    // A caller deleting rows by hand (DeleteSessions takes no subtree):
    // the child row stays, its links cleared by the foreign keys, and it tops
    // a unit of its own -- what it launched re-rooted under it.
    CHECK(db.DeleteSessions({root.session_id}) == 1);
    const auto kept = db.GetSession(sub.session_id);
    REQUIRE(kept);
    CHECK_FALSE(kept->launched_by_session_id);
    CHECK_FALSE(kept->root_session_id);
    CHECK(kept->depth == 0);
    const auto moved = db.GetSession(grand.session_id);
    REQUIRE(moved);
    CHECK(moved->launched_by_session_id == std::optional<std::string>(sub.session_id));
    CHECK(moved->root_session_id == std::optional<std::string>(sub.session_id));
    CHECK(moved->depth == 1);
    CHECK(db.SubtreeIds(sub.session_id, false) ==
          std::vector<std::string>{sub.session_id, grand.session_id});
}

TEST_CASE("a deleted group takes no members and no changes; the tombstone can be lifted",
          "[session][groups][regression]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    NewGroup request;
    request.name = "review";
    request.project_root = "/p";
    const auto group = db.CreateGroup(request);
    const auto loner = db.CreateSession("", "/p", "build");

    CHECK(db.MarkGroupDeleted(group.group_id));
    const auto first_mark = db.GetGroup(group.group_id)->deleted_at_unix_ms;
    CHECK(db.MarkGroupDeleted(group.group_id));  // idempotent: the first time stands
    CHECK(db.GetGroup(group.group_id)->deleted_at_unix_ms == first_mark);

    CHECK_THROWS_WITH(db.CreateSession("", "/p", "node", std::nullopt,
                                       Links("headless", "runs", std::nullopt, group.group_id)),
                      Catch::Matchers::ContainsSubstring("group not found"));
    std::vector<std::string> refusals{"stale entry"};
    CHECK_FALSE(db.AddToGroup(group.group_id, {loner.session_id}, refusals));
    REQUIRE(refusals.size() == 1);  // replaced, not appended to
    CHECK(refusals[0].find("deleted") != std::string::npos);
    CHECK_FALSE(db.GetSession(loner.session_id)->group_id);
    CHECK_FALSE(db.FinishGroup(group.group_id, "ok", ""));
    CHECK_FALSE(db.SetGroupRetention(group.group_id, "keep"));
    CHECK_FALSE(db.RenameGroup(group.group_id, "other"));
    CHECK(db.GetGroup(group.group_id)->status == "running");

    CHECK(db.UnmarkGroupDeleted(group.group_id));
    CHECK(db.AddToGroup(group.group_id, {loner.session_id}, refusals));
    CHECK(refusals.empty());

    // DeleteEmptyGroup removes only a group nothing references.
    CHECK_FALSE(db.DeleteEmptyGroup(group.group_id));
    request.name = "empty";
    const auto empty = db.CreateGroup(request);
    CHECK(db.DeleteEmptyGroup(empty.group_id));
    CHECK_FALSE(db.GetGroup(empty.group_id));
}

TEST_CASE("v13 -> v14 keeps every group and member and leaves them untitled",
          "[session][migrations][groups]") {
    TempDir dir;
    const auto path = dir.path() / "v13.db";
    std::string member_id;
    std::string group_id;
    {
        // A real v13 database, written through the store at v13 (whose
        // statements need no v14 column), then stamped 13.
        OpenOptions v13;
        v13.migrations.emplace();
        for (const auto& migration : DefaultMigrations()) {
            if (migration.version <= 13) v13.migrations->push_back(migration);
        }
        { SessionDatabase db(path, v13); }
        RawExec(path, "PRAGMA user_version = 13;");
        group_id = "01GROUP000000000000000000A";
        member_id = "01MEMBER00000000000000000B";
        RawExec(path,
                "INSERT INTO groups (id, name, project_root, tool, status, created_at, updated_at)"
                " VALUES ('" + group_id + "', 'review-main', '/p', 'minimal-review', 'ok', 1, 7);"
                "INSERT INTO sessions (id, name, project_root, agent_preset, created_at,"
                " updated_at, message_count, group_id, retention_class, retention_source)"
                " VALUES ('" + member_id + "', 'planner', '/p', 'review', 2, 5, 1, '" +
                    group_id + "', 'runs', 'group');"
                "INSERT INTO messages (session_id, seq, role, content_json, created_at)"
                " VALUES ('" + member_id + "', 0, 'user', '{}', 2);");
    }
    REQUIRE(RawScalar(path, "PRAGMA user_version;") == "13");

    SessionDatabase db(path);
    CHECK(RawScalar(path, "PRAGMA user_version;") ==
          std::to_string(SessionDatabase::kSchemaVersion));
    CHECK(RawScalar(path, "SELECT COUNT(*) FROM messages;") == "1");
    const auto group = db.GetGroup(group_id);
    REQUIRE(group);
    CHECK(group->name == "review-main");
    CHECK(group->tool == "minimal-review");
    CHECK(group->status == "ok");
    CHECK(group->updated_at_unix_ms == 7);
    CHECK(group->member_count == 1);
    CHECK(group->title.empty());
    CHECK(group->title_source.empty());  // never titled: a namer may title it
    const auto member = db.GetSession(member_id);
    REQUIRE(member);
    CHECK(member->group_id == std::optional<std::string>(group_id));
    CHECK(member->group_name == "review-main");
    CHECK(member->group_title.empty());
    CHECK(member->retention_class == std::optional<std::string>("runs"));
    CHECK(db.FirstGroupMember(group_id) == std::optional<std::string>(member_id));
}

TEST_CASE("groups: a generated title lands once and never over the user's",
          "[session][groups]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    NewGroup request;
    request.name = "review-main";
    request.project_root = "/p";
    const auto group = db.CreateGroup(request);
    CHECK(group.title.empty());
    CHECK(group.title_source.empty());

    SECTION("generated first, then the user's") {
        const auto before = db.GetGroup(group.group_id)->updated_at_unix_ms;
        CHECK(db.SetGroupTitleIfUntitled(group.group_id, "Review the main branch"));
        auto stored = db.GetGroup(group.group_id);
        CHECK(stored->title == "Review the main branch");
        CHECK(stored->title_source == "observer");
        CHECK(stored->name == "review-main");  // the slug never moves
        CHECK(stored->updated_at_unix_ms == before);  // not activity
        // Once: a second generated title is refused.
        CHECK_FALSE(db.SetGroupTitleIfUntitled(group.group_id, "Something else"));
        CHECK(db.GetGroup(group.group_id)->title == "Review the main branch");
        // The user's replaces it.
        CHECK(db.UpdateGroupTitle(group.group_id, "Main review"));
        stored = db.GetGroup(group.group_id);
        CHECK(stored->title == "Main review");
        CHECK(stored->title_source == "explicit");
    }
    SECTION("the user's first: a generated one never replaces it") {
        CHECK(db.UpdateGroupTitle(group.group_id, "Main review"));
        CHECK_FALSE(db.SetGroupTitleIfUntitled(group.group_id, "Generated"));
        CHECK(db.GetGroup(group.group_id)->title == "Main review");
    }
    SECTION("a user who cleared the title keeps it cleared") {
        CHECK(db.UpdateGroupTitle(group.group_id, ""));
        CHECK_FALSE(db.SetGroupTitleIfUntitled(group.group_id, "Generated"));
        const auto stored = db.GetGroup(group.group_id);
        CHECK(stored->title.empty());
        CHECK(stored->title_source == "explicit");
    }
    SECTION("a title given at creation is the user's") {
        NewGroup titled;
        titled.name = "titled";
        titled.project_root = "/p";
        titled.title = "Given at create";
        const auto made = db.CreateGroup(titled);
        CHECK(made.title == "Given at create");
        CHECK(made.title_source == "explicit");
        CHECK_FALSE(db.SetGroupTitleIfUntitled(made.group_id, "Generated"));
        // A keyed create that finds its group leaves the title as it was.
        titled.idempotency_key = "k";
        titled.name = "keyed";
        const auto keyed = db.CreateGroup(titled);
        titled.title = "Another";
        bool created = true;
        const auto found = db.CreateGroup(titled, &created);
        CHECK_FALSE(created);
        CHECK(found.group_id == keyed.group_id);
        CHECK(found.title == "Given at create");
    }
    SECTION("a rename changes the name only") {
        CHECK(db.SetGroupTitleIfUntitled(group.group_id, "Review the main branch"));
        CHECK(db.RenameGroup(group.group_id, "review-2") == std::optional<std::string>("review-2"));
        CHECK(db.GetGroup(group.group_id)->title == "Review the main branch");
    }
    SECTION("unknown and deleted groups are refused") {
        CHECK_FALSE(db.UpdateGroupTitle("01NOPE", "x"));
        CHECK_FALSE(db.SetGroupTitleIfUntitled("01NOPE", "x"));
        REQUIRE(db.MarkGroupDeleted(group.group_id));
        CHECK_FALSE(db.UpdateGroupTitle(group.group_id, "x"));
        CHECK_FALSE(db.SetGroupTitleIfUntitled(group.group_id, "x"));
    }
}

TEST_CASE("groups: the first member is the earliest top-level session, and members carry "
          "the group title",
          "[session][groups]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    NewGroup request;
    request.name = "review-main";
    request.project_root = "/p";
    const auto group = db.CreateGroup(request);
    CHECK_FALSE(db.FirstGroupMember(group.group_id));

    // A child session is no member of its own, even one whose row names the
    // group and is older than every member.
    const auto launcher = db.CreateSession("", "/p", "lead");
    SessionLinks child_links = minimal::testing::ChildOf(launcher.session_id);
    child_links.group_id = group.group_id;
    const auto grouped_child = db.CreateSession("", "/p", "explore", std::nullopt, child_links);
    CHECK_FALSE(db.FirstGroupMember(group.group_id));
    CHECK(db.GetGroup(group.group_id)->member_count == 0);
    // ... nor a retention candidate of the group's: it expires on its own.
    for (const auto& candidate : db.ListRetentionCandidates(/*include_keep=*/true)) {
        if (candidate.session_id == grouped_child.session_id) CHECK_FALSE(candidate.group_id);
    }
    const auto first =
        db.CreateSession("", "/p", "review", std::nullopt,
                         Links("headless", "runs", std::nullopt, group.group_id));
    const auto second =
        db.CreateSession("", "/other", "review", std::nullopt,
                         Links("headless", "runs", std::nullopt, group.group_id));
    CHECK(db.FirstGroupMember(group.group_id) == std::optional<std::string>(first.session_id));

    REQUIRE(db.SetGroupTitleIfUntitled(group.group_id, "Review the main branch"));
    CHECK(db.GetSession(second.session_id)->group_title == "Review the main branch");
    ListSessionsFilter filter;
    filter.group_id = group.group_id;
    for (const auto& row : db.ListSessions(filter)) {
        CHECK(row.group_title == "Review the main branch");
    }
    // A new member reports it at creation too.
    const auto third =
        db.CreateSession("", "/p", "review", std::nullopt,
                         Links("headless", "runs", std::nullopt, group.group_id));
    CHECK(third.group_title == "Review the main branch");

    // A first member whose transcript was purged has no message to title
    // from: the next one stands in.
    RawExec(dir.path() / "s.db", "UPDATE sessions SET pruned_at = 1 WHERE id = '" +
                                     first.session_id + "';");
    CHECK(db.FirstGroupMember(group.group_id) == std::optional<std::string>(second.session_id));
}

TEST_CASE("groups: a listing is newest activity first, whatever the member counts",
          "[session][groups]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    NewGroup request;
    request.project_root = "/p";
    request.name = "busy";
    const auto busy = db.CreateGroup(request);
    for (int i = 0; i < 2; ++i) {
        db.CreateSession("", "/p", "review", std::nullopt,
                         Links("headless", "runs", std::nullopt, busy.group_id));
    }
    request.name = "fresh";
    const auto fresh = db.CreateGroup(request);  // no members, but the newest
    const auto listed = db.ListGroups(std::string("/p"), false);
    REQUIRE(listed.size() == 2);
    CHECK(listed[0].group_id == fresh.group_id);
    CHECK(listed[1].group_id == busy.group_id);
}

TEST_CASE("a purge never takes an append it did not see, whatever id the append reuses",
          "[session][purge][retention][regression]") {
    // Review: messages.id is a reusable rowid. A purge of the table's newest
    // rows frees their ids, so an append in the unlocked gap between chunks
    // could land at or under the snapshot's id ceiling -- and the extra
    // chunk after an exactly full one deleted it. The shape: one full chunk
    // that is the whole table, and an appender that writes only once the
    // purge has emptied the session -- so every append comes after the
    // purge's snapshot, and every one must survive. Nothing can force an
    // append into that gap from outside, so this pins the invariant whenever
    // the scheduler lands one there; the stamp test below pins the boundary
    // the fix rests on.
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    const auto row = db.CreateSession("", "/p", "build", std::nullopt,
                                      Links("headless", "scratch"));
    const std::string id = row.session_id;
    for (int i = 0; i < kRowsPerLockedChunk; ++i) db.AppendMessage(id, Text("old"));
    db.MarkPruned({id});

    std::atomic<bool> purged{false};
    std::atomic<bool> append_failed{false};
    int appended = 0;  // read only after the join
    std::thread appender([&] {
        // No assertions here: a worker thread reports, the test thread checks.
        constexpr int kAfterPurge = 5;
        int after = 0;
        try {
            while (after < kAfterPurge) {
                if (purged.load()) {
                    ++after;
                } else if (db.GetSession(id)->message_count != 0) {
                    continue;  // the purge has not emptied it yet
                }
                db.AppendMessage(id, Text("new " + std::to_string(appended)));
                ++appended;
            }
        } catch (...) {
            append_failed = true;
        }
    });
    {
        // Joined on a throw from the purge too: a joinable thread's
        // destructor would terminate the test binary instead of failing it.
        struct JoinAppender {
            std::atomic<bool>& purged;
            std::thread& appender;
            ~JoinAppender() {
                purged = true;
                appender.join();
            }
        } join_appender{purged, appender};
        db.PurgeTranscripts({id});
    }
    REQUIRE_FALSE(append_failed.load());

    std::vector<int> survivors;
    for (const auto& stored : db.LoadMessages(id)) {
        const auto* text = std::get_if<llm::TextBlock>(&stored.message.content.front());
        REQUIRE(text != nullptr);
        REQUIRE(text->text.rfind("new ", 0) == 0);  // every message from before is gone
        survivors.push_back(std::stoi(text->text.substr(4)));
    }
    // Every append came after the snapshot, so every one survived, in order.
    REQUIRE(survivors.size() == static_cast<std::size_t>(appended));
    for (std::size_t i = 0; i < survivors.size(); ++i) {
        CHECK(survivors[i] == static_cast<int>(i));
    }
    CHECK(db.GetSession(id)->message_count == static_cast<std::int64_t>(survivors.size()));
}

TEST_CASE("a purge takes a message stamped ahead of the clock without moving the clock",
          "[session][purge][retention][regression]") {
    // The purge's boundary is a creation stamp as well as an id: a row an
    // earlier process stamped with a clock that ran ahead must still be
    // under it. Review: raising the database's clock to that stamp put every
    // later session a year in the future and stalled time-based retention;
    // only appends to the session while its purge runs move past it.
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    const auto row = db.CreateSession("", "/p", "build", std::nullopt,
                                      Links("headless", "scratch"));
    for (const char* text : {"a", "b"}) db.AppendMessage(row.session_id, Text(text));
    constexpr std::int64_t kAhead = 1000LL * 60 * 60 * 24 * 365;  // a year, in ms
    RawExec(db.path(), "UPDATE messages SET created_at = created_at + " + std::to_string(kAhead) +
                           ";");
    const auto ahead = std::stoll(RawScalar(db.path(), "SELECT MAX(created_at) FROM messages;"));
    db.MarkPruned({row.session_id});
    db.PurgeTranscripts({row.session_id});
    CHECK(RawScalar(db.path(), "SELECT COUNT(*) FROM messages;") == "0");
    db.AppendMessage(row.session_id, Text("after"));
    CHECK(std::stoll(RawScalar(db.path(), "SELECT MAX(created_at) FROM messages;")) < ahead);
    const auto later = db.CreateSession("", "/p", "build", std::nullopt,
                                        Links("headless", "scratch"));
    CHECK(later.created_at_unix_ms < ahead);
}

TEST_CASE("v15 -> v16 keeps every group, with no plugin options", "[session][migrations][groups]") {
    TempDir dir;
    const auto path = dir.path() / "v15.db";
    const std::string group_id = "01GROUP000000000000000000A";
    {
        // A real v15 database (no plugin_options column yet), stamped 15.
        OpenOptions v15;
        v15.migrations.emplace();
        for (const auto& migration : DefaultMigrations()) {
            if (migration.version <= 15) v15.migrations->push_back(migration);
        }
        { SessionDatabase db(path, v15); }
        RawExec(path, "PRAGMA user_version = 15;");
        RawExec(path,
                "INSERT INTO groups (id, name, project_root, tool, status, created_at, updated_at,"
                " title, title_source)"
                " VALUES ('" + group_id + "', 'research', '/p', '', 'running', 1, 7, 'Research',"
                " 'explicit');");
    }
    REQUIRE(RawScalar(path, "PRAGMA user_version;") == "15");

    SessionDatabase db(path);
    CHECK(RawScalar(path, "PRAGMA user_version;") ==
          std::to_string(SessionDatabase::kSchemaVersion));
    CHECK(RawScalar(path, "SELECT plugin_options FROM groups;") == "{}");
    const auto group = db.GetGroup(group_id);
    REQUIRE(group);
    CHECK(group->name == "research");
    CHECK(group->title == "Research");
    CHECK(group->updated_at_unix_ms == 7);
    CHECK(group->plugin_options == nlohmann::json::object());
    // The new column takes options like any group's.
    CHECK(db.UpdateGroupPluginOptions(group_id, {{"cost-tracker", {{"group_max_usd", 5}}}}));
    CHECK(db.GetGroup(group_id)->plugin_options ==
          nlohmann::json{{"cost-tracker", {{"group_max_usd", 5}}}});
}

TEST_CASE("v16 -> v17 walks every parent chain, then moves it onto the launch link",
          "[session][migrations][retention]") {
    TempDir dir;
    const auto path = dir.path() / "v16.db";
    // root -> child -> grandchild, a second root (class 'runs') with a pre-v13
    // child (origin ''), and a run the root's process launched (no parent).
    const std::string root = "01ROOT0000000000000000000A";
    const std::string child = "01CHILD000000000000000000B";
    const std::string grand = "01GRAND000000000000000000C";
    const std::string other = "01OTHER000000000000000000D";
    const std::string old_child = "01OLDCHILD0000000000000000";
    const std::string run = "01RUN00000000000000000000E";
    // A child whose parent row is gone (a store written before deletes
    // unlinked children) heads its own unit, its own child kept under it.
    const std::string orphan = "01ORPHAN00000000000000000F";
    const std::string orphan_child = "01ORPHANCHILD0000000000000";
    {
        OpenOptions v16;
        v16.migrations.emplace();
        for (const auto& migration : DefaultMigrations()) {
            if (migration.version <= 16) v16.migrations->push_back(migration);
        }
        { SessionDatabase db(path, v16); }
        RawExec(path, "PRAGMA user_version = 16;");
        const auto row = [](const std::string& id, const std::string& parent,
                            const std::string& launched_by, const std::string& origin,
                            const std::string& cls, int updated) {
            const auto text = [](const std::string& value) {
                return value.empty() ? std::string("NULL") : "'" + value + "'";
            };
            return "INSERT INTO sessions (id, parent_session_id, launched_by_session_id,"
                   " project_root, agent_preset, created_at, updated_at, origin,"
                   " retention_class, retention_source) VALUES ('" + id + "', " + text(parent) +
                   ", " + text(launched_by) + ", '/p', 'build', 1, " + std::to_string(updated) +
                   ", '" + origin + "', " + text(cls) + ", '" + (cls.empty() ? "" : "default") +
                   "');";
        };
        RawExec(path, row(root, "", "", "interactive", "keep", 10) +
                          row(child, root, "", "subagent", "", 11) +
                          row(grand, child, "", "subagent", "", 12) +
                          row(other, "", "", "headless", "runs", 13) +
                          row(old_child, other, "", "", "", 14) +
                          row(run, "", root, "headless", "runs", 15) +
                          row(orphan, "01GONE00000000000000000000", "", "subagent", "runs", 16) +
                          row(orphan_child, orphan, "", "subagent", "", 17) +
                          "INSERT INTO messages (session_id, seq, role, content_json, created_at)"
                          " VALUES ('" + grand + "', 0, 'user', '{}', 1);");
    }
    REQUIRE(RawScalar(path, "PRAGMA user_version;") == "16");

    SessionDatabase db(path);
    CHECK(RawScalar(path, "PRAGMA user_version;") ==
          std::to_string(SessionDatabase::kSchemaVersion));
    // Every row and message survives; no parent edge is left.
    CHECK(RawScalar(path, "SELECT COUNT(*) FROM sessions;") == "8");
    CHECK(RawScalar(path, "SELECT COUNT(*) FROM messages;") == "1");
    CHECK(RawScalar(path, "SELECT COUNT(*) FROM sessions WHERE parent_session_id IS NOT NULL;") ==
          "0");

    const auto at = [&db](const std::string& id) {
        auto summary = db.GetSession(id);
        REQUIRE(summary);
        return *summary;
    };
    // The tops: their own unit, untouched.
    for (const auto& id : {root, other}) {
        CHECK_FALSE(at(id).root_session_id);
        CHECK(at(id).depth == 0);
        CHECK_FALSE(at(id).launched_by_session_id);
    }
    CHECK(at(root).retention_source == "default");
    // The chain, walked before the links moved: launcher, root and depth.
    CHECK(at(child).launched_by_session_id == std::optional<std::string>(root));
    CHECK(at(child).root_session_id == std::optional<std::string>(root));
    CHECK(at(child).depth == 1);
    CHECK(at(grand).launched_by_session_id == std::optional<std::string>(child));
    CHECK(at(grand).root_session_id == std::optional<std::string>(root));
    CHECK(at(grand).depth == 2);
    CHECK(at(grand).message_count == 0);  // the column, not the rows: untouched
    // Each takes its ROOT's class, as inherited -- the grandchild too.
    CHECK(at(child).retention_class == std::optional<std::string>("keep"));
    CHECK(at(grand).retention_class == std::optional<std::string>("keep"));
    CHECK(at(grand).retention_source == "inherited");
    CHECK(at(old_child).retention_class == std::optional<std::string>("runs"));
    CHECK(at(old_child).retention_source == "inherited");
    CHECK(at(old_child).origin == "subagent");  // a pre-v13 child says what it was
    CHECK(at(old_child).launched_by_session_id == std::optional<std::string>(other));
    CHECK(at(old_child).root_session_id == std::optional<std::string>(other));
    CHECK(at(old_child).depth == 1);
    // The orphan heads its unit; the edge below it is kept.
    CHECK_FALSE(at(orphan).root_session_id);
    CHECK(at(orphan).depth == 0);
    CHECK_FALSE(at(orphan).launched_by_session_id);
    CHECK(at(orphan_child).launched_by_session_id == std::optional<std::string>(orphan));
    CHECK(at(orphan_child).root_session_id == std::optional<std::string>(orphan));
    CHECK(at(orphan_child).depth == 1);
    CHECK(at(orphan_child).retention_class == std::optional<std::string>("runs"));
    CHECK(at(child).origin == "subagent");
    // A run the root's process launched is no child: no unit, its own class.
    CHECK(at(run).launched_by_session_id == std::optional<std::string>(root));
    CHECK_FALSE(at(run).root_session_id);
    CHECK(at(run).depth == 0);
    CHECK(at(run).retention_source == "default");

    // The new edges serve the readers: the unit below the root, its launch
    // chain, and a child listed among the root's runs.
    CHECK(db.SubtreeIds(root, /*include_launched=*/false) ==
          std::vector<std::string>{root, child, grand});
    CHECK(db.LauncherChain(grand) == std::vector<std::string>{child, root});
    ListSessionsFilter children;
    children.children_of = root;
    CHECK(Ids(db.ListSessions(children)) == std::set<std::string>{child, run});
    // A child is a retention candidate of its own now ('runs' expires).
    std::set<std::string> candidates;
    for (const auto& candidate : db.ListRetentionCandidates()) {
        candidates.insert(candidate.session_id);
    }
    CHECK(candidates == std::set<std::string>{other, old_child, run, orphan, orphan_child});
    // The retention index is rebuilt without the parent filter; the unit's
    // root is indexed.
    const std::string retention_index =
        RawScalar(path, "SELECT sql FROM sqlite_master WHERE name = 'idx_sessions_retention';");
    CHECK(retention_index.find("pruned_at IS NULL") != std::string::npos);
    CHECK(retention_index.find("parent_session_id") == std::string::npos);
    CHECK(RawScalar(path, "SELECT COUNT(*) FROM sqlite_master WHERE name = 'idx_sessions_root';") ==
          "1");
}

TEST_CASE("groups: plugin options are stored as given and change key by key",
          "[session][groups][plugin_options]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    NewGroup request;
    request.name = "research";
    request.project_root = "/p";
    request.plugin_options = {{"cost-tracker", {{"group_max_usd", 20}, {"label", "nightly"}}}};
    const auto group = db.CreateGroup(request);
    CHECK(group.plugin_options == request.plugin_options);
    CHECK(db.GetGroup(group.group_id)->plugin_options == request.plugin_options);
    CHECK(db.ListGroups(std::nullopt, false).front().plugin_options == request.plugin_options);

    SECTION("a change sets and removes keys and leaves the rest") {
        const auto before = db.GetGroup(group.group_id)->updated_at_unix_ms;
        CHECK(db.UpdateGroupPluginOptions(
            group.group_id,
            {{"cost-tracker", {{"group_max_usd", 50}, {"label", nullptr}}}, {"other", {{"x", 1}}}}));
        const auto stored = db.GetGroup(group.group_id);
        CHECK(stored->plugin_options ==
              nlohmann::json{{"cost-tracker", {{"group_max_usd", 50}}}, {"other", {{"x", 1}}}});
        CHECK(stored->updated_at_unix_ms > before);
        // A plugin left with no keys is gone.
        CHECK(db.UpdateGroupPluginOptions(group.group_id, {{"other", {{"x", nullptr}}}}));
        CHECK(db.GetGroup(group.group_id)->plugin_options ==
              nlohmann::json{{"cost-tracker", {{"group_max_usd", 50}}}});
    }
    SECTION("a keyed create that finds its group leaves its options") {
        NewGroup keyed = request;
        keyed.name = "keyed";
        keyed.idempotency_key = "k";
        const auto first = db.CreateGroup(keyed);
        keyed.plugin_options = {{"cost-tracker", {{"group_max_usd", 1}}}};
        bool created = true;
        const auto found = db.CreateGroup(keyed, &created);
        CHECK_FALSE(created);
        CHECK(found.group_id == first.group_id);
        CHECK(found.plugin_options == request.plugin_options);
    }
    SECTION("an unknown or deleted group takes no change") {
        CHECK_FALSE(db.UpdateGroupPluginOptions("01NOSUCHGROUP0000000000000", {{"p", {{"k", 1}}}}));
        CHECK(db.MarkGroupDeleted(group.group_id));
        CHECK_FALSE(db.UpdateGroupPluginOptions(group.group_id, {{"p", {{"k", 1}}}}));
    }
    SECTION("a damaged row is an error, never read as no options") {
        RawExec(dir.path() / "s.db", "UPDATE groups SET plugin_options = '[1]';");
        CHECK_THROWS(db.GetGroup(group.group_id));
        // A plugin's options that are not an object are damage too.
        RawExec(dir.path() / "s.db", "UPDATE groups SET plugin_options = '{\"p\": 1}';");
        CHECK_THROWS(db.GetGroup(group.group_id));
        // A change does not write over it, and leaves the row as it was.
        CHECK_THROWS(db.UpdateGroupPluginOptions(group.group_id, {{"p", {{"k", 1}}}}));
        CHECK(RawScalar(dir.path() / "s.db", "SELECT plugin_options FROM groups;") ==
              "{\"p\": 1}");
        // ...and the store is usable after the rollback.
        RawExec(dir.path() / "s.db", "UPDATE groups SET plugin_options = '{}';");
        CHECK(db.UpdateGroupPluginOptions(group.group_id, {{"p", {{"k", 1}}}}));
    }
    SECTION("options not shaped plugin -> object are refused before anything is written") {
        NewGroup bad = request;
        bad.name = "bad";
        bad.plugin_options = {{"cost-tracker", 5}};
        CHECK_THROWS_AS(db.CreateGroup(bad), std::invalid_argument);
        bad.plugin_options = nlohmann::json::array();
        CHECK_THROWS_AS(db.CreateGroup(bad), std::invalid_argument);
        CHECK(db.ListGroups(std::nullopt, false).size() == 1);
        // Keyed, refused alike even when the key finds a group.
        NewGroup keyed = request;
        keyed.name = "keyed";
        keyed.idempotency_key = "k";
        (void)db.CreateGroup(keyed);
        keyed.plugin_options = {{"cost-tracker", 5}};
        CHECK_THROWS_AS(db.CreateGroup(keyed), std::invalid_argument);
    }
    SECTION("concurrent changes both land") {
        constexpr int kWriters = 8;
        std::vector<std::thread> writers;
        for (int i = 0; i < kWriters; ++i) {
            writers.emplace_back([&db, &group, i] {
                db.UpdateGroupPluginOptions(group.group_id,
                                            {{"p", {{"k" + std::to_string(i), i}}}});
            });
        }
        for (auto& writer : writers) writer.join();
        const auto stored = db.GetGroup(group.group_id)->plugin_options;
        REQUIRE(stored.contains("p"));
        CHECK(stored.at("p").size() == kWriters);
        CHECK(stored.at("cost-tracker") == request.plugin_options.at("cost-tracker"));
    }
}

TEST_CASE("MergePluginOptions: a run's options override its group's key by key",
          "[session][groups][plugin_options]") {
    nlohmann::json options = {{"a", {{"x", 1}, {"y", 2}}}, {"b", {{"z", 3}}}};
    MergePluginOptions(options, {{"a", {{"y", 20}, {"w", 4}}}, {"c", {{"v", 5}}}});
    CHECK(options == nlohmann::json{{"a", {{"x", 1}, {"y", 20}, {"w", 4}}},
                                    {"b", {{"z", 3}}},
                                    {"c", {{"v", 5}}}});
    MergePluginOptions(options, {{"b", {{"z", nullptr}}}, {"a", {{"x", nullptr}}}});
    CHECK(options == nlohmann::json{{"a", {{"y", 20}, {"w", 4}}}, {"c", {{"v", 5}}}});
    // An object value is replaced whole, not merged into.
    options = {{"a", {{"x", {{"deep", 1}}}}}};
    MergePluginOptions(options, {{"a", {{"x", {{"other", 2}}}}}});
    CHECK(options == nlohmann::json{{"a", {{"x", {{"other", 2}}}}}});
}
