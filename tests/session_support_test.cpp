// SessionSupportService -- the core-provided pull seam for session-lifecycle
// plugins. The interface contract is tested against the real implementation
// over a real SessionRegistry and SessionDatabase: what a titler plugin will
// actually do (resolve the session's own provider, read the transcript, rename
// with notification) is what these tests drive.

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

#include "fakes.hpp"
#include "session_events.hpp"
#include "minimal/rpc/session_wiring.hpp"
#include "minimal/agent/session_registry.hpp"
#include "minimal/agent/session_support.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/policy.hpp"
#include "child_links.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using namespace std::chrono_literals;

namespace {

// Same shape as session_registry_test.cpp's fixture: one config dir per test
// process (catch_discover_tests runs every TEST_CASE as its own ctest entry).
struct SupportFixture {
    // First member: the layout must exist before anything loads -- member
    // initializers run in declaration order.
    struct Layout {
        explicit Layout(const std::filesystem::path& base) {
            std::filesystem::create_directories(base / "agents");
        }
    };
    testing::TempDir dir;
    Layout layout{dir.path()};
    tools::ToolRegistry tools;
    llm::ProviderFactoryRegistry providers;
    std::unique_ptr<agent::AgentPresetRegistry> presets;
    std::unique_ptr<agent::SessionObserverRegistry> observers;
    std::unique_ptr<session::SessionDatabase> db;
    std::unique_ptr<agent::SessionRegistry> registry;
    std::unique_ptr<agent::SessionSupport> support;

    SupportFixture() {
        Write("providers.json",
              nlohmann::json{{"providers",
                              {{"main",
                                {{"backend", "fake"},
                                 {"url", "http://localhost:8080/v1"},
                                 {"models", {{"test-model", nlohmann::json::object()}}}}}}}}
                  .dump());
        Write("settings.json", R"({"default_model": "main/test-model"})");
        Write("agents/build.md",
              "---\nname: build\nmodel: main/test-model\n---\nYou are a build agent.\n");
        presets = std::make_unique<agent::AgentPresetRegistry>(
            dir.path(), config::LoadSettingsConfig(dir.path() / "settings.json"));
        providers.Register("fake", [](const llm::ProviderConfig&) {
            return std::make_unique<testing::FakeLlmProvider>();
        });
        observers = std::make_unique<agent::SessionObserverRegistry>(common::DefaultLogger());
        db = std::make_unique<session::SessionDatabase>(dir.path() / "sessions.db");
        registry = std::make_unique<agent::SessionRegistry>(*presets, rpc::FinishSessionWiring,
            plugins::HostRegistries{.tools = &tools,
                                    .providers = &providers,
                                    .observers = observers.get()},
            *db, agent::LoopConfig{}, common::DefaultLogger());
        support = std::make_unique<agent::SessionSupport>(common::DefaultLogger());
        support->Wire(*registry, *db, *presets);
    }

    void Write(const std::filesystem::path& relative, const std::string& contents) const {
        const auto path = dir.path() / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }

    // A session backed by a REAL row (SessionSupport's rename path reads and
    // writes the database, unlike registry-only tests).
    std::shared_ptr<agent::Session> CreateSession(const std::string& name,
                                                  const session::SessionLinks& links = {}) {
        const auto row = db->CreateSession(name, "/p", "build", std::nullopt, links);
        agent::SessionParams params;
        params.session_id = row.session_id;
        params.name = name;
        params.agent_preset = "build";
        params.project_root = std::filesystem::temp_directory_path();
        return registry->Create(std::move(params));
    }
};

// Drains the session's outbound queue, looking for a session_metadata event.
bool QueueHasRename(agent::Session& session, const std::string& name) {
    bool found = false;
    for (const auto& event : testing::DrainEvents(session)) {
        if (event.has_session_metadata() && event.session_metadata().name() == name &&
            event.session_metadata().session_id() == session.session_id()) {
            found = true;
        }
    }
    return found;
}

}  // namespace

TEST_CASE("LlmForSession returns the session's own provider and model",
          "[session_support]") {
    SupportFixture fixture;
    auto session = fixture.CreateSession("");
    REQUIRE(session != nullptr);

    const auto llm = fixture.support->LlmForSession(session->session_id());
    REQUIRE(llm.has_value());
    CHECK(llm->model == "test-model");
    CHECK(llm->provider != nullptr);
    // The same shared instance the session holds -- the cache, not a second
    // connection to the same backend.
    CHECK(llm->provider.get() == session->ProviderSnapshot().get());
}

TEST_CASE("ModelRefProblem with nothing to resolve against says it did not check",
          "[session_support]") {
    // Callers (subagents, auto-naming) tell "not checked" from a refusal by
    // its prefix; this answer had none, so it read as a bad model.
    common::Logger& logger = common::DefaultLogger();
    agent::SessionSupport support(logger);
    CHECK(support.ModelRefProblem("main/test-model").rfind("not checked: ", 0) == 0);
}

TEST_CASE("LlmForSession degrades on an unknown session", "[session_support]") {
    SupportFixture fixture;
    CHECK_FALSE(fixture.support->LlmForSession("no-such-session").has_value());
    CHECK(fixture.support->HistoryFor("no-such-session") == nullptr);
    CHECK_FALSE(fixture.support->RenameSession("no-such-session", "x"));
}

TEST_CASE("a DB-backed session gone from the registry still titles and reads",
          "[session_support]") {
    // The race the titler actually hits: a one-shot headless turn closes its
    // stream the instant TurnCompletedEvent lands, and the session can be
    // erased from the registry BEFORE the queued OnTurnCompleted dispatches.
    // The service must fall back to the database -- the authoritative record
    // -- rather than report "no session" for a session that ran a real turn.
    SupportFixture fixture;
    // A real row, no registry session: the exact state a raced teardown leaves.
    const auto row = fixture.db->CreateSession("", "/p", "build");

    const auto reader = fixture.support->HistoryFor(row.session_id);
    REQUIRE(reader != nullptr);
    // The same class over the same database the live session's reader served.
    const auto page = reader->GetMessages(row.session_id, std::nullopt, 10);
    CHECK(page.messages.empty());

    const auto llm = fixture.support->LlmForSession(row.session_id);
    REQUIRE(llm.has_value());
    CHECK(llm->model == "test-model");
    CHECK(llm->provider != nullptr);

    CHECK(fixture.support->RenameSession(row.session_id, "late title"));
    CHECK(fixture.db->GetSession(row.session_id)->name == "late title");
}

TEST_CASE("a stored session's project-local preset resolves against its own project",
          "[session_support]") {
    // The DB fallback resolved the stored preset with an empty project root,
    // so a project-local preset was "unknown" and the title was skipped. (The
    // model asserted below is settings.default_model either way: a primary
    // session's preset does not choose its model.)
    SupportFixture fixture;
    const auto project = fixture.dir.path() / "project";
    fixture.Write("project/.minimal/agents/local.md",
                  "---\nname: local\nmodel: main/test-model\n---\nYou are local.\n");
    const auto row =
        fixture.db->CreateSession("", project.string(), "local");

    const auto llm = fixture.support->LlmForSession(row.session_id);
    REQUIRE(llm.has_value());
    CHECK(llm->model == "test-model");
}

TEST_CASE("ResolveModelRef shares the cached instance and rejects junk",
          "[session_support]") {
    SupportFixture fixture;
    auto session = fixture.CreateSession("");

    const auto resolved = fixture.support->ResolveModelRef("main/test-model");
    REQUIRE(resolved.has_value());
    CHECK(resolved->model == "test-model");
    CHECK(resolved->provider.get() == session->ProviderSnapshot().get());

    // Not a <provider>/<model> ref, and a well-formed ref resolving to nothing.
    CHECK_FALSE(fixture.support->ResolveModelRef("test-model").has_value());
    CHECK_FALSE(fixture.support->ResolveModelRef("main/nope").has_value());
    CHECK_FALSE(fixture.support->ResolveModelRef("no-such-provider/test-model").has_value());
}

TEST_CASE("HistoryFor hands out the session's own transcript reader",
          "[session_support]") {
    SupportFixture fixture;
    auto session = fixture.CreateSession("");
    const auto reader = fixture.support->HistoryFor(session->session_id());
    REQUIRE(reader != nullptr);
    // The same reader the session's tools see through ToolContext::history.
    CHECK(reader.get() == session->history_reader().get());
}

TEST_CASE("RenameSession persists, updates the live session, and notifies",
          "[session_support][naming]") {
    SupportFixture fixture;
    auto session = fixture.CreateSession("");
    REQUIRE(session != nullptr);

    CHECK(fixture.support->RenameSession(session->session_id(), "a generated title"));

    // Database: the authoritative record.
    CHECK(fixture.db->GetSession(session->session_id())->name == "a generated title");
    // Live session: later observer payloads and info() readers see it.
    CHECK(session->info().name == "a generated title");
    // Wire: the attached client is told, so a tab label refreshes.
    CHECK(QueueHasRename(*session, "a generated title"));
}

TEST_CASE("RenameSession refuses a session the user named at creation",
          "[session_support][naming]") {
    // The protection mirroring the free default's `name = ''` guard: a name the
    // user chose is a decision, and a generated title never clobbers it.
    SupportFixture fixture;
    auto session = fixture.CreateSession("chosen by the user");
    REQUIRE(session != nullptr);

    CHECK_FALSE(fixture.support->RenameSession(session->session_id(), "a generated title"));
    CHECK(session->info().name == "chosen by the user");
    CHECK(fixture.db->GetSession(session->session_id())->name == "chosen by the user");
    // No event: nothing changed, so nothing to refresh.
    CHECK(testing::DrainEvents(*session).empty());
}

TEST_CASE("RenameSession refuses an empty name", "[session_support][naming]") {
    SupportFixture fixture;
    auto session = fixture.CreateSession("");
    REQUIRE(session != nullptr);
    CHECK_FALSE(fixture.support->RenameSession(session->session_id(), ""));
    CHECK(session->info().name.empty());
}

TEST_CASE("RenameSession survives a terminated (unfindable) session",
          "[session_support][naming]") {
    // The rename persists even when the live object is already gone from the
    // registry -- the database is authoritative, and the notification is best
    // effort.
    SupportFixture fixture;
    auto session = fixture.CreateSession("");
    const auto id = session->session_id();
    fixture.registry->Terminate(id);
    session.reset();

    CHECK(fixture.support->RenameSession(id, "named after the fact"));
    CHECK(fixture.db->GetSession(id)->name == "named after the fact");
}

// --- the USER rename seam (SessionControl::RenameSession, /rename) ----------

TEST_CASE("a user rename persists as 'explicit' and notifies, unconditionally",
          "[session_support][naming]") {
    // Unlike the titler's seam, a USER rename clobbers anything -- including
    // a name the user chose at creation -- and stamps name_source='explicit',
    // which is what makes a later titler pass skip the session.
    SupportFixture fixture;
    auto session = fixture.CreateSession("chosen by the user");
    REQUIRE(session != nullptr);

    CHECK(session->RenameSession("my own tab name"));

    CHECK(fixture.db->GetSession(session->session_id())->name == "my own tab name");
    CHECK(fixture.db->GetSession(session->session_id())->name_source == "explicit");
    CHECK(session->info().name == "my own tab name");
    CHECK(QueueHasRename(*session, "my own tab name"));
}

TEST_CASE("a user rename over an observer-set name also lands as 'explicit'",
          "[session_support][naming]") {
    // The titler renamed first; the user overrides. After this the titler
    // must never fire again for the session -- IsExplicitlyNamed now reads
    // true, exactly the guard the titler's own seam consults.
    SupportFixture fixture;
    auto session = fixture.CreateSession("");
    REQUIRE(session != nullptr);
    REQUIRE(fixture.support->RenameSession(session->session_id(), "a generated title"));

    CHECK(session->RenameSession("user wins"));

    CHECK(fixture.db->GetSession(session->session_id())->name == "user wins");
    CHECK(fixture.db->GetSession(session->session_id())->name_source == "explicit");
    CHECK(fixture.db->IsExplicitlyNamed(session->session_id()));
}

TEST_CASE("a user rename of an unknown name is refused, and an empty one never "
          "reaches the database",
          "[session_support][naming]") {
    SupportFixture fixture;
    auto session = fixture.CreateSession("");
    REQUIRE(session != nullptr);

    CHECK_FALSE(session->RenameSession(""));
    CHECK(session->info().name.empty());
    CHECK(testing::DrainEvents(*session).empty());
}

TEST_CASE("ListSessions reports a terminated session not yet reaped as not live",
          "[session_support][regression]") {
    // A one-shot session stays in the registry until the reaper's next
    // sweep; it was listed live, and in a live-only listing.
    SupportFixture fixture;
    auto session = fixture.CreateSession("ended");
    REQUIRE(session != nullptr);
    // Not asserted still registered: a reaper tick may collect it first,
    // and the listing must say "not live" either way.
    session->Terminate();
    agent::SessionListQuery query;
    query.live_only = true;
    CHECK(fixture.support->ListSessions(query).empty());
    query.live_only = false;
    const auto listed = fixture.support->ListSessions(query);
    REQUIRE(listed.size() == 1);
    CHECK_FALSE(listed.front().live);
}

TEST_CASE("a roots-only stored listing is not crowded out by a review's node runs",
          "[session_support][signals_message]") {
    // search_sessions scans a bounded window of the newest stored sessions;
    // 600 node rows of one review used to fill it and push every session a
    // person started out of reach.
    SupportFixture fixture;
    const auto real = fixture.db->CreateSession("the real work", "/p", "build");
    const auto launcher = fixture.db->CreateSession("review lead", "/p", "build");
    session::NewGroup group;
    group.name = "review";
    group.project_root = "/p";
    const auto made = fixture.db->CreateGroup(group);
    for (int i = 0; i < 600; ++i) {
        session::SessionLinks links;
        links.origin = "headless";
        links.retention_class = "runs";
        links.launched_by_session_id = launcher.session_id;
        links.group_id = made.group_id;
        (void)fixture.db->CreateSession("node", "/p", "node", std::nullopt, links);
    }
    agent::SessionListQuery query;
    query.live_only = false;
    query.limit = 500;
    query.roots_only = true;
    const auto listed = fixture.support->ListSessions(query);
    REQUIRE(listed.size() == 2);
    CHECK(std::any_of(listed.begin(), listed.end(),
                      [&](const auto& row) { return row.session_id == real.session_id; }));
    query.roots_only = false;
    CHECK(fixture.support->ListSessions(query).size() == 500);
}

TEST_CASE("a roots-only stored listing never folds a live session away",
          "[session_support][signals_message][regression]") {
    // The fold is for stored rows (SessionListQuery::roots_only); the store
    // folded every launched row, live ones included, so a live run -- a
    // subagent looking for itself -- went missing.
    SupportFixture fixture;
    const auto launcher = fixture.db->CreateSession("lead", "/p", "build");
    session::SessionLinks links;
    links.origin = "headless";
    links.launched_by_session_id = launcher.session_id;
    auto live_run = fixture.CreateSession("live run", links);
    REQUIRE(live_run != nullptr);
    const auto stored_run =
        fixture.db->CreateSession("stored run", "/p", "node", std::nullopt, links);

    agent::SessionListQuery query;
    query.live_only = false;
    query.roots_only = true;
    std::vector<std::string> ids;
    for (const auto& row : fixture.support->ListSessions(query)) ids.push_back(row.session_id);
    CHECK(std::find(ids.begin(), ids.end(), live_run->info().session_id) != ids.end());
    CHECK(std::find(ids.begin(), ids.end(), stored_run.session_id) == ids.end());
    CHECK(std::find(ids.begin(), ids.end(), launcher.session_id) != ids.end());
}

TEST_CASE("GroupOfSession reports a session's group and first member; SetGroupTitle is once",
          "[session_support][groups]") {
    SupportFixture fixture;
    const auto loner = fixture.db->CreateSession("", "/p", "build");
    CHECK_FALSE(fixture.support->GroupOfSession(loner.session_id).group);
    CHECK_FALSE(fixture.support->GroupOfSession("no-such-session").group);
    CHECK_FALSE(fixture.support->GroupOfSession("no-such-session").failed);

    session::NewGroup request;
    request.name = "review-main";
    request.project_root = "/p";
    const auto group = fixture.db->CreateGroup(request);
    session::SessionLinks links;
    links.origin = "headless";
    links.group_id = group.group_id;
    const auto first =
        fixture.db->CreateSession("", "/p", "build", std::nullopt, links);
    const auto second =
        fixture.db->CreateSession("", "/p", "build", std::nullopt, links);

    auto found = fixture.support->GroupOfSession(second.session_id).group;
    REQUIRE(found);
    CHECK(found->group_id == group.group_id);
    CHECK(found->name == "review-main");
    CHECK(found->title.empty());
    CHECK_FALSE(found->titled);
    CHECK(found->first_member_session_id == first.session_id);

    CHECK_FALSE(fixture.support->SetGroupTitle(group.group_id, ""));
    CHECK(fixture.support->SetGroupTitle(group.group_id, "Review of main"));
    found = fixture.support->GroupOfSession(first.session_id).group;
    REQUIRE(found);
    CHECK(found->title == "Review of main");
    CHECK(found->titled);
    // Once per group, and never over the user's.
    CHECK_FALSE(fixture.support->SetGroupTitle(group.group_id, "Another"));
    CHECK(fixture.db->GetGroup(group.group_id)->title == "Review of main");
    CHECK(fixture.db->GetGroup(group.group_id)->name == "review-main");

    CHECK_FALSE(fixture.support->SetGroupTitle("01NOPE", "Another"));
    CHECK_FALSE(fixture.support->SetGroupTitle(group.group_id, "  "));

    // A title the user cleared is still the user's: it stays cleared.
    request.name = "cleared";
    const auto cleared = fixture.db->CreateGroup(request);
    links.group_id = cleared.group_id;
    const auto member =
        fixture.db->CreateSession("", "/p", "build", std::nullopt, links);
    REQUIRE(fixture.db->UpdateGroupTitle(cleared.group_id, ""));
    found = fixture.support->GroupOfSession(member.session_id).group;
    REQUIRE(found);
    CHECK(found->title.empty());
    CHECK(found->titled);
    CHECK_FALSE(fixture.support->SetGroupTitle(cleared.group_id, "Generated"));

    // A deleted group is no group to title.
    REQUIRE(fixture.db->MarkGroupDeleted(group.group_id));
    CHECK_FALSE(fixture.support->GroupOfSession(first.session_id).group);
    CHECK_FALSE(fixture.support->SetGroupTitle(group.group_id, "Late"));
}

TEST_CASE("SetGroupTitle holds a generated title to the rule a user's meets",
          "[session_support][groups][regression]") {
    // Only an all-blank title was refused: a newline, a control byte or an
    // over-long title went into groups.title as the model wrote it.
    SupportFixture fixture;
    session::NewGroup request;
    request.name = "titles";
    request.project_root = "/p";
    const auto group = fixture.db->CreateGroup(request);
    CHECK_FALSE(fixture.support->SetGroupTitle(group.group_id, "two\nlines"));
    CHECK_FALSE(fixture.support->SetGroupTitle(group.group_id, "bell\a"));
    const std::string long_title(common::kGroupTitleMaxChars + 1, 'x');
    CHECK_FALSE(fixture.support->SetGroupTitle(group.group_id, long_title));
    CHECK(fixture.db->GetGroup(group.group_id)->title_source.empty());  // never titled
    CHECK(fixture.support->SetGroupTitle(group.group_id, "  Review of main\n"));
    CHECK(fixture.db->GetGroup(group.group_id)->title == "Review of main");
}

TEST_CASE("GroupOfSession tells a store error apart from no group",
          "[session_support][groups]") {
    // A store error used to read as "in no group": the cost-tracker then
    // reported and gated a grouped session as ungrouped.
    SupportFixture fixture;
    session::NewGroup request;
    request.name = "review-main";
    request.project_root = "/p";
    const auto group = fixture.db->CreateGroup(request);
    session::SessionLinks links;
    links.origin = "headless";
    links.group_id = group.group_id;
    const auto member = fixture.db->CreateSession("", "/p", "build", std::nullopt, links);
    REQUIRE(fixture.support->GroupOfSession(member.session_id).group);

    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open((fixture.dir.path() / "sessions.db").string().c_str(), &raw) ==
            SQLITE_OK);
    REQUIRE(sqlite3_exec(raw, "PRAGMA foreign_keys = OFF; DROP TABLE groups;", nullptr, nullptr,
                         nullptr) == SQLITE_OK);
    sqlite3_close(raw);

    const auto lookup = fixture.support->GroupOfSession(member.session_id);
    CHECK(lookup.failed);
    CHECK_FALSE(lookup.group);
}

TEST_CASE("GroupMembers lists a group's top-level members, oldest first",
          "[session_support][groups]") {
    SupportFixture fixture;
    session::NewGroup request;
    request.name = "research";
    request.project_root = "/p";
    const auto group = fixture.db->CreateGroup(request);
    session::SessionLinks links;
    links.origin = "headless";
    links.group_id = group.group_id;
    const auto first =
        fixture.db->CreateSession("", "/p", "build", std::nullopt, links);
    const auto second =
        fixture.db->CreateSession("", "/elsewhere", "build", std::nullopt, links);
    // A member's child session is not a member, even when its row names the
    // group: a plugin finds it by its launcher.
    session::SessionLinks child_links = testing::ChildOf(first.session_id);
    child_links.group_id = group.group_id;
    (void)fixture.db->CreateSession("", "/p", "build", std::nullopt, child_links);
    fixture.db->CreateSession("", "/p", "build");   // not in the group
    // A pruned member (a run record now) still did what it did.
    const auto pruned =
        fixture.db->CreateSession("", "/p", "build", std::nullopt, links);
    REQUIRE(fixture.db->MarkPruned({pruned.session_id}).size() == 1);

    auto members = fixture.support->GroupMembers(group.group_id);
    REQUIRE(members);
    CHECK(*members ==
          std::vector<std::string>{first.session_id, second.session_id, pruned.session_id});
    // "Cannot say" is nullopt, never an empty list: an unknown or deleted group.
    CHECK_FALSE(fixture.support->GroupMembers("01NOSUCHGROUP0000000000000"));
    REQUIRE(fixture.db->MarkGroupDeleted(group.group_id));
    CHECK_FALSE(fixture.support->GroupMembers(group.group_id));
}
