#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <sqlite3.h>

#include "fakes.hpp"
#include "minimal/common/clock.hpp"
#include "minimal/rpc/session_wiring.hpp"
#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/agent/live_settings.hpp"
#include "minimal/agent/reload_registry.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/agent/session_registry.hpp"
#include "minimal/agent/signal_router.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/lifetime/pending_tasks.hpp"
#include "minimal/mcp/mcp_permission_model.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_source.hpp"
#include "session_events.hpp"
#include "child_links.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "deadline.hpp"
#include "project_context.hpp"
#include "permissions_brief.hpp"
#include "tools-bash/permission.hpp"
#include "tools-fs/permission.hpp"
#include "token_counters.hpp"

using namespace minimal;
using namespace std::chrono_literals;

namespace {

// Session's public surface no longer owns Subscribe/Unsubscribe (Phase 4:
// SessionServiceImpl owns them against the transport directly); these mirror
// what it does, for tests that just need a subscriber present.
rpc::EventBroadcaster::Handle Subscribe(agent::Session& session) {
    auto handle = testing::Transport(session).queue().Subscribe();
    session.NotifyAttached();
    return handle;
}

void Unsubscribe(agent::Session& session, const rpc::EventBroadcaster::Handle& handle) {
    testing::Transport(session).queue().Unsubscribe(handle);
    session.NotifyDetached();
}

// A throwaway config directory, unique per process: catch_discover_tests runs
// every TEST_CASE as its own ctest entry, so a fixed path would be wiped out
// from under a concurrent run of this very file (ctest -j).
struct TempConfigDir {
    testing::TempDir tempdir;
    std::filesystem::path dir = tempdir.path();

    // TempDir owns the arena and removes it; no explicit destructor needed.
    TempConfigDir() { std::filesystem::create_directories(dir / "agents"); }

    void Write(const std::filesystem::path& relative, const std::string& contents) const {
        const auto path = dir / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }

    void WriteDefaults(const std::string& provider_kind = "fake") const {
        Write("providers.json",
              nlohmann::json{{"providers",
                              {{"main",
                                {{"backend", provider_kind},
                                 {"url", "http://localhost:8080/v1"},
                                 {"models", {{"test-model", nlohmann::json::object()}}}}}}}}
                  .dump());
        Write("settings.json", R"({"default_model": "main/test-model"})");
        Write("agents/build.md",
              "---\nname: build\nmodel: main/test-model\n---\nYou are a build agent.\n");
    }
};

// Everything SessionRegistry borrows, in one place and destroyed after it.
struct RegistryFixture {
    explicit RegistryFixture(std::chrono::milliseconds guard = std::chrono::seconds(10))
        : guard_(guard) {
        options.reaper.initial_attach_guard = guard;
    }

    // The registry's startup wiring; set before Build() (it is constructor-injected).
    agent::SessionRegistry::Options options;

    void Build(bool register_provider_kind = true) {
        presets = std::make_unique<agent::AgentPresetRegistry>(
            config.dir, config::LoadSettingsConfig(config.dir / "settings.json"));
        presets->SetToolSources(tool_sources);
        presets->SetExtensions(preset_extensions);
        if (register_provider_kind) {
            providers.Register("fake", [](const llm::ProviderConfig&) {
                return std::make_unique<testing::FakeLlmProvider>();
            });
        }
        observers = std::make_unique<agent::SessionObserverRegistry>(common::DefaultLogger());
        // A real database, but no rows: these tests never run a turn, and
        // SqliteHistoryStore does not touch the connection until it appends.
        // What is being tested is registry lifetime, not persistence.
        db = std::make_unique<session::SessionDatabase>(db_dir.path() / "sessions.db");
        BuildRegistry();
    }

    // A fresh registry over the same store, with the current options -- a
    // server restart, as far as the store is concerned.
    void BuildRegistry() {
        registry.reset();
        registry = std::make_unique<agent::SessionRegistry>(*presets, rpc::FinishSessionWiring,
            plugins::HostRegistries{.tools = &tools_registry,
                                    .providers = &providers,
                                    .commands = commands,
                                    .observers = observers.get(),
                                    .tool_sources = tool_sources,
                                    .compaction_strategies = compaction_strategies,
                                    .context_contributors = context_contributors,
                                    .reloadables = reloadables},
            *db, loop_config, common::DefaultLogger(), options);
    }

    // Optional; set before Build().
    agent::LoopConfig loop_config{.token_counters = &minimal::testing::EstimateTokenCounters()};
    agent::CompactionStrategyRegistry* compaction_strategies = nullptr;
    agent::ContextContributorRegistry* context_contributors = nullptr;
    tools::ToolSourceRegistry* tool_sources = nullptr;
    agent::ReloadRegistry* reloadables = nullptr;
    commands::CommandRegistry* commands = nullptr;
    const agent::PresetExtensionRegistry* preset_extensions = nullptr;

    ~RegistryFixture() { registry.reset(); }

    TempConfigDir config;
    tools::ToolRegistry tools_registry;
    llm::ProviderFactoryRegistry providers;
    std::unique_ptr<agent::AgentPresetRegistry> presets;
    std::unique_ptr<agent::SessionObserverRegistry> observers;
    testing::TempDir db_dir;
    std::unique_ptr<session::SessionDatabase> db;
    std::unique_ptr<agent::SessionRegistry> registry;
    std::chrono::milliseconds guard_;
};

agent::SessionParams Params(std::string id, std::string preset = "build") {
    agent::SessionParams params;
    params.session_id = std::move(id);
    params.agent_preset = std::move(preset);
    params.project_root = std::filesystem::temp_directory_path();
    return params;
}

// A child session of `launcher`, started OWNED by it as core.child_sessions
// starts one: its task's end is what `on_finished` hears.
agent::SessionParams OwnedChild(std::string id, const std::string& launcher, int depth = 1,
                                std::function<void(const agent::TurnResult&)> on_finished =
                                    [](const agent::TurnResult&) {}) {
    agent::SessionParams params = Params(std::move(id));
    params.launched_by_session_id = launcher;
    params.root_session_id = launcher;
    params.depth = depth;
    params.on_turn_finished = std::move(on_finished);
    return params;
}

}  // namespace

TEST_CASE("creating a session resolves its preset and provider", "[session_registry]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    auto session = fixture.registry->Create(Params("s1"));
    REQUIRE(session != nullptr);
    CHECK(fixture.registry->size() == 1);
    CHECK(fixture.registry->Find("s1") == session);
    CHECK(session->info().session_id == "s1");
}

TEST_CASE("a user-chosen model outranks the preset's", "[session_registry][invariant]") {
    // THE PRECEDENCE RULE, and the correction that shaped this change: /agent and
    // /model are two knobs, not one. A preset supplies a DEFAULT model; a model
    // the user named is a decision, and it wins. Tested here, before /model
    // exists, because --model already exercises the same path -- and because
    // /agent will re-resolve the preset and must not quietly undo it.
    RegistryFixture fixture;
    fixture.config.Write("providers.json",
                         nlohmann::json{{"providers",
                                         {{"main",
                                           {{"backend", "fake"},
                                            {"url", "http://localhost:8080/v1"},
                                            {"max_tokens", 4096},
                                            {"models",
                                             {{"test-model", nlohmann::json::object()},
                                              {"other-model", {{"max_tokens", 512}}}}}}}}}}
                             .dump());
    fixture.config.Write("settings.json", R"({"default_model": "main/test-model"})");
    fixture.config.Write("agents/build.md",
                         "---\nname: build\nmodel: main/test-model\n---\nbody\n");
    fixture.Build();

    auto params = Params("s1");
    params.model_override = minimal::common::ModelRef{"main", "other-model"};
    auto session = fixture.registry->Create(std::move(params));
    REQUIRE(session != nullptr);

    // The preset still says test-model; this session runs other-model, with that
    // model's own cap rather than the provider default the preset resolved to.
    CHECK(fixture.presets->Resolve("build").provider.model_name == "test-model");
    CHECK(session->preset().provider.model_name == "other-model");
    REQUIRE(session->preset().max_tokens.has_value());
    CHECK(*session->preset().max_tokens == 512);
}

TEST_CASE("a runtime model override is persisted to the session row",
          "[session_registry][invariant]") {
    // THE DURABLE HALF of the precedence rule above: /model records the choice
    // on the session AND in the row, so a resume after a server restart
    // re-resolves with it instead of falling back to the preset default. The
    // registry wires the persistence hook in the one funnel every session
    // passes through, so a plain Create carries it.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    // The row must exist for the UPDATE to land: the registry never mints
    // rows itself (the service does), so this test mints one like the
    // service's CreateSession would.
    const auto row = fixture.db->CreateSession(
        "", std::filesystem::temp_directory_path().string(), "build");
    auto session = fixture.registry->Create(Params(row.session_id));
    REQUIRE(session != nullptr);

    // /model's path: the decision lands in the row as the full reference.
    session->set_model_override(minimal::common::ModelRef{"main", "test-model"});
    const auto stored = fixture.db->GetSession(row.session_id);
    REQUIRE(stored.has_value());
    REQUIRE(stored->model.has_value());
    CHECK(*stored->model == "main/test-model");

    // Clearing persists as absence -- a later resume goes back to the preset.
    session->set_model_override(std::nullopt);
    CHECK_FALSE(fixture.db->GetSession(row.session_id)->model.has_value());
}

TEST_CASE("an unknown model override is named, with what is available",
          "[session_registry]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    auto params = Params("s1");
    params.model_override = minimal::common::ModelRef{"main", "nope"};
    try {
        fixture.registry->Create(std::move(params));
        FAIL("expected an unknown model to throw");
    } catch (const std::runtime_error& error) {
        const std::string message = error.what();
        CHECK(message.find("main/nope") != std::string::npos);
        CHECK(message.find("main/test-model") != std::string::npos);
    }
    CHECK(fixture.registry->size() == 0);
}

TEST_CASE("an unknown preset fails loudly", "[session_registry]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    CHECK_THROWS_AS(fixture.registry->Create(Params("s1", "nonexistent")), std::runtime_error);
    CHECK(fixture.registry->size() == 0);
}

TEST_CASE("a provider kind no plugin registered is named, not a null deref",
          "[session_registry]") {
    // AgentPreset carries provider_kind precisely so this check is possible.
    // Without it a session would construct with a null provider and fail on its
    // first turn for no stated reason.
    RegistryFixture fixture;
    fixture.config.WriteDefaults("kind-nobody-registered");
    fixture.Build(/*register_provider_kind=*/false);

    try {
        fixture.registry->Create(Params("s1"));
        FAIL("expected a throw naming the missing provider kind");
    } catch (const std::runtime_error& e) {
        const std::string message = e.what();
        INFO(message);
        CHECK(message.find("kind-nobody-registered") != std::string::npos);
    }
    CHECK(fixture.registry->size() == 0);
}

TEST_CASE("terminating removes the session from the registry", "[session_registry]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    auto session = fixture.registry->Create(Params("s1"));
    fixture.registry->Terminate("s1");
    CHECK(fixture.registry->size() == 0);
    CHECK(fixture.registry->Find("s1") == nullptr);
    CHECK(session->terminated());
}

TEST_CASE("a unit's sessions share its grants; another unit's never; they end with the unit",
          "[session_registry][grants][unit]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    auto root = fixture.registry->Create(Params("root"));
    auto child = fixture.registry->Create(OwnedChild("child", "root"));
    auto grandchild = fixture.registry->Create(OwnedChild("grandchild", "root", 2));
    auto other = fixture.registry->Create(Params("other"));

    // An approval for the run, minted in the root's unit: every member holds it.
    REQUIRE(fixture.registry->GrantsForUnit("root") != nullptr);
    fixture.registry->GrantsForUnit("root")->Add("bash:/usr/bin/git");
    for (const auto& member : {root, child, grandchild}) {
        CHECK(member->permissions().granted_keys() ==
              std::vector<std::string>{"bash:/usr/bin/git"});
    }
    // Another unit holds none of it, and its own stay its own.
    CHECK(other->permissions().granted_keys().empty());
    CHECK(other->permissions().RevokeAllGrants() == 0);
    CHECK(child->permissions().granted_keys().size() == 1);

    // While any member is live the unit's set is kept...
    fixture.registry->Terminate("grandchild");
    fixture.registry->Terminate("child");
    REQUIRE(fixture.registry->GrantsForUnit("root") != nullptr);
    CHECK(fixture.registry->GrantsForUnit("root")->Holds("bash:/usr/bin/git"));
    // ...and with the last one gone, the unit's approvals are gone -- even
    // while a caller still holds the Session object: a session that tops the
    // same unit again starts with none.
    fixture.registry->Terminate("root");
    CHECK(root != nullptr);   // still referenced here
    CHECK(fixture.registry->GrantsForUnit("root") == nullptr);
    auto again = fixture.registry->Create(Params("root-again"));
    CHECK(again->permissions().granted_keys().empty());
    CHECK(fixture.registry->GrantsForUnit("other") != nullptr);
    fixture.registry->Terminate("other");
    CHECK(fixture.registry->GrantsForUnit("other") == nullptr);
}

TEST_CASE("terminating an unknown id is a no-op", "[session_registry]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();
    fixture.registry->Terminate("never-existed");
    CHECK(fixture.registry->size() == 0);
}

TEST_CASE("a never-attached session is reaped by the initial-attach guard",
          "[session_registry]") {
    // A SAFETY NET, not a designed flow: attaching is a client protocol
    // obligation, and this only fires against a client that failed it.
    RegistryFixture fixture(200ms);
    fixture.config.WriteDefaults();
    fixture.Build();

    auto session = fixture.registry->Create(Params("s1"));
    CHECK(fixture.registry->size() == 1);

    // size() drops to 0 as soon as a doomed session is erased from the
    // registry's map, but Terminate() (which sets terminated()) runs
    // afterward, outside the registry lock -- so the deadline loop must wait
    // on terminated() too, not just size(), or this races against Terminate()
    // completing (visible under asan/tsan's slower execution). Same shape the
    // detached-TTL test below uses.
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while ((fixture.registry->size() > 0 || !session->terminated()) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(fixture.registry->size() == 0);
    CHECK(session->terminated());
}

TEST_CASE("a running, never-attached subagent is not killed by the attach guard",
          "[session_registry][subagent]") {
    // A blocking spawn waits on its child with nobody attached; the guard is
    // for top-level sessions whose client never opened a stream.
    RegistryFixture fixture(200ms);
    fixture.config.WriteDefaults();
    fixture.Build();

    auto parent = fixture.registry->Create(Params("p"));
    const auto subscriber = Subscribe(*parent);
    auto child = fixture.registry->Create(OwnedChild("c", "p"));
    // Its sibling, created with it but owned by nobody (a child whose task
    // finished): the guard collects it -- which is also the sign a pass has
    // looked at both. Not the old "any child is exempt" rule.
    auto params = OwnedChild("finished", "p");
    params.on_turn_finished = nullptr;
    auto finished = fixture.registry->Create(std::move(params));

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!finished->terminated() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    REQUIRE(finished->terminated());
    CHECK(fixture.registry->Find("c") != nullptr);
    CHECK_FALSE(child->terminated());
}

TEST_CASE("an attached session outlives the guard", "[session_registry]") {
    // The rule is not "unattached => terminate". A subagent emits events before
    // its tab attaches, and an attached session must never be reaped for being
    // idle -- only for never having been attached at all.
    RegistryFixture fixture(200ms);
    fixture.config.WriteDefaults();
    fixture.Build();

    auto session = fixture.registry->Create(Params("s1"));
    const auto subscriber = Subscribe(*session);

    std::this_thread::sleep_for(700ms);  // several guard periods
    CHECK(fixture.registry->size() == 1);
    CHECK_FALSE(session->terminated());
}

TEST_CASE("a finished child once attached is collected when detached, paused or not",
          "[session_registry][subagent]") {
    // A child a client showed and then let go: its task is over, so it goes
    // as a never-shown sibling does, after the same guard -- paused or not:
    // a pause is stored, and the child's reopen is paused again. The TTL is
    // for sessions a person may come back to: a top-level one detached
    // beside it stays.
    RegistryFixture fixture(200ms);
    fixture.config.WriteDefaults();
    fixture.options.reaper.detached_idle_ttl = std::chrono::hours(1);
    fixture.Build();

    auto parent = fixture.registry->Create(Params("p"));
    auto params = OwnedChild("shown", "p");
    params.on_turn_finished = nullptr;   // owned by nobody: its task finished
    auto shown = fixture.registry->Create(std::move(params));
    auto paused_params = OwnedChild("paused", "p");
    paused_params.on_turn_finished = nullptr;
    auto paused = fixture.registry->Create(std::move(paused_params));
    paused->SetPaused(true);   // stored: the collection loses nothing
    auto top = fixture.registry->Create(Params("top"));
    const auto parent_sub = Subscribe(*parent);
    {
        const auto shown_sub = Subscribe(*shown);
        Unsubscribe(*shown, shown_sub);
        const auto paused_sub = Subscribe(*paused);
        Unsubscribe(*paused, paused_sub);
        const auto top_sub = Subscribe(*top);
        Unsubscribe(*top, top_sub);
    }

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while ((!shown->terminated() || !paused->terminated()) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(shown->terminated());
    CHECK(fixture.registry->Find("shown") == nullptr);
    CHECK(paused->terminated());
    CHECK(fixture.registry->Find("paused") == nullptr);
    CHECK_FALSE(top->terminated());
    CHECK(fixture.registry->Find("top") != nullptr);
}

TEST_CASE("two detached quiescent sessions are both reaped by the idle TTL, on schedule",
          "[session_registry]") {
    // The bug: erasing session A from sessions_ advances `it` to session B (the
    // only other live entry), and the old code then erased B's quiescent_since_
    // entry instead of A's. B's clock restarted at A's reap, so B outlived A by
    // a whole detached_idle_ttl. Detached with no sweep between them, the two
    // are stamped by the same sweep and fall due at the same sweep, which
    // erases both under one hold of the registry lock: size() goes from 2 to
    // 0 and never reads 1. An order, not a deadline -- a slow runner delays
    // that sweep, it never splits it.
    constexpr auto kGuard = 50ms;   // the sweeps still run kMinReapInterval apart
    RegistryFixture fixture(kGuard);
    fixture.config.WriteDefaults();
    fixture.options.reaper.detached_idle_ttl = std::chrono::seconds(1);
    fixture.Build();

    auto first = fixture.registry->Create(Params("s1"));
    auto second = fixture.registry->Create(Params("s2"));
    // Attached once, ever_attached() latches; detached, has_subscribers()
    // drops: exactly the detached-quiescent state the reaper reaps.
    auto first_sub = Subscribe(*first);
    auto second_sub = Subscribe(*second);

    // A sweep between the two detaches would stamp them a sweep apart. A
    // never-attached session past the guard is reaped by whichever sweep
    // comes next, so one still there after both detaches shows none ran
    // between them; the pair is attached again and retried when one did.
    int probes = 0;
    const auto probe = [&] {
        const std::string id = "probe-" + std::to_string(probes++);
        (void)fixture.registry->Create(Params(id));
        return id;
    };
    const auto gone = [&](const std::string& id) { return fixture.registry->Find(id) == nullptr; };
    bool together = false;
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (!together && std::chrono::steady_clock::now() < deadline) {
        // A sweep that saw the pair attached: neither holds a stamp.
        const auto seen = probe();
        REQUIRE(testing::WaitForDeadline(30s, [&] { return gone(seen); }));
        const auto next = probe();
        std::this_thread::sleep_for(2 * kGuard);   // past the guard
        if (gone(next)) continue;
        Unsubscribe(*first, first_sub);
        Unsubscribe(*second, second_sub);
        together = !gone(next);
        if (!together) {
            first_sub = Subscribe(*first);
            second_sub = Subscribe(*second);
        }
    }
    REQUIRE(together);

    // The probe left is reaped by the sweep that stamps the pair, a TTL before
    // the pair falls due, so size() reads 1 only with one of the pair left.
    // It drops as soon as a doomed session is erased from the map, but
    // Terminate() (which sets terminated()) runs afterward, outside the
    // registry lock -- so the wait is on terminated() too.
    bool apart = false;   // one left the registry a sweep before the other
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        const auto size = fixture.registry->size();
        apart = apart || size == 1;
        return size == 0 && first->terminated() && second->terminated();
    }));
    CHECK_FALSE(apart);
}

TEST_CASE("a brief attach between sweeps restarts the detached-idle TTL",
          "[session_registry]") {
    // The quiescence stamp survives an attach no sweep saw; the TTL must
    // still count from the last detach. Only a lower bound is checked: a
    // slow run delays the reap, never advances it. The buggy reap counts
    // from the first detach's stamp, ~1.3s after the second detach.
    RegistryFixture fixture(200ms);
    fixture.config.WriteDefaults();
    constexpr auto kTtl = std::chrono::seconds(2);
    fixture.options.reaper.detached_idle_ttl = kTtl;
    fixture.Build();

    auto session = fixture.registry->Create(Params("s1"));
    Unsubscribe(*session, Subscribe(*session));
    std::this_thread::sleep_for(700ms);  // stamped quiescent, well short of the TTL
    REQUIRE_FALSE(session->terminated());
    const auto handle = Subscribe(*session);
    const auto last_detach = std::chrono::steady_clock::now();
    Unsubscribe(*session, handle);

    REQUIRE(testing::WaitForDeadline(10s, [&] { return session->terminated(); }));
    CHECK(std::chrono::steady_clock::now() - last_detach >= kTtl);
}

// --- What holds the process up (the idle exit's session half) ---------------
// The timing half -- linger, Ping, the exit callback -- is ServerHousekeeping's
// and is tested in server_housekeeping_test.cpp.

TEST_CASE("a never-attached session holds the process until its guard reaps it",
          "[session_registry]") {
    RegistryFixture fixture(std::chrono::seconds(60));
    fixture.config.WriteDefaults();
    fixture.Build();
    CHECK_FALSE(fixture.registry->AnySessionHolds());

    auto session = fixture.registry->Create(Params("s1"));
    CHECK(fixture.registry->AnySessionHolds());
}

TEST_CASE("a detached busy session holds the process until its work finishes",
          "[session_registry]") {
    // Close-with-detach: the client is gone but left a background task
    // running. A detached-busy session holds the exit; the moment its work
    // finishes it is exit-transparent.
    RegistryFixture fixture(std::chrono::seconds(60));
    fixture.config.WriteDefaults();
    fixture.Build();

    auto session = fixture.registry->Create(Params("s1"));
    {
        const auto sub = Subscribe(*session);
        Unsubscribe(*session, sub);
    }
    session->SetBackgroundTasksForTesting(1);
    CHECK(fixture.registry->AnySessionHolds());

    session->SetBackgroundTasksForTesting(0);
    CHECK_FALSE(fixture.registry->AnySessionHolds());
}

TEST_CASE("an attached session holds the process; a detached idle one does not",
          "[session_registry]") {
    RegistryFixture fixture(std::chrono::seconds(60));
    fixture.config.WriteDefaults();
    fixture.Build();

    auto session = fixture.registry->Create(Params("s1"));
    const auto sub = Subscribe(*session);
    CHECK(fixture.registry->AnySessionHolds());
    Unsubscribe(*session, sub);
    CHECK_FALSE(fixture.registry->AnySessionHolds());
    CHECK_FALSE(session->terminated());
}

TEST_CASE("TerminateAll stops every live session", "[session_registry]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    auto first = fixture.registry->Create(Params("s1"));
    auto second = fixture.registry->Create(Params("s2"));
    const auto first_sub = Subscribe(*first);
    const auto second_sub = Subscribe(*second);
    CHECK(fixture.registry->size() == 2);

    fixture.registry->TerminateAll();
    CHECK(fixture.registry->size() == 0);
    CHECK(first->terminated());
    CHECK(second->terminated());
}

TEST_CASE("TerminateAll closes the registry to new sessions", "[session_registry][regression]") {
    // The bug: TerminateAll only cleared the map, so a worker mid-spawn could
    // publish a child into it afterwards -- a live session past the exit
    // cascade's plugin teardown.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    fixture.registry->TerminateAll();
    CHECK_THROWS_AS(fixture.registry->Create(Params("late")), std::runtime_error);
    CHECK(fixture.registry->size() == 0);
    CHECK(fixture.registry->Find("late") == nullptr);
}

TEST_CASE("Terminate erases the session's signal-router subscription entry",
          "[session_registry][regression]") {
    // The bug: SignalRouter::Unsubscribe was only ever called from
    // PublishSession on a RESUME (session_registry.cpp, gated by
    // signal_resume). A session that terminates normally -- the common
    // case, especially for short-lived subagents -- left its subs_ entry
    // behind for the life of the process, since nothing in Terminate/
    // TerminateAll/the reaper ever called Unsubscribe.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    agent::SignalRouter router;
    fixture.options.signal_router = &router;
    fixture.Build();

    auto params = Params("s1");
    params.signal_router = &router;
    params.signal_selectors = {"sessions"};  // the internal source; needs no channels.json
    auto session = fixture.registry->Create(std::move(params));
    REQUIRE(router.SubscriptionEntriesForTesting() == 1);

    fixture.registry->Terminate("s1");
    CHECK(router.SubscriptionEntriesForTesting() == 0);
}

TEST_CASE(
    "TerminateAll erases every session's signal-router subscription entry too",
    "[session_registry][regression]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    agent::SignalRouter router;
    fixture.options.signal_router = &router;
    fixture.Build();

    for (const char* id : {"s1", "s2", "s3"}) {
        auto params = Params(id);
        params.signal_router = &router;
        params.signal_selectors = {"sessions"};
        fixture.registry->Create(std::move(params));
    }
    REQUIRE(router.SubscriptionEntriesForTesting() == 3);

    fixture.registry->TerminateAll();
    CHECK(router.SubscriptionEntriesForTesting() == 0);
}

TEST_CASE("a default subscription reaches every top-level session undeclared, not a child",
          "[session_registry][signals]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    agent::SignalRouter router;
    fixture.options.signal_router = &router;
    std::string error;
    REQUIRE(router.AddDefaultSubscription("sessions", error));
    fixture.Build();

    // Neither declares a selector: a TUI session declares none, a child
    // never. A child's subscriptions are its starter's to wire
    // (SignalService::Subscribe), so the default skips it.
    fixture.registry->Create(Params("top"));
    fixture.registry->Create(OwnedChild("child", "top"));

    CHECK(router.DeliverInternal("top", "child", "status?") ==
          agent::SignalDelivery::kNoSubscriber);
    CHECK(router.DeliverInternal("child", "top", "done") == agent::SignalDelivery::kDelivered);
    // Wired by id, it hears.
    REQUIRE(router.Subscribe("child", "sessions", error));
    CHECK(router.DeliverInternal("top", "child", "status?") == agent::SignalDelivery::kDelivered);
    CHECK_FALSE(router.Subscribe("nobody", "sessions", error));

    // A declared selector keeps its place beside the default, without a
    // second subscription entry.
    auto declared = Params("declared");
    declared.signal_router = &router;
    declared.signal_selectors = {"sessions"};
    fixture.registry->Create(std::move(declared));
    CHECK(router.SubscriptionEntriesForTesting() == 3);  // top, child (wired), declared
    // Before `router` goes: the registry unsubscribes what it terminates.
    fixture.registry->TerminateAll();
}

TEST_CASE("without a default subscription only declared ones receive",
          "[session_registry][signals]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    agent::SignalRouter router;
    fixture.options.signal_router = &router;
    fixture.Build();

    fixture.registry->Create(Params("quiet"));
    CHECK(router.DeliverInternal("x", "quiet", "hi") == agent::SignalDelivery::kNoSubscriber);
    fixture.registry->TerminateAll();
}

TEST_CASE("LiveSessionIds lists the open sessions", "[session_registry]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    fixture.registry->Create(Params("a"));
    fixture.registry->Create(Params("b"));
    auto ids = fixture.registry->LiveSessionIds();
    std::sort(ids.begin(), ids.end());
    CHECK(ids == std::vector<std::string>{"a", "b"});

    fixture.registry->Terminate("a");
    CHECK(fixture.registry->LiveSessionIds() == std::vector<std::string>{"b"});
}

TEST_CASE("sessions are independent", "[session_registry]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    auto first = fixture.registry->Create(Params("s1"));
    auto second = fixture.registry->Create(Params("s2"));
    const auto first_sub = Subscribe(*first);
    const auto second_sub = Subscribe(*second);

    fixture.registry->Terminate("s1");
    CHECK(first->terminated());
    CHECK_FALSE(second->terminated());
    CHECK(fixture.registry->Find("s2") == second);
}

// --- Resume ------------------------------------------------------------------

TEST_CASE("resume loads the stored transcript and repairs a torn tool tail",
          "[session_registry][resume]") {
    // A session cancelled mid-tool-execution ends with an unanswered tool_use.
    // Resume must persist synthesized error results for it BEFORE the session
    // starts, or the first provider call of the resumed session is a hard 400.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    const auto row = fixture.db->CreateSession("torn", "/proj", "build");
    fixture.db->AppendMessage(row.session_id,
                              llm::Message{llm::Role::User, {llm::TextBlock{"run it"}}});
    llm::Message tool_use{llm::Role::Assistant, {}};
    tool_use.content.push_back(llm::ToolUseBlock{"call-1", "bash", {{"command", "make"}}});
    fixture.db->AppendMessage(row.session_id, tool_use);
    // ...and nothing after it: the session died before results were appended.

    auto params = Params(row.session_id);
    params.resume = true;
    auto session = fixture.registry->Create(std::move(params));
    REQUIRE(session != nullptr);

    const auto loaded = fixture.db->LoadMessages(row.session_id);
    REQUIRE(loaded.size() == 3);
    REQUIRE(loaded[2].message.role == llm::Role::User);
    REQUIRE(loaded[2].message.content.size() == 1);
    const auto* repair = std::get_if<llm::ToolResultBlock>(&loaded[2].message.content.front());
    REQUIRE(repair != nullptr);
    CHECK(repair->tool_use_id == "call-1");
    CHECK(repair->is_error);
}

TEST_CASE("resume of a clean transcript appends nothing", "[session_registry][resume]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    const auto row = fixture.db->CreateSession("clean", "/proj", "build");
    fixture.db->AppendMessage(row.session_id,
                              llm::Message{llm::Role::User, {llm::TextBlock{"hi"}}});
    fixture.db->AppendMessage(
        row.session_id,
        llm::Message{llm::Role::Assistant, {llm::TextBlock{"hello"}}}, 5);

    auto params = Params(row.session_id);
    params.resume = true;
    auto session = fixture.registry->Create(std::move(params));
    REQUIRE(session != nullptr);

    // Exactly the stored rows -- resume itself never re-appends history.
    CHECK(fixture.db->LoadMessages(row.session_id).size() == 2);
}

TEST_CASE("resume with a compaction checkpoint reconstructs the compacted view",
          "[session_registry][resume][checkpoint]") {
    // The checkpoint is the cached view the live session left behind. Resume
    // must seed the loop with [summary + tail] -- what the live session's
    // working set actually was -- not the full uncompacted transcript, and it
    // must not spend a provider call re-summarizing on the way in.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();

    // Capture the provider instance the resumed session constructs, so the
    // first request can be inspected after the turn.
    testing::FakeLlmProvider* provider = nullptr;
    fixture.providers.Register("fake", [&provider](const llm::ProviderConfig&) {
        auto owned = std::make_unique<testing::FakeLlmProvider>();
        provider = owned.get();
        return owned;
    });
    fixture.Build(/*register_provider_kind=*/false);

    const auto row = fixture.db->CreateSession("ckpt", "/proj", "build");
    fixture.db->AppendMessage(row.session_id,
                              llm::Message{llm::Role::User, {llm::TextBlock{"old-1"}}});
    fixture.db->AppendMessage(row.session_id,
                              llm::Message{llm::Role::Assistant, {llm::TextBlock{"old-2"}}});
    fixture.db->AppendMessage(row.session_id,
                              llm::Message{llm::Role::User, {llm::TextBlock{"tail"}}});
    // The live session compacted everything through seq 1 into one summary.
    fixture.db->SaveCompactionCheckpoint(
        row.session_id, 1, llm::Message{llm::Role::User, {llm::TextBlock{"[compacted]"}}});

    auto params = Params(row.session_id);
    params.resume = true;
    auto session = fixture.registry->Create(std::move(params));
    REQUIRE(session != nullptr);

    REQUIRE(provider != nullptr);
    provider->PushResponse(testing::TextResponse("ok"));

    session->SubmitTurn("new");
    REQUIRE(session->WaitForIdleForTesting(5s));

    // Exactly one provider call -- the turn itself, no summarization -- and
    // its context is [summary, tail, turn], not the four stored messages.
    CHECK(provider->call_count() == 1);
    const auto& requests = provider->requests();
    REQUIRE(requests.size() == 1);
    REQUIRE(requests[0].messages.size() == 3);
    CHECK(std::get<llm::TextBlock>(requests[0].messages[0].content.front()).text == "[compacted]");
    CHECK(std::get<llm::TextBlock>(requests[0].messages[1].content.front()).text == "tail");
    CHECK(std::get<llm::TextBlock>(requests[0].messages[2].content.front()).text == "new");
}

TEST_CASE("resume of an already-open session is refused", "[session_registry][resume]") {
    // Backstop: two live Sessions on one transcript would interleave appends.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    const auto row = fixture.db->CreateSession("live", "/proj", "build");
    auto params = Params(row.session_id);
    params.resume = true;
    REQUIRE(fixture.registry->Create(std::move(params)) != nullptr);
    auto dup = Params(row.session_id);
    dup.resume = true;
    CHECK_THROWS_AS(fixture.registry->Create(std::move(dup)), agent::SessionAlreadyOpen);
    CHECK(fixture.registry->size() == 1);
}

TEST_CASE("top-level and resumed sessions share the registry's one SessionReader instance",
          "[session_registry][resume]") {
    // SessionReader is stateless (holds only the database, every method takes
    // session_id) -- CreateResolved used to build a fresh one per session plus
    // a second stack-local one just for resume; both collapse onto one
    // registry-lifetime instance.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    const auto row = fixture.db->CreateSession("resumable", "/proj", "build");
    auto fresh = fixture.registry->Create(Params("fresh"));

    auto resume_params = Params(row.session_id);
    resume_params.resume = true;
    auto resumed = fixture.registry->Create(std::move(resume_params));

    REQUIRE(fresh->history_reader() != nullptr);
    REQUIRE(resumed->history_reader() != nullptr);
    CHECK(fresh->history_reader() == resumed->history_reader());
}

TEST_CASE("a concurrent duplicate construction is refused before any side effect",
          "[session_registry][resume][invariant]") {
    // THE RESERVATION: the id is claimed under the registry mutex before any
    // construction work runs. The old guard checked at the END of
    // construction, so two concurrent resumes both loaded the transcript and
    // both appended a torn-tail repair row before the loser was refused.
    // Here the winner parks INSIDE CreateResolved -- after the reservation,
    // before the transcript load -- making the loser's refusal observable
    // while the winner is provably mid-construction.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();

    std::promise<void> factory_entered;
    std::promise<void> factory_release;
    fixture.providers.Register("fake", [&, entered = false](const llm::ProviderConfig&) mutable {
        if (!entered) {
            entered = true;
            factory_entered.set_value();
            factory_release.get_future().wait();
        }
        return std::make_unique<testing::FakeLlmProvider>();
    });
    fixture.Build(/*register_provider_kind=*/false);

    // A TORN tail: if the loser got past the reservation it would append a
    // synthesized repair row, and the count below would expose it.
    const auto row = fixture.db->CreateSession("raced", "/proj", "build");
    fixture.db->AppendMessage(row.session_id,
                              llm::Message{llm::Role::User, {llm::TextBlock{"run it"}}});
    llm::Message tool_use{llm::Role::Assistant, {}};
    tool_use.content.push_back(llm::ToolUseBlock{"call-1", "bash", {{"command", "make"}}});
    fixture.db->AppendMessage(row.session_id, tool_use);

    auto winner_params = Params(row.session_id);
    winner_params.resume = true;
    std::thread winner([&] { (void)fixture.registry->Create(std::move(winner_params)); });
    factory_entered.get_future().wait();

    auto loser_params = Params(row.session_id);
    loser_params.resume = true;
    CHECK_THROWS_AS(fixture.registry->Create(std::move(loser_params)),
                    agent::SessionAlreadyOpen);
    // The loser never touched the transcript: no repair row, no duplicate.
    CHECK(fixture.db->LoadMessages(row.session_id).size() == 2);

    factory_release.set_value();
    winner.join();
    CHECK(fixture.registry->Find(row.session_id) != nullptr);
    // The winner's own resume repair landed exactly once.
    CHECK(fixture.db->LoadMessages(row.session_id).size() == 3);
}

TEST_CASE("a session's id stays claimed until its teardown has finished",
          "[session_registry][resume][invariant]") {
    // Terminate and the reaper used to drop the id from the map BEFORE the
    // worker was joined, so a resume in that window built a second live
    // Session on the transcript the first one was still unwinding over. The
    // teardown parks here in its completion hook -- inside Session::Terminate,
    // after the id left the map -- making the window observable.
    const bool reaped = GENERATE(false, true);
    RegistryFixture fixture(reaped ? 200ms : std::chrono::milliseconds(std::chrono::seconds(60)));
    fixture.config.WriteDefaults();
    fixture.Build();

    std::promise<void> teardown_entered;
    std::promise<void> teardown_release;
    auto release = teardown_release.get_future().share();
    auto params = Params("s1");
    params.on_turn_finished = [&teardown_entered, release](const agent::TurnResult&) {
        teardown_entered.set_value();
        release.wait();
    };
    auto session = fixture.registry->Create(std::move(params));

    // Never attached: with the short guard the reaper collects it; otherwise
    // it is terminated explicitly.
    std::thread terminator;
    if (!reaped) terminator = std::thread([&] { fixture.registry->Terminate("s1"); });
    REQUIRE(teardown_entered.get_future().wait_for(5s) == std::future_status::ready);

    CHECK(fixture.registry->Find("s1") == nullptr);
    CHECK_THROWS_AS(fixture.registry->Create(Params("s1")), agent::SessionAlreadyOpen);

    teardown_release.set_value();
    if (terminator.joinable()) terminator.join();
    // Released once the teardown returned: the id opens again.
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    std::shared_ptr<agent::Session> reopened;
    while (reopened == nullptr && std::chrono::steady_clock::now() < deadline) {
        try {
            reopened = fixture.registry->Create(Params("s1"));
        } catch (const agent::SessionAlreadyOpen&) {
            std::this_thread::sleep_for(10ms);
        }
    }
    CHECK(reopened != nullptr);
}

// --- Subagents -------------------------------------------------------------

TEST_CASE("CreateResolved uses the preset it is handed", "[session_registry][subagent]") {
    // Starting a child adapts a resolved preset before the session exists (the
    // starter's prompt prefix, intersected allowed lists); no name-based
    // lookup can express that. The registry must take the preset as given --
    // here proven by handing it a system prompt no file on disk contains.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    agent::AgentPreset adapted = fixture.presets->Resolve("build");
    adapted.system_prompt = "[subagent] " + adapted.system_prompt;

    auto session = fixture.registry->CreateResolved(Params("s1"), adapted);
    REQUIRE(session != nullptr);
    CHECK(session->preset().system_prompt.rfind("[subagent] ", 0) == 0);
}

TEST_CASE("ChildCount counts only live sessions that owner owns", "[session_registry][subagent]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();

    auto parent = fixture.registry->Create(Params("p"));
    agent::SessionParams other = Params("other");
    fixture.registry->Create(OwnedChild("ca", "p"));
    fixture.registry->Create(OwnedChild("cb", "p"));
    fixture.registry->Create(std::move(other));
    // A run "p" launched but does not own (a `minimal run` its process
    // started) is no child slot.
    auto unowned = Params("run");
    unowned.launched_by_session_id = "p";
    fixture.registry->Create(std::move(unowned));

    CHECK(fixture.registry->ChildCount("p") == 2);
    CHECK(fixture.registry->ChildCount("other") == 0);

    // Terminated children stop counting: the concurrency limit is about live
    // subagents, not historical ones.
    fixture.registry->Terminate("ca");
    CHECK(fixture.registry->ChildCount("p") == 1);
}

// --- Launched runs: announcements and the cascade --------------------------

namespace {

// A unit in the store and live in the registry: root -> child -> grandchild,
// each child owned by its launcher, plus a run the root's process launched
// (not owned) and an unrelated session.
struct Unit {
    std::shared_ptr<agent::Session> root, child, grand, run, unrelated;
};

Unit BuildUnit(RegistryFixture& fixture) {
    auto& db = *fixture.db;
    const std::string dir = std::filesystem::temp_directory_path().string();
    const auto root_row = db.CreateSession("", dir, "build");
    const auto child_row =
        db.CreateSession("", dir, "build", std::nullopt, testing::ChildOf(root_row.session_id));
    const auto grand_row =
        db.CreateSession("", dir, "build", std::nullopt, testing::ChildOf(child_row.session_id));
    session::SessionLinks launched;
    launched.launched_by_session_id = root_row.session_id;
    const auto run_row = db.CreateSession("", dir, "build", std::nullopt, launched);
    const auto other_row = db.CreateSession("", dir, "build");
    Unit unit;
    unit.root = fixture.registry->Create(Params(root_row.session_id));
    auto child = OwnedChild(child_row.session_id, root_row.session_id);
    unit.child = fixture.registry->Create(std::move(child));
    auto grand = OwnedChild(grand_row.session_id, child_row.session_id, 2);
    grand.root_session_id = root_row.session_id;
    unit.grand = fixture.registry->Create(std::move(grand));
    auto run = Params(run_row.session_id);
    run.launched_by_session_id = root_row.session_id;
    unit.run = fixture.registry->Create(std::move(run));
    unit.unrelated = fixture.registry->Create(Params(other_row.session_id));
    return unit;
}

std::vector<v1::SessionLaunchedEvent> Launches(testing::SessionStream& stream) {
    std::vector<v1::SessionLaunchedEvent> out;
    for (const auto& event : stream.Drain()) {
        if (event.has_session_launched()) out.push_back(event.session_launched());
    }
    return out;
}

}  // namespace

TEST_CASE("a launch is announced on every live session above it in its unit, once each",
          "[session_registry][launched]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();
    const Unit unit = BuildUnit(fixture);
    testing::SessionStream root_stream(*unit.root);
    testing::SessionStream child_stream(*unit.child);
    testing::SessionStream other_stream(*unit.unrelated);
    testing::SessionStream grand_stream(*unit.grand);
    (void)root_stream.Drain();
    (void)child_stream.Drain();
    (void)other_stream.Drain();
    (void)grand_stream.Drain();

    agent::SessionLaunched launched;
    launched.session_id = unit.grand->info().session_id;
    launched.launched_by_session_id = unit.child->info().session_id;
    launched.root_session_id = unit.root->info().session_id;
    launched.depth = 2;
    launched.owned = true;
    fixture.registry->AnnounceToLaunchers(unit.grand->info(), agent::SessionEvent{launched});

    // The grandchild's launcher AND the root: the root's tab shows the subtree.
    for (auto* stream : {&root_stream, &child_stream}) {
        const auto seen = Launches(*stream);
        REQUIRE(seen.size() == 1);
        CHECK(seen[0].session_id() == unit.grand->info().session_id);
        CHECK(seen[0].root_session_id() == unit.root->info().session_id);
        CHECK(seen[0].depth() == 2);
        CHECK(seen[0].owned());
    }
    CHECK(Launches(other_stream).empty());
    CHECK(Launches(grand_stream).empty());  // never to itself

    // A run outside any unit reaches its launcher alone.
    agent::SessionLaunched run_launch;
    run_launch.session_id = unit.run->info().session_id;
    run_launch.launched_by_session_id = unit.root->info().session_id;
    fixture.registry->AnnounceToLaunchers(unit.run->info(), agent::SessionEvent{run_launch});
    CHECK(Launches(root_stream).size() == 1);
    CHECK(Launches(child_stream).empty());
    fixture.registry->TerminateAll();
}

TEST_CASE("terminating a session terminates what it owns, and theirs; a run it does not own "
          "stays",
          "[session_registry][launched][cascade]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();
    const Unit unit = BuildUnit(fixture);
    // A child of the root whose task has ended: launched, no longer owned.
    auto& db = *fixture.db;
    const auto done_row = db.CreateSession("", std::filesystem::temp_directory_path().string(),
                                           "build", std::nullopt,
                                           testing::ChildOf(unit.root->info().session_id));
    auto done_params = Params(done_row.session_id);
    done_params.launched_by_session_id = unit.root->info().session_id;
    done_params.root_session_id = unit.root->info().session_id;
    done_params.depth = 1;
    const auto done = fixture.registry->Create(std::move(done_params));
    CHECK(fixture.registry->ChildCount(unit.root->info().session_id) == 1);
    CHECK(fixture.registry->OwnedBy(unit.root->info().session_id) ==
          std::vector<std::string>{unit.child->info().session_id});

    // The root's end is announced to nothing (nothing launched it); the
    // run's, when it ends, to its launcher.
    testing::SessionStream root_stream(*unit.root);
    (void)root_stream.Drain();
    fixture.registry->Terminate(unit.run->info().session_id);
    bool run_end_heard = false;
    for (const auto& event : root_stream.Drain()) {
        if (!event.has_session_launch_ended()) continue;
        CHECK(event.session_launch_ended().session_id() == unit.run->info().session_id);
        CHECK(event.session_launch_ended().session_ended());
        // Never announced as launched in this server (made here as a resume
        // makes one): its end is still news, newer than any launch heard.
        CHECK(event.session_launch_ended().generation() > 0);
        run_end_heard = true;
    }
    CHECK(run_end_heard);
    // A run the root does not own outlives it: re-create one to watch.
    session::SessionLinks launched;
    launched.launched_by_session_id = unit.root->info().session_id;
    const auto run_row = db.CreateSession("", std::filesystem::temp_directory_path().string(),
                                          "build", std::nullopt, launched);
    auto run_params = Params(run_row.session_id);
    run_params.launched_by_session_id = unit.root->info().session_id;
    const auto run = fixture.registry->Create(std::move(run_params));

    fixture.registry->Terminate(unit.root->info().session_id);
    CHECK(unit.root->terminated());
    CHECK(unit.child->terminated());  // owned by the root
    CHECK(unit.grand->terminated());  // owned by the child: the cascade goes on
    CHECK(fixture.registry->Find(unit.child->info().session_id) == nullptr);
    CHECK(fixture.registry->Find(unit.grand->info().session_id) == nullptr);
    CHECK_FALSE(done->terminated());  // its task was over: an ordinary session now
    CHECK_FALSE(run->terminated());   // a `minimal run` has a client of its own
    CHECK_FALSE(unit.unrelated->terminated());
    fixture.registry->TerminateAll();
}

// --- Permissions brief ---------------------------------------------------------

TEST_CASE("a session's context states its permission rules",
          "[session_registry][permissions_brief]") {
    // The permissions-brief plugin's contributor, fed by the funnel the
    // session's own rules: the preset's spec rules, for the tools it offers,
    // under the run mode it starts in.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.config.Write("agents/build.md",
                         "---\nname: build\nmodel: main/test-model\nplugins:\n"
                         "  tools-fs: {enabled_tools: [read, write]}\n---\n"
                         "You are a build agent.\n");
    fixture.tools_registry.SetAttribution("tools-fs");
    fixture.tools_registry.Register(std::make_unique<testing::FakeTool>("read"));
    fixture.tools_registry.Register(std::make_unique<testing::FakeTool>("write"));
    fixture.tools_registry.Register(std::make_unique<testing::FakeTool>("edit"));
    fixture.tools_registry.ClearAttribution();
    tools::PermissionModelRegistry models;
    models.SetAttribution("tools-fs");
    REQUIRE(models.RegisterSpec(tools_fs::MakePermissionSpec()));
    models.ClearAttribution();
    agent::ContextContributorRegistry contributors(common::DefaultLogger());
    contributors.Register(permissions_brief::MakePermissionsBriefContributor());
    fixture.context_contributors = &contributors;
    fixture.Build();
    fixture.presets->SetPermissionModels(&models);

    const auto system_of = [&](const std::string& id, tools::PermissionRunMode mode) {
        auto params = Params(id);
        params.run_mode_override = mode;
        auto session = fixture.registry->Create(std::move(params));
        REQUIRE(session != nullptr);
        REQUIRE(session->WaitForIdleForTesting(5s));
        return session->loop().BuildChatRequest().system.value_or("");
    };

    const std::string allow_only = system_of("s1", tools::PermissionRunMode::AllowOnly);
    CHECK(allow_only.find("<context-section title=\"Permissions\">") != std::string::npos);
    CHECK(allow_only.find("- `read`: allowed, except paths matching `**/.env`") !=
          std::string::npos);
    CHECK(allow_only.find("- `write`: denied") != std::string::npos);
    // Only what the preset offers.
    CHECK(allow_only.find("`edit`") == std::string::npos);
    // Any other run mode: only what is denied outright -- the default
    // .env patterns, not the whole rule set.
    const std::string normal = system_of("s2", tools::PermissionRunMode::Normal);
    CHECK(normal.find("<context-section title=\"Permissions\">") != std::string::npos);
    CHECK(normal.find("- `read`: paths matching `**/.env`") != std::string::npos);
    CHECK(normal.find("allowed, except") == std::string::npos);
    CHECK(normal.find("`edit`") == std::string::npos);
}

TEST_CASE("without the permissions-brief contributor a session's context states no rules",
          "[session_registry][permissions_brief]") {
    // The brief is the plugin's alone: core renders nothing in its place,
    // whatever the run mode and however much the rules deny.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.config.Write("agents/build.md",
                         "---\nname: build\nmodel: main/test-model\nplugins:\n"
                         "  tools-bash: {enabled_tools: [bash], permissions: {deny: [git push *]}}\n"
                         "---\nbody\n");
    fixture.tools_registry.SetAttribution("tools-bash");
    fixture.tools_registry.Register(std::make_unique<testing::FakeTool>("bash"));
    fixture.tools_registry.ClearAttribution();
    tools::PermissionModelRegistry models;
    models.SetAttribution("tools-bash");
    REQUIRE(models.RegisterSpec(tools_bash::MakePermissionSpec()));
    models.ClearAttribution();
    agent::ContextContributorRegistry contributors(common::DefaultLogger());
    fixture.context_contributors = &contributors;
    fixture.Build();
    fixture.presets->SetPermissionModels(&models);

    for (const auto mode : {tools::PermissionRunMode::AllowOnly, tools::PermissionRunMode::Normal}) {
        auto params = Params(mode == tools::PermissionRunMode::AllowOnly ? "s1" : "s2");
        params.run_mode_override = mode;
        auto session = fixture.registry->Create(std::move(params));
        REQUIRE(session != nullptr);
        REQUIRE(session->WaitForIdleForTesting(5s));
        const std::string system = session->loop().BuildChatRequest().system.value_or("");
        CHECK(system.find("title=\"Permissions\"") == std::string::npos);
        CHECK(system.find("git push") == std::string::npos);
    }
}

TEST_CASE("the permissions brief describes a tool's write rule beside it",
          "[session_registry][permissions_brief]") {
    // bash_redirect is not a tool, but it governs what bash may write: where
    // bash is offered, the brief has to say which redirect targets pass.
    struct RedirectingBash final : testing::FakeTool {
        RedirectingBash() : FakeTool("bash") {}
        std::string_view write_rule() const override { return tools_bash::kRedirectRule; }
    };
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.config.Write("agents/build.md",
                         "---\nname: build\nmodel: main/test-model\nplugins:\n"
                         "  tools-bash: {enabled_tools: [bash], permissions: {default: deny, allow: [jq *], "
                         "bash_redirect: {allow: ['**/out/**']}}}\n---\nbody\n");
    fixture.tools_registry.SetAttribution("tools-bash");
    fixture.tools_registry.Register(std::make_unique<RedirectingBash>());
    fixture.tools_registry.ClearAttribution();
    tools::PermissionModelRegistry models;
    models.SetAttribution("tools-bash");
    REQUIRE(models.RegisterSpec(tools_bash::MakePermissionSpec()));
    models.ClearAttribution();
    agent::ContextContributorRegistry contributors(common::DefaultLogger());
    contributors.Register(permissions_brief::MakePermissionsBriefContributor());
    fixture.context_contributors = &contributors;
    fixture.Build();
    fixture.presets->SetPermissionModels(&models);

    auto params = Params("s1");
    params.run_mode_override = tools::PermissionRunMode::AllowOnly;
    auto session = fixture.registry->Create(std::move(params));
    REQUIRE(session != nullptr);
    REQUIRE(session->WaitForIdleForTesting(5s));
    const std::string system = session->loop().BuildChatRequest().system.value_or("");
    CHECK(system.find("- `bash`: only commands matching `jq *`") != std::string::npos);
    CHECK(system.find("- `bash_redirect`: only paths matching `**/out/**`") != std::string::npos);
    CHECK(system.find("redirect rule above") != std::string::npos);
}

// --- Project context (AGENTS.md / CLAUDE.md) ---------------------------------

TEST_CASE("project context is loaded from the session's project_root into the system prompt",
          "[session_registry][project_context]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    // The project-context plugin's contributor, as the loader would register it.
    agent::ContextContributorRegistry contributors(common::DefaultLogger());
    contributors.Register(project_context::MakeProjectContextContributor({}, nullptr));
    fixture.context_contributors = &contributors;
    fixture.Build();

    testing::TempDir project;
    { std::ofstream(project.path() / "AGENTS.md") << "Always run the tests.\n"; }

    auto params = Params("s1");
    params.project_root = project.path();
    auto session = fixture.registry->Create(std::move(params));
    REQUIRE(session != nullptr);

    // Past the worker's startup (its tool-group refresh writes the loop), so
    // reading the loop from this thread does not race it.
    REQUIRE(session->WaitForIdleForTesting(5s));
    const auto request = session->loop().BuildChatRequest();
    REQUIRE(request.system.has_value());
    CHECK(request.system->find(
              "<context-section title=\"Project instructions\" source=\"AGENTS.md\">") !=
          std::string::npos);
    CHECK(request.system->find("Always run the tests.") != std::string::npos);
    // Appended after the preset body, which stays at the front.
    CHECK(request.system->rfind("You are a build agent.", 0) == 0);
}

TEST_CASE("project context falls back to CLAUDE.md and skips empty files",
          "[session_registry][project_context]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    agent::ContextContributorRegistry contributors(common::DefaultLogger());
    contributors.Register(project_context::MakeProjectContextContributor({}, nullptr));
    fixture.context_contributors = &contributors;
    fixture.Build();

    testing::TempDir project;
    { std::ofstream(project.path() / "AGENTS.md") << ""; }
    { std::ofstream(project.path() / "CLAUDE.md") << "Claude-side instructions.\n"; }

    auto params = Params("s1");
    params.project_root = project.path();
    auto session = fixture.registry->Create(std::move(params));

    // Past the worker's startup (its tool-group refresh writes the loop), so
    // reading the loop from this thread does not race it.
    REQUIRE(session->WaitForIdleForTesting(5s));
    const auto request = session->loop().BuildChatRequest();
    REQUIRE(request.system.has_value());
    CHECK(request.system->find(
              "<context-section title=\"Project instructions\" source=\"CLAUDE.md\">") !=
          std::string::npos);
    CHECK(request.system->find("Claude-side instructions.") != std::string::npos);
}

TEST_CASE("project context is absent without the plugin or when no candidate file exists",
          "[session_registry][project_context]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();

    SECTION("no project-context plugin: nothing is read") {
        fixture.Build();
        auto session = fixture.registry->Create(Params("s1"));
        // Past the worker's startup (its tool-group refresh writes the loop), so
    // reading the loop from this thread does not race it.
    REQUIRE(session->WaitForIdleForTesting(5s));
    const auto request = session->loop().BuildChatRequest();
        REQUIRE(request.system.has_value());
        CHECK(request.system->find("title=\"Project instructions\"") == std::string::npos);
    }
    SECTION("the plugin is there, but the project has neither file") {
        agent::ContextContributorRegistry contributors(common::DefaultLogger());
        contributors.Register(project_context::MakeProjectContextContributor({}, nullptr));
        fixture.context_contributors = &contributors;
        fixture.Build();
        auto session = fixture.registry->Create(Params("s1"));
        // Past the worker's startup (its tool-group refresh writes the loop), so
    // reading the loop from this thread does not race it.
    REQUIRE(session->WaitForIdleForTesting(5s));
    const auto request = session->loop().BuildChatRequest();
        REQUIRE(request.system.has_value());
        CHECK(request.system->find("title=\"Project instructions\"") == std::string::npos);
    }
}

TEST_CASE("ForkSession persists an explicit model override to the child's row",
          "[session_registry][fork][regression]") {
    // The bug: ForkSession applied an explicit request-level model override
    // only to the in-memory params.model_override; db_.ForkSession only ever
    // copies the SOURCE's own model column into the new row, with no
    // parameter for a request-level override. A restart resuming the forked
    // session re-reads the row and silently loses the override.
    RegistryFixture fixture;
    fixture.config.Write(
        "providers.json",
        nlohmann::json{{"providers",
                        {{"main",
                          {{"backend", "fake"},
                           {"url", "http://localhost:8080/v1"},
                           {"models", {{"test-model", nlohmann::json::object()},
                                       {"other-model", nlohmann::json::object()}}}}}}}}
            .dump());
    fixture.config.Write("settings.json", R"({"default_model": "main/test-model"})");
    fixture.config.Write("agents/build.md",
                         "---\nname: build\nmodel: main/test-model\n---\nYou are a build agent.\n");
    fixture.Build();

    const auto source_row = fixture.db->CreateSession("source", fixture.config.dir.string(), "build");
    auto source = fixture.registry->Create(Params(source_row.session_id));
    REQUIRE(source != nullptr);
    REQUIRE(source->SubmitTurn("hello"));
    REQUIRE(source->WaitForIdleForTesting(5s));

    const auto override_model = config::SplitModelRef("main/other-model");
    REQUIRE(override_model.has_value());
    auto child = fixture.registry->ForkSession(source_row.session_id, /*name=*/"",
                                               /*instruction=*/"", override_model, std::nullopt,
                                               std::nullopt);
    REQUIRE(child != nullptr);

    // In-memory: the forked session actually runs on the override.
    CHECK(child->preset_snapshot().provider.model_name == "other-model");

    // Durable: a restart resuming this row must see the same override, not
    // the source's model (which was never explicitly set here, so it would
    // read back as nullopt/absent without the fix).
    const auto row = fixture.db->GetSession(child->info().session_id);
    REQUIRE(row.has_value());
    REQUIRE(row->model.has_value());
    CHECK(*row->model == "main/other-model");
}

TEST_CASE("plugin context contributors land in the system prompt, after project context",
          "[session_registry][context]") {
    // The funnel end to end: a registered contributor's section reaches the
    // provider request's system field, and the contributor sees the session's
    // identity.
    struct Contributor final : agent::ContextContributor {
        std::optional<agent::ContextSection> Contribute(const agent::ContextRequest& request) override {
            seen = request;
            return agent::ContextSection{"Memory", "remembered fact", ""};
        }
        std::optional<agent::ContextRequest> seen;
    };

    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    testing::FakeLlmProvider* provider = nullptr;
    fixture.providers.Register("fake", [&provider](const llm::ProviderConfig&) {
        auto owned = std::make_unique<testing::FakeLlmProvider>();
        provider = owned.get();
        return owned;
    });
    agent::ContextContributorRegistry contributors(common::DefaultLogger());
    auto contributor = std::make_shared<Contributor>();
    contributors.Register(contributor);
    fixture.context_contributors = &contributors;
    fixture.Build(/*register_provider_kind=*/false);

    const auto row = fixture.db->CreateSession("ctx", "/proj", "build");
    auto params = Params(row.session_id);
    params.resume = true;
    auto session = fixture.registry->Create(std::move(params));
    REQUIRE(session != nullptr);

    REQUIRE(contributor->seen.has_value());
    CHECK(contributor->seen->session_id == row.session_id);
    CHECK(contributor->seen->preset_name == "build");
    CHECK(contributor->seen->resume);
    CHECK(contributor->seen->launched_by_session_id.empty());

    REQUIRE(provider != nullptr);
    provider->PushResponse(testing::TextResponse("ok"));
    session->SubmitTurn("hi");
    REQUIRE(session->WaitForIdleForTesting(5s));
    const auto& requests = provider->requests();
    REQUIRE(requests.size() == 1);
    REQUIRE(requests[0].system.has_value());
    const std::string& system = *requests[0].system;
    CHECK(system.rfind("You are a build agent.", 0) == 0);
    CHECK(system.find("<context-section title=\"Memory\">\nremembered fact\n</context-section>") != std::string::npos);
}

TEST_CASE("context contributors are told the tool-source groups a bound model governs",
          "[session_registry][context]") {
    // Regression: tool_keys held only the registry's offered tools, so the
    // permissions brief never described the mcp (or sdk-tools) model -- its
    // tools ride the live groups, not the offered list.
    struct Contributor final : agent::ContextContributor {
        std::optional<agent::ContextSection> Contribute(const agent::ContextRequest& request) override {
            keys = request.tool_keys;
            return std::nullopt;
        }
        std::vector<std::string> keys;
    };
    class Source final : public tools::ToolSource {
    public:
        std::vector<std::string> Members() const override { return {"gh", "docs"}; }
        std::vector<std::string> MembersFor(const nlohmann::json& options) const override {
            if (options.is_null()) return {};
            return options.at("servers").get<std::vector<std::string>>();
        }
        std::string GroupOf(const std::string& member) const override {
            return "mcp__" + member + "__";
        }
        bool Activate(const std::string&, std::string&) override { return true; }
    };

    // Declared before the fixture: its sessions use them until it is gone.
    agent::ContextContributorRegistry contributors(common::DefaultLogger());
    tools::ToolSourceRegistry sources;
    tools::PermissionModelRegistry models;
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.config.Write("agents/linked.md",
                         "---\nname: linked\nplugins:\n  mcp: {options: {servers: [gh]}}\n"
                         "  other: {options: {servers: [x]}}\n---\nBody.\n");
    auto contributor = std::make_shared<Contributor>();
    contributors.Register(contributor);
    fixture.context_contributors = &contributors;
    sources.SetAttribution("mcp");
    sources.Register("mcp", std::make_shared<Source>());
    sources.ClearAttribution();
    fixture.tool_sources = &sources;
    models.SetAttribution("mcp");
    REQUIRE(models.Register(mcp::MakeMcpPermissionModel()));
    models.ClearAttribution();
    fixture.Build();
    fixture.presets->SetPermissionModels(&models);

    auto session = fixture.registry->Create(Params("s1", "linked"));
    REQUIRE(session != nullptr);
    // The preset's mcp member, by its group; not the member no loaded source
    // provides, nor one the preset does not name.
    CHECK(std::count(contributor->keys.begin(), contributor->keys.end(), "mcp__gh__") == 1);
    CHECK(std::count(contributor->keys.begin(), contributor->keys.end(), "mcp__docs__") == 0);
    CHECK(std::count(contributor->keys.begin(), contributor->keys.end(), "x") == 0);
}

TEST_CASE("context contributors are given their own plugin's preset state",
          "[session_registry][context]") {
    // A contributor describing a plugin's tools reads the state those tools
    // read at each call (memory's scopes): each is handed its own plugin's.
    struct Contributor final : agent::ContextContributor {
        std::optional<agent::ContextSection> Contribute(const agent::ContextRequest& request) override {
            asked = true;
            if (request.preset_state != nullptr) {
                seen = *static_cast<const nlohmann::json*>(request.preset_state);
            }
            return std::nullopt;
        }
        bool asked = false;
        nlohmann::json seen;
    };
    // Memory's binder keeps its options as its state; the other plugin binds none.
    agent::PresetExtensionRegistry extensions;
    extensions.SetAttribution("memory");
    extensions.SetStateBinder([](const agent::PresetStateContext& ctx) -> config::PresetState {
        return ctx.options != nullptr ? std::make_shared<const nlohmann::json>(*ctx.options)
                                      : nullptr;
    });
    extensions.ClearAttribution();
    agent::ContextContributorRegistry contributors(common::DefaultLogger());
    RegistryFixture fixture;
    fixture.preset_extensions = &extensions;
    fixture.config.WriteDefaults();
    fixture.config.Write("agents/scoped.md",
                         "---\nname: scoped\nplugins:\n"
                         "  memory: {enabled_tools: [], options: {scopes: {global: read}}}\n---\n"
                         "Body.\n");
    auto contributor = std::make_shared<Contributor>();
    contributors.SetAttribution("memory");
    contributors.Register(contributor);
    auto other = std::make_shared<Contributor>();
    contributors.SetAttribution("other");
    contributors.Register(other);
    contributors.ClearAttribution();
    fixture.context_contributors = &contributors;
    fixture.Build();

    auto session = fixture.registry->Create(Params("s1", "scoped"));
    REQUIRE(session != nullptr);
    CHECK(contributor->seen == nlohmann::json({{"scopes", {{"global", "read"}}}}));
    // Another plugin's contributor never sees memory's state.
    CHECK(other->asked);
    CHECK(other->seen.is_null());
}

TEST_CASE("a preset's context_contributors narrows the sections its session gets",
          "[session_registry][context]") {
    // A node preset's contract must not depend on which plugins happen to
    // contribute context: `enable: []` keeps every plugin section out.
    struct Contributor final : agent::ContextContributor {
        std::optional<agent::ContextSection> Contribute(const agent::ContextRequest&) override {
            asked = true;
            return agent::ContextSection{"Memory", "remembered fact", ""};
        }
        bool asked = false;
    };

    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.config.Write("agents/build.md",
                         "---\nname: build\nmodel: main/test-model\n"
                         "context_contributors: {enable: []}\n---\nYou are a build agent.\n");
    agent::ContextContributorRegistry contributors(common::DefaultLogger());
    contributors.SetAttribution("memory");
    auto contributor = std::make_shared<Contributor>();
    contributors.Register(contributor);
    contributors.ClearAttribution();
    fixture.context_contributors = &contributors;
    fixture.Build();

    auto session = fixture.registry->Create(Params("s1"));
    REQUIRE(session != nullptr);
    // Filtered before the contributor runs: an excluded plugin does no work.
    CHECK_FALSE(contributor->asked);
}

// --- Project trust notice ------------------------------------------------------

namespace {

// A provider per session whose requests a test reads: the last one built.
struct CapturingProviders {
    testing::FakeLlmProvider* last = nullptr;
    void RegisterInto(llm::ProviderFactoryRegistry& providers) {
        providers.Register("fake", [this](const llm::ProviderConfig&) {
            auto owned = std::make_unique<testing::FakeLlmProvider>();
            last = owned.get();
            return owned;
        });
    }
};

// The system prompt of the next request `session` sends.
std::string NextSystem(agent::Session& session, testing::FakeLlmProvider& provider) {
    provider.PushResponse(testing::TextResponse("ok"));
    const std::size_t before = provider.requests().size();
    session.SubmitTurn("hi");
    REQUIRE(session.WaitForIdleForTesting(5s));
    REQUIRE(provider.requests().size() == before + 1);
    REQUIRE(provider.requests().back().system.has_value());
    return *provider.requests().back().system;
}

// Switches `session` to `preset` the way /agent does, on its worker.
void SwitchAgent(agent::Session& session, const std::string& preset) {
    agent::QueuedSelection selection;
    selection.request_id = "switch-" + preset;
    selection.target = agent::QueuedSelection::Target::kAgentPreset;
    selection.value = preset;
    REQUIRE(session.SubmitSelection(selection));
    REQUIRE(session.WaitForIdleForTesting(5s));
    REQUIRE(session.preset().key == preset);
}

}  // namespace

TEST_CASE("an agent switch re-renders the context sections for the new preset",
          "[session_registry][context][hot_reload][regression]") {
    // The tail was rendered once at creation: after /agent, a section that
    // describes the preset (the permissions brief) kept describing the old
    // one's tools and rules.
    struct Contributor final : agent::ContextContributor {
        std::optional<agent::ContextSection> Contribute(const agent::ContextRequest& request) override {
            return agent::ContextSection{"Rules", "rules of " + request.preset_name, ""};
        }
    };
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.config.Write("agents/plan.md", "---\nname: plan\n---\nYou plan.\n");
    CapturingProviders providers;
    providers.RegisterInto(fixture.providers);
    agent::ContextContributorRegistry contributors(common::DefaultLogger());
    contributors.Register(std::make_shared<Contributor>());
    fixture.context_contributors = &contributors;
    fixture.Build(/*register_provider_kind=*/false);

    const auto row = fixture.db->CreateSession("", "/proj", "build");
    auto session = fixture.registry->Create(Params(row.session_id));
    REQUIRE(providers.last != nullptr);
    CHECK(NextSystem(*session, *providers.last).find("rules of build") != std::string::npos);

    SwitchAgent(*session, "plan");
    const std::string system = NextSystem(*session, *providers.last);
    CHECK(system.rfind("You plan.", 0) == 0);
    CHECK(system.find("rules of plan") != std::string::npos);
    CHECK(system.find("rules of build") == std::string::npos);
}

TEST_CASE("a child's prefix leads its system prompt and survives an agent switch",
          "[session_registry][hot_reload][regression]") {
    // The prefix was folded into the preset at the start, so /agent in the
    // child's tab -- a fresh resolve -- dropped it.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.config.Write("agents/plan.md", "---\nname: plan\n---\nYou plan.\n");
    fixture.config.Write("prompts/subagent.md", "SUBAGENT MODE.\n");
    CapturingProviders providers;
    providers.RegisterInto(fixture.providers);
    fixture.Build(/*register_provider_kind=*/false);

    const auto parent = fixture.db->CreateSession("", "/proj", "build");
    session::SessionLinks links;
    links.launched_by_session_id = parent.session_id;
    links.child = true;
    const auto row = fixture.db->CreateSession("", "/proj", "build", std::nullopt, links);
    auto params = Params(row.session_id);
    params.depth = row.depth;
    params.root_session_id = row.root_session_id.value_or("");
    params.launched_by_session_id = parent.session_id;
    params.system_prefix_prompt = "subagent";
    auto session = fixture.registry->Create(std::move(params));
    REQUIRE(providers.last != nullptr);
    CHECK(NextSystem(*session, *providers.last).rfind("SUBAGENT MODE.\n\nYou are a build agent.", 0) ==
          0);

    SwitchAgent(*session, "plan");
    CHECK(NextSystem(*session, *providers.last).rfind("SUBAGENT MODE.\n\nYou plan.", 0) == 0);
}

TEST_CASE("a child's prefix prompt is kept on its row and read again when it reopens",
          "[session_registry][hot_reload][regression]") {
    // A resumed child ran without the prefix: nothing kept it. The row keeps
    // the prompt's NAME, so the reopened child reads the file as it is now.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.config.Write("prompts/subagent.md", "first prefix\n");
    CapturingProviders providers;
    providers.RegisterInto(fixture.providers);
    fixture.Build(/*register_provider_kind=*/false);

    const auto parent = fixture.db->CreateSession("", "/proj", "build");
    session::SessionLinks links;
    links.origin = "subagent";
    links.launched_by_session_id = parent.session_id;
    links.child = true;
    links.system_prefix_prompt = "subagent";
    const auto child = fixture.db->CreateSession("", "/proj", "build", std::nullopt, links);
    const auto stored = fixture.db->GetSession(child.session_id);
    REQUIRE(stored.has_value());
    CHECK(stored->system_prefix_prompt == "subagent");

    fixture.config.Write("prompts/subagent.md", "edited prefix\n");
    auto params = Params(child.session_id);
    params.resume = true;
    params.depth = stored->depth;
    params.root_session_id = stored->root_session_id.value_or("");
    params.system_prefix_prompt = stored->system_prefix_prompt;
    auto session = fixture.registry->Create(std::move(params));
    REQUIRE(providers.last != nullptr);
    CHECK(NextSystem(*session, *providers.last).rfind("edited prefix\n", 0) == 0);
}

TEST_CASE("every reloadable cache is refreshed before a session is built",
          "[session_registry][hot_reload]") {
    // New sessions read prompt content as it is on disk now: core runs every
    // registered refresh in the funnel, with the session's project root.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    agent::ReloadRegistry reloadables(common::DefaultLogger());
    std::vector<std::filesystem::path> roots;
    reloadables.Register("probe", [&roots](const agent::ReloadScope& scope) {
        roots.push_back(scope.project_root);
        return agent::ReloadReport{{"probe re-read"}, {}};
    });
    fixture.reloadables = &reloadables;
    fixture.Build();

    auto params = Params("s1");
    params.project_root = "/some/project";
    REQUIRE(fixture.registry->Create(std::move(params)) != nullptr);
    REQUIRE(roots.size() == 1);
    CHECK(roots[0] == std::filesystem::path("/some/project"));
}

namespace {

// /reload's mechanism, as a command the worker runs: keeps what it found.
class ReloadProbe : public commands::HarnessCommand {
public:
    std::string_view Name() const override { return "reload"; }
    std::string_view Summary() const override { return "reloads"; }
    std::string_view Usage() const override { return "/reload"; }
    bool FencesTurn() const override { return true; }
    commands::CommandResult Execute(commands::CommandContext& context,
                                    const commands::CommandArgs&) override {
        last = context.session().ReloadPrompt();
        return commands::CommandResult::Ok("reloaded");
    }
    commands::PromptReload last;
};

commands::PromptReload Reload(agent::Session& session, ReloadProbe& probe) {
    agent::QueuedCommand command;
    command.request_id = "reload";
    command.name = "reload";
    REQUIRE(session.SubmitFenced(std::move(command), /*compaction=*/false));
    REQUIRE(session.WaitForIdleForTesting(5s));
    return probe.last;
}

// A registry with /reload and the session it runs in.
// Declared before the fixture, so destroyed after it: its sessions hold the
// command registry and the provider factory until they are gone.
struct ReloadFixture {
    CapturingProviders providers;
    commands::CommandRegistry commands;
    ReloadProbe* probe = nullptr;
    RegistryFixture fixture;

    ReloadFixture() {
        fixture.config.WriteDefaults();
        providers.RegisterInto(fixture.providers);
        auto owned = std::make_unique<ReloadProbe>();
        probe = owned.get();
        commands.Register(std::move(owned));
        fixture.commands = &commands;
    }
};

}  // namespace

TEST_CASE("/reload with nothing changed keeps the request byte-identical",
          "[session_registry][hot_reload]") {
    // Rebuilding what did not change must not cost the prompt cache: the
    // answer says so, and the next request is the same bytes.
    ReloadFixture f;
    f.fixture.Build(/*register_provider_kind=*/false);
    const auto row = f.fixture.db->CreateSession("", "/proj", "build");
    auto session = f.fixture.registry->Create(Params(row.session_id));
    REQUIRE(f.providers.last != nullptr);
    const std::string before = NextSystem(*session, *f.providers.last);

    const auto reload = Reload(*session, *f.probe);
    CHECK(reload.error.empty());
    CHECK_FALSE(reload.request_changed());
    CHECK(reload.sections_changed.empty());
    CHECK(reload.launched_sessions.empty());
    CHECK(NextSystem(*session, *f.providers.last) == before);
}

TEST_CASE("/reload brings an edited preset and prefix into a live session at once",
          "[session_registry][hot_reload]") {
    ReloadFixture f;
    f.fixture.config.Write("prompts/subagent.md", "OLD PREFIX.\n");
    f.fixture.Build(/*register_provider_kind=*/false);
    const auto parent = f.fixture.db->CreateSession("", "/proj", "build");
    session::SessionLinks links;
    links.launched_by_session_id = parent.session_id;
    links.child = true;
    links.system_prefix_prompt = "subagent";
    const auto row = f.fixture.db->CreateSession("", "/proj", "build", std::nullopt, links);
    auto params = Params(row.session_id);
    params.depth = row.depth;
    params.root_session_id = row.root_session_id.value_or("");
    params.launched_by_session_id = parent.session_id;
    params.system_prefix_prompt = "subagent";
    auto session = f.fixture.registry->Create(std::move(params));
    REQUIRE(f.providers.last != nullptr);
    const std::string before = NextSystem(*session, *f.providers.last);
    CHECK(before.rfind("OLD PREFIX.\n\nYou are a build agent.", 0) == 0);

    f.fixture.config.Write("agents/build.md",
                           "---\nname: build\nmodel: main/test-model\n---\nYou build, carefully.\n");
    f.fixture.config.Write("prompts/subagent.md", "NEW PREFIX.\n");
    // Before /reload the session runs what it started with.
    CHECK(NextSystem(*session, *f.providers.last) == before);

    const auto reload = Reload(*session, *f.probe);
    CHECK(reload.error.empty());
    CHECK(reload.system_changed);
    CHECK(reload.system_bytes_before == before.size());
    CHECK(reload.system_bytes_after != reload.system_bytes_before);
    CHECK(reload.tools_added.empty());
    CHECK(reload.tools_removed.empty());
    CHECK(reload.next_request_tokens > 0);
    const std::string after = NextSystem(*session, *f.providers.last);
    CHECK(after.rfind("NEW PREFIX.\n\nYou build, carefully.", 0) == 0);
    CHECK(reload.system_bytes_after == after.size());
}

namespace {

// The tool names of the next request `session` sends.
std::vector<std::string> NextToolNames(agent::Session& session,
                                       testing::FakeLlmProvider& provider) {
    provider.PushResponse(testing::TextResponse("ok"));
    const std::size_t before = provider.requests().size();
    session.SubmitTurn("hi");
    REQUIRE(session.WaitForIdleForTesting(5s));
    REQUIRE(provider.requests().size() == before + 1);
    std::vector<std::string> names;
    for (const auto& tool : provider.requests().back().tools) names.push_back(tool.name);
    return names;
}

// Core's summarize, and a strategy declaring a request tool the way the
// structured plugin's declares record_summary.
void RegisterTwoStrategies(agent::CompactionStrategyRegistry& strategies) {
    REQUIRE(strategies.Register("summarize", agent::MakeSummarizeCompactionStrategy()));
    agent::CompactionStrategy with_tool = agent::MakeSummarizeCompactionStrategy();
    with_tool.request_tools = {llm::ToolDefinition{.name = "record_summary"}};
    REQUIRE(strategies.Register("structured", std::move(with_tool)));
}

}  // namespace

TEST_CASE("a compaction strategy set from /config reaches new sessions at once, a live one at "
          "its /reload",
          "[session_registry][hot_reload][compaction]") {
    // Its request tools are part of the request: a running session taking
    // them at its next turn would re-send the context uncached unasked.
    agent::CompactionStrategyRegistry strategies;
    RegisterTwoStrategies(strategies);
    ReloadFixture f;
    f.fixture.compaction_strategies = &strategies;
    f.fixture.loop_config.compaction_strategy = "summarize";
    f.fixture.Build(/*register_provider_kind=*/false);

    const auto old_row = f.fixture.db->CreateSession("", "/proj", "build");
    auto old_session = f.fixture.registry->Create(Params(old_row.session_id));
    REQUIRE(f.providers.last != nullptr);
    testing::FakeLlmProvider* old_provider = f.providers.last;
    CHECK(NextToolNames(*old_session, *old_provider).empty());

    f.fixture.registry->SetCompactionStrategy("structured");
    CHECK(NextToolNames(*old_session, *old_provider).empty());

    const auto new_row = f.fixture.db->CreateSession("", "/proj", "build");
    auto new_session = f.fixture.registry->Create(Params(new_row.session_id));
    REQUIRE(f.providers.last != nullptr);
    CHECK(NextToolNames(*new_session, *f.providers.last) ==
          std::vector<std::string>{"record_summary"});

    const auto reload = Reload(*old_session, *f.probe);
    CHECK(reload.error.empty());
    CHECK(reload.compaction_strategy_before == "summarize");
    CHECK(reload.compaction_strategy_after == "structured");
    CHECK(reload.tools_added == std::vector<std::string>{"record_summary"});
    CHECK(reload.request_changed());
    CHECK(NextToolNames(*old_session, *old_provider) ==
          std::vector<std::string>{"record_summary"});

    // And back: /reload names the tool removed.
    f.fixture.registry->SetCompactionStrategy("summarize");
    const auto back = Reload(*old_session, *f.probe);
    CHECK(back.compaction_strategy_before == "structured");
    CHECK(back.compaction_strategy_after == "summarize");
    CHECK(back.tools_removed == std::vector<std::string>{"record_summary"});
    CHECK(NextToolNames(*old_session, *old_provider).empty());
}

TEST_CASE("/config's live settings refuse an unregistered compaction strategy and take nothing",
          "[session_registry][compaction][config]") {
    agent::CompactionStrategyRegistry strategies;
    RegisterTwoStrategies(strategies);
    ReloadFixture f;
    f.fixture.compaction_strategies = &strategies;
    f.fixture.loop_config.compaction_strategy = "structured";
    f.fixture.Build(/*register_provider_kind=*/false);

    std::string error;
    CHECK_FALSE(agent::ApplyLiveSettings(
        nlohmann::json{{"compaction", {{"compaction_strategy", "drop-oldest"}}}},
        *f.fixture.presets, *f.fixture.registry, strategies, error));
    CHECK(error.find("'drop-oldest' is not registered") != std::string::npos);
    CHECK(error.find("summarize") != std::string::npos);
    CHECK(error.find("structured") != std::string::npos);
    CHECK(f.fixture.registry->compaction_strategy() == "structured");
    const auto refused_row = f.fixture.db->CreateSession("", "/proj", "build");
    auto refused = f.fixture.registry->Create(Params(refused_row.session_id));
    REQUIRE(f.providers.last != nullptr);
    CHECK(NextToolNames(*refused, *f.providers.last) ==
          std::vector<std::string>{"record_summary"});

    error.clear();
    CHECK(agent::ApplyLiveSettings(
        nlohmann::json{{"compaction", {{"compaction_strategy", "summarize"}}}},
        *f.fixture.presets, *f.fixture.registry, strategies, error));
    CHECK(error.empty());
    CHECK(f.fixture.registry->compaction_strategy() == "summarize");
    const auto taken_row = f.fixture.db->CreateSession("", "/proj", "build");
    auto taken = f.fixture.registry->Create(Params(taken_row.session_id));
    CHECK(NextToolNames(*taken, *f.providers.last).empty());
}

TEST_CASE("an unregistered strategy the server already runs with does not hold back a save",
          "[session_registry][compaction][config]") {
    // The seeded "structured" with its plugin disabled: startup warned, and
    // a /config save of another live field must still apply.
    agent::CompactionStrategyRegistry strategies;
    RegisterTwoStrategies(strategies);
    ReloadFixture f;
    f.fixture.compaction_strategies = &strategies;
    f.fixture.loop_config.compaction_strategy = "gone";
    f.fixture.Build(/*register_provider_kind=*/false);

    std::string error;
    CHECK(agent::ApplyLiveSettings(nlohmann::json{{"default_agent_preset", "build"},
                                                  {"compaction", {{"compaction_strategy", "gone"}}}},
                                   *f.fixture.presets, *f.fixture.registry, strategies, error));
    CHECK(error.empty());
    CHECK(f.fixture.registry->compaction_strategy() == "gone");
}

TEST_CASE("/reload with the strategy unchanged reports no compaction change",
          "[session_registry][hot_reload][compaction]") {
    agent::CompactionStrategyRegistry strategies;
    RegisterTwoStrategies(strategies);
    ReloadFixture f;
    f.fixture.compaction_strategies = &strategies;
    f.fixture.loop_config.compaction_strategy = "structured";
    f.fixture.Build(/*register_provider_kind=*/false);
    const auto row = f.fixture.db->CreateSession("", "/proj", "build");
    auto session = f.fixture.registry->Create(Params(row.session_id));

    const auto reload = Reload(*session, *f.probe);
    CHECK(reload.error.empty());
    CHECK(reload.compaction_strategy_before == "structured");
    CHECK(reload.compaction_strategy_after == "structured");
    CHECK_FALSE(reload.request_changed());
}

TEST_CASE("/reload over a broken edit leaves the session as it was, and says why",
          "[session_registry][hot_reload]") {
    ReloadFixture f;
    f.fixture.Build(/*register_provider_kind=*/false);
    const auto row = f.fixture.db->CreateSession("", "/proj", "build");
    auto session = f.fixture.registry->Create(Params(row.session_id));
    REQUIRE(f.providers.last != nullptr);
    const std::string before = NextSystem(*session, *f.providers.last);

    f.fixture.config.Write("agents/build.md", "---\nname: build\nplugins: {\n---\nbroken\n");
    const auto reload = Reload(*session, *f.probe);
    CHECK(reload.error.find("build") != std::string::npos);
    CHECK(NextSystem(*session, *f.providers.last) == before);
    CHECK(session->preset().key == "build");
}

TEST_CASE("/reload names the live sessions it left alone", "[session_registry][hot_reload]") {
    // Each session reloads in its own tab: a parent's /reload does not reach
    // into the children it launched, and says which those are.
    ReloadFixture f;
    f.fixture.Build(/*register_provider_kind=*/false);
    const auto parent_row = f.fixture.db->CreateSession("", "/proj", "build");
    auto parent = f.fixture.registry->Create(Params(parent_row.session_id));
    session::SessionLinks links;
    links.launched_by_session_id = parent_row.session_id;
    links.child = true;
    const auto child_row =
        f.fixture.db->CreateSession("helper", "/proj", "build", std::nullopt, links);
    auto params = Params(child_row.session_id);
    params.name = "helper";
    params.depth = child_row.depth;
    params.root_session_id = child_row.root_session_id.value_or("");
    params.launched_by_session_id = parent_row.session_id;
    auto child = f.fixture.registry->Create(std::move(params));
    REQUIRE(child != nullptr);

    const auto reload = Reload(*parent, *f.probe);
    CHECK(reload.error.empty());
    CHECK(reload.launched_sessions == std::vector<std::string>{"helper"});
    CHECK(Reload(*child, *f.probe).launched_sessions.empty());
}

TEST_CASE("a session in an untrusted project that ships its own content is told once",
          "[session_registry][trust]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();
    config::ProjectTrust trust(fixture.config.dir / "trusted_projects.json",
                               config::ProjectLocalMode::kTrusted);
    fixture.presets->SetProjectTrust(&trust);

    testing::TempDir project;
    std::filesystem::create_directories(project.path() / ".git");
    std::filesystem::create_directories(project.path() / ".minimal" / "agents");
    { std::ofstream(project.path() / ".minimal" / "agents" / "local.md") << "---\nname: local\n---\nbody\n"; }

    auto notified = [](agent::Session& session) {
        for (const auto& event : testing::DrainEvents(session)) {
            // A notice, never an error: the session runs fine without it.
            CHECK_FALSE(event.has_error());
            if (event.has_notice() &&
                event.notice().message().find("/trust-directory") != std::string::npos) {
                return true;
            }
        }
        return false;
    };

    auto params = Params("s1");
    params.project_root = project.path();
    auto untrusted = fixture.registry->Create(std::move(params));
    REQUIRE(untrusted != nullptr);
    CHECK(notified(*untrusted));

    // Nothing to say when the project ships nothing, or once it is trusted.
    auto bare = Params("s2");
    auto bare_session = fixture.registry->Create(std::move(bare));
    CHECK_FALSE(notified(*bare_session));

    std::string error;
    REQUIRE(trust.Trust(project.path(), error));
    auto again = Params("s3");
    again.project_root = project.path();
    auto trusted = fixture.registry->Create(std::move(again));
    CHECK_FALSE(notified(*trusted));
}

// --- retention sweeper ---------------------------------------------------------

namespace {

session::SessionLinks RetentionLinks(std::string retention_class,
                                     std::optional<std::string> group_id = std::nullopt) {
    session::SessionLinks links;
    links.origin = "headless";
    links.retention_class = std::move(retention_class);
    links.retention_source = "flag";
    links.group_id = std::move(group_id);
    return links;
}

llm::Message UserText(std::string text) {
    return llm::Message{llm::Role::User, {llm::TextBlock{std::move(text)}}};
}

// Moves a row's last activity into the past (the sweeper measures idleness
// from updated_at), through a second connection like any out-of-process
// reader.
void Backdate(const std::filesystem::path& db_path, const std::string& table,
              const std::string& id, std::chrono::hours by) {
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open(db_path.c_str(), &raw) == SQLITE_OK);
    sqlite3_busy_timeout(raw, 5000);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(by).count();
    const std::string sql = "UPDATE " + table + " SET updated_at = updated_at - " +
                            std::to_string(ms) + " WHERE id = '" + id + "';";
    REQUIRE(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(raw);
}

bool Pruned(session::SessionDatabase& db, const std::string& id) {
    const auto row = db.GetSession(id);
    return row && row->pruned_at_unix_ms.has_value();
}

// The registry's sweeper once its startup pass is over: nothing wakes it
// again in these tests (no session leaves, the period is 15 minutes), so the
// passes a test runs are the only ones -- its report is the whole story.
agent::RetentionSweeper& SettledSweeper(RegistryFixture& fixture) {
    agent::RetentionSweeper* sweeper = fixture.registry->retention_sweeper();
    REQUIRE(sweeper != nullptr);
    REQUIRE(testing::WaitForDeadline(5s, [&] { return sweeper->passes_completed() >= 1; }));
    return *sweeper;
}

}  // namespace

TEST_CASE("the startup sweep purges what expired while no server ran, and keeps the rest",
          "[session_registry][retention]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();
    auto& db = *fixture.db;
    const auto scratch =
        db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("scratch"));
    const auto runs =
        db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("runs"));
    const auto kept =
        db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("keep"));
    const auto unknown =
        db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("gone"));
    for (const auto* row : {&scratch, &runs, &kept, &unknown}) {
        db.AppendMessage(row->session_id, UserText("hi"));
        Backdate(db.path(), "sessions", row->session_id, std::chrono::hours(24 * 365));
    }
    // A fresh run of `runs` (7d) is not due.
    const auto fresh =
        db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("runs"));

    fixture.options.retention = config::RetentionSettings{};
    fixture.BuildRegistry();  // the server start
    REQUIRE(testing::WaitForDeadline(5s, [&] { return Pruned(db, scratch.session_id); }));
    REQUIRE(testing::WaitForDeadline(5s, [&] { return Pruned(db, runs.session_id); }));
    // pruned_at is the mark, set before the transcript goes: wait for the
    // pass that set it to finish.
    SettledSweeper(fixture);
    CHECK(db.GetSession(scratch.session_id)->message_count == 0);
    CHECK(db.UnfinishedPurges().empty());
    CHECK_FALSE(Pruned(db, kept.session_id));
    CHECK_FALSE(Pruned(db, unknown.session_id));  // an unknown class keeps
    CHECK_FALSE(Pruned(db, fresh.session_id));
}

TEST_CASE("a purge tells the plugins the sessions it took are gone for good",
          "[session_registry][retention][session_deleted]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();
    struct Deleted final : agent::SessionObserver {
        std::mutex mu;
        std::vector<std::string> ids;
        void OnSessionDeleted(const std::string& session_id) override {
            std::lock_guard lock(mu);
            ids.push_back(session_id);
        }
        std::vector<std::string> Seen() {
            std::lock_guard lock(mu);
            return ids;
        }
    };
    auto deleted = std::make_shared<Deleted>();
    fixture.observers->Register(deleted);
    auto& db = *fixture.db;
    const auto scratch =
        db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("scratch"));
    const auto kept = db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("keep"));
    for (const auto* row : {&scratch, &kept}) {
        db.AppendMessage(row->session_id, UserText("hi"));
        Backdate(db.path(), "sessions", row->session_id, std::chrono::hours(24 * 365));
    }
    fixture.options.retention = config::RetentionSettings{};
    fixture.BuildRegistry();
    SettledSweeper(fixture);
    REQUIRE(Pruned(db, scratch.session_id));
    fixture.observers->WaitForIdleForTesting();
    CHECK(deleted->Seen() == std::vector<std::string>{scratch.session_id});

    // A run record deleted for good says so again (its purge may predate
    // this server); a kept session is never named.
    auto& sweeper = *fixture.registry->retention_sweeper();
    agent::PruneRequest records;
    records.records = true;
    const auto report = sweeper.Run(records);
    CHECK(report.deleted == std::vector<std::string>{scratch.session_id});
    fixture.observers->WaitForIdleForTesting();
    CHECK(deleted->Seen() == std::vector<std::string>{scratch.session_id, scratch.session_id});
}

TEST_CASE("a retention pass is a pending task while it runs, and only then",
          "[session_registry][retention]") {
    testing::TempDir dir;
    session::SessionDatabase db(dir.path() / "sessions.db");
    const auto row =
        db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("scratch"));
    db.AppendMessage(row.session_id, UserText("ran a turn"));  // class 0: due at once

    // The pass parks in its reservation until the test lets it go: the
    // moment "mid-pass" is the test's to choose, not a sleep's.
    std::promise<void> entered;
    std::promise<void> release;
    auto released = release.get_future().share();
    std::atomic<bool> first{true};
    agent::RetentionSweeper::Registry hooks;
    hooks.is_live = [](const std::string&) { return false; };
    hooks.try_reserve = [&](const std::vector<std::string>&) {
        if (first.exchange(false)) entered.set_value();
        released.wait();
        return true;
    };
    hooks.release = [](const std::vector<std::string>&) {};
    lifetime::PendingTasks tasks;
    agent::RetentionSweeper sweeper(db, config::RetentionSettings{}, std::move(hooks),
                                    common::DefaultLogger(), std::chrono::hours(1), &tasks);
    // Destroyed before the sweeper: a failed REQUIRE lets the parked pass go
    // instead of leaving ~RetentionSweeper to join it forever.
    struct Release {
        std::promise<void>& release;
        bool done = false;
        void operator()() {
            if (!done) release.set_value();
            done = true;
        }
        ~Release() { (*this)(); }
    } let_go{release};
    CHECK(tasks.Count() == 0);
    sweeper.Start();  // the startup pass
    REQUIRE(entered.get_future().wait_for(60s) == std::future_status::ready);
    REQUIRE(tasks.Count() == 1);
    CHECK(tasks.Snapshot().front().name == "retention: sweep");

    let_go();
    REQUIRE(testing::WaitForDeadline(60s, [&] { return sweeper.passes_completed() >= 1; }));
    // The idle thread between passes holds nothing.
    CHECK(tasks.Count() == 0);
    sweeper.Stop();
}

TEST_CASE("a retention pass whose pending task is born cancelled purges nothing",
          "[session_registry][retention]") {
    // Begun once shutdown started, the task is cancelled from birth: the
    // pass must notice before its first batch, not after a whole one.
    struct Cancelled final : lifetime::PendingTask {
        bool cancel_requested() const override { return true; }
        bool WaitForCancel(std::chrono::milliseconds) const override { return true; }
    };
    struct Draining final : lifetime::PendingTaskService {
        std::unique_ptr<lifetime::PendingTask> Begin(std::string, lifetime::PendingTaskKind) override {
            return std::make_unique<Cancelled>();
        }
    };
    testing::TempDir dir;
    session::SessionDatabase db(dir.path() / "sessions.db");
    const auto row =
        db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("scratch"));
    db.AppendMessage(row.session_id, UserText("ran a turn"));  // class 0: due at once
    std::atomic<int> reserved{0};
    agent::RetentionSweeper::Registry hooks;
    hooks.is_live = [](const std::string&) { return false; };
    hooks.try_reserve = [&](const std::vector<std::string>&) {
        ++reserved;
        return true;
    };
    hooks.release = [](const std::vector<std::string>&) {};
    Draining tasks;
    agent::RetentionSweeper sweeper(db, config::RetentionSettings{}, std::move(hooks),
                                    common::DefaultLogger(), std::chrono::hours(1), &tasks);
    sweeper.Start();  // the startup pass
    REQUIRE(testing::WaitForDeadline(60s, [&] { return sweeper.passes_completed() >= 1; }));
    sweeper.Stop();
    CHECK(reserved.load() == 0);
    CHECK_FALSE(Pruned(db, row.session_id));
}

TEST_CASE("a fresh, empty class-0 row is not swept from under its own creation",
          "[session_registry][retention]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.options.retention = config::RetentionSettings{};
    fixture.Build();
    const auto row = fixture.db->CreateSession("", "/p", "build", std::nullopt,
                                               RetentionLinks("scratch"));
    CHECK(SettledSweeper(fixture).Run(agent::PruneRequest{}).purged.empty());
    CHECK_FALSE(Pruned(*fixture.db, row.session_id));
}

TEST_CASE("the sweeper skips a live session and purges a class-0 one once it leaves",
          "[session_registry][retention]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.options.retention = config::RetentionSettings{};
    fixture.Build();
    auto& db = *fixture.db;
    // The startup pass runs on its own thread: let it finish before the row
    // exists, or on a slow runner it claims the already-due class-0 row
    // before Create() can make it live.
    agent::RetentionSweeper& sweeper = SettledSweeper(fixture);
    const auto row =
        db.CreateSession("", std::filesystem::temp_directory_path().string(),
                         "build", std::nullopt, RetentionLinks("scratch"));
    db.AppendMessage(row.session_id, UserText("ran a turn"));
    auto session = fixture.registry->Create(Params(row.session_id));
    REQUIRE(session != nullptr);

    const auto report = sweeper.Run(agent::PruneRequest{});
    CHECK(std::find(report.skipped_live.begin(), report.skipped_live.end(), row.session_id) !=
          report.skipped_live.end());
    CHECK_FALSE(Pruned(db, row.session_id));

    // Leaving the registry wakes the sweeper: TTL 0 means "when it ends".
    fixture.registry->Terminate(row.session_id);
    CHECK(testing::WaitForDeadline(5s, [&] { return Pruned(db, row.session_id); }));
}

TEST_CASE("a removal reservation refuses resume and fork until released",
          "[session_registry][retention]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();
    const auto row = fixture.db->CreateSession("", std::filesystem::temp_directory_path().string(),
                                               "build");
    REQUIRE(fixture.registry->TryReserveForRemoval({row.session_id}));
    // All or none: a second claim of the same id fails.
    CHECK_FALSE(fixture.registry->TryReserveForRemoval({row.session_id}));
    const auto resume_params = [&] {
        auto params = Params(row.session_id);
        params.resume = true;
        return params;
    };
    try {
        fixture.registry->Create(resume_params());
        FAIL("resume of a reserved session must be refused");
    } catch (const agent::SessionAlreadyOpen& e) {
        CHECK(std::string(e.what()).find("being pruned") != std::string::npos);
    }
    CHECK_THROWS_WITH(fixture.registry->ForkSession(row.session_id, "", "", std::nullopt,
                                                    std::nullopt, std::nullopt),
                      Catch::Matchers::ContainsSubstring("being pruned"));
    fixture.registry->ReleaseRemoval({row.session_id});
    CHECK(fixture.registry->Create(resume_params()) != nullptr);
    // A live session cannot be claimed at all.
    CHECK_FALSE(fixture.registry->TryReserveForRemoval({row.session_id}));
}

TEST_CASE("a running group is never purged; a finished one goes as a unit",
          "[session_registry][retention][groups]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.options.retention = config::RetentionSettings{};
    fixture.Build();
    auto& db = *fixture.db;
    session::NewGroup request;
    request.name = "review-main";
    request.project_root = "/p";
    const auto group = db.CreateGroup(request);
    // A class-0 planner whose own run ended: the merger will resume it.
    const auto planner = db.CreateSession("", "/p", "plan", std::nullopt,
                                          RetentionLinks("scratch", group.group_id));
    const auto node = db.CreateSession("", "/p", "node", std::nullopt,
                                       RetentionLinks("runs", group.group_id));
    db.AppendMessage(planner.session_id, UserText("plan"));
    Backdate(db.path(), "sessions", node.session_id, std::chrono::hours(24 * 30));
    auto* sweeper = &SettledSweeper(fixture);
    REQUIRE(sweeper != nullptr);

    sweeper->Run(agent::PruneRequest{});
    CHECK_FALSE(Pruned(db, planner.session_id));
    CHECK_FALSE(Pruned(db, node.session_id));

    db.FinishGroup(group.group_id, "partial", "/p/report.md");
    const auto report = sweeper->Run(agent::PruneRequest{});
    CHECK(Pruned(db, planner.session_id));
    CHECK(Pruned(db, node.session_id));
    CHECK(report.purged.size() == 2);
}

TEST_CASE("a finished group with one kept member keeps every member",
          "[session_registry][retention][groups]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.options.retention = config::RetentionSettings{};
    fixture.Build();
    auto& db = *fixture.db;
    session::NewGroup request;
    request.name = "nightly";
    request.project_root = "/p";
    const auto group = db.CreateGroup(request);
    const auto expired = db.CreateSession("", "/p", "node", std::nullopt,
                                          RetentionLinks("scratch", group.group_id));
    db.AppendMessage(expired.session_id, UserText("ran"));
    (void)db.CreateSession("", "/p", "node", std::nullopt,
                           RetentionLinks("keep", group.group_id));
    db.FinishGroup(group.group_id, "ok", "");
    SettledSweeper(fixture).Run(agent::PruneRequest{});
    CHECK_FALSE(Pruned(db, expired.session_id));
}

TEST_CASE("an abandoned running group is closed as done, then its retention applies",
          "[session_registry][retention][groups]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.options.retention = config::RetentionSettings{};
    fixture.Build();
    auto& db = *fixture.db;
    session::NewGroup request;
    request.name = "orphan";
    request.project_root = "/p";
    const auto group = db.CreateGroup(request);
    const auto member = db.CreateSession("", "/p", "node", std::nullopt,
                                         RetentionLinks("scratch", group.group_id));
    db.AppendMessage(member.session_id, UserText("ran"));
    auto* sweeper = &SettledSweeper(fixture);

    // Idle, but not for long enough: still running, nothing purged.
    sweeper->Run(agent::PruneRequest{});
    CHECK(db.GetGroup(group.group_id)->status == "running");
    CHECK_FALSE(Pruned(db, member.session_id));

    Backdate(db.path(), "sessions", member.session_id, std::chrono::hours(48));
    Backdate(db.path(), "groups", group.group_id, std::chrono::hours(48));
    // A dry run previews both halves: the close, and the purge it enables.
    agent::PruneRequest preview;
    preview.dry_run = true;
    const auto previewed = sweeper->Run(preview);
    CHECK(previewed.closed_groups == std::vector<std::string>{group.group_id});
    CHECK(previewed.purged == std::vector<std::string>{member.session_id});
    CHECK(db.GetGroup(group.group_id)->status == "running");
    CHECK_FALSE(Pruned(db, member.session_id));

    const auto report = sweeper->Run(agent::PruneRequest{});
    CHECK(report.closed_groups == std::vector<std::string>{group.group_id});
    CHECK(db.GetGroup(group.group_id)->status == "done");
    CHECK(Pruned(db, member.session_id));
}

TEST_CASE("a prune dry run changes nothing; records mode deletes run records",
          "[session_registry][retention]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.options.retention = config::RetentionSettings{};
    fixture.Build();
    auto& db = *fixture.db;
    const auto kept =
        db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("keep"));
    Backdate(db.path(), "sessions", kept.session_id, std::chrono::hours(24 * 10));
    auto* sweeper = &SettledSweeper(fixture);

    agent::PruneRequest dry;
    dry.dry_run = true;
    dry.older_than_seconds = 24 * 3600;
    dry.classes = {"keep"};  // keep is only touched when named
    CHECK(sweeper->Run(dry).purged == std::vector<std::string>{kept.session_id});
    CHECK_FALSE(Pruned(db, kept.session_id));

    agent::PruneRequest without_keep = dry;
    without_keep.classes.clear();
    CHECK(sweeper->Run(without_keep).purged.empty());

    agent::PruneRequest now = dry;
    now.dry_run = false;
    sweeper->Run(now);
    CHECK(Pruned(db, kept.session_id));

    agent::PruneRequest records;
    records.records = true;
    CHECK(sweeper->Run(records).deleted == std::vector<std::string>{kept.session_id});
    CHECK_FALSE(db.SessionExists(kept.session_id));
}


TEST_CASE("records mode with no page size still deletes one batch and says where next",
          "[session_registry][retention]") {
    testing::TempDir dir;
    session::SessionDatabase db(dir.path() / "sessions.db");
    std::vector<std::string> ids;
    for (std::size_t i = 0; i <= agent::kPurgeSessionsPerPass; ++i) {
        ids.push_back(
            db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("keep")).session_id);
    }
    db.MarkPruned(ids);
    agent::RetentionSweeper::Registry hooks;
    hooks.is_live = [](const std::string&) { return false; };
    hooks.try_reserve = [](const std::vector<std::string>&) { return true; };
    hooks.release = [](const std::vector<std::string>&) {};
    agent::RetentionSweeper sweeper(db, config::RetentionSettings{}, std::move(hooks),
                                    common::DefaultLogger(), std::chrono::hours(1), nullptr);

    agent::PruneRequest records;
    records.records = true;
    const auto first = sweeper.Run(records);
    CHECK(first.deleted.size() == agent::kPurgeSessionsPerPass);
    REQUIRE_FALSE(first.next.empty());
    records.after = first.next;
    const auto second = sweeper.Run(records);
    CHECK(second.deleted.size() == 1);
    CHECK(second.next.empty());
}

TEST_CASE("a resume's release keeps the sweeper off the session until it reopens",
          "[session_registry][retention][regression]") {
    // ReleaseForResume closed the detached session and freed its id; the
    // sweep its termination woke could purge the class-0 transcript before
    // the resume re-reserved it, reopening the session over nothing.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.options.retention = config::RetentionSettings{};
    fixture.Build();
    auto& db = *fixture.db;
    auto& sweeper = SettledSweeper(fixture);
    const auto row =
        db.CreateSession("", std::filesystem::temp_directory_path().string(),
                         "build", std::nullopt, RetentionLinks("scratch"));
    db.AppendMessage(row.session_id, UserText("ran a turn"));
    auto session = fixture.registry->Create(Params(row.session_id));
    const auto handle = Subscribe(*session);
    Unsubscribe(*session, handle);  // detached and idle: a resume may close it
    REQUIRE(session->WaitForIdleForTesting(5s));
    session.reset();

    SECTION("the handoff is claimed by the resume") {
        REQUIRE(fixture.registry->ReleaseForResume(row.session_id));
        // The sweep that runs in the gap: expired, not live -- and refused.
        const auto report = sweeper.Run(agent::PruneRequest{});
        CHECK(std::find(report.skipped_live.begin(), report.skipped_live.end(),
                        row.session_id) != report.skipped_live.end());
        CHECK_FALSE(Pruned(db, row.session_id));
        auto params = Params(row.session_id);
        params.resume = true;
        auto resumed = fixture.registry->Create(std::move(params));
        REQUIRE(resumed != nullptr);
        CHECK(db.GetSession(row.session_id)->message_count == 1);
    }
    SECTION("an unused handoff is released, and the session expires as usual") {
        REQUIRE(fixture.registry->ReleaseForResume(row.session_id));
        fixture.registry->CancelResumeHandoff(row.session_id);
        CHECK(testing::WaitForDeadline(5s, [&] { return Pruned(db, row.session_id); }));
    }
}

TEST_CASE("a resume of a row purged after it was read is refused, not opened empty",
          "[session_registry][retention][regression]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();
    const auto row = fixture.db->CreateSession("", std::filesystem::temp_directory_path().string(),
                                               "build");
    fixture.db->AppendMessage(row.session_id, UserText("hello"));
    fixture.db->MarkPruned({row.session_id});  // the sweep won the race
    auto params = Params(row.session_id);
    params.resume = true;
    CHECK_THROWS_WITH(fixture.registry->Create(std::move(params)),
                      Catch::Matchers::ContainsSubstring("pruned"));
    CHECK(fixture.registry->Find(row.session_id) == nullptr);
    // The refused resume held its reservation only for the attempt.
    CHECK(fixture.registry->TryReserveForRemoval({row.session_id}));
    fixture.registry->ReleaseRemoval({row.session_id});
}

TEST_CASE("a finished group with a live member is skipped whole, never purged in part",
          "[session_registry][retention][groups][regression]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.options.retention = config::RetentionSettings{};
    fixture.Build();
    auto& db = *fixture.db;
    auto& sweeper = SettledSweeper(fixture);
    session::NewGroup request;
    request.name = "batch";
    request.project_root = std::filesystem::temp_directory_path().string();
    const auto group = db.CreateGroup(request);
    const auto ended = db.CreateSession("", request.project_root, "build",
                                        std::nullopt, RetentionLinks("scratch", group.group_id));
    const auto live = db.CreateSession("", request.project_root, "build",
                                       std::nullopt, RetentionLinks("scratch", group.group_id));
    db.AppendMessage(ended.session_id, UserText("done"));
    db.AppendMessage(live.session_id, UserText("still going"));
    db.FinishGroup(group.group_id, "ok", "");
    auto session = fixture.registry->Create(Params(live.session_id));
    REQUIRE(session != nullptr);

    const auto report = sweeper.Run(agent::PruneRequest{});
    CHECK(report.purged.empty());
    CHECK(std::find(report.skipped_live.begin(), report.skipped_live.end(), ended.session_id) !=
          report.skipped_live.end());
    CHECK_FALSE(Pruned(db, ended.session_id));
    CHECK_FALSE(Pruned(db, live.session_id));
}

TEST_CASE("/retention on a child session sets its own class, not its root's",
          "[session_registry][retention]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();
    auto& db = *fixture.db;
    const std::string root_dir = std::filesystem::temp_directory_path().string();
    const auto root_row = db.CreateSession("", root_dir, "build", std::nullopt,
                                           RetentionLinks("keep"));
    const auto sub_row = db.CreateSession("", root_dir, "build", std::nullopt,
                                          testing::ChildOf(root_row.session_id));
    CHECK(sub_row.retention_class == std::optional<std::string>("keep"));
    CHECK(sub_row.retention_source == "inherited");
    auto root = fixture.registry->Create(Params(root_row.session_id));
    auto sub = fixture.registry->Create(OwnedChild(sub_row.session_id, root_row.session_id));
    (void)testing::DrainEvents(*root);
    (void)testing::DrainEvents(*sub);

    std::string error;
    REQUIRE(sub->SetRetention("runs", &error));
    CHECK(db.GetSession(sub_row.session_id)->retention_class ==
          std::optional<std::string>("runs"));
    CHECK(db.GetSession(sub_row.session_id)->retention_source == "user");
    CHECK(db.GetSession(root_row.session_id)->retention_class ==
          std::optional<std::string>("keep"));
    const auto announced_on = [](agent::Session& session) {
        bool announced = false;
        for (const auto& event : testing::DrainEvents(session)) {
            if (event.has_session_metadata() &&
                event.session_metadata().retention_class() == "runs") {
                CHECK(event.session_metadata().retention_seconds() == 7 * 24 * 3600);
                announced = true;
            }
        }
        return announced;
    };
    CHECK(announced_on(*sub));
    CHECK_FALSE(announced_on(*root));
    CHECK_FALSE(sub->SetRetention("forever", &error));
    CHECK(error.find("unknown retention class") != std::string::npos);
}

// --- review fixes ---------------------------------------------------------------

TEST_CASE("a class duration too large to add to a timestamp reads as never, not as expired",
          "[session_registry][retention][regression]") {
    config::RetentionSettings retention;
    retention.classes["forever-ish"] = std::numeric_limits<std::int64_t>::max() / 10;
    const auto at = agent::RetentionSweeper::ExpiresAt(
        retention, std::string("forever-ish"), common::NowMillis());
    REQUIRE(at.has_value());
    CHECK(*at > common::NowMillis());
    // A plain class is unchanged.
    retention.classes["day"] = 24 * 3600;
    CHECK(agent::RetentionSweeper::ExpiresAt(retention, std::string("day"), 1000) ==
          1000 + std::int64_t{24} * 3600 * 1000);
}

TEST_CASE("an unfinished purge tells the plugins before the transcript goes",
          "[session_registry][retention][session_deleted][regression]") {
    // UnfinishedPurges finds only rows that still hold messages: told after
    // the delete, a crash between the two would leave nothing to tell again.
    testing::TempDir dir;
    session::SessionDatabase db(dir.path() / "sessions.db");
    const auto row = db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("keep"));
    db.AppendMessage(row.session_id, UserText("ran a turn"));
    db.MarkPruned({row.session_id});  // the pass that marked it died here
    REQUIRE(db.UnfinishedPurges().size() == 1);

    std::vector<std::int64_t> messages_when_told;
    agent::RetentionSweeper::Registry hooks;
    hooks.is_live = [](const std::string&) { return false; };
    hooks.try_reserve = [](const std::vector<std::string>&) { return true; };
    hooks.release = [](const std::vector<std::string>&) {};
    hooks.removed = [&](const std::vector<std::string>& ids) {
        for (const auto& id : ids) messages_when_told.push_back(db.GetSession(id)->message_count);
    };
    agent::RetentionSweeper sweeper(db, config::RetentionSettings{}, std::move(hooks),
                                    common::DefaultLogger(), std::chrono::hours(1), nullptr);
    sweeper.Run(agent::PruneRequest{});

    REQUIRE(messages_when_told.size() == 1);
    CHECK(messages_when_told.front() == 1);
    CHECK(db.UnfinishedPurges().empty());
}

TEST_CASE("a group member deleted before the mark is not reported purged",
          "[session_registry][retention][groups]") {
    testing::TempDir dir;
    session::SessionDatabase db(dir.path() / "sessions.db");
    session::NewGroup request;
    request.name = "nightly";
    request.project_root = "/p";
    const auto group = db.CreateGroup(request);
    const auto kept = db.CreateSession("", "/p", "node", std::nullopt,
                                       RetentionLinks("scratch", group.group_id));
    const auto gone = db.CreateSession("", "/p", "node", std::nullopt,
                                       RetentionLinks("scratch", group.group_id));
    db.AppendMessage(kept.session_id, UserText("ran"));
    db.AppendMessage(gone.session_id, UserText("ran"));
    db.FinishGroup(group.group_id, "ok", "");

    agent::RetentionSweeper::Registry hooks;
    hooks.is_live = [](const std::string&) { return false; };
    // A delete lands between the candidate listing and the mark.
    hooks.try_reserve = [&](const std::vector<std::string>& ids) {
        if (ids.size() == 2) db.DeleteSessions({gone.session_id});
        return true;
    };
    hooks.release = [](const std::vector<std::string>&) {};
    agent::RetentionSweeper sweeper(db, config::RetentionSettings{}, std::move(hooks),
                                    common::DefaultLogger(), std::chrono::hours(1), nullptr);
    const auto report = sweeper.Run(agent::PruneRequest{});

    CHECK(report.purged == std::vector<std::string>{kept.session_id});
}

TEST_CASE("unfinished purges finish row by row, in the prune's project only",
          "[session_registry][retention][session_deleted]") {
    // One held row no longer holds back the others, and a project-scoped
    // prune leaves another project's rows to a prune of that one.
    testing::TempDir dir;
    session::SessionDatabase db(dir.path() / "sessions.db");
    const auto held_row = db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("keep"));
    const auto free_row = db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("keep"));
    const auto other = db.CreateSession("", "/q", "build", std::nullopt, RetentionLinks("keep"));
    for (const auto* row : {&held_row, &free_row, &other}) {
        db.AppendMessage(row->session_id, UserText("ran a turn"));
    }
    db.MarkPruned({held_row.session_id, free_row.session_id, other.session_id});
    REQUIRE(db.UnfinishedPurges().size() == 3);

    std::vector<std::string> told;
    bool held = true;
    agent::RetentionSweeper::Registry hooks;
    hooks.is_live = [](const std::string&) { return false; };
    hooks.try_reserve = [&](const std::vector<std::string>& ids) {
        return !(held && std::find(ids.begin(), ids.end(), held_row.session_id) != ids.end());
    };
    hooks.release = [](const std::vector<std::string>&) {};
    hooks.removed = [&](const std::vector<std::string>& ids) {
        told.insert(told.end(), ids.begin(), ids.end());
    };
    agent::RetentionSweeper sweeper(db, config::RetentionSettings{}, std::move(hooks),
                                    common::DefaultLogger(), std::chrono::hours(1), nullptr);
    agent::PruneRequest scoped;
    scoped.project_root = "/p";
    sweeper.Run(scoped);
    CHECK(told == std::vector<std::string>{free_row.session_id});
    CHECK(db.UnfinishedPurges().size() == 2);

    held = false;
    told.clear();
    sweeper.Run(agent::PruneRequest{});
    std::sort(told.begin(), told.end());
    std::vector<std::string> rest{held_row.session_id, other.session_id};
    std::sort(rest.begin(), rest.end());
    CHECK(told == rest);
    CHECK(db.UnfinishedPurges().empty());
}

TEST_CASE("an unfinished purge a delete holds is left for the next pass",
          "[session_registry][retention][session_deleted][regression]") {
    // The delete holding the row tells the plugins itself: finishing the
    // purge under it as well told them twice.
    testing::TempDir dir;
    session::SessionDatabase db(dir.path() / "sessions.db");
    const auto row = db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("keep"));
    db.AppendMessage(row.session_id, UserText("ran a turn"));
    db.MarkPruned({row.session_id});
    REQUIRE(db.UnfinishedPurges().size() == 1);

    int told = 0;
    bool held = true;   // a delete of the same row is in flight
    agent::RetentionSweeper::Registry hooks;
    hooks.is_live = [](const std::string&) { return false; };
    hooks.try_reserve = [&](const std::vector<std::string>&) { return !held; };
    hooks.release = [](const std::vector<std::string>&) {};
    hooks.removed = [&](const std::vector<std::string>&) { ++told; };
    agent::RetentionSweeper sweeper(db, config::RetentionSettings{}, std::move(hooks),
                                    common::DefaultLogger(), std::chrono::hours(1), nullptr);
    sweeper.Run(agent::PruneRequest{});
    CHECK(told == 0);
    CHECK(db.UnfinishedPurges().size() == 1);

    held = false;
    sweeper.Run(agent::PruneRequest{});
    CHECK(told == 1);
    CHECK(db.UnfinishedPurges().empty());
}

TEST_CASE("an unfinished purge a delete finished before the claim is not told again",
          "[session_registry][retention][session_deleted][regression]") {
    testing::TempDir dir;
    session::SessionDatabase db(dir.path() / "sessions.db");
    const auto row = db.CreateSession("", "/p", "build", std::nullopt, RetentionLinks("keep"));
    db.AppendMessage(row.session_id, UserText("ran a turn"));
    db.MarkPruned({row.session_id});
    REQUIRE(db.UnfinishedPurges().size() == 1);

    int told = 0;
    agent::RetentionSweeper::Registry hooks;
    hooks.is_live = [](const std::string&) { return false; };
    // The delete, which told the plugins itself, finishes between the
    // sweeper's listing and its claim.
    hooks.try_reserve = [&](const std::vector<std::string>& ids) {
        for (const auto& id : ids) db.DeleteSession(id);
        return true;
    };
    hooks.release = [](const std::vector<std::string>&) {};
    hooks.removed = [&](const std::vector<std::string>&) { ++told; };
    agent::RetentionSweeper sweeper(db, config::RetentionSettings{}, std::move(hooks),
                                    common::DefaultLogger(), std::chrono::hours(1), nullptr);
    sweeper.Run(agent::PruneRequest{});
    CHECK(told == 0);
}

TEST_CASE("a project-scoped prune closes no other project's abandoned group",
          "[session_registry][retention][groups][regression]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.options.retention = config::RetentionSettings{};
    fixture.Build();
    auto& db = *fixture.db;
    // The startup pass over first: an unscoped pass of its own would close
    // both groups before the scoped one runs.
    auto& sweeper = SettledSweeper(fixture);
    const auto abandoned = [&](const std::string& root) {
        session::NewGroup request;
        request.name = "orphan";
        request.project_root = root;
        const auto group = db.CreateGroup(request);
        const auto member = db.CreateSession("", root, "node", std::nullopt,
                                             RetentionLinks("keep", group.group_id));
        Backdate(db.path(), "sessions", member.session_id, std::chrono::hours(48));
        Backdate(db.path(), "groups", group.group_id, std::chrono::hours(48));
        return group.group_id;
    };
    const auto here = abandoned("/p");
    const auto elsewhere = abandoned("/q");

    agent::PruneRequest scoped;
    scoped.project_root = "/p";
    const auto report = sweeper.Run(scoped);

    CHECK(report.closed_groups == std::vector<std::string>{here});
    CHECK(db.GetGroup(here)->status == "done");
    CHECK(db.GetGroup(elsewhere)->status == "running");
}

TEST_CASE("a never-attached session still working outlives the attach guard until it settles",
          "[session_registry][regression]") {
    // A fork's first instruction or a wake runs with no client attached: the
    // guard collects the session once that work is over, never mid-way.
    RegistryFixture fixture(200ms);
    fixture.config.WriteDefaults();
    fixture.Build();
    auto session = fixture.registry->Create(Params("s1"));
    session->SetBackgroundTasksForTesting(1);
    // A sibling past the same guard and idle: reaped, which is the sign the
    // guard has had its look at the busy one too.
    auto idle = fixture.registry->Create(Params("s2"));
    REQUIRE(testing::WaitForDeadline(5s, [&] { return idle->terminated(); }));
    CHECK_FALSE(session->terminated());
    CHECK(fixture.registry->Find("s1") != nullptr);

    session->SetBackgroundTasksForTesting(0);
    CHECK(testing::WaitForDeadline(5s, [&] { return session->terminated(); }));
}

TEST_CASE("a resume of a session deleted after it was read is refused, not opened rowless",
          "[session_registry][resume][regression]") {
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.Build();
    const auto row = fixture.db->CreateSession(
        "", std::filesystem::temp_directory_path().string(), "build");
    fixture.db->AppendMessage(row.session_id, UserText("hello"));
    fixture.db->DeleteSessions({row.session_id});  // a delete won the race
    auto params = Params(row.session_id);
    params.resume = true;
    CHECK_THROWS_WITH(fixture.registry->Create(std::move(params)),
                      Catch::Matchers::ContainsSubstring("deleted"));
    CHECK(fixture.registry->Find(row.session_id) == nullptr);
}

TEST_CASE("a resumed child resolves its preset as a child, as it was started",
          "[session_registry][resume][subagent][regression]") {
    // A child row keeps no model when it ran on its preset's: the resume
    // must resolve the preset the way the start did, or it lands on the
    // default model instead.
    RegistryFixture fixture;
    fixture.config.WriteDefaults();
    fixture.config.Write(
        "providers.json",
        nlohmann::json{{"providers",
                        {{"main",
                          {{"backend", "fake"},
                           {"url", "http://localhost:8080/v1"},
                           {"models", {{"test-model", nlohmann::json::object()},
                                       {"child-model", nlohmann::json::object()}}}}}}}}
            .dump());
    fixture.config.Write("agents/worker.md",
                         "---\nname: worker\nmodel: main/child-model\n---\nYou work.\n");
    fixture.Build();
    const std::string root = std::filesystem::temp_directory_path().string();
    const auto parent_row = fixture.db->CreateSession("", root, "build");
    auto parent = fixture.registry->Create(Params(parent_row.session_id));
    const auto row = fixture.db->CreateSession("", root, "worker", std::nullopt,
                                               testing::ChildOf(parent_row.session_id));
    fixture.db->AppendMessage(row.session_id, UserText("hello"));
    auto params = OwnedChild(row.session_id, parent_row.session_id);
    params.agent_preset = "worker";
    params.resume = true;
    const auto resumed = fixture.registry->Create(std::move(params));
    REQUIRE(resumed != nullptr);
    CHECK(resumed->preset().provider.model_name == "child-model");
}

// --- A pause across a close (sessions.pause_state) ----------------------------
//
// Every way a live session closes is a normal one (idle exit, SIGTERM, the
// reaper, a client's close), so the pause lives on the row: a reopened
// session comes back paused, and still owes what the pause stopped on.

namespace {

// A registry over a real store whose preset offers one tool that parks until
// released (GatedTool), run in bypass so it never asks; the providers each
// session builds are captured. RestartServer is a server restart: the old
// registry shut down (TerminateAll), a new one over the same store.
struct PauseRestartFixture {
    RegistryFixture fixture;
    CapturingProviders providers;
    std::atomic<bool> started{false};
    testing::GatedTool* gate = nullptr;
    std::string id;

    PauseRestartFixture() {
        fixture.config.WriteDefaults();
        fixture.config.Write("agents/build.md",
                             "---\nname: build\nmodel: main/test-model\nplugins:\n"
                             "  pausetest: {}\n---\nYou are a build agent.\n");
        fixture.tools_registry.SetAttribution("pausetest");
        auto tool = std::make_unique<testing::GatedTool>("gate", started);
        gate = tool.get();
        fixture.tools_registry.Register(std::move(tool));
        fixture.tools_registry.ClearAttribution();
        providers.RegisterInto(fixture.providers);
        fixture.Build(/*register_provider_kind=*/false);
        id = fixture.db->CreateSession("", std::filesystem::temp_directory_path().string(),
                                       "build")
                 .session_id;
    }

    std::shared_ptr<agent::Session> Open(bool resume) {
        auto params = Params(id);
        params.resume = resume;
        params.run_mode_override = tools::PermissionRunMode::Bypass;
        auto session = fixture.registry->Create(std::move(params));
        REQUIRE(session != nullptr);
        REQUIRE(providers.last != nullptr);
        return session;
    }

    void RestartServer() {
        fixture.registry->TerminateAll();
        fixture.BuildRegistry();
    }

    session::PauseState Stored() const {
        const auto row = fixture.db->GetSession(id);
        REQUIRE(row.has_value());
        return row->pause_state;
    }
    std::string StoredStop() const {
        const auto row = fixture.db->GetSession(id);
        REQUIRE(row.has_value());
        return row->last_stop_reason;
    }

    // A turn that runs the gate, with a pause landing while it is parked.
    void PauseMidRound(agent::Session& session) {
        providers.last->PushResponse(testing::ToolUseResponse("call-1", "gate"));
        REQUIRE(session.SubmitTurn("go"));
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!started.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(started.load());
        session.SetPaused(true);
    }
};

bool WaitForCalls(const testing::FakeLlmProvider& provider, std::size_t calls) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (provider.call_count() < calls && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    return provider.call_count() >= calls;
}

bool EndsInToolResult(const llm::ChatRequest& request) {
    return !request.messages.empty() && !request.messages.back().content.empty() &&
           std::holds_alternative<llm::ToolResultBlock>(request.messages.back().content.front());
}

}  // namespace

TEST_CASE("a session paused mid-round is paused after a restart, and /resume continues it",
          "[session_registry][pause][resume]") {
    PauseRestartFixture f;
    auto session = f.Open(false);
    f.PauseMidRound(*session);
    f.gate->Release();
    REQUIRE(session->WaitForIdleForTesting(5s));
    // The turn's outcome and its pause, stored together.
    CHECK(f.StoredStop() == "paused");
    CHECK(f.Stored() == session::PauseState::kPausedWithContinuation);
    session.reset();

    f.RestartServer();
    auto reopened = f.Open(true);
    CHECK(reopened->paused());
    REQUIRE(reopened->WaitForIdleForTesting(5s));
    auto& provider = *f.providers.last;
    CHECK(provider.call_count() == 0);   // a reopen starts nothing

    provider.PushResponse(testing::TextResponse("continued"));
    reopened->SetPaused(false);
    REQUIRE(WaitForCalls(provider, 1));
    REQUIRE(reopened->WaitForIdleForTesting(5s));
    CHECK(provider.call_count() == 1);
    // The continuation answers the stored result of the round the pause
    // stopped after.
    CHECK(EndsInToolResult(provider.requests().front()));
    CHECK_FALSE(reopened->paused());
    CHECK(f.Stored() == session::PauseState::kNotPaused);
}

TEST_CASE("an idle pause survives a restart, with nothing to continue",
          "[session_registry][pause][resume]") {
    PauseRestartFixture f;
    auto session = f.Open(false);
    session->SetPaused(true);
    // Stored by the worker, with no provider call.
    REQUIRE(session->WaitForIdleForTesting(5s));
    CHECK(f.Stored() == session::PauseState::kPaused);
    CHECK(f.providers.last->call_count() == 0);
    session.reset();

    f.RestartServer();
    auto reopened = f.Open(true);
    CHECK(reopened->paused());
    reopened->SetPaused(false);
    REQUIRE(reopened->WaitForIdleForTesting(5s));
    CHECK_FALSE(reopened->paused());
    CHECK(f.providers.last->call_count() == 0);   // nothing was owed
    CHECK(f.Stored() == session::PauseState::kNotPaused);
}

TEST_CASE("a stored continuation owed while not paused reopens paused, and runs only on resume",
          "[session_registry][pause][resume]") {
    PauseRestartFixture f;
    f.fixture.db->AppendMessage(f.id, llm::Message{llm::Role::User, {llm::TextBlock{"go"}}});
    f.fixture.db->AppendMessage(
        f.id, llm::Message{llm::Role::Assistant,
                           {llm::ToolUseBlock{"call-1", "gate", nlohmann::json::object()}}});
    f.fixture.db->AppendMessage(
        f.id, llm::Message{llm::Role::User,
                           {llm::ToolResultBlock{"call-1", {llm::TextBlock{"done"}}, false}}});
    REQUIRE(f.fixture.db->UpdatePauseState(f.id, session::PauseState::kContinuationPending));

    auto reopened = f.Open(true);
    CHECK(reopened->paused());
    REQUIRE(reopened->WaitForIdleForTesting(5s));
    auto& provider = *f.providers.last;
    CHECK(provider.call_count() == 0);
    // Written back as what the session holds now.
    CHECK(f.Stored() == session::PauseState::kPausedWithContinuation);

    provider.PushResponse(testing::TextResponse("continued"));
    reopened->SetPaused(false);
    REQUIRE(WaitForCalls(provider, 1));
    REQUIRE(reopened->WaitForIdleForTesting(5s));
    CHECK(EndsInToolResult(provider.requests().front()));
}

TEST_CASE("a cancel clears the stored pause; a close keeps it",
          "[session_registry][pause]") {
    PauseRestartFixture f;
    SECTION("cancel beats pause, on the row too") {
        auto session = f.Open(false);
        session->SetPaused(true);
        REQUIRE(session->WaitForIdleForTesting(5s));
        REQUIRE(f.Stored() == session::PauseState::kPaused);
        session->Cancel();
        REQUIRE(session->WaitForIdleForTesting(5s));
        f.fixture.registry->Terminate(f.id);
        CHECK(f.Stored() == session::PauseState::kNotPaused);
        CHECK_FALSE(f.Open(true)->paused());
    }
    SECTION("a client's close, straight after the pause") {
        auto session = f.Open(false);
        session->SetPaused(true);
        // No wait for the worker's write: the teardown stores what is left.
        f.fixture.registry->Terminate(f.id);
        CHECK(f.Stored() == session::PauseState::kPaused);
        CHECK(f.Open(true)->paused());
    }
}

TEST_CASE("a pause that lands during a tool, closed before the round ends, is kept",
          "[session_registry][pause]") {
    // The SIGTERM shape: shutdown cancels the running round rather than
    // draining it, and owes nothing -- but the person's pause stays.
    PauseRestartFixture f;
    auto session = f.Open(false);
    f.PauseMidRound(*session);
    f.fixture.registry->Terminate(f.id);   // fires the tool's cancel token
    CHECK(f.StoredStop() == "cancelled");
    CHECK(f.Stored() == session::PauseState::kPaused);
    session.reset();

    f.RestartServer();
    auto reopened = f.Open(true);
    CHECK(reopened->paused());
    reopened->SetPaused(false);
    REQUIRE(reopened->WaitForIdleForTesting(5s));
    CHECK(f.providers.last->call_count() == 0);
}

TEST_CASE("a message to a session reopened paused resumes it, and the row follows",
          "[session_registry][pause][resume]") {
    PauseRestartFixture f;
    REQUIRE(f.fixture.db->UpdatePauseState(f.id, session::PauseState::kPaused));
    auto reopened = f.Open(true);
    REQUIRE(reopened->paused());
    f.providers.last->PushResponse(testing::TextResponse("hello"));
    REQUIRE(reopened->SubmitTurn("anyone there?"));
    REQUIRE(reopened->WaitForIdleForTesting(5s));
    CHECK_FALSE(reopened->paused());
    CHECK(f.providers.last->call_count() == 1);
    CHECK(f.Stored() == session::PauseState::kNotPaused);
}

TEST_CASE("a resume that closes the live paused session reopens it paused",
          "[session_registry][pause][resume]") {
    // ReleaseForResume: the detached live session is closed at once for the
    // resume that names it, and the reopen finds the pause on the row.
    PauseRestartFixture f;
    auto session = f.Open(false);
    const auto handle = Subscribe(*session);
    Unsubscribe(*session, handle);
    session->SetPaused(true);
    REQUIRE(session->WaitForIdleForTesting(5s));
    session.reset();

    REQUIRE(f.fixture.registry->ReleaseForResume(f.id));
    CHECK(f.Stored() == session::PauseState::kPaused);
    CHECK(f.Open(true)->paused());
}

TEST_CASE("what arrived while paused survives a restart, and the resume answers it",
          "[session_registry][pause][resume]") {
    PauseRestartFixture f;
    auto session = f.Open(false);
    session->SetPaused(true);
    REQUIRE(session->WaitForIdleForTesting(5s));
    REQUIRE(session->QueueInjectedMessage(
        llm::Message{llm::Role::User, {llm::TextBlock{"<signal source=\"test\">mango</signal>"}}}));
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (f.Stored() != session::PauseState::kPausedWithContinuation &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(f.Stored() == session::PauseState::kPausedWithContinuation);
    CHECK(f.providers.last->call_count() == 0);
    session.reset();

    f.RestartServer();
    auto reopened = f.Open(true);
    CHECK(reopened->paused());
    auto& provider = *f.providers.last;
    REQUIRE(reopened->WaitForIdleForTesting(5s));
    CHECK(provider.call_count() == 0);   // the reopen answers nothing by itself
    provider.PushResponse(testing::TextResponse("MANGO"));
    reopened->SetPaused(false);
    REQUIRE(WaitForCalls(provider, 1));
    REQUIRE(reopened->WaitForIdleForTesting(5s));
    const auto& last = provider.requests().front().messages.back();
    REQUIRE_FALSE(last.content.empty());
    const auto* text = std::get_if<llm::TextBlock>(&last.content.front());
    REQUIRE(text != nullptr);
    CHECK(text->text.find("mango") != std::string::npos);
}

TEST_CASE("a detached paused session holds the server only for a turn held behind the pause",
          "[session_registry][pause]") {
    PauseRestartFixture f;
    auto params = Params(f.id);
    params.pause_auto_resume_on_submit = false;
    auto session = f.fixture.registry->Create(std::move(params));
    REQUIRE(session != nullptr);
    const auto handle = Subscribe(*session);
    Unsubscribe(*session, handle);
    session->SetPaused(true);
    REQUIRE(session->QueueInjectedMessage(
        llm::Message{llm::Role::User, {llm::TextBlock{"<signal source=\"test\">later</signal>"}}}));
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (f.Stored() != session::PauseState::kPausedWithContinuation &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(session->WaitForIdleForTesting(5s));
    // Written down: nothing in memory, the server may go.
    CHECK(session->settled());
    CHECK_FALSE(f.fixture.registry->AnySessionHolds());

    // A message held behind the pause is in memory only: it holds.
    REQUIRE(session->SubmitTurn("wait for me"));
    CHECK_FALSE(session->settled());
    CHECK(f.fixture.registry->AnySessionHolds());
}
