// cost-tracker's per-project scope (project_scope.hpp): which stored sessions
// a directory tree holds, the backfill for blobs that predate project_root,
// and the surfaces that take a project -- the endpoint's "spend" and "list"
// methods and `/cost project`.

#include <chrono>
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "commands_core_fixture.hpp"
#include "cost_command.hpp"
#include "cost_settings.hpp"
#include "cost_store.hpp"
#include "minimal/plugins/plugin_storage.hpp"
#include "project_scope.hpp"
#include "spend.hpp"
#include "temp_dir.hpp"

#include "../plugins/server/cost-tracker/in_flight.hpp"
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
        return std::unordered_map<std::string, std::string>{{"old", "/work/repo/sub"}};
    });
    SessionHistory recorded;
    recorded.project_root = "/work/repo";
    CHECK(scope.Contains("new", recorded));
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
                           harness.index, FixedClock(), [] {
                               return std::unordered_map<std::string, std::string>{
                                   {"legacy", "/work/repo"}};
                           });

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
        std::make_unique<CostCommand>(harness.store, harness.rates, FixedClock()));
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
        std::make_unique<CostCommand>(harness.store, harness.rates, FixedClock()));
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
    // A directory that is gone resolves as far as it exists, else stays as given.
    CHECK(ResolveProjectRoot("/no/such/dir/anywhere") == "/no/such/dir/anywhere");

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
