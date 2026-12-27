// Session store v13: launch links, run groups, retention classes, run records.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "minimal/llm/message.hpp"
#include "minimal/session/policy.hpp"
#include "minimal/session/session_database.hpp"
#include "temp_dir.hpp"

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
    CHECK(RawScalar(path, "PRAGMA user_version;") == "13");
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
    // A subagent follows its root: no class of its own.
    const auto child = db.GetSession(child_id);
    REQUIRE(child);
    CHECK_FALSE(child->retention_class);
    // Nothing is a retention candidate: every top-level row is keep.
    CHECK(db.ListRetentionCandidates().empty());
}

TEST_CASE("the v13 list filters fold launched runs and group members under their own project",
          "[session][listing][retention]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    const auto launcher = db.CreateSession("lead", std::nullopt, "/a", "build", std::nullopt,
                                           Links("interactive", "keep"));
    const auto sub = db.CreateSession("", launcher.session_id, "/a", "explore", std::nullopt,
                                      Links("subagent", std::nullopt));
    const auto run = db.CreateSession("node", std::nullopt, "/a", "node", std::nullopt,
                                      Links("headless", "runs", launcher.session_id));
    // A run launched from /a but working in /b stays listed in /b: its
    // launcher is not in /b's list to fold under.
    const auto far_run = db.CreateSession("far", std::nullopt, "/b", "node", std::nullopt,
                                          Links("headless", "runs", launcher.session_id));
    NewGroup new_group;
    new_group.name = "review-main";
    new_group.project_root = "/a";
    const auto group = db.CreateGroup(new_group);
    const auto member = db.CreateSession("planner", std::nullopt, "/a", "plan", std::nullopt,
                                         Links("headless", "runs", std::nullopt, group.group_id));
    const auto far_member =
        db.CreateSession("node-b", std::nullopt, "/b", "node", std::nullopt,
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

    // Without roots_only the classic listing is unchanged: every top-level row.
    ListSessionsFilter all_a;
    all_a.project_root = "/a";
    CHECK(Ids(db.ListSessions(all_a)) ==
          std::set<std::string>{launcher.session_id, run.session_id, member.session_id});

    ListSessionsFilter children;
    children.children_of = launcher.session_id;
    CHECK(Ids(db.ListSessions(children)) ==
          std::set<std::string>{sub.session_id, run.session_id, far_run.session_id});

    ListSessionsFilter members;
    members.group_id = group.group_id;
    CHECK(Ids(db.ListSessions(members)) ==
          std::set<std::string>{member.session_id, far_member.session_id});

    // child_count counts both edges.
    for (const auto& row : db.ListSessions(all_a)) {
        if (row.session_id == launcher.session_id) CHECK(row.child_count == 3);
    }
    CHECK(db.GetSession(launcher.session_id)->child_count == 3);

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
        const auto root = db.CreateSession("r", std::nullopt, "/p", "build", std::nullopt,
                                           Links("headless", "scratch"));
        const auto sub = db.CreateSession("", root.session_id, "/p", "explore", std::nullopt,
                                          Links("subagent", std::nullopt));
        const auto run = db.CreateSession("", std::nullopt, "/p", "node", std::nullopt,
                                          Links("headless", "runs", root.session_id));
        root_id = root.session_id;
        sub_id = sub.session_id;
        run_id = run.session_id;
        db.AppendMessage(root_id, Text("hello"));
        db.AppendMessage(sub_id, Text("child"));
        db.AppendMessage(run_id, Text("run"));
        db.RecordOutcome(root_id, "end_turn", "", R"({"ok":true})");

        // Step 1 only: what a crash right after the mark leaves.
        const auto marked = db.MarkPruned({root_id});
        REQUIRE(marked.size() == 2);  // root + its subagent, never the launched run
        std::set<std::string> marked_ids;
        for (const auto& target : marked) {
            marked_ids.insert(target.session_id);
            CHECK(target.project_root == "/p");
        }
        CHECK(marked_ids == std::set<std::string>{root_id, sub_id});
        CHECK(db.GetSession(root_id)->pruned_at_unix_ms);
        CHECK(db.GetSession(sub_id)->pruned_at_unix_ms);
        CHECK_FALSE(db.GetSession(run_id)->pruned_at_unix_ms);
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
    const auto row = db.CreateSession("", std::nullopt, "/p", "build");
    db.RecordOutcome(row.session_id, "end_turn", "",
                     "\"" + std::string(kRunRecordResultCapBytes, 'x') + "\"");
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
    const auto launcher = db.CreateSession("", std::nullopt, "/p", "build");
    const auto run = db.CreateSession("", std::nullopt, "/p", "node", std::nullopt,
                                      Links("headless", "runs", launcher.session_id));
    const auto grandchild = db.CreateSession("", std::nullopt, "/p", "node", std::nullopt,
                                             Links("headless", "runs", run.session_id));
    db.AppendMessage(grandchild.session_id, Text("deep"));

    CHECK(db.SubtreeIds(launcher.session_id, true).size() == 3);
    CHECK(db.SubtreeIds(launcher.session_id, false).size() == 1);

    SECTION("include_launched takes the runs, recursively") {
        CHECK(db.DeleteSession(launcher.session_id));
        CHECK_FALSE(db.SessionExists(launcher.session_id));
        CHECK_FALSE(db.SessionExists(run.session_id));
        CHECK_FALSE(db.SessionExists(grandchild.session_id));
        CHECK(RawScalar(db.path(), "SELECT COUNT(*) FROM messages;") == "0");
    }
    SECTION("without it the runs stay, unlinked") {
        CHECK(db.DeleteSession(launcher.session_id, /*include_launched=*/false));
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
    CHECK_THROWS_WITH(db.CreateSession("", std::nullopt, "/p", "build", std::nullopt,
                                       Links("headless", "runs", std::string("01NOPE"))),
                      Catch::Matchers::ContainsSubstring("launching session not found"));
    // Refused, not half-written.
    CHECK(db.ListSessions({}).empty());
    CHECK_THROWS_WITH(
        db.CreateSession("", std::nullopt, "/p", "build", std::nullopt,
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
    const auto ok = db.CreateSession("", std::nullopt, "/a", "node", std::nullopt,
                                     Links("headless", "runs", std::nullopt, group.group_id));
    const auto bad = db.CreateSession("", std::nullopt, "/b", "node", std::nullopt,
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

TEST_CASE("retention: SetRetention changes a root's class, never a subagent's, and forks keep",
          "[session][retention]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    const auto root = db.CreateSession("", std::nullopt, "/p", "build", std::nullopt,
                                       Links("interactive", "keep"));
    const auto sub = db.CreateSession("", root.session_id, "/p", "explore", std::nullopt,
                                      Links("subagent", std::nullopt));
    CHECK(db.SetRetention(root.session_id, "runs", "user"));
    CHECK_FALSE(db.SetRetention(sub.session_id, "runs", "user"));
    const auto stored = db.GetSession(root.session_id);
    CHECK(stored->retention_class == std::optional<std::string>("runs"));
    CHECK(stored->retention_source == "user");

    const auto candidates = db.ListRetentionCandidates();
    REQUIRE(candidates.size() == 1);
    CHECK(candidates[0].session_id == root.session_id);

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
    CHECK_FALSE(db.SetRetention(root.session_id, "keep", "user"));
    CHECK(db.GetSession(root.session_id)->retention_class == std::optional<std::string>("runs"));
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
    const auto ended = db.CreateSession("", std::nullopt, "/a", "node", std::nullopt, defaulted);
    db.AppendMessage(ended.session_id, Text("done long ago"));
    const auto far = db.CreateSession("", std::nullopt, "/b", "node", std::nullopt, flagged);
    const auto sub = db.CreateSession("", ended.session_id, "/a", "explore", std::nullopt,
                                      Links("subagent", std::nullopt));
    const auto elsewhere = db.CreateSession("", std::nullopt, "/a", "node", std::nullopt,
                                            Links("headless", "runs", std::nullopt, other.group_id));

    SECTION("a mixed batch changes nothing and names every offender") {
        std::vector<std::string> refusals;
        CHECK_FALSE(db.AddToGroup(group.group_id,
                                  {ended.session_id, sub.session_id, elsewhere.session_id,
                                   "01UNKNOWN"},
                                  refusals));
        REQUIRE(refusals.size() == 3);
        CHECK(refusals[0].find(sub.session_id) == 0);
        CHECK(refusals[0].find("subagent") != std::string::npos);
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
    const auto doomed = db.CreateSession("", std::nullopt, "/p", "build");
    const auto bystander = db.CreateSession("", std::nullopt, "/p", "build");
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
    const auto runs = db.CreateSession("", std::nullopt, "/p", "node", std::nullopt,
                                       Links("headless", "runs"));
    const auto kept = db.CreateSession("", std::nullopt, "/p", "build", std::nullopt,
                                       Links("interactive", "keep"));
    const auto kept_member = db.CreateSession("", std::nullopt, "/p", "node", std::nullopt,
                                              Links("headless", "keep", std::nullopt,
                                                    group.group_id));
    (void)db.CreateSession("", runs.session_id, "/p", "explore", std::nullopt,
                           Links("subagent", std::nullopt));
    const auto pruned = db.CreateSession("", std::nullopt, "/p", "node", std::nullopt,
                                         Links("headless", "runs"));
    db.AppendMessage(runs.session_id, Text("one"));
    db.MarkPruned({pruned.session_id});

    const auto by_id = [](const std::vector<RetentionCandidate>& list) {
        std::map<std::string, RetentionCandidate> out;
        for (const auto& c : list) out[c.session_id] = c;
        return out;
    };
    const auto candidates = by_id(db.ListRetentionCandidates());
    // runs (expires) and the keep group member (a group goes as a unit) --
    // never a plain keep row, a subagent or a run record.
    REQUIRE(candidates.size() == 2);
    REQUIRE(candidates.count(runs.session_id) == 1);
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

    const auto with_keep = by_id(db.ListRetentionCandidates(/*include_keep=*/true));
    CHECK(with_keep.size() == 3);
    CHECK(with_keep.count(kept.session_id) == 1);
    CHECK(with_keep.count(pruned.session_id) == 0);
}

TEST_CASE("a half-done purge is found by its rows, discarded ones included",
          "[session][purge][retention][regression]") {
    // message_count tracks the ACTIVE transcript: a run record left holding
    // only a rewound-away tail read as finished, its rows on disk forever.
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    const auto row = db.CreateSession("", std::nullopt, "/p", "build", std::nullopt,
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
    const auto launcher = db.CreateSession("lead", std::nullopt, "/a", "build");
    const auto run = db.CreateSession("node", std::nullopt, "/a", "node", std::nullopt,
                                      Links("headless", "runs", launcher.session_id));
    NewGroup request;
    request.name = "gone";
    request.project_root = "/a";
    const auto group = db.CreateGroup(request);
    const auto member = db.CreateSession("m", std::nullopt, "/a", "node", std::nullopt,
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

TEST_CASE("DeleteSessions counts a subagent its root's cascade took",
          "[session][delete][regression]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    const auto root = db.CreateSession("", std::nullopt, "/p", "build");
    const auto sub = db.CreateSession("", root.session_id, "/p", "explore");
    CHECK(db.DeleteSessions({root.session_id, sub.session_id, "01UNKNOWN"}) == 2);
    CHECK_FALSE(db.SessionExists(sub.session_id));
}

TEST_CASE("a deleted group takes no members and no changes; the tombstone can be lifted",
          "[session][groups][regression]") {
    TempDir dir;
    SessionDatabase db(dir.path() / "s.db");
    NewGroup request;
    request.name = "review";
    request.project_root = "/p";
    const auto group = db.CreateGroup(request);
    const auto loner = db.CreateSession("", std::nullopt, "/p", "build");

    CHECK(db.MarkGroupDeleted(group.group_id));
    const auto first_mark = db.GetGroup(group.group_id)->deleted_at_unix_ms;
    CHECK(db.MarkGroupDeleted(group.group_id));  // idempotent: the first time stands
    CHECK(db.GetGroup(group.group_id)->deleted_at_unix_ms == first_mark);

    CHECK_THROWS_WITH(db.CreateSession("", std::nullopt, "/p", "node", std::nullopt,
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
