// cost-tracker's per-project scope (project_scope.hpp): which stored sessions
// a directory tree holds, the backfill for blobs that predate project_root,
// and the surfaces that take a project -- the endpoint's "spend" and "list"
// methods and `/cost project`.

#include <atomic>
#include <chrono>
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "commands_core_fixture.hpp"
#include "cost_command.hpp"
#include "cost_settings.hpp"
#include "cost_store.hpp"
#include "minimal/agent/session_support_service.hpp"
#include "minimal/plugins/plugin_storage.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "project_scope.hpp"
#include "spend.hpp"

#include "../plugins/server/cost-tracker/in_flight.hpp"
#include "../plugins/server/cost-tracker/policy.hpp"
#include "../plugins/server/cost-tracker/rpc_service.hpp"
#include "../plugins/server/cost-tracker/session_index.hpp"

using namespace minimal;
using namespace minimal::cost_tracker;
using namespace std::chrono;
using Status = commands::CommandResult::Status;

namespace {

std::int64_t Utc(int y, unsigned m, unsigned d, int h = 0) {
    const sys_seconds at = sys_days{year{y} / month{m} / day{d}} + hours{h};
    return duration_cast<milliseconds>(at.time_since_epoch()).count();
}

const std::int64_t kNow = Utc(2026, 12, 18, 14);

// $2 per million input tokens: `millions` of them cost $2 each.
TurnRecord Turn(std::int64_t millions) {
    TurnRecord turn;
    turn.model = "m1";
    turn.at_unix_ms = Utc(2026, 12, 18, 9);
    turn.usage = UsageRecord{millions * 1'000'000, 0, 0, 0, true};
    return turn;
}

SpendClock FixedClock() { return SpendClock{[] { return kNow; }, FixedUtcOffset(seconds{0})}; }

struct Harness {
    minimal::testing::TempDir dir;
    plugins::PluginStorage storage{dir.path() / "plugin_storage.db"};
    CostStore store{&storage};
    InFlightUsage in_flight;
    SessionIndex index{store};
    RateTable rates{[] {
                        RateSources sources;
                        sources.config_rates =
                            nlohmann::json::parse(R"({"m1": {"input": 2.0, "output": 8.0}})");
                        return sources;
                    }(),
                    &storage};
};

// A report's lookup over a fixed listing: "" for a session it lacks.
ProjectLookup Projects(ProjectMap projects) {
    return [projects = std::move(projects)](const std::string& id) -> std::optional<std::string> {
        const auto it = projects.find(id);
        return it != projects.end() ? it->second : std::string();
    };
}

agent::SessionListing Listing(std::string id, std::string root) {
    agent::SessionListing listing;
    listing.session_id = std::move(id);
    listing.project_root = std::move(root);
    return listing;
}

// The one core seam the database lookup uses: ListSessions. Everything else
// is unreachable from it.
class ListingSupport final : public agent::SessionSupportService {
public:
    std::vector<agent::SessionListing> listing;
    bool fail = false;
    int calls = 0;
    agent::SessionListQuery last_query;

    std::vector<agent::SessionListing> ListSessions(const agent::SessionListQuery& query) override {
        ++calls;
        last_query = query;
        if (fail) throw std::runtime_error("database is locked");
        return listing;
    }
    std::optional<agent::SessionLlm> LlmForSession(const std::string&) override {
        return std::nullopt;
    }
    std::optional<agent::SessionLlm> ResolveModelRef(const std::string&) override {
        return std::nullopt;
    }
    std::shared_ptr<const session::SessionReader> HistoryFor(const std::string&) override {
        return nullptr;
    }
    bool RenameSession(const std::string&, const std::string&) override { return false; }
};

// A blob as the store wrote it before project_root existed.
void StoreLegacyBlob(Harness& harness, const std::string& session_id, std::int64_t millions) {
    nlohmann::json turn{{"model", "m1"}, {"at", Utc(2026, 12, 18, 9)}, {"in", millions * 1'000'000},
                        {"out", 0}, {"cr", 0}, {"cw", 0}, {"reported", true}};
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + session_id,
                        nlohmann::json{{"parent_session_id", ""},
                                       {"turns", nlohmann::json::array({turn})}}
                            .dump());
}

}  // namespace

TEST_CASE("PathWithin holds the root and what lies under it, by whole components",
          "[cost_tracker][project]") {
    CHECK(PathWithin("/work/repo", "/work/repo"));
    CHECK(PathWithin("/work/repo", "/work/repo/sub/dir"));
    CHECK(PathWithin("/work/repo/", "/work/repo/sub"));
    CHECK(PathWithin("/work/repo", "/work/repo/"));
    CHECK(PathWithin("/work/./repo", "/work/repo/x"));
    CHECK(PathWithin("/", "/anything"));
    CHECK_FALSE(PathWithin("/work/repo", "/work/repository"));
    CHECK_FALSE(PathWithin("/work/repo", "/work"));
    CHECK_FALSE(PathWithin("/work/repo/sub", "/work/repo"));
    CHECK_FALSE(PathWithin("", "/work/repo"));
    CHECK_FALSE(PathWithin("/work/repo", ""));
}

TEST_CASE("ProjectRootError refuses empty and relative directories", "[cost_tracker][project]") {
    CHECK(ProjectRootError("/work/repo").empty());
    CHECK_FALSE(ProjectRootError("").empty());
    CHECK_FALSE(ProjectRootError("work/repo").empty());
}

TEST_CASE("the first turn pins a session's project; an old blob gains it on its next turn",
          "[cost_tracker][project]") {
    Harness harness;
    harness.store.AppendTurn("s1", "", "/work/repo", Turn(1));
    harness.store.AppendTurn("s1", "", "/elsewhere", Turn(1));
    CHECK(harness.store.Load("s1").project_root == "/work/repo");

    StoreLegacyBlob(harness, "old", 1);
    CHECK(harness.store.Load("old").project_root.empty());
    harness.store.AppendTurn("old", "", "/work/repo", Turn(1));
    const auto upgraded = harness.store.Load("old");
    CHECK(upgraded.project_root == "/work/repo");
    CHECK(upgraded.turns.size() == 2);
}

TEST_CASE("a project scope asks the session database once, and only for old blobs",
          "[cost_tracker][project]") {
    int asked = 0;
    ProjectScope scope("/work/repo", [&asked] {
        ++asked;
        return Projects({{"old", "/work/repo/sub"}});
    });
    SessionHistory recorded;
    recorded.project_root = "/work/repo";
    CHECK(scope.Contains("new", recorded));
    recorded.project_root = "/elsewhere";
    CHECK_FALSE(scope.Contains("other", recorded));   // a recorded root decides, even a miss
    CHECK(asked == 0);

    CHECK(scope.Contains("old", SessionHistory{}));
    CHECK_FALSE(scope.Contains("gone", SessionHistory{}));   // in neither: no project
    CHECK(asked == 1);

    ProjectScope blind("/work/repo", StoredProjects{});
    CHECK_FALSE(blind.Contains("old", SessionHistory{}));
}

TEST_CASE("spend and list scoped to a project count its tree, subagents and old blobs included",
          "[cost_tracker][project][rpc]") {
    Harness harness;
    harness.store.AppendTurn("root", "", "/work/repo", Turn(1));             // $2
    harness.store.AppendTurn("child", "root", "/work/repo", Turn(1));        // $2
    harness.store.AppendTurn("nested", "", "/work/repo/pkg", Turn(2));       // $4
    harness.store.AppendTurn("sibling", "", "/work/repository", Turn(10));   // not in it
    StoreLegacyBlob(harness, "legacy", 3);                                   // $6, via the db
    StoreLegacyBlob(harness, "orphan", 5);                                   // no project anywhere
    CostRpcService service(harness.store, harness.rates, CostSettings{}, harness.in_flight,
                           harness.index, FixedClock(),
                           [] { return Projects({{"legacy", "/work/repo"}}); });

    const auto spend = service.Handle("spend", R"({"by": "day", "last": 1, "project": "/work/repo"})");
    REQUIRE(spend.ok);
    const auto body = nlohmann::json::parse(spend.payload);
    CHECK(body.at("project") == "/work/repo");
    CHECK(body.at("total").at("turns") == 4);
    CHECK(body.at("total").at("cost") == 14.0);

    const auto everything = nlohmann::json::parse(service.Handle("spend", R"({"by": "day", "last": 1})").payload);
    CHECK(everything.at("project") == "");
    CHECK(everything.at("total").at("turns") == 6);

    const auto list = service.Handle("list", R"({"project": "/work/repo"})");
    REQUIRE(list.ok);
    const auto listed = nlohmann::json::parse(list.payload);
    std::vector<std::string> ids;
    for (const auto& row : listed.at("sessions")) {
        ids.push_back(row.at("session_id").get<std::string>());
    }
    std::sort(ids.begin(), ids.end());
    CHECK(ids == std::vector<std::string>{"child", "legacy", "nested", "root"});

    CHECK_FALSE(service.Handle("spend", R"({"by": "day", "project": "work/repo"})").ok);
    CHECK_FALSE(service.Handle("spend", R"({"by": "day", "project": ""})").ok);
    CHECK_FALSE(service.Handle("list", R"({"project": 7})").ok);

    // null is absent: unscoped, not refused.
    const auto unscoped = service.Handle("spend", R"({"by": "day", "last": 1, "project": null})");
    REQUIRE(unscoped.ok);
    CHECK(nlohmann::json::parse(unscoped.payload).at("total").at("turns") == 6);
    // Only list and spend read the member: totals ignores a bad one.
    CHECK(service.Handle("totals", R"({"session_id": "root", "project": 7})").ok);
}

TEST_CASE("a project scope counts an unreadable history as skipped, never as its turns",
          "[cost_tracker][project]") {
    Harness harness;
    harness.store.AppendTurn("good", "", "/work/repo", Turn(1));
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "broken", "{nope");
    ProjectScope scope("/work/repo", StoredProjects{});
    const StoredTurns stored = CollectStoredTurns(harness.store, &scope);
    CHECK(stored.sessions == 1);
    CHECK(stored.turns.size() == 1);
    CHECK(stored.skipped_sessions == 1);
}

TEST_CASE("a relative session root belongs to no project, recorded or from the database",
          "[cost_tracker][project]") {
    // weakly_canonical would resolve "repo" against the SERVER's cwd.
    const std::string cwd = std::filesystem::current_path().string();
    ProjectScope scope(cwd, [] { return Projects({{"old", "repo"}}); });
    SessionHistory recorded;
    recorded.project_root = "repo";
    CHECK_FALSE(scope.Contains("new", recorded));
    CHECK_FALSE(scope.Contains("old", SessionHistory{}));
}

TEST_CASE("the session-database lookup lists once per report, retrying only a failure",
          "[cost_tracker][project]") {
    CHECK_FALSE(SessionDatabaseProjects(nullptr));   // no registry: nothing to ask

    // No session-support service: nothing could ever place an old blob, so
    // it is in no project -- not unplaced, which would keep every scoped
    // report incomplete (and rebuilt) for good.
    plugins::ServiceRegistry empty;
    const auto absent = SessionDatabaseProjects(&empty);
    REQUIRE(absent);
    const auto blind = absent();
    REQUIRE(blind);
    CHECK(blind("old") == std::string());

    ListingSupport support;
    support.listing = {Listing("old", "/work/repo"), Listing("child", "/work/repo")};
    plugins::ServiceRegistry services;
    services.Provide(agent::kSessionSupportServiceName, &support);
    const auto lookup = SessionDatabaseProjects(&services);

    support.fail = true;
    const auto failing = lookup();
    CHECK_FALSE(failing("old").has_value());    // a failure is not kept...
    CHECK_FALSE(failing("child").has_value());  // ...nor retried within its report
    CHECK(support.calls == 1);
    support.fail = false;
    const auto report = lookup();               // ...the next report asks again
    CHECK(report("old") == std::string("/work/repo"));
    CHECK(report("child") == std::string("/work/repo"));
    CHECK(report("gone") == std::string());     // listed once for the whole report
    CHECK(support.calls == 2);
    CHECK_FALSE(support.last_query.live_only);   // stored sessions, subagents included

    // Kept: a copy of the function (the RPC's and the command's) shares what
    // was placed, and a later report asks nothing it already answered.
    const auto copy = lookup;
    CHECK(copy()("old") == std::string("/work/repo"));
    CHECK(lookup()("gone") == std::string());
    CHECK(support.calls == 2);
}

TEST_CASE("the session-database lookup keeps only the sessions it was asked about",
          "[cost_tracker][project][regression]") {
    // It used to keep the whole listing -- every stored session -- for the
    // life of the process. Only what a report asked is kept: a session it
    // never asked about is not known to a later report, which lists again.
    ListingSupport support;
    support.listing = {Listing("old", "/work/repo"), Listing("new", "/work/other")};
    plugins::ServiceRegistry services;
    services.Provide(agent::kSessionSupportServiceName, &support);
    const auto lookup = SessionDatabaseProjects(&services);
    CHECK(lookup()("old") == std::string("/work/repo"));
    CHECK(support.calls == 1);
    CHECK(lookup()("new") == std::string("/work/other"));
    CHECK(support.calls == 2);
    CHECK(lookup()("old") == std::string("/work/repo"));
    CHECK(lookup()("new") == std::string("/work/other"));
    CHECK(support.calls == 2);
}

TEST_CASE("/cost project sums this session's project tree, all time or by period",
          "[cost_tracker][project][commands]") {
    Harness harness;
    testing::CommandFixture fixture;
    const std::string root = fixture.project_root().string();
    harness.store.AppendTurn("a", "", root, Turn(1));                // $2
    harness.store.AppendTurn("b", "", root + "/pkg", Turn(2));       // $4
    harness.store.AppendTurn("c", "", root + "-other", Turn(10));    // not in it
    fixture.registry.Register(
        std::make_unique<CostCommand>(harness.store, harness.rates, harness.in_flight, FixedClock()));
    const std::string shown = ResolveProjectRoot(root);   // reports name the physical path

    const auto all_time = fixture.Run("cost", {"project"});
    REQUIRE(all_time.status == Status::kOk);
    CHECK(all_time.message.find("project " + shown + ": 2 session(s)") != std::string::npos);
    CHECK(all_time.message.find("$6.0000") != std::string::npos);
    CHECK(all_time.message.find("$26.0000") == std::string::npos);

    const auto by_day = fixture.Run("cost", {"project", "by", "day", "2"});
    REQUIRE(by_day.status == Status::kOk);
    CHECK(by_day.message.find("project " + shown) != std::string::npos);
    CHECK(by_day.message.find("2026-12-18 Fri") != std::string::npos);
    CHECK(by_day.message.find("$6.0000") != std::string::npos);

    CHECK(fixture.Run("cost", {"project", "bogus"}).status == Status::kError);
    CHECK(fixture.Run("cost", {"project", "by", "fortnight"}).status == Status::kError);
}

TEST_CASE("/cost project with nothing recorded under the project says so",
          "[cost_tracker][project][commands]") {
    Harness harness;
    harness.store.AppendTurn("x", "", "/somewhere/else", Turn(1));
    testing::CommandFixture fixture;
    fixture.registry.Register(
        std::make_unique<CostCommand>(harness.store, harness.rates, harness.in_flight, FixedClock()));
    const auto result = fixture.Run("cost", {"project"});
    REQUIRE(result.status == Status::kOk);
    CHECK(result.message.find("no recorded cost yet under") != std::string::npos);
}

TEST_CASE("a project queried through a symlink matches the physical roots sessions record",
          "[cost_tracker][project]") {
    minimal::testing::TempDir dir;
    const auto real = std::filesystem::weakly_canonical(dir.path()) / "repo";
    std::filesystem::create_directories(real / "sub");
    const auto link = dir.path() / "link";
    std::filesystem::create_directory_symlink(real, link);

    CHECK(ResolveProjectRoot(link.string()) == real.string());
    CHECK(ResolveProjectRoot((link / "sub").string()) == (real / "sub").string());

    ProjectScope scope(link.string(), StoredProjects{});
    CHECK(scope.root() == real.string());
    SessionHistory history;
    history.project_root = (real / "sub").string();
    CHECK(scope.Contains("s", history));
    // A root recorded through the link matches a query by the real path.
    ProjectScope by_real(real.string(), StoredProjects{});
    history.project_root = (link / "sub").string();
    CHECK(by_real.Contains("s", history));
}

TEST_CASE("the spend body echoes the project with its symlinks resolved",
          "[cost_tracker][project][rpc]") {
    minimal::testing::TempDir dir;
    const auto real = std::filesystem::weakly_canonical(dir.path()) / "repo";
    std::filesystem::create_directories(real);
    const auto link = dir.path() / "link";
    std::filesystem::create_directory_symlink(real, link);
    Harness harness;
    harness.store.AppendTurn("s", "", real.string(), Turn(1));
    CostRpcService service(harness.store, harness.rates, CostSettings{}, harness.in_flight,
                           harness.index, FixedClock());

    const auto reply = service.Handle(
        "spend", nlohmann::json{{"by", "day"}, {"last", 1}, {"project", link.string()}}.dump());
    REQUIRE(reply.ok);
    const auto body = nlohmann::json::parse(reply.payload);
    CHECK(body.at("project") == real.string());   // the link resolved, on every platform
    CHECK(body.at("total").at("turns") == 1);
}

TEST_CASE("a symlink leading out of the project tree takes its sessions out with it",
          "[cost_tracker][project]") {
    minimal::testing::TempDir dir;
    const auto base = std::filesystem::weakly_canonical(dir.path());
    const auto repo = base / "repo";
    const auto outside = base / "outside";
    std::filesystem::create_directories(repo);
    std::filesystem::create_directories(outside / "work");
    // repo/escape -> outside: lexically inside repo, physically not.
    std::filesystem::create_directory_symlink(outside, repo / "escape");
    // query -> outside: a query root that is a link names where it leads.
    std::filesystem::create_directory_symlink(outside, base / "query");

    SessionHistory escaped;
    escaped.project_root = (repo / "escape" / "work").string();
    ProjectScope in_repo(repo.string(), StoredProjects{});
    CHECK_FALSE(in_repo.Contains("s", escaped));
    ProjectScope in_outside(outside.string(), StoredProjects{});
    CHECK(in_outside.Contains("s", escaped));

    SessionHistory beside_link;
    beside_link.project_root = (base / "sibling").string();
    ProjectScope through_link((base / "query").string(), StoredProjects{});
    CHECK(through_link.root() == outside.string());
    CHECK_FALSE(through_link.Contains("s", beside_link));
}

TEST_CASE("roots whose directories are gone still compare, as stored",
          "[cost_tracker][project]") {
    minimal::testing::TempDir dir;
    const auto base = std::filesystem::weakly_canonical(dir.path());
    const auto gone = base / "gone" / "repo";   // never created
    CHECK(ResolveProjectRoot(gone.string()) == gone.string());

    ProjectScope scope(gone.string(), StoredProjects{});
    SessionHistory inside;
    inside.project_root = (gone / "sub").string();
    CHECK(scope.Contains("a", inside));
    SessionHistory beside;
    beside.project_root = (base / "gone" / "repository").string();
    CHECK_FALSE(scope.Contains("b", beside));

    // A dangling link resolves as far as it exists, without throwing.
    std::filesystem::create_directory_symlink(base / "nowhere", base / "dangling");
    CHECK_NOTHROW(ResolveProjectRoot((base / "dangling" / "x").string()));
}

TEST_CASE("the spend cache keeps scoped and unscoped reports apart, and never a short one",
          "[cost_tracker][project][spend]") {
    Harness harness;
    harness.store.AppendTurn("in", "", "/work/repo", Turn(1));
    harness.store.AppendTurn("out", "", "/elsewhere", Turn(1));
    StoreLegacyBlob(harness, "legacy", 1);
    SpendReportCache cache;
    bool database_up = false;
    int listings = 0;
    const StoredProjects stored = [&]() -> ProjectLookup {
        ++listings;
        if (!database_up) return {};
        return Projects({{"legacy", "/work/repo"}});
    };

    std::int64_t now = kNow;
    const SpendClock clock{[&now] { return now; }, FixedUtcOffset(seconds{0})};

    ProjectScope down("/work/repo", stored);
    const auto short_report =
        cache.Get(harness.store, harness.rates, SpendPeriod::kDay, 1, clock, &down);
    CHECK(short_report.window.total_turns == 1);   // the legacy session could not be placed
    CHECK(short_report.unplaced_sessions == 1);    // ...and the report says so
    CHECK(short_report.project == "/work/repo");

    // Kept only a while: a poll right after is answered from the cache, not
    // by rebuilding (and re-listing) every few seconds.
    database_up = true;
    ProjectScope soon("/work/repo", stored);
    CHECK(cache.Get(harness.store, harness.rates, SpendPeriod::kDay, 1, clock, &soon)
              .window.total_turns == 1);
    CHECK(listings == 1);

    now += duration_cast<milliseconds>(kIncompleteReportRetry).count() + 1;
    ProjectScope up("/work/repo", stored);
    const auto full = cache.Get(harness.store, harness.rates, SpendPeriod::kDay, 1, clock, &up);
    CHECK(full.window.total_turns == 2);   // rebuilt, not the short report kept
    CHECK(full.unplaced_sessions == 0);
    CHECK(listings == 2);

    const auto everything = cache.Get(harness.store, harness.rates, SpendPeriod::kDay, 1, clock);
    CHECK(everything.window.total_turns == 3);
    CHECK(everything.project.empty());

    ProjectScope again("/work/repo", stored);
    CHECK(cache.Get(harness.store, harness.rates, SpendPeriod::kDay, 1, clock, &again)
              .window.total_turns == 2);
}

TEST_CASE("an empty session listing is not kept: it places nothing, and is asked again",
          "[cost_tracker][project]") {
    // A history lacking its root was written by a session the database had a
    // row for: an empty listing says the service could not list (not wired
    // yet), and kept, it undercounted every scoped report for good.
    ListingSupport support;
    plugins::ServiceRegistry services;
    services.Provide(agent::kSessionSupportServiceName, &support);
    const auto lookup = SessionDatabaseProjects(&services);
    CHECK_FALSE(lookup()("old").has_value());
    support.listing = {Listing("old", "/work/repo")};
    CHECK(lookup()("old") == std::string("/work/repo"));
    CHECK(support.calls == 2);
}

TEST_CASE("concurrent reports list the session database once between them",
          "[cost_tracker][project]") {
    ListingSupport support;
    support.listing = {Listing("old", "/work/repo")};
    plugins::ServiceRegistry services;
    services.Provide(agent::kSessionSupportServiceName, &support);
    const auto lookup = SessionDatabaseProjects(&services);
    std::vector<std::thread> reports;
    std::atomic<int> placed{0};
    for (int i = 0; i < 8; ++i) {
        reports.emplace_back([lookup, &placed] {
            if (lookup()("old") == std::string("/work/repo")) ++placed;
        });
    }
    for (auto& report : reports) report.join();
    CHECK(placed == 8);
    CHECK(support.calls == 1);
}

TEST_CASE("a scoped report says how many older sessions it could not place",
          "[cost_tracker][project][rpc]") {
    Harness harness;
    harness.store.AppendTurn("in", "", "/work/repo", Turn(1));
    StoreLegacyBlob(harness, "legacy", 1);
    CostRpcService service(harness.store, harness.rates, CostSettings{}, harness.in_flight,
                           harness.index, FixedClock(),
                           []() -> ProjectLookup { return {}; });

    const auto spend = nlohmann::json::parse(
        service.Handle("spend", R"({"by": "day", "last": 1, "project": "/work/repo"})").payload);
    CHECK(spend.at("unplaced_sessions") == 1);
    CHECK(spend.at("total").at("turns") == 1);
    const auto list =
        nlohmann::json::parse(service.Handle("list", R"({"project": "/work/repo"})").payload);
    CHECK(list.at("unplaced_sessions") == 1);
    // Unscoped, every history counts: nothing to place.
    const auto all = nlohmann::json::parse(service.Handle("spend", R"({"by": "day"})").payload);
    CHECK(all.at("unplaced_sessions") == 0);
    CHECK_FALSE(nlohmann::json::parse(service.Handle("list", "{}").payload)
                    .contains("unplaced_sessions"));
}

TEST_CASE("/cost project does not say 'nothing yet' when histories were missed",
          "[cost_tracker][project][commands]") {
    Harness harness;
    testing::CommandFixture fixture;
    StoreLegacyBlob(harness, "legacy", 1);
    fixture.registry.Register(std::make_unique<CostCommand>(
        harness.store, harness.rates, harness.in_flight, FixedClock(),
        []() -> ProjectLookup { return {}; }));
    const auto result = fixture.Run("cost", {"project"});
    REQUIRE(result.status == Status::kOk);
    CHECK(result.message.find("no recorded cost yet") == std::string::npos);
    CHECK(result.message.find("no readable cost under") != std::string::npos);
    CHECK(result.message.find("1 older session(s) not counted") != std::string::npos);
}

TEST_CASE("the spend cache sees writes made through another store over the same storage",
          "[cost_tracker][spend]") {
    Harness harness;
    CostStore other{&harness.storage};
    SpendReportCache cache;
    harness.store.AppendTurn("a", "", "/work/repo", Turn(1));
    CHECK(cache.Get(harness.store, harness.rates, SpendPeriod::kDay, 1, FixedClock())
              .window.total_turns == 1);
    other.AppendTurn("b", "", "/work/repo", Turn(1));
    CHECK(cache.Get(harness.store, harness.rates, SpendPeriod::kDay, 1, FixedClock())
              .window.total_turns == 2);
}

// --- pre-1.3 review fixes ---------------------------------------------------

TEST_CASE("a project scope never decodes a history its head places elsewhere",
          "[cost_tracker][project][regression]") {
    // Every session's whole history was decoded before the scope, which
    // needs the head's project_root alone.
    Harness harness;
    harness.store.AppendTurn("here", "", "/work/repo", Turn(1));
    // Elsewhere, and its counted chunk is missing: decoded, it would throw.
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "there",
                        R"({"project_root": "/other", "chunk_gen": 0, "chunks": 1, "turns": []})");
    ProjectScope scope("/work/repo", StoredProjects{});
    const StoredTurns scoped = CollectStoredTurns(harness.store, &scope);
    CHECK(scoped.sessions == 1);
    CHECK(scoped.skipped_sessions == 0);
    const StoredTurns unscoped = CollectStoredTurns(harness.store, nullptr);
    CHECK(unscoped.skipped_sessions == 1);

    CostRpcService service(harness.store, harness.rates, CostSettings{}, harness.in_flight,
                           harness.index);
    const auto reply = service.Handle("list", R"({"project": "/work/repo"})");
    REQUIRE(reply.ok);
    CHECK(nlohmann::json::parse(reply.payload).at("sessions").size() == 1);
}

TEST_CASE("/cost by does not say 'no recorded cost' when histories were missed",
          "[cost_tracker][spend][regression]") {
    SpendReport report;
    report.skipped_sessions = 1;
    const std::string missed = FormatSpend(report);
    CHECK(missed.find("no readable cost in the") != std::string::npos);
    CHECK(missed.find("no recorded cost") == std::string::npos);
    report.skipped_sessions = 0;
    CHECK(FormatSpend(report).find("no recorded cost in the") != std::string::npos);
}
