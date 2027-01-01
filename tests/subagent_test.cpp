// Subagent spawning, end to end but in-process: a real SessionRegistry and
// SessionDatabase, real Sessions with worker threads, scripted providers -- no
// socket. The socket tier comes later (headless attach); this tier proves the
// spawn paths themselves:
//
//   - blocking spawn returns the child's final text as the parent's result;
//   - non-blocking completion is injected at a turn boundary;
//   - the concurrency limit is an error the model adapts to, not a queue;
//   - a child runs its own preset's rules in its parent's run mode, with none
//     of its parent's grants, and spawns nothing past the depth limit;
//   - spawning is a permission per target preset;
//   - termination and cancellation unblock a waiting parent instead of hanging.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "minimal/agent/stream_guard.hpp"

#include "deadline.hpp"
#include "minimal/rpc/session_wiring.hpp"
#include "minimal/tools/permission_advisor.hpp"
#include "../plugins/server/commands-core/core_commands.hpp"
#include "fakes.hpp"
#include "session_events.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/agent/session.hpp"
#include "minimal/agent/session_registry.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/agent/child_sessions.hpp"
#include "minimal/agent/signal_router.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "../plugins/server/subagents/spawn_permission_model.hpp"
#include "../plugins/server/subagents/spawn_tool.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/advisor_policy.hpp"
#include "minimal/hooks/hook_dispatcher.hpp"
#include "minimal/llm/turn_notices.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "skill_registry.hpp"
#include "skill_tool.hpp"
#include "skills_model.hpp"
#include "skills_preset.hpp"
#include "task_index.hpp"
#include "task_waiters.hpp"
#include "tasks_endpoint.hpp"
#include "tasks_hub.hpp"
#include "tasks_observer.hpp"
#include "tasks_rpc_service.hpp"
#include "wait_tasks_tool.hpp"
#include "../plugins/server/tasks/permission.hpp"
#include "../plugins/server/node/node_config.hpp"
#include "../plugins/server/node/permission.hpp"
#include "../plugins/server/node/report_failure_tool.hpp"
#include "../plugins/server/node/schema_cache.hpp"
#include "../plugins/server/node/submit_result_tool.hpp"
#include "../plugins/server/node/contract_service.hpp"

using namespace minimal;
using namespace std::chrono_literals;

namespace {

// A parent's injection channel for a test that reads the child, not the
// result staged for the parent: a non-blocking spawn is refused without one.
bool AcceptInjection(llm::Message) { return true; }

// A spawn's answer without the continue line it ends with.
std::string AnswerOf(const std::string& text) {
    const auto at = text.rfind("\n\n[to continue this child: ");
    return at == std::string::npos ? text : text.substr(0, at);
}

constexpr const char* kSubagentPrefix = "SUBAGENT MODE. Report back one final summary.";

// ScriptedProvider (minimal/testing/server/fake_provider.hpp) consumes a SHARED script per
// model key: a blocking child reusing its parent's preset pulls from the
// parent's queue in real time, which is what makes interleaved parent/child
// scripting deterministic.
using Script = testing::ScriptedProviderScript;
using ScriptedProvider = testing::ScriptedProvider;

// --- Fixture --------------------------------------------------------------------

struct SubagentFixture {
    explicit SubagentFixture(std::int64_t limit = 4) : max_concurrent(limit) {
        std::filesystem::create_directories(dir.path() / "agents");
        std::filesystem::create_directories(dir.path() / "prompts");
        std::filesystem::create_directories(workdir);

        Write("providers.json",
              nlohmann::json{{"providers",
                              {{"main",
                                {{"backend", "fake"},
                                 {"url", "http://localhost/v1"},
                                 {"models", {{"parent-script", nlohmann::json::object()}}}}},
                               // Configured, but the factory builds no provider for
                               // it: a start on it fails after its row exists.
                               {"broken",
                                {{"backend", "fake"},
                                 {"url", "http://localhost/v1"},
                                 {"models", {{"no-script", nlohmann::json::object()}}}}},
                               {"childmain",
                                {{"backend", "fake"},
                                 {"url", "http://localhost/v1"},
                                 {"models", {{"child-script", nlohmann::json::object()}}}}}}}}
                  .dump());
        Write("settings.json", nlohmann::json{{"default_agent_preset", "main"},
                                              {"default_model", "main/parent-script"}}
                                   .dump());
        // The permissions every preset resolves against, as plugins register
        // them: the subagents plugin's per-target spawn model (allow from a
        // trusted preset), and a spec standing in for the plugins the fake
        // tools mimic -- read is allowed like tools-fs's, bash, slow and write
        // ask like any tool that runs or changes things.
        permission_models.SetAttribution("subagents");
        permission_models.Register(subagents::MakeSpawnPermissionModel());
        permission_models.SetAttribution("fakes");
        permission_models.RegisterSpec({.tools = {{"read", tools::PermissionMode::AlwaysAllow},
                                                  {"bash", tools::PermissionMode::Ask},
                                                  {"slow", tools::PermissionMode::Ask},
                                                  {"write", tools::PermissionMode::Ask}}});
        permission_models.ClearAttribution();
        // model doubles as the script key: the factory routes each session's
        // provider at its script by it.
        Write("agents/main.md",
              "---\nname: main\nmodel: main/parent-script\nplugins:\n"
              "  subagents: {enabled_tools: [spawn_subagent], permissions: ['*']}\n"
              "  fakes: {enabled_tools: [bash, read, write, slow]}\n"
              "  node: {enabled_tools: [submit_result, report_failure]}\n"
              "  tasks: {enabled_tools: [wait_tasks]}\n---\nYou are the main agent.\n");
        Write("agents/child.md",
              "---\nname: child\nmodel: childmain/child-script\nplugins:\n"
              "  fakes: {enabled_tools: [bash, read, write, slow]}\n"
              "  node: {enabled_tools: [submit_result, report_failure]}\n"
              "  tasks: {enabled_tools: [wait_tasks]}\n"
              "  subagents: {enabled_tools: [spawn_subagent]}\n---\nYou are the child agent.\n");
        // bash: allow at the preset level: a child on it runs bash unprompted,
        // whatever its parent's rules (a child's role is its own).
        Write("agents/child-allow.md",
              "---\nname: child-allow\nmodel: childmain/child-script\nplugins:\n"
              "  fakes: {enabled_tools: [bash, read, write, slow], permissions: {bash: allow}}\n"
              "  node: {enabled_tools: [submit_result, report_failure]}\n"
              "  tasks: {enabled_tools: [wait_tasks]}\n"
              "  subagents: {enabled_tools: [spawn_subagent]}\n---\nYou are the child agent.\n");
        Write("prompts/subagent.md", std::string(kSubagentPrefix) + "\n");

        // Both scripts exist before any provider is constructed: the map is
        // never mutated after this, so concurrent factory calls only read it.
        scripts["parent-script"] = std::make_shared<Script>();
        scripts["child-script"] = std::make_shared<Script>();

        providers.Register("fake", [scripts = this->scripts](const llm::ProviderConfig& cfg)
                                       -> std::unique_ptr<llm::LlmProvider> {
            const auto it = scripts.find(cfg.model_name);
            if (it == scripts.end()) return nullptr;
            return std::make_unique<ScriptedProvider>(it->second);
        });
    }

    // The server's wiring, in its order: the plugins' registrations (the
    // subagents plugin's tool, its builder), the preset registry over the
    // tool vocabulary, the session registry, then core.child_sessions wired
    // to it.
    void Build(std::shared_ptr<tools::PermissionAdvisor> advisor = nullptr,
               bool advisor_inherit = false,
               std::string default_subagent_model = "") {
        subagents::SubagentsConfig config;
        config.max_concurrent = max_concurrent;
        config.max_depth = max_depth;
        config.max_per_run = max_per_run;
        if (!default_subagent_model.empty()) {
            config.default_model = common::SplitModelRef(default_subagent_model);
        }
        plugin_config = std::make_shared<common::LiveValue<subagents::SubagentsConfig>>(config);
        subagents::SpawnDeps deps;
        deps.services = &services;
        deps.config = plugin_config;
        deps.tree = tree;
        deps.choices = choices;
        deps.started = started_point;
        deps.completed = completed_point;
        if (with_plugin) {
            tools.SetAttribution("subagents");
            auto tool = subagents::MakeSpawnTool(std::move(deps));
            spawn_tool = tool.get();
            tools.Register(std::move(tool));
            tools.ClearAttribution();
            // Attributed as the loader does: the builder reads the subagents
            // entry's options.
            skill_extensions.SetAttribution("subagents");
            skill_extensions.AddDefinitionBuilder(
                subagents::kSpawnToolName, subagents::MakeSpawnDefinitionBuilder(&services));
            skill_extensions.ClearAttribution();
        }

        // The tool vocabulary as main.cpp hands it down: what a test
        // registered before Build(), keyed by the plugin it attributed it to.
        presets = std::make_unique<agent::AgentPresetRegistry>(
            dir.path(), config::LoadSettingsConfig(dir.path() / "settings.json"),
            agent::ToolPermissionKeys{tools.PermissionKeys(), tools.PermissionKeysByPlugin()});
        // The skills plugin's seams, as the loader would register them.
        permission_models.SetAttribution("skills");
        permission_models.Register(skills::MakeSkillsPermissionModel());
        permission_models.ClearAttribution();
        skill_extensions.AddDefinitionBuilder(skills::kSkillToolName,
                                              skills::MakeSkillDefinitionBuilder(skill_registry));
        skill_extensions.AddPromptAppendix(skills::MakePreloadAppendix(skill_registry));
        presets->SetPermissionModels(&permission_models, operator_slices);
        presets->SetExtensions(&skill_extensions);
        observers = std::make_unique<agent::SessionObserverRegistry>(common::DefaultLogger());
        db = std::make_unique<session::SessionDatabase>(dir.path() / "sessions.db");
        // A long guard: unattached children are normal here (no client in this
        // tier), and a test parked on a permission prompt must not be reaped
        // mid-assertion. Attach-guard behaviour has its own tests.
        agent::SessionRegistry::Options options;
        options.reaper.initial_attach_guard = 60s;
        options.signal_router = signal_router;
        sessions = std::make_unique<agent::SessionRegistry>(*presets, rpc::FinishSessionWiring,
            plugins::HostRegistries{.tools = &tools,
                                    .providers = &providers,
                                    .commands = commands,
                                    .observers = observers.get(),
                                    .stream_guards = stream_guards},
            *db, loop_config, common::DefaultLogger(), std::move(options));
        child_sessions = std::make_unique<agent::ChildSessions>(common::DefaultLogger());
        agent::ChildSessions::Options child_options;
        child_options.advisor = std::move(advisor);
        child_options.advisor_inherit = advisor_inherit;
        // What reopening a stored child takes (a continue's resume path).
        settings = config::LoadSettingsConfig(dir.path() / "settings.json");
        child_options.settings = &settings;
        child_options.signal_router = signal_router;
        child_sessions->Wire(*sessions, *db, *presets, std::move(child_options));
        services.Provide(agent::kChildSessionServiceName,
                         static_cast<agent::ChildSessionService*>(child_sessions.get()));
        if (signal_router != nullptr) {
            services.Provide(agent::kSignalServiceName,
                             static_cast<agent::SignalService*>(signal_router));
        }
    }

    // Optional; set before Build().
    commands::CommandRegistry* commands = nullptr;
    agent::StreamGuardRegistry* stream_guards = nullptr;
    agent::SignalRouter* signal_router = nullptr;
    hooks::HookPoint started_point;    // the plugin's points, when a test registers them
    hooks::HookPoint completed_point;
    // false: the subagents plugin is disabled -- core alone.
    bool with_plugin = true;
    // The operator's slices, plugin name -> plugins.d "permissions".
    nlohmann::json operator_slices = nlohmann::json::object();
    // plugins.d/subagents.json.
    std::int64_t max_concurrent = 4;
    std::int64_t max_depth = 1;
    std::int64_t max_per_run = 8;
    // Every session's loop settings (a test that fails a provider call drops
    // the retries' backoff).
    agent::LoopConfig loop_config;

    void BuildWithLimit(std::int64_t limit) {
        max_concurrent = limit;
        Build();
    }

    // One spawn_subagent call, run directly the way the parent's tool round
    // would (a test owning the timing of concurrent spawns).
    tools::ToolResult Spawn(const tools::ToolContext& ctx, const nlohmann::json& input) {
        tools::ToolContext call = ctx;
        return spawn_tool->execute(input, call);
    }

    // `model`: the user's pick for the parent (a top-level session runs it,
    // else settings.default_model).
    std::shared_ptr<agent::Session> CreateParent(
        std::optional<tools::PermissionRunMode> run_mode = std::nullopt,
        std::optional<common::ModelRef> model = std::nullopt) {
        const auto row = db->CreateSession("", workdir.string(), "main");
        agent::SessionParams params;
        params.session_id = row.session_id;
        params.agent_preset = "main";
        params.project_root = workdir;
        params.run_mode_override = run_mode;
        params.model_override = std::move(model);
        auto session = sessions->Create(std::move(params));
        // A client is present in every designed flow: the persistent stream
        // DrainQueue() opens on first use is that client.
        return session;
    }

    std::vector<v1::ServerEvent> DrainQueue(const std::shared_ptr<agent::Session>& session) {
        // ONE PERSISTENT subscriber per session, kept across drains: events
        // are per-subscriber now, so a one-shot subscription would miss
        // everything an earlier subscriber already took (it would see a
        // resync notice and an empty backlog instead). The stream's first
        // subscribe also marks the session ever_attached for the reaper.
        auto& entry = streams_[session->info().session_id];
        if (entry.second == nullptr) entry = {session, std::make_unique<testing::SessionStream>(*session)};
        return entry.second->Drain();
    }

    // The stream OWNS its session's shared_ptr: a child the test terminates
    // (and the registry erases) must stay alive until the stream unsubscribes,
    // or the stream's destructor would Unsubscribe through a dangling Session&.
    std::map<std::string, std::pair<std::shared_ptr<agent::Session>,
                                    std::unique_ptr<testing::SessionStream>>>
        streams_;

    // Drains until SessionLaunchedEvent shows up, returning the child id. The
    // event is pushed before the child produces anything, so this is also the
    // attach-obligation starting gun.
    std::optional<std::string> WaitForSubagentStarted(
        const std::shared_ptr<agent::Session>& parent,
                                                      bool* blocking_out = nullptr) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            for (const auto& event : DrainQueue(parent)) {
                if (event.has_session_launched()) {
                    if (blocking_out != nullptr) {
                        *blocking_out = event.session_launched().focus();
                    }
                    return event.session_launched().session_id();
                }
            }
            std::this_thread::sleep_for(5ms);
        }
        return std::nullopt;
    }

    // Answers the next permission request on a session's queue, optionally
    // taking grants. Parks the caller until the prompt is visible.
    std::optional<std::string> WaitForPermissionRequest(
        const std::shared_ptr<agent::Session>& session) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            for (const auto& event : DrainQueue(session)) {
                if (event.has_permission_request()) return event.permission_request().request_id();
            }
            std::this_thread::sleep_for(5ms);
        }
        return std::nullopt;
    }

    void AnswerPermission(agent::Session& session, const std::string& request_id,
                          std::vector<std::string> granted_keys = {}) {
        REQUIRE(testing::Transport(session).pending().Resolve(
            request_id,
            rpc::PermissionAnswer{tools::PermissionDecision::Allow, std::move(granted_keys)}));
    }

    void Write(const std::filesystem::path& relative, const std::string& contents) {
        // Parent directories too: the ctor pre-creates agents/ and prompts/, but
        // a test writing skills/<name>/SKILL.md has no such head start.
        std::filesystem::create_directories(dir.path() / relative.parent_path());
        std::ofstream(dir.path() / relative) << contents;
    }

    testing::TempDir dir;
    std::filesystem::path workdir = dir.path() / "work";
    skills::SkillRegistry skill_registry;
    tools::PermissionModelRegistry permission_models;
    agent::PresetExtensionRegistry skill_extensions;

    // Scans skills/ AFTER a test has written skill files, before Build().
    void LoadSkills() { skill_registry = skills::SkillRegistry::Load(dir.path()); }
    tools::ToolRegistry tools;
    llm::ProviderFactoryRegistry providers;
    std::map<std::string, std::shared_ptr<Script>> scripts;
    std::unique_ptr<agent::AgentPresetRegistry> presets;
    std::unique_ptr<agent::SessionObserverRegistry> observers;
    std::unique_ptr<session::SessionDatabase> db;
    std::unique_ptr<agent::SessionRegistry> sessions;
    plugins::ServiceRegistry services;
    std::unique_ptr<agent::ChildSessions> child_sessions;
    std::shared_ptr<common::LiveValue<subagents::SubagentsConfig>> plugin_config;
    std::shared_ptr<subagents::SpawnTree> tree = std::make_shared<subagents::SpawnTree>();
    std::shared_ptr<subagents::ModelChoices> choices =
        std::make_shared<subagents::ModelChoices>(nullptr);
    tools::Tool* spawn_tool = nullptr;  // owned by `tools`
    config::SettingsConfig settings;    // borrowed by child_sessions
};

// '... with session_id "<id>"]' -- the id a spawn's last line names.
std::string ChildIdOf(const tools::ToolResult& result) {
    constexpr std::string_view kHead = "with session_id \"";
    const auto at = result.content_text.rfind(kHead);
    if (result.is_error || at == std::string::npos) return {};
    const auto from = at + kHead.size();
    return result.content_text.substr(from, result.content_text.find('"', from) - from);
}

const llm::Message* FirstUserMessage(std::span<const llm::Message> messages) {
    for (const auto& message : messages) {
        if (message.role == llm::Role::User) return &message;
    }
    return nullptr;
}

std::string TextOf(const llm::ToolResultBlock& block) {
    std::string out;
    for (const auto& content : block.content) {
        if (const auto* text = std::get_if<llm::TextBlock>(&content)) out += text->text;
    }
    return out;
}

const llm::ToolResultBlock* ResultFor(const session::MessagePage& page,
                                      const std::string& tool_use_id) {
    for (const auto& row : page.messages) {
        for (const auto& part : row.message.content) {
            if (const auto* block = std::get_if<llm::ToolResultBlock>(&part)) {
                if (block->tool_use_id == tool_use_id) return block;
            }
        }
    }
    return nullptr;
}

}  // namespace

// (The tool in isolation -- its input checks, wording and disclosure -- is
// subagents_plugin_test.cpp's.)

TEST_CASE("a per-turn model override borrows another backend for exactly one turn",
          "[subagent][override]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* other_script = fixture.scripts["child-script"].get();

    parent_script->Push(testing::TextResponse("sticky done"));
    other_script->Push(testing::TextResponse("borrowed done"));

    // Turn 1 borrows childmain/child-script; turn 2 is plain.
    agent::QueuedTurn borrowed;
    borrowed.text = "borrow";
    borrowed.model = "childmain/child-script";
    REQUIRE(parent->SubmitTurnWithOverrides(std::move(borrowed)));
    REQUIRE(parent->WaitForIdleForTesting(10s));
    REQUIRE(parent->SubmitTurn("plain"));
    REQUIRE(parent->WaitForIdleForTesting(10s));

    // The borrowed turn's request reached the OTHER script; the plain turn
    // came back to the sticky one.
    REQUIRE(other_script->requests.size() == 1);
    REQUIRE(parent_script->requests.size() == 1);
    CHECK(parent_script->requests[0].model == "parent-script");
    CHECK(other_script->requests[0].model == "child-script");

    // The session's sticky preset and model override are untouched.
    CHECK(parent->preset().model_ref.str() == "main/parent-script");
    CHECK_FALSE(parent->model_override().has_value());
}

TEST_CASE("a per-turn agent override runs one turn on the borrowed preset",
          "[subagent][override]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* other_script = fixture.scripts["child-script"].get();

    parent_script->Push(testing::TextResponse("planner done"));
    parent_script->Push(testing::TextResponse("back home"));

    agent::QueuedTurn borrowed;
    borrowed.text = "plan it";
    // The borrowed preset brings its prompt and policy, not its model: a
    // preset's `model:` applies only when it is spawned as a subagent, so the
    // turn stays on the session's model.
    borrowed.agent_preset = "child";
    REQUIRE(parent->SubmitTurnWithOverrides(std::move(borrowed)));
    REQUIRE(parent->WaitForIdleForTesting(10s));
    REQUIRE(parent->SubmitTurn("plain"));
    REQUIRE(parent->WaitForIdleForTesting(10s));

    CHECK(other_script->requests.empty());
    REQUIRE(parent_script->requests.size() == 2);
    REQUIRE(parent_script->requests[0].system.has_value());
    CHECK(parent_script->requests[0].system->find("You are the child agent.") != std::string::npos);
    REQUIRE(parent_script->requests[1].system.has_value());
    CHECK(parent_script->requests[1].system->find("You are the main agent.") != std::string::npos);
    CHECK(parent->preset().model_ref.str() == "main/parent-script");
    CHECK(parent->info().agent_preset == "main");
}

TEST_CASE("a continue refused early names the preset the turn runs, as a later refusal does",
          "[subagent][override][continue]") {
    // Calls a continue for an unknown child from inside the parent's
    // borrowed turn, where the effective preset is not the sticky one.
    struct ContinueProbe final : tools::Tool {
        explicit ContinueProbe(std::function<void()> run) : run_(std::move(run)) {
            spec_.name = "read";
            spec_.definition.name = spec_.name;
            spec_.definition.description = "probe";
            spec_.definition.input_schema = nlohmann::json::object();
        }
        const tools::ToolSpec& spec() const override { return spec_; }
        tools::ToolResult execute(const nlohmann::json&, tools::ToolContext&) override {
            run_();
            return tools::ToolResult{false, "ok"};
        }
        tools::ToolSpec spec_;
        std::function<void()> run_;
    };
    SubagentFixture fixture;
    std::string parent_id;
    agent::ChildStart refused;
    fixture.tools.Register(std::make_unique<ContinueProbe>([&] {
        agent::ChildSpec spec;
        spec.parent_session_id = parent_id;
        spec.task = "next";
        refused = fixture.child_sessions->Continue("no-such-child", std::move(spec));
    }));
    fixture.Build();
    auto parent = fixture.CreateParent();
    parent_id = parent->info().session_id;
    auto* parent_script = fixture.scripts["parent-script"].get();
    parent_script->Push(testing::ToolUseResponse("probe", "read", nlohmann::json::object()));
    parent_script->Push(testing::TextResponse("done"));

    agent::QueuedTurn borrowed;
    borrowed.text = "probe it";
    borrowed.agent_preset = "child";
    REQUIRE(parent->SubmitTurnWithOverrides(std::move(borrowed)));
    REQUIRE(parent->WaitForIdleForTesting(10s));

    CHECK(refused.error == agent::ChildStartError::kUnknownSession);
    CHECK(refused.preset_key == "child");
    CHECK(parent->info().agent_preset == "main");
}

TEST_CASE("a failing per-turn override fails the turn, not the session",
          "[subagent][override][invariant]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    parent_script->Push(testing::TextResponse("still here"));

    // Unknown model, malformed model, unknown preset -- each fails the turn
    // with a named error on the wire, and the session keeps working.
    for (const char* bad_model : {"childmain/nope", "noslash"}) {
        agent::QueuedTurn turn;
        turn.text = "borrow";
        turn.model = bad_model;
        REQUIRE(parent->SubmitTurnWithOverrides(std::move(turn)));
        REQUIRE(parent->WaitForIdleForTesting(10s));
        const auto events = fixture.DrainQueue(parent);
        bool saw_named_error = false;
        for (const auto& event : events) {
            if (event.has_error() &&
                event.error().message().find("per-turn override failed") != std::string::npos) {
                saw_named_error = true;
            }
        }
        CHECK(saw_named_error);
    }
    agent::QueuedTurn bad_agent;
    bad_agent.text = "borrow";
    bad_agent.agent_preset = "no-such-preset";
    REQUIRE(parent->SubmitTurnWithOverrides(std::move(bad_agent)));
    REQUIRE(parent->WaitForIdleForTesting(10s));

    // And the next plain turn runs on the sticky model, untouched by the
    // failed borrows (the restore guard fired on every exit path).
    REQUIRE(parent->SubmitTurn("plain"));
    REQUIRE(parent->WaitForIdleForTesting(10s));
    REQUIRE(parent_script->requests.size() == 1);
    CHECK(parent_script->requests[0].model == "parent-script");
}

// --- blocking spawn ---------------------------------------------------------------

TEST_CASE("a blocking subagent returns its final text as the parent's tool result",
          "[subagent][blocking]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();

    // The child uses the parent's own preset, so both consume ONE shared queue
    // in real time: parent call 1 (the spawn), the child's only call, parent
    // call 2. The blocking wait is what forces that order.
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"agent_preset", "main"}, {"task", "do the thing"}}));
    parent_script->Push(testing::TextResponse("child result"));
    parent_script->Push(testing::TextResponse("parent done"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    // Transcript: user, assistant(spawn), user(tool_result = child's text),
    // assistant. The child's whole life is the middle two rows of its own.
    const auto& stored = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    REQUIRE(stored.messages.size() == 4);
    // Page is descending by seq; oldest last.
    const auto& result_message = stored.messages[1].message;
    REQUIRE(result_message.role == llm::Role::User);
    REQUIRE(result_message.content.size() == 1);
    const auto& block = std::get<llm::ToolResultBlock>(result_message.content.front());
    CHECK(block.tool_use_id == "call-spawn");
    CHECK_FALSE(block.is_error);
    CHECK(AnswerOf(TextOf(block)) == "child result");

    // The child row exists, points at its parent, and was named from the task.
    bool blocking_flag = false;
    const auto child_id = fixture.WaitForSubagentStarted(parent, &blocking_flag);
    REQUIRE(child_id.has_value());
    CHECK(blocking_flag);
    const auto child_row = fixture.db->GetSession(*child_id);
    REQUIRE(child_row.has_value());
    // A launched run of its parent, in its unit, at depth 1.
    CHECK(child_row->launched_by_session_id == parent->info().session_id);
    CHECK(child_row->root_session_id == parent->info().session_id);
    CHECK(child_row->depth == 1);
    CHECK(child_row->origin == "subagent");
    CHECK(child_row->name == "do the thing");
    // The blocking child's turn has ENDED: it is finished (its result was the
    // tool result above) and holds no concurrency slot, but stays in the
    // registry until its client's stream closes it.
    const auto child_session = fixture.sessions->Find(*child_id);
    REQUIRE(child_session != nullptr);
    CHECK(child_session->owned() == false);
    CHECK(fixture.sessions->ChildCount(parent->info().session_id) == 0);

    // The child's one provider call: prefixed system prompt, the task as its
    // seed, and NO spawn_subagent among its tools even though its tools list is
    // "*" and the tool is registered: at max_depth 1 the plugin withholds it
    // from the child (ChildSpec::withheld_tools). Drop that and this fails.
    const auto& requests = parent_script->requests;
    REQUIRE(requests.size() == 3);
    const auto& child_request = requests[1];
    REQUIRE(child_request.system.has_value());
    CHECK(child_request.system->rfind(kSubagentPrefix, 0) == 0);
    REQUIRE(FirstUserMessage(child_request.messages) != nullptr);
    CHECK(std::get<llm::TextBlock>(FirstUserMessage(child_request.messages)->content.front())
              .text == "do the thing");
    for (const auto& def : child_request.tools) {
        CHECK(def.name != "spawn_subagent");
    }
    // ...while the parent DID have it.
    bool parent_had_spawn = false;
    for (const auto& def : requests[0].tools) {
        if (def.name == "spawn_subagent") parent_had_spawn = true;
    }
    CHECK(parent_had_spawn);

    // And the parent's next request saw the result in its history.
    const auto& parent_second = requests[2];
    bool saw_result = false;
    for (const auto& message : parent_second.messages) {
        for (const auto& content : message.content) {
            if (const auto* result = std::get_if<llm::ToolResultBlock>(&content)) {
                if (result->tool_use_id == "call-spawn") saw_result = true;
            }
        }
    }
    CHECK(saw_result);
}

TEST_CASE("a subagent cut off by a stream guard is an error result for its parent",
          "[subagent][blocking][stream_guard]") {
    // Whatever text the child left was cut off, not an answer: the parent
    // must not take it for a result.
    struct StopOnLoop final : agent::StreamGuardFactory {
        std::unique_ptr<agent::StreamGuard> Begin(const agent::StreamGuardRequest&) override {
            struct Guard final : agent::StreamGuard {
                std::optional<agent::StreamStop> OnDelta(agent::StreamChannel,
                                                         std::string_view delta) override {
                    if (delta != "LOOP") return std::nullopt;
                    return agent::StreamStop{"looping", nullptr, /*code=*/""};
                }
            };
            return std::make_unique<Guard>();
        }
    };
    agent::StreamGuardRegistry guards(common::DefaultLogger());
    guards.SetAttribution("looper");
    guards.Register(std::make_shared<StopOnLoop>());
    guards.ClearAttribution();
    SubagentFixture fixture;
    fixture.stream_guards = &guards;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* script = fixture.scripts["parent-script"].get();
    script->Push(testing::ToolUseResponse("call-spawn", "spawn_subagent", {{"agent_preset", "main"}, {"task", "loop"}}));
    script->Push(testing::TextResponse("LOOP LOOP"),
                 {llm::StreamEvent{llm::MessageStartEvent{"m-1", "parent-script"}},
                  llm::StreamEvent{llm::TextDeltaEvent{0, "LOOP"}}});
    script->Push(testing::TextResponse("parent done"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    const auto& stored = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    REQUIRE(stored.messages.size() == 4);
    const auto& block =
        std::get<llm::ToolResultBlock>(stored.messages[1].message.content.front());
    CHECK(block.is_error);
    // The guard's reason is the user's (it may point at the plugin's
    // config): the parent model reads that the child stopped, not why.
    CHECK(TextOf(block).find("subagent was stopped before it finished") != std::string::npos);
    CHECK(TextOf(block).find("looper") == std::string::npos);

    // The child's own stream says why its turn stopped.
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    bool said = false;
    for (const auto& event : fixture.DrainQueue(child)) {
        if (event.has_error() &&
            event.error().message().find("the turn was stopped by plugin 'looper'") != std::string::npos) {
            said = true;
        }
    }
    CHECK(said);
}

TEST_CASE("a blocking subagent's failure reaches its parent with the reason",
          "[subagent][blocking][failed_turn]") {
    // The parent used to read "subagent failed to produce a result" whatever
    // went wrong, and could not tell a backend blip from a refused request.
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* script = fixture.scripts["parent-script"].get();
    script->Push(testing::ToolUseResponse("call-spawn", "spawn_subagent", {{"agent_preset", "main"}, {"task", "do it"}}));
    script->Push(llm::LlmError(llm::LlmErrorCategory::RequestError, "prompt is too long", 400));
    script->Push(testing::TextResponse("parent done"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    const auto& stored = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    REQUIRE(stored.messages.size() == 4);
    const auto& block =
        std::get<llm::ToolResultBlock>(stored.messages[1].message.content.front());
    CHECK(block.is_error);
    const std::string text = TextOf(block);
    CHECK(text.find("subagent failed: prompt is too long") != std::string::npos);
    CHECK(text.find("not transient") != std::string::npos);
}

TEST_CASE("a non-blocking subagent's transient failure says a later spawn may succeed",
          "[subagent][nonblocking][failed_turn]") {
    SubagentFixture fixture;
    fixture.loop_config.max_retries = 0;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "work in the background"}, {"blocking", false}, {"agent_preset", "child"}}));
    parent_script->Push(testing::TextResponse("parent continues"));
    child_script->Push(llm::LlmError(llm::LlmErrorCategory::ServerError, "overloaded", 529));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    REQUIRE(child->WaitForIdleForTesting(10s));

    // The staged result, read by the parent's next turn.
    parent_script->Push(testing::TextResponse("turn two"));
    parent->SubmitTurn("next");
    REQUIRE(parent->WaitForIdleForTesting(10s));
    bool saw_result = false;
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 100);
    for (const auto& stored : page.messages) {
        for (const auto& content : stored.message.content) {
            const auto* text = std::get_if<llm::TextBlock>(&content);
            if (text == nullptr || !text->text.starts_with(common::kTaskResultTag)) continue;
            saw_result = true;
            CHECK(text->text.find("status=\"error\"") != std::string::npos);
            CHECK(text->text.find("subagent failed: overloaded") != std::string::npos);
            CHECK(text->text.find("may succeed if you spawn it again later") != std::string::npos);
        }
    }
    CHECK(saw_result);
}

TEST_CASE("a non-blocking subagent's later result says how to continue the child",
          "[subagent][nonblocking]") {
    // The acknowledgement carried the continue line and the result did not,
    // though the result may land turns later, the acknowledgement compacted
    // away by then. Now the result ends with it too.
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "work in the background"}, {"blocking", false}, {"agent_preset", "child"}}));
    parent_script->Push(testing::TextResponse("parent continues"));
    child_script->Push(testing::TextResponse("background answer"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    REQUIRE(child->WaitForIdleForTesting(10s));

    parent_script->Push(testing::TextResponse("turn two"));
    parent->SubmitTurn("next");
    REQUIRE(parent->WaitForIdleForTesting(10s));
    std::string result;
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 100);
    for (const auto& stored : page.messages) {
        for (const auto& content : stored.message.content) {
            const auto* text = std::get_if<llm::TextBlock>(&content);
            if (text != nullptr && text->text.starts_with(common::kTaskResultTag)) {
                result = text->text;
            }
        }
    }
    REQUIRE_FALSE(result.empty());
    CHECK(result.find("status=\"ok\"") != std::string::npos);
    // The line names the child's preset too: a model copying it must not
    // guess the required agent_preset, and a wrong one switches the child.
    std::string expected = "background answer\n\n[to continue this child: spawn_subagent with "
                           "session_id \"";
    expected += *child_id;
    expected += "\" and agent_preset \"child\"]\n</task-result>";
    CHECK(result.find(expected) != std::string::npos);
}

TEST_CASE("subagents.completed classifies a submitted result as the parent does",
          "[subagent][blocking][hooks]") {
    // A child that answers through a tool (a node's submit_result) ends
    // EndTurn with no text. The parent is told it succeeded; the hook used its
    // own rule -- not EndTurn, or no text -- and reported an error.
    testing::TempDir hook_dir;
    const auto record = hook_dir.path() / "completed.json";
    const auto started_record = hook_dir.path() / "started.json";
    config::HookActionConfig action;
    action.on = subagents::kCompletedPoint;
    action.command = "cat > '" + record.string() + "'";
    config::HookActionConfig started_action;
    started_action.on = subagents::kStartedPoint;
    started_action.command = "cat > '" + started_record.string() + "'";
    config::HooksConfig hooks_config;
    hooks_config.hooks.push_back(std::move(action));
    hooks_config.hooks.push_back(std::move(started_action));
    hooks::HookDispatcher dispatcher(common::DefaultLogger());
    SubagentFixture fixture;
    // The plugin's points, registered before hooks.json is applied -- the
    // loader's order.
    fixture.started_point =
        dispatcher.RegisterPoint({subagents::kStartedPoint, /*veto_capable=*/false, {}});
    fixture.completed_point = dispatcher.RegisterPoint(
        {subagents::kCompletedPoint, /*veto_capable=*/false, {"stop_reason"}});
    // Both actions bind: no "unknown point" among what Configure says.
    for (const auto& warning : dispatcher.Configure(hooks_config)) {
        CHECK(warning.find("unknown") == std::string::npos);
    }

    // "read" is allowed outright, so the child runs it unasked.
    auto submit = std::make_unique<testing::FakeTool>("read", "submitted");
    submit->set_turn_result(nlohmann::json{{"answer", 42}});
    fixture.tools.Register(std::move(submit));
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"agent_preset", "main"}, {"task", "answer it"}}));
    parent_script->Push(testing::ToolUseResponse("call-submit", "read", {{"path", "x"}}));
    parent_script->Push(testing::TextResponse("parent done"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    // Observe-only points dispatch asynchronously.
    nlohmann::json payload;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        std::ifstream in(record);
        payload = nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
        if (payload.is_object()) break;
        std::this_thread::sleep_for(20ms);
    }
    REQUIRE(payload.is_object());
    CHECK(payload["is_error"] == false);
    CHECK(payload["stop_reason"] == "end_turn");

    // subagents.started carried the spawn as the parent asked for it.
    nlohmann::json started;
    const auto started_deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < started_deadline) {
        std::ifstream in(started_record);
        started = nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
        if (started.is_object()) break;
        std::this_thread::sleep_for(20ms);
    }
    REQUIRE(started.is_object());
    CHECK(started["parent_session_id"] == parent->info().session_id);
    CHECK(started["task"] == "answer it");
    CHECK(started["blocking"] == true);
    CHECK(started["agent_preset"] == "main");
    CHECK(started["child_session_id"] == payload["child_session_id"]);
}

// --- non-blocking spawn -------------------------------------------------------------

TEST_CASE("a non-blocking subagent's completion is injected at a turn boundary",
          "[subagent][nonblocking]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();

    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "work in the background"}, {"blocking", false}, {"agent_preset", "child"}}));
    parent_script->Push(testing::TextResponse("parent continues"));
    child_script->Push(testing::TextResponse("background result"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    bool blocking_flag = true;
    const auto child_id = fixture.WaitForSubagentStarted(parent, &blocking_flag);
    REQUIRE(child_id.has_value());
    CHECK_FALSE(blocking_flag);

    // The acknowledgment is NOT the child's result. Found by content rather than
    // position: a fast child's completion injection can land in this same turn,
    // shifting rows.
    {
        const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
        bool saw_ack = false;
        for (const auto& stored : page.messages) {
            if (stored.message.role != llm::Role::User) continue;
            for (const auto& content : stored.message.content) {
                const auto* result = std::get_if<llm::ToolResultBlock>(&content);
                if (result == nullptr || result->tool_use_id != "call-spawn") continue;
                if (TextOf(*result).find("started") != std::string::npos) {
                    saw_ack = true;
                    CHECK_FALSE(result->is_error);
                }
            }
        }
        CHECK(saw_ack);
    }

    // Let the child finish, then run a second parent turn: the completion must
    // reach the parent's history whole -- never between a tool_use and its
    // tool_result, which would be a hard 400 on both wire formats.
    auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    REQUIRE(child->WaitForIdleForTesting(10s));

    parent_script->Push(testing::TextResponse("turn two"));
    parent->SubmitTurn("next");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    std::vector<llm::Message> history;
    {
        auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 100);
        for (auto it = page.messages.rbegin(); it != page.messages.rend(); ++it) {
            history.push_back(it->message);
        }
    }

    bool saw_injection = false;
    for (std::size_t i = 0; i < history.size(); ++i) {
        const auto& message = history[i];
        if (message.role != llm::Role::User) continue;
        for (const auto& content : message.content) {
            // The ack already answered "call-spawn"; the child's actual text
            // arrives as a task-result notification, never a second tool_result.
            if (const auto* second = std::get_if<llm::ToolResultBlock>(&content)) {
                if (second->tool_use_id == "call-spawn") {
                    CHECK(TextOf(*second).find("started") != std::string::npos);
                }
            }
            const auto* text = std::get_if<llm::TextBlock>(&content);
            if (text == nullptr || !text->text.starts_with(common::kTaskResultTag)) continue;
            if (text->text.find("tool_use_id=\"call-spawn\"") != std::string::npos &&
                text->text.find("background result") != std::string::npos) {
                saw_injection = true;
                CHECK(text->text.find("status=\"ok\"") != std::string::npos);
            }
        }
        // Boundary invariant, checked at every assistant tool call: the message
        // after an assistant message's tool_use blocks is the user message
        // holding their results -- nothing injected in between.
        if (message.role == llm::Role::Assistant && i + 1 < history.size()) {
            for (const auto& content : message.content) {
                const auto* use = std::get_if<llm::ToolUseBlock>(&content);
                if (use == nullptr) continue;
                const auto& next = history[i + 1];
                REQUIRE(next.role == llm::Role::User);
                bool paired = false;
                for (const auto& next_content : next.content) {
                    if (const auto* r = std::get_if<llm::ToolResultBlock>(&next_content)) {
                        if (r->tool_use_id == use->id) paired = true;
                    }
                }
                CHECK(paired);
            }
        }
    }
    CHECK(saw_injection);
}

// --- limits ---------------------------------------------------------------------

// Polls until `done` or the deadline. Spawn results land on other threads'
// workers, so every wait here names what it waited on and cannot wedge.
bool WaitForSpawned(const std::function<bool()>& done,
                    std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

TEST_CASE("an over-limit spawn is an error result, not a queue", "[subagent][limit]") {
    SubagentFixture fixture;
    fixture.BuildWithLimit(1);
    // The admitted child parks on a permission prompt for the whole turn, so
    // its slot is held for the duration of the assertion. (The child's script
    // used to be a plain text response -- which made the child's turn finish
    // in microseconds, and the test's determinism then rested on the admission
    // ticket never being released: with the ticket working, the sibling spawn
    // can legitimately arrive after the first child has finished and free its
    // slot. Holding the child live is what pins "concurrent".)
    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("slow"));
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();

    llm::ChatResponse two_spawns;
    two_spawns.content.push_back(llm::ToolUseBlock{
        "sp1", "spawn_subagent",
        {{"task", "first"}, {"blocking", false}, {"agent_preset", "child"}}});
    two_spawns.content.push_back(llm::ToolUseBlock{
        "sp2", "spawn_subagent",
        {{"task", "second"}, {"blocking", false}, {"agent_preset", "child"}}});
    two_spawns.stop_reason = llm::StopReason::ToolUse;
    two_spawns.usage.input_tokens = 10;
    two_spawns.usage.output_tokens = 5;

    llm::ChatResponse child_parks;
    child_parks.content.push_back(llm::ToolUseBlock{"t1", "slow", nlohmann::json::object()});
    child_parks.stop_reason = llm::StopReason::ToolUse;

    parent_script->Push(std::move(two_spawns));
    parent_script->Push(testing::TextResponse("adapted"));
    child_script->Push(std::move(child_parks));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    // One child live, one spawn refused with a reason the model can act on.
    CHECK(fixture.sessions->ChildCount(parent->info().session_id) == 1);

    // The two results, found by content rather than position: whether the live
    // child's completion injection landed during this turn shifts rows. Under
    // parallel dispatch WHICH call wins the admission ticket is genuinely
    // nondeterministic (sibling spawns execute concurrently, and the pool does
    // not order concurrent starts), so the assertion is "exactly one refused",
    // never "the second one".
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    bool saw_results = false;
    for (const auto& stored : page.messages) {
        if (stored.message.role != llm::Role::User || stored.message.content.size() != 2) {
            continue;
        }
        const auto* first = std::get_if<llm::ToolResultBlock>(&stored.message.content[0]);
        const auto* second = std::get_if<llm::ToolResultBlock>(&stored.message.content[1]);
        if (first == nullptr || second == nullptr) continue;
        if (first->tool_use_id != "sp1" || second->tool_use_id != "sp2") continue;
        saw_results = true;
        const bool first_refused = first->is_error;
        const bool second_refused = second->is_error;
        // Exactly one admission, exactly one refusal naming the limit.
        CHECK((first_refused ^ second_refused));
        const auto& refused = first_refused ? *first : *second;
        const auto& admitted = first_refused ? *second : *first;
        CHECK(TextOf(refused).find("limit") != std::string::npos);
        CHECK_FALSE(admitted.is_error);
    }
    CHECK(saw_results);
    // The parked child holds its slot until teardown; TerminateAll unblocks
    // its worker from the permission wait and reaps everything.
    fixture.sessions->TerminateAll();
}

TEST_CASE("a refused spawn leaves nothing counted", "[subagent][limit][regression]") {
    // An admission refused -- the limit reached, the depth exceeded, a preset
    // the allow-list refuses after admission -- must give its place back:
    // every distinct parent (session ids are unique ULIDs, never reused) that
    // ever hit a refusal once would otherwise hold a count for the life of
    // the process.
    SubagentFixture fixture;
    fixture.BuildWithLimit(1);
    for (int i = 0; i < 5; ++i) {
        auto parent = fixture.CreateParent();
        tools::ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = parent->info().session_id;
        ctx.schedule_injection = AcceptInjection;  // refused at admission, not before
        ctx.tool_use_id = "tu-" + std::to_string(i);
        const auto result = fixture.Spawn(
            ctx, {{"task", "task"}, {"agent_preset", "nonexistent"}, {"blocking", false}});
        REQUIRE(result.is_error);
    }
    CHECK(fixture.tree->LiveForTesting() == 0);
}

TEST_CASE("sequential spawns past the limit keep succeeding", "[subagent][limit]") {
    // The admission ticket once leaked on every SUCCESSFUL spawn: its guard
    // skipped the decrement when the success path marked it released, so the
    // count inflated permanently and after max_concurrent_subagents spawns --
    // even sequential ones, each long finished before the next -- every future
    // spawn refused with "limit reached". The limit means CONCURRENT; this is
    // that regression.
    SubagentFixture fixture;
    fixture.BuildWithLimit(4);
    auto parent = fixture.CreateParent();
    auto* child_script = fixture.scripts["child-script"].get();

    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = parent->info().session_id;
    ctx.schedule_injection = AcceptInjection;  // a non-blocking spawn needs one

    for (int i = 0; i < 10; ++i) {
        child_script->Push(testing::TextResponse("result " + std::to_string(i)));
        ctx.tool_use_id = "tu-" + std::to_string(i);
        const auto outcome = fixture.Spawn(ctx, {{"task", "task " + std::to_string(i)},
                                                 {"agent_preset", "child"},
                                                 {"blocking", false}});
        if (outcome.is_error) FAIL("spawn " << i << " refused: " << outcome.content_text);
        // Drain each child before the next spawn so at most one is ever live:
        // far below the limit of 4, which is what isolates the ticket leak
        // from genuine concurrency.
        REQUIRE(WaitForSpawned([&] {
            const auto child = fixture.sessions->Find(ChildIdOf(outcome));
            return child != nullptr && child->owned() == false;
        }));
    }
    fixture.sessions->TerminateAll();
}

TEST_CASE("a finished child's open tab does not consume a concurrency slot",
          "[subagent][limit]") {
    // A finished child stays in the registry until its client's stream closes
    // it -- the natural thing for a TUI that wants to keep reading the output.
    // Counting it made the limit mean "children not yet reaped"; the slot must
    // free when the child's single turn ends.
    SubagentFixture fixture;
    fixture.BuildWithLimit(1);
    auto parent = fixture.CreateParent();
    auto* child_script = fixture.scripts["child-script"].get();

    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = parent->info().session_id;
    ctx.schedule_injection = AcceptInjection;  // a non-blocking spawn needs one
    const auto spawn = [&](int i) {
        child_script->Push(testing::TextResponse("result"));
        ctx.tool_use_id = "tu-" + std::to_string(i);
        return fixture.Spawn(ctx,
                             {{"task", "task"}, {"agent_preset", "child"}, {"blocking", false}});
    };

    const auto first = spawn(1);
    REQUIRE_FALSE(first.is_error);
    REQUIRE(WaitForSpawned([&] {
        const auto child = fixture.sessions->Find(ChildIdOf(first));
        return child != nullptr && child->owned() == false;
    }));
    // Still in the registry -- nothing reaped it -- and still holding no slot
    // (the plugin gives it back in the child's completion, a moment after
    // the session reads finished).
    REQUIRE(fixture.sessions->Find(ChildIdOf(first)) != nullptr);
    REQUIRE(WaitForSpawned([&] { return fixture.tree->LiveForTesting() == 0; }, 30s));

    const auto second = spawn(2);
    INFO("second spawn: " << second.content_text);
    CHECK_FALSE(second.is_error);
    fixture.sessions->TerminateAll();
}

TEST_CASE("five concurrent sibling spawns against one live child admit exactly one",
          "[subagent][limit]") {
    // The ticket exists for the window where a spawn is in flight but its
    // child is not yet countable in ChildCount; the ChildCount read sharing
    // the admission lock is what keeps the two halves from interleaving. A
    // child parked on a permission prompt holds its slot deterministically, so
    // every concurrent sibling must see either the child or the ticket and
    // refuse -- never neither.
    SubagentFixture fixture;
    fixture.BuildWithLimit(1);
    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("slow"));
    auto parent = fixture.CreateParent();
    auto* child_script = fixture.scripts["child-script"].get();

    llm::ChatResponse use_slow;
    use_slow.content.push_back(llm::ToolUseBlock{"t1", "slow", nlohmann::json::object()});
    use_slow.stop_reason = llm::StopReason::ToolUse;
    child_script->Push(std::move(use_slow));

    const std::string parent_id = parent->info().session_id;
    std::atomic<int> ready{0};
    std::vector<tools::ToolResult> outcomes(5);
    std::vector<std::thread> threads;
    for (int i = 0; i < 5; ++i) {
        threads.emplace_back([&, i] {
            tools::ToolContext ctx{common::DefaultLogger()};
            ctx.session_id = parent_id;
            ctx.schedule_injection = AcceptInjection;  // a non-blocking spawn needs one
            ctx.tool_use_id = "tu-" + std::to_string(i);
            ready.fetch_add(1);
            while (ready.load() < 5) {
            }  // release all five into the admission check together
            outcomes[i] = fixture.Spawn(
                ctx, {{"task", "sibling"}, {"agent_preset", "child"}, {"blocking", false}});
        });
    }
    for (auto& thread : threads) thread.join();

    int admitted = 0;
    int refused = 0;
    for (const auto& outcome : outcomes) {
        if (outcome.is_error) {
            ++refused;
            INFO(outcome.content_text);
            CHECK(outcome.content_text.find("limit") != std::string::npos);
        } else {
            ++admitted;
        }
    }
    CHECK(admitted == 1);
    CHECK(refused == 4);
    // The one admitted child is parked on its prompt: live, counted.
    CHECK(fixture.sessions->ChildCount(parent_id) == 1);
    fixture.sessions->TerminateAll();
}

// --- permission inheritance -------------------------------------------------------

TEST_CASE("a child of an AllowOnly parent auto-denies instead of prompting",
          "[subagent][permissions]") {
    // The parent runs AllowOnly (headless posture): the run mode is the
    // user's STANCE, which a child inherits. Re-prompting on a stream nobody
    // answers would hang the child.
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent(tools::PermissionRunMode::AllowOnly);

    auto bash = std::make_unique<testing::FakeTool>("bash", "ran");
    auto* bash_ptr = bash.get();
    fixture.tools.Register(std::move(bash));

    auto* script = fixture.scripts["parent-script"].get();
    script->Push(testing::ToolUseResponse("call-spawn", "spawn_subagent", {{"agent_preset", "main"}, {"task", "run it"}}));
    script->Push(testing::ToolUseResponse("call-bash", "bash"));
    script->Push(testing::TextResponse("child gave up"));
    script->Push(testing::TextResponse("parent done"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));  // nothing blocked on a prompt

    CHECK(bash_ptr->calls.empty());  // Ask clamped to AllowOnly -> auto-denied
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto& result_row = page.messages[1].message;
    const auto& block = std::get<llm::ToolResultBlock>(result_row.content.front());
    CHECK(AnswerOf(TextOf(block)) == "child gave up");
}

TEST_CASE("a read-only orchestrator's child writes under its own preset's rules",
          "[subagent][permissions][role]") {
    // ROLE IS NOT INHERITED. The orchestrator may read and spawn, and its
    // rules deny writing; its executor's preset allows writing in the project.
    // A child bound by its parent's rules could never do the work it was
    // started for.
    SubagentFixture fixture;
    fixture.Write("agents/main.md",
                  "---\nname: main\nmodel: main/parent-script\nplugins:\n"
                  "  fakes: {enabled_tools: [read, write], permissions: {write: deny}}\n"
                  "  subagents: {enabled_tools: [spawn_subagent], permissions: [writer]}\n"
                  "---\nYou orchestrate.\n");
    fixture.Write("agents/writer.md",
                  "---\nname: writer\nmodel: childmain/child-script\nplugins:\n"
                  "  fakes: {enabled_tools: [read, write], permissions: {write: allow}}\n---\n"
                  "You write.\n");
    auto write = std::make_unique<testing::FakeTool>("write", "written");
    auto* write_ptr = write.get();
    fixture.tools.SetAttribution("fakes");
    fixture.tools.Register(std::move(write));
    fixture.tools.ClearAttribution();
    fixture.Build();
    auto parent = fixture.CreateParent();

    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"task", "write it"}, {"agent_preset", "writer"}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::ToolUseResponse("call-write", "write", {{"path", "out.txt"}}));
    child_script->Push(testing::TextResponse("written"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(30s));  // nothing parked on a prompt

    CHECK(write_ptr->calls.size() == 1);
    // The parent itself still may not write: its rules are its own.
    CHECK(parent->policy().tools.at("write").call.mode == tools::PermissionMode::AlwaysDeny);
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto* result = ResultFor(page, "call-spawn");
    REQUIRE(result != nullptr);
    CHECK_FALSE(result->is_error);
}

TEST_CASE("a node child has its implied tools under a parent whose tools lack them",
          "[subagent][node]") {
    // A child's tools are its own preset's: a node's submit_result and
    // report_failure, which it needs to finish its task, whatever its parent
    // was offered.
    SubagentFixture fixture;
    fixture.Write("agents/main.md",
                  "---\nname: main\nmodel: main/parent-script\nplugins:\n"
                  "  fakes: {enabled_tools: [read]}\n"
                  "  subagents: {enabled_tools: [spawn_subagent], permissions: ['*']}\n"
                  "---\nYou are the main agent.\n");
    fixture.Write("agents/node-child.md",
                  "---\nname: node-child\nmodel: childmain/child-script\nplugins:\n"
                  "  fakes: {enabled_tools: [read]}\n"
                  "  node: {enabled_tools: [], options: {output_schema: {type: object, "
                  "required: [answer], additionalProperties: false, "
                  "properties: {answer: {type: integer}}}}}\n---\nAnswer the task.\n");
    // The node plugin, as the loader registers it.
    auto schemas = std::make_shared<node::SchemaCache>();
    fixture.tools.SetAttribution(node::kPluginName);
    fixture.tools.Register(node::MakeSubmitResultTool());
    fixture.tools.Register(node::MakeReportFailureTool());
    fixture.tools.ClearAttribution();
    fixture.permission_models.SetAttribution(node::kPluginName);
    REQUIRE(fixture.permission_models.RegisterSpec(node::MakePermissionSpec()));
    fixture.permission_models.ClearAttribution();
    fixture.skill_extensions.SetAttribution(node::kPluginName);
    fixture.skill_extensions.SetStateBinder(node::MakeNodeBinder(schemas));
    fixture.skill_extensions.AddDefinitionBuilder(
        node::kSubmitToolName, [](const agent::PresetToolContext& context) {
            return node::BuildSubmitResultDefinition(context);
        });
    fixture.skill_extensions.AddDefinitionBuilder(
        node::kFailureToolName, [](const agent::PresetToolContext& context) {
            return node::BuildReportFailureDefinition(context);
        });
    fixture.skill_extensions.AddImpliedTools([](const agent::PresetToolContext& context) {
        return node::ImpliedTools(node::NodeStateOf(context.preset_state));
    });
    fixture.skill_extensions.ClearAttribution();
    fixture.Build();
    auto parent = fixture.CreateParent();

    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"task", "answer it"}, {"agent_preset", "node-child"}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(
        testing::ToolUseResponse("call-fail", "report_failure", {{"reason", "no number given"}}));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    const auto names = [](const llm::ChatRequest& request) {
        std::vector<std::string> out;
        for (const auto& def : request.tools) out.push_back(def.name);
        std::sort(out.begin(), out.end());
        return out;
    };
    REQUIRE(child_script->requests.size() == 1);
    CHECK(names(child_script->requests[0]) ==
          std::vector<std::string>{"report_failure", "submit_result"});
    // The parent itself was offered neither.
    CHECK(names(parent_script->requests[0]) == std::vector<std::string>{"spawn_subagent"});

    // The child's call ran: its failure is the parent's tool result.
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto& block =
        std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
    CHECK(TextOf(block).find("no number given") != std::string::npos);
}

TEST_CASE("a child shares its unit's grants: the parent's approval for the run covers it",
          "[subagent][grants][unit]") {
    // A grant is for the run: every session of the unit holds it. The child
    // runs the call its parent's approval covers without asking again -- few,
    // meaningful prompts -- and a revoke in either drops it for both.
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();

    auto bash = std::make_unique<testing::FakeTool>("bash", "ran");
    tools::PermissionDisclosure disclosure;
    disclosure.summary = "a command";
    disclosure.grants.push_back(tools::GrantOffer{"bash:/usr/bin/tool", "/usr/bin/tool *"});
    bash->set_disclosure(std::move(disclosure));
    fixture.tools.Register(std::move(bash));

    // One assistant turn asking for two things in sequence: the gated tool
    // (answered with a grant), then a blocking spawn of a child that runs the
    // same tool.
    llm::ChatResponse bash_then_spawn;
    bash_then_spawn.content.push_back(llm::ToolUseBlock{"b1", "bash", {{"command", "tool"}}});
    bash_then_spawn.content.push_back(
        llm::ToolUseBlock{"sp1", "spawn_subagent", {{"agent_preset", "main"}, {"task", "same again"}}});
    bash_then_spawn.stop_reason = llm::StopReason::ToolUse;
    bash_then_spawn.usage.input_tokens = 10;
    bash_then_spawn.usage.output_tokens = 5;

    auto* script = fixture.scripts["parent-script"].get();
    script->Push(std::move(bash_then_spawn));
    script->Push(testing::ToolUseResponse("b2", "bash", {{"command", "tool"}}));
    script->Push(testing::TextResponse("child done"));
    script->Push(testing::TextResponse("parent done"));

    parent->SubmitTurn("go");

    // The parent's own prompt: answered, and the grant taken for the run.
    const auto request_id = fixture.WaitForPermissionRequest(parent);
    REQUIRE(request_id.has_value());
    fixture.AnswerPermission(*parent, *request_id, {"bash:/usr/bin/tool"});

    // The child's call is covered: the whole run finishes with no second
    // prompt (an unanswered one would park the child, and the parent with it).
    REQUIRE(parent->WaitForIdleForTesting(30s));
    std::string child_id;
    for (const auto& row : fixture.db->ListSessions({})) {
        if (row.launched_by_session_id == parent->info().session_id) child_id = row.session_id;
    }
    REQUIRE_FALSE(child_id.empty());
    auto child = fixture.sessions->Find(child_id);
    REQUIRE(child != nullptr);
    CHECK(child->permissions().granted_keys() == std::vector<std::string>{"bash:/usr/bin/tool"});
    CHECK(child->permissions().RevokeGrant("bash:/usr/bin/tool"));
    CHECK(parent->permissions().granted_keys().empty());
}

TEST_CASE("terminating a blocking subagent unblocks its parent with an error result",
          "[subagent][lifetime]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();

    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"task", "long job"}, {"agent_preset", "child"}}));
    parent_script->Push(testing::TextResponse("after"));
    // The child parks on an unanswered permission prompt: a deterministic
    // "still running" that needs no sleeps.
    child_script->Push(testing::ToolUseResponse("call-bash", "bash"));
    child_script->Push(testing::TextResponse("never"));

    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("bash", "ran"));

    parent->SubmitTurn("go");
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    REQUIRE(fixture.WaitForPermissionRequest(fixture.sessions->Find(*child_id)).has_value());

    // Closing the child's tab terminates it; the parent must unblock with an
    // error rather than hang on its synchronous wait.
    fixture.sessions->Terminate(*child_id);
    REQUIRE(parent->WaitForIdleForTesting(10s));

    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    // Descending: [assistant "after", user(result), assistant(spawn), user "go"].
    REQUIRE(page.messages.size() == 4);
    const auto& block =
        std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
    CHECK(block.is_error);
    CHECK(TextOf(block).find("terminated") != std::string::npos);
    CHECK(fixture.sessions->ChildCount(parent->info().session_id) == 0);
}

TEST_CASE("cancelling a parent turn terminates its blocking child", "[subagent][lifetime]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();

    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"task", "long job"}, {"agent_preset", "child"}}));
    child_script->Push(testing::ToolUseResponse("call-bash", "bash"));

    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("bash", "ran"));

    parent->SubmitTurn("go");
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    REQUIRE(fixture.WaitForPermissionRequest(child).has_value());

    // CancelTurn while the parent is parked in the blocking wait. The wait
    // loop must observe the cancellation, terminate the child, and return --
    // in that order -- instead of waiting out a turn nobody wants any more.
    parent->Cancel();
    REQUIRE(parent->WaitForIdleForTesting(10s));
    CHECK(child->terminated());
    CHECK(fixture.sessions->ChildCount(parent->info().session_id) == 0);

    // The turn ended cancelled, and the session survives it.
    bool saw_cancelled_turn = false;
    for (const auto& event : fixture.DrainQueue(parent)) {
        if (event.has_turn_completed() &&
            event.turn_completed().stop_reason() == v1::STOP_REASON_CANCELLED) {
            saw_cancelled_turn = true;
        }
    }
    CHECK(saw_cancelled_turn);
    CHECK_FALSE(parent->terminated());
}

// --- max_turns ---------------------------------------------------------------------

TEST_CASE("max_turns bounds the child's loop", "[subagent][max_turns]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();

    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("read", "data"));

    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "loop forever"}, {"agent_preset", "child"}, {"max_turns", 2}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::ToolUseResponse("r1", "read"));
    child_script->Push(testing::ToolUseResponse("r2", "read"));
    // The yank: tools off, so this call is not run.
    child_script->Push(testing::ToolUseResponse("r3", "read"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    // Two tool rounds, then the cap: no final text, so the parent sees an
    // error naming the reason rather than an empty success.
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto& block =
        std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
    CHECK(block.is_error);
    CHECK(TextOf(block).find("max_turns") != std::string::npos);

    {
        std::lock_guard<std::mutex> lock(child_script->mu);
        CHECK(child_script->steps.empty());  // r2 refused, r3 the yank's
    }
}

TEST_CASE(
    "max_turns is reported as an error even when the capping round left narration text",
    "[subagent][max_turns][regression]") {
    // The bug: ResultOf() checked final_text.empty() before hit_max_turns, so
    // a subagent that hit its max_turns limit on a round whose response
    // carried BOTH narration text and a tool_use (final_text therefore
    // non-empty) was reported to the parent as a successful completion --
    // silently truncating an incomplete task with no error signal.
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();

    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("read", "data"));

    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "loop forever"}, {"agent_preset", "child"}, {"max_turns", 2}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::ToolUseResponse("r1", "read"));
    // The capping round: narration alongside the tool_use, so final_text is
    // non-empty even though this is the round that trips max_turns.
    llm::ChatResponse capping_round;
    capping_round.content.push_back(llm::TextBlock{"let me check one more thing"});
    capping_round.content.push_back(llm::ToolUseBlock{"r2", "read", nlohmann::json::object()});
    capping_round.stop_reason = llm::StopReason::ToolUse;
    child_script->Push(capping_round);
    child_script->Push(testing::ToolUseResponse("r3", "read"));  // the yank's, not run

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto& block =
        std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
    CHECK(block.is_error);
    CHECK(TextOf(block).find("max_turns") != std::string::npos);
    // Not the capping round's leftover narration read as a successful answer.
    CHECK(TextOf(block).find("let me check one more thing") == std::string::npos);
}

TEST_CASE("a child that runs out of rounds still delivers its final-round report",
          "[subagent][max_turns]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();

    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("read", "data"));

    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "find all callers"}, {"agent_preset", "child"}, {"max_turns", 2}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::ToolUseResponse("r1", "read"));
    child_script->Push(testing::TextResponse("callers: a.cpp, b.cpp; c/ not searched"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    // Delivered, not discarded -- and labelled, so the parent does not read a
    // budget-cut report as a finished task.
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto& block =
        std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
    CHECK_FALSE(block.is_error);
    CHECK(TextOf(block).find("callers: a.cpp, b.cpp; c/ not searched") != std::string::npos);
    CHECK(TextOf(block).find("may be incomplete") != std::string::npos);

    // The child was told its budget up front, in its first message.
    std::lock_guard<std::mutex> lock(child_script->mu);
    REQUIRE(!child_script->requests.empty());
    const auto& first = child_script->requests.front().messages.front();
    CHECK(llm::TextOf(first).find("Budget: 2 rounds") != std::string::npos);
    CHECK(llm::TextOf(first).find("The last one is for your answer, given as your reply; a tool "
                                  "call there is not run unless it ends your task.") !=
          std::string::npos);

    // ...but its name is its task alone: the budget line the harness added
    // is no part of it (`minimal sessions show` read "find all callers
    // (Budget: 2 rounds. The last one is for…").
    std::optional<std::string> child_name;
    for (const auto& row : fixture.db->ListSessions({})) {
        if (row.launched_by_session_id == parent->info().session_id) child_name = row.name;
    }
    REQUIRE(child_name.has_value());
    CHECK(*child_name == "find all callers");
}

namespace {

// `read`, which also runs `probe` on the calling worker first.
class ProbingTool final : public testing::FakeTool {
public:
    explicit ProbingTool(std::function<void()> probe)
        : testing::FakeTool("read", "data"), probe_(std::move(probe)) {}
    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        probe_();
        return testing::FakeTool::execute(input, ctx);
    }

private:
    std::function<void()> probe_;
};

}  // namespace

TEST_CASE("a child is named from its task as it starts, not once its first turn ends",
          "[subagent][naming]") {
    // A child running its first turn used to be "(unnamed)" to every list
    // (`minimal sessions show`), while a TUI labelled it from the launch's
    // title. The row carries that title from the start.
    SubagentFixture fixture;
    std::mutex mu;
    std::optional<std::string> name_while_running;
    fixture.tools.Register(std::make_unique<ProbingTool>([&] {
        // On the child's worker, inside its first turn: recorded only.
        for (const auto& row : fixture.db->ListSessions({})) {
            if (row.launched_by_session_id.has_value()) {
                std::lock_guard<std::mutex> lock(mu);
                name_while_running = row.name;
            }
        }
    }));
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "survey\nthe   callers"}, {"agent_preset", "child"}, {"max_turns", 3}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::ToolUseResponse("r1", "read"));
    child_script->Push(testing::TextResponse("surveyed"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));
    std::lock_guard<std::mutex> lock(mu);
    REQUIRE(name_while_running.has_value());
    CHECK(*name_while_running == "survey the callers");
}

TEST_CASE("the preset's steps ceiling bounds the child even when the spawn does not",
          "[subagent][max_turns][compat]") {
    SubagentFixture fixture;
    // The fixture's child preset without a request max_turns: the frontmatter
    // ceiling is what bounds the loop -- a spawn request may lower it, never
    // raise it, so its absence must not mean unbounded under a bounded preset.
    fixture.Write("agents/child.md",
                  "---\nname: child\nmodel: childmain/child-script\nplugins:\n"
                  "  fakes: {enabled_tools: [bash, read, write, slow]}\n"
                  "  node: {enabled_tools: [submit_result, report_failure]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n"
                  "  subagents: {enabled_tools: [spawn_subagent]}\nsteps: 2\n---\n"
                  "You are the child agent.\n");
    fixture.Build();
    auto parent = fixture.CreateParent();

    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("read", "data"));

    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"task", "loop forever"}, {"agent_preset", "child"}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::ToolUseResponse("r1", "read"));
    child_script->Push(testing::ToolUseResponse("r2", "read"));
    child_script->Push(testing::ToolUseResponse("r3", "read"));  // the yank's, not run

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto& block =
        std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
    CHECK(block.is_error);
    CHECK(TextOf(block).find("max_turns") != std::string::npos);

    {
        std::lock_guard<std::mutex> lock(child_script->mu);
        CHECK(child_script->steps.empty());  // r2 refused, r3 the yank's
    }
}

// --- skills -------------------------------------------------------------------------

TEST_CASE("a child's skills are its own preset's: it preloads what its parent only lists",
          "[subagent][role]") {
    SubagentFixture fixture;
    fixture.Write("skills/research/SKILL.md",
                  "---\nname: research\ndescription: Deep research.\n---\nRESEARCH BODY.\n");
    fixture.Write("agents/main.md",
                  "---\nname: main\nmodel: main/parent-script\nplugins:\n"
                  "  skills: {permissions: {research: allow}}\n"
                  "  subagents: {enabled_tools: [spawn_subagent], permissions: ['*']}\n"
                  "  fakes: {enabled_tools: [bash, read, write, slow]}\n"
                  "  node: {enabled_tools: [submit_result, report_failure]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n---\nYou are the main agent.\n");
    fixture.Write("agents/child.md",
                  "---\nname: child\nmodel: childmain/child-script\nplugins:\n"
                  "  skills: {permissions: {research: preload}}\n"
                  "  fakes: {enabled_tools: [bash, read, write, slow]}\n"
                  "  node: {enabled_tools: [submit_result, report_failure]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n"
                  "  subagents: {enabled_tools: [spawn_subagent]}\n---\nYou are the child agent.\n");
    fixture.LoadSkills();
    fixture.Build();
    auto parent = fixture.CreateParent();

    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "go"}, {"agent_preset", "child"}, {"blocking", false}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::TextResponse("child done"));

    parent->SubmitTurn("go");
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    REQUIRE(child->WaitForIdleForTesting(10s));

    // Preloaded, as its preset says, and not listed: a preloaded skill is
    // never tool-loadable ("already in your context").
    CHECK(child->preset().system_prompt.find("RESEARCH BODY.") != std::string::npos);
    const auto listing = child->preset().tool_definition_overrides.find(skills::kSkillToolName);
    CHECK((listing == child->preset().tool_definition_overrides.end() ||
           listing->second.description.find("- research:") == std::string::npos));

    // The parent itself only allows it: listed, not preloaded.
    CHECK(parent->preset().system_prompt.find("RESEARCH BODY.") == std::string::npos);
}

// --- preset errors -------------------------------------------------------------------

TEST_CASE("an unknown preset refuses the spawn without creating anything",
          "[subagent][preset]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();

    auto* script = fixture.scripts["parent-script"].get();
    script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"task", "doomed"}, {"agent_preset", "nonexistent"}}));
    script->Push(testing::TextResponse("parent done"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    CHECK(fixture.sessions->ChildCount(parent->info().session_id) == 0);
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto& block =
        std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
    CHECK(block.is_error);
    CHECK(TextOf(block).find("nonexistent") != std::string::npos);
}

TEST_CASE("a subagent that calls spawn_subagent anyway is refused",
          "[subagent][permissions]") {
    // The spawn tool is withheld from a child's tool list, but the registry
    // still holds it: a model that emits the call anyway is refused by core
    // (a withheld tool never runs) -- and the plugin's depth check stands
    // behind that.
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* script = fixture.scripts["parent-script"].get();

    // One shared queue: parent spawn, child's forbidden spawn, child's
    // final text, parent's final text.
    script->Push(testing::ToolUseResponse("call-spawn", "spawn_subagent", {{"agent_preset", "main"}, {"task", "outer"}}));
    script->Push(testing::ToolUseResponse("call-nested", "spawn_subagent", {{"agent_preset", "main"}, {"task", "inner"}}));
    script->Push(testing::TextResponse("child result"));
    script->Push(testing::TextResponse("parent done"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    const auto child_id = fixture.WaitForSubagentStarted(parent, nullptr);
    REQUIRE(child_id.has_value());
    CHECK(fixture.sessions->ChildCount(*child_id) == 0);
    const auto page = fixture.db->GetMessagesPage(*child_id, std::nullopt, 50);
    bool refused = false;
    for (const auto& row : page.messages) {
        for (const auto& part : row.message.content) {
            if (const auto* block = std::get_if<llm::ToolResultBlock>(&part)) {
                refused = refused ||
                          (block->is_error && TextOf(*block).find("not available in this "
                                                                  "session") != std::string::npos);
            }
        }
    }
    CHECK(refused);
}

TEST_CASE("the parent's subagents permissions list gates spawns", "[subagent][preset]") {
    // The same list the spawn tool's per-preset description and enum
    // advertise, enforced by the permission gate: an unlisted preset is
    // denied as an error result the model adapts to, before any child row
    // exists -- the parent's own preset included.
    const std::string main_with_allowlist =
        "---\nname: main\nmodel: main/parent-script\nplugins:\n"
        "  subagents: {enabled_tools: [spawn_subagent], permissions: [child]}\n"
        "  fakes: {enabled_tools: [bash, read, write, slow]}\n"
        "  node: {enabled_tools: [submit_result, report_failure]}\n"
        "  tasks: {enabled_tools: [wait_tasks]}\n---\nYou are the main agent.\n";

    SECTION("a listed preset spawns normally") {
        SubagentFixture fixture;
        fixture.Write("agents/main.md", main_with_allowlist);
        fixture.Build();
        auto parent = fixture.CreateParent();
        auto* script = fixture.scripts["parent-script"].get();
        auto* child_script = fixture.scripts["child-script"].get();

        script->Push(testing::ToolUseResponse(
            "call-spawn", "spawn_subagent",
            {{"task", "allowed"}, {"agent_preset", "child"}}));
        script->Push(testing::TextResponse("parent done"));
        child_script->Push(testing::TextResponse("allowlisted child result"));

        parent->SubmitTurn("go");
        REQUIRE(parent->WaitForIdleForTesting(10s));

        const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
        const auto& block = std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
        CHECK_FALSE(block.is_error);
        CHECK(AnswerOf(TextOf(block)) == "allowlisted child result");
    }

    SECTION("an unlisted preset is refused, naming the gate") {
        SubagentFixture fixture;
        fixture.Write("agents/main.md", main_with_allowlist);
        fixture.Build();
        auto parent = fixture.CreateParent();
        auto* script = fixture.scripts["parent-script"].get();

        script->Push(testing::ToolUseResponse(
            "call-spawn", "spawn_subagent",
            {{"task", "doomed"}, {"agent_preset", "child-allow"}}));
        script->Push(testing::TextResponse("parent done"));

        parent->SubmitTurn("go");
        REQUIRE(parent->WaitForIdleForTesting(10s));

        CHECK(fixture.sessions->ChildCount(parent->info().session_id) == 0);
        const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
        const auto& block = std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
        CHECK(block.is_error);
        CHECK(TextOf(block).find("a rule denies starting a `child-allow` subagent") !=
              std::string::npos);
        CHECK(TextOf(block).find("permissions") == std::string::npos);
    }

    SECTION("own preset not listed: spawning itself is refused too") {
        SubagentFixture fixture;
        fixture.Write("agents/main.md", main_with_allowlist);
        fixture.Build();
        auto parent = fixture.CreateParent();
        auto* script = fixture.scripts["parent-script"].get();

        script->Push(testing::ToolUseResponse(
            "call-spawn", "spawn_subagent", {{"agent_preset", "main"}, {"task", "doomed"}}));
        script->Push(testing::TextResponse("parent done"));

        parent->SubmitTurn("go");
        REQUIRE(parent->WaitForIdleForTesting(10s));

        CHECK(fixture.sessions->ChildCount(parent->info().session_id) == 0);
        const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
        const auto& block = std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
        CHECK(block.is_error);
        CHECK(TextOf(block).find("a rule denies starting a `main` subagent") != std::string::npos);
    }
}

TEST_CASE("a child that cannot be built rolls back the minted row without masking the error",
          "[subagent][preset][invariant]") {
    // Distinct from the "unknown preset" case above: an unresolvable preset
    // or model fails before db_.CreateSession ever runs, so nothing exists to
    // roll back. broken/no-script resolves (providers.json defines it) but no
    // provider can be built for it, so SessionRegistry::CreateResolved fails
    // AFTER ChildSessions::Start minted the row -- exercising the rollback
    // DeleteSession() call in Start's catch block. What a caller sees is the
    // original failure, not a rollback message, and no orphan row is left --
    // and the observers hear the row is gone, as after any delete.
    struct DeletedLog final : agent::SessionObserver {
        void OnSessionDeleted(const std::string& session_id) override {
            std::lock_guard<std::mutex> lock(mu);
            ids.push_back(session_id);
        }
        std::mutex mu;
        std::vector<std::string> ids;
    };
    SubagentFixture fixture;
    fixture.Build();
    auto deleted = std::make_shared<DeletedLog>();
    fixture.observers->Register(deleted);
    auto parent = fixture.CreateParent();
    std::vector<std::string> rows_before;
    {
        for (const auto& summary : fixture.db->ListSessions({})) {
            rows_before.push_back(summary.session_id);
        }
    }

    auto* script = fixture.scripts["parent-script"].get();
    script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"agent_preset", "main"}, {"task", "doomed"}, {"model", "broken/no-script"}}));
    script->Push(testing::TextResponse("parent done"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    CHECK(fixture.sessions->ChildCount(parent->info().session_id) == 0);
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto& block =
        std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
    CHECK(block.is_error);
    // The model reads what it asked for; why it failed (providers.json and
    // the models it defines) is the operator's.
    CHECK(TextOf(block).find("could not start a subagent") != std::string::npos);
    CHECK(TextOf(block).find("broken/no-script") != std::string::npos);
    CHECK(TextOf(block).find("providers.json") == std::string::npos);

    // No orphan child row survives the failed spawn: the rows are exactly
    // the ones before it.
    std::vector<std::string> rows_after;
    for (const auto& summary : fixture.db->ListSessions({})) {
        if (summary.launched_by_session_id == parent->info().session_id) {
            FAIL("an orphan child row survived a rolled-back spawn: " + summary.session_id);
        }
        rows_after.push_back(summary.session_id);
    }
    std::sort(rows_before.begin(), rows_before.end());
    std::sort(rows_after.begin(), rows_after.end());
    CHECK(rows_after == rows_before);

    fixture.observers->WaitForIdleForTesting();
    std::lock_guard<std::mutex> lock(deleted->mu);
    REQUIRE(deleted->ids.size() == 1);
    CHECK(deleted->ids.front() != parent->info().session_id);
    CHECK(std::find(rows_after.begin(), rows_after.end(), deleted->ids.front()) ==
          rows_after.end());
}

TEST_CASE("a spawned child inherits its parent's model when nothing more specific applies",
          "[subagent][model]") {
    // THE DEFAULT. A preset with no `model:` used to be an unresolvable
    // spawn; the child now simply runs what its parent runs -- not the
    // settings default_model, which names the OTHER script here (the parent
    // runs main/parent-script as the user's pick), so a child that fell
    // through to it would take child-script's step. The nomodel
    // preset resolves onto the parent's model (main/parent-script), so its
    // provider is the SAME script queue -- the interleaving below is the
    // assertion: parent's spawn call, the child's only call, parent's
    // continuation.
    SubagentFixture fixture;
    fixture.Write("settings.json", nlohmann::json{{"default_agent_preset", "main"},
                                                  {"default_model", "childmain/child-script"}}
                                       .dump());
    fixture.Write("agents/nomodel.md",
                  "---\nname: nomodel\nplugins:\n"
                  "  fakes: {enabled_tools: [bash, read, write, slow]}\n"
                  "  node: {enabled_tools: [submit_result, report_failure]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n"
                  "  subagents: {enabled_tools: [spawn_subagent]}\n---\n"
                  "You are the model-less child.\n");
    fixture.Build();
    auto parent =
        fixture.CreateParent(std::nullopt, common::SplitModelRef("main/parent-script"));
    auto* script = fixture.scripts["parent-script"].get();

    script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "inherit me"}, {"agent_preset", "nomodel"}}));
    script->Push(testing::TextResponse("inherited child result"));
    script->Push(testing::TextResponse("parent done"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    REQUIRE(page.messages.size() == 4);
    const auto& block = std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
    CHECK_FALSE(block.is_error);
    CHECK(AnswerOf(TextOf(block)) == "inherited child result");

    bool blocking_flag = false;
    const auto child_id = fixture.WaitForSubagentStarted(parent, &blocking_flag);
    REQUIRE(child_id.has_value());
    const auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    CHECK(child->preset().model_ref.str() == "main/parent-script");
}

TEST_CASE("a child preset's declared model outranks the inherited default",
          "[subagent][model]") {
    // `model:` frontmatter is an explicit per-agent declaration: "same as
    // parent" must not clobber it. The child preset names childmain/child-script,
    // so its call lands on the OTHER script queue.
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();

    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "declared"}, {"agent_preset", "child"}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::TextResponse("declared child result"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    REQUIRE(page.messages.size() == 4);
    const auto& block = std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
    CHECK_FALSE(block.is_error);
    CHECK(AnswerOf(TextOf(block)) == "declared child result");

    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    const auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    CHECK(child->preset().model_ref.str() == "childmain/child-script");
    // ...and the parent's own sticky state is untouched.
    CHECK(parent->preset().model_ref.str() == "main/parent-script");
}

TEST_CASE("the session's /subagent-model choice steers spawns",
          "[subagent][model]") {
    SubagentFixture fixture;
    fixture.Write("agents/nomodel.md",
                  "---\nname: nomodel\nplugins:\n"
                  "  fakes: {enabled_tools: [bash, read, write, slow]}\n"
                  "  node: {enabled_tools: [submit_result, report_failure]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n"
                  "  subagents: {enabled_tools: [spawn_subagent]}\n---\n"
                  "You are the model-less child.\n");
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();

    const auto override_ref = common::SplitModelRef("childmain/child-script");
    REQUIRE(override_ref.has_value());
    // The plugin's record of the choice (/subagent-model writes it; its
    // persistence is subagents_plugin_test.cpp's).
    fixture.choices->Set(parent->info().session_id, *override_ref);

    // Spawn 1: preset declares nothing, so the session override beats the
    // inherited default -- the child runs childmain/child-script.
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "steered"}, {"agent_preset", "nomodel"}}));
    parent_script->Push(testing::TextResponse("parent continues"));
    child_script->Push(testing::TextResponse("steered child result"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    const auto first_child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(first_child_id.has_value());
    const auto first_child = fixture.sessions->Find(*first_child_id);
    REQUIRE(first_child != nullptr);
    CHECK(first_child->preset().model_ref.str() == "childmain/child-script");

    // Spawn 2: an explicit model ON THE CALL outranks the session override.
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "explicit"}, {"agent_preset", "nomodel"}, {"model", "main/parent-script"}}));
    // The explicit model routes the child onto the parent's script queue.
    parent_script->Push(testing::TextResponse("explicit child result"));
    parent_script->Push(testing::TextResponse("parent done 2"));

    parent->SubmitTurn("again");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    bool second_blocking = false;
    const auto second_child_id = fixture.WaitForSubagentStarted(parent, &second_blocking);
    REQUIRE(second_child_id.has_value());
    const auto second_child = fixture.sessions->Find(*second_child_id);
    REQUIRE(second_child != nullptr);
    CHECK(second_child->preset().model_ref.str() == "main/parent-script");
}

TEST_CASE("the plugin's default_model applies when nothing more specific fires",
          "[subagent][model]") {
    SubagentFixture fixture;
    fixture.Write("agents/nomodel.md",
                  "---\nname: nomodel\nplugins:\n"
                  "  fakes: {enabled_tools: [bash, read, write, slow]}\n"
                  "  node: {enabled_tools: [submit_result, report_failure]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n"
                  "  subagents: {enabled_tools: [spawn_subagent]}\n---\n"
                  "You are the model-less child.\n");
    fixture.Build(nullptr, false, "childmain/child-script");
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();

    // Global default beats the inherit-parent fallback: the nomodel child
    // runs childmain/child-script, not the parent's model.
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "global"}, {"agent_preset", "nomodel"}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::TextResponse("global child result"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    const auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    CHECK(child->preset().model_ref.str() == "childmain/child-script");
}

TEST_CASE("a default_model that does not resolve behaves as unset",
          "[subagent][model]") {
    // The config check warns at startup; the spawn path must still degrade
    // gracefully rather than refuse -- the child falls back to its parent.
    SubagentFixture fixture;
    fixture.Write("agents/nomodel.md",
                  "---\nname: nomodel\nplugins:\n"
                  "  fakes: {enabled_tools: [bash, read, write, slow]}\n"
                  "  node: {enabled_tools: [submit_result, report_failure]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n"
                  "  subagents: {enabled_tools: [spawn_subagent]}\n---\n"
                  "You are the model-less child.\n");
    fixture.Build(nullptr, false, "nowhere/no-such-model");
    auto parent = fixture.CreateParent();
    auto* script = fixture.scripts["parent-script"].get();

    script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "fallback"}, {"agent_preset", "nomodel"}}));
    script->Push(testing::TextResponse("inherited child result"));
    script->Push(testing::TextResponse("parent done"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    REQUIRE(page.messages.size() == 4);
    const auto& block = std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
    CHECK_FALSE(block.is_error);
    CHECK(AnswerOf(TextOf(block)) == "inherited child result");
}

// --- advisor inheritance ----------------------------------------------------------

namespace {

// Auto-approves everything -- the shape of a configured advisor in these tests.
class AllowAllAdvisor : public tools::PermissionAdvisor {
public:
    std::optional<tools::PermissionResponse> Advise(const tools::PermissionRequest&,
                                                    const tools::AdvisorContext&) override {
        return tools::PermissionResponse{tools::PermissionDecision::Allow, {}};
    }
};

}  // namespace

TEST_CASE("a child defaults to no advisor even when one is configured",
          "[subagent][advisor]") {
    // An auto-approver silently governing children the user never sees run is
    // not a choice to make for them. core.child_sessions holds the advisor,
    // but without advisor_inherit the child's Ask reaches the WIRE --
    // the prompt arriving at all is the proof the advisor never ran.
    SubagentFixture fixture;
    fixture.Build(std::make_shared<AllowAllAdvisor>(), /*advisor_inherit=*/false);
    auto parent = fixture.CreateParent();

    auto bash = std::make_unique<testing::FakeTool>("bash", "ran");
    auto* bash_ptr = bash.get();
    fixture.tools.Register(std::move(bash));

    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"task", "run it"}, {"agent_preset", "child"}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::ToolUseResponse("call-bash", "bash"));
    child_script->Push(testing::TextResponse("child result"));

    parent->SubmitTurn("go");
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);

    // The child parks on the wire prompt: the child preset's bash rule is Ask and
    // no advisor answered it, even though core.child_sessions holds an auto-approver.
    const auto request_id = fixture.WaitForPermissionRequest(child);
    REQUIRE(request_id.has_value());
    CHECK(bash_ptr->calls.empty());

    fixture.AnswerPermission(*child, *request_id);
    REQUIRE(parent->WaitForIdleForTesting(10s));
    CHECK(bash_ptr->calls.size() == 1);
}

TEST_CASE("advisor_inherit opts the child into the configured advisor",
          "[subagent][advisor]") {
    SubagentFixture fixture;
    fixture.Build(std::make_shared<AllowAllAdvisor>(), /*advisor_inherit=*/true);
    auto parent = fixture.CreateParent();

    auto bash = std::make_unique<testing::FakeTool>("bash", "ran");
    auto* bash_ptr = bash.get();
    fixture.tools.Register(std::move(bash));

    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"task", "run it"}, {"agent_preset", "child"}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::ToolUseResponse("call-bash", "bash"));
    child_script->Push(testing::TextResponse("child result"));

    parent->SubmitTurn("go");
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());

    // The inherited advisor answered the child's Ask: the tool runs without any
    // prompt on the child's queue.
    REQUIRE(parent->WaitForIdleForTesting(10s));
    CHECK(bash_ptr->calls.size() == 1);
    auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    for (const auto& event : fixture.DrainQueue(child)) {
        CHECK_FALSE(event.has_permission_request());
    }
}

TEST_CASE("a fork borrows the transcript and runs as its own top-level session",
          "[subagent][fork]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* other_script = fixture.scripts["child-script"].get();

    // One completed turn: seq 0 user, seq 1 assistant.
    parent_script->Push(testing::TextResponse("answer one"));
    parent->SubmitTurn("first question");
    REQUIRE(parent->WaitForIdleForTesting(10s));
    const auto source_before = fixture.db->GetMessagesPage(parent->info().session_id,
                                                           std::nullopt, 50);

    // Fork the WHOLE transcript onto another model; the instruction is the
    // fork's first turn, run on the borrowed model.
    other_script->Push(testing::TextResponse("fork answer"));
    auto fork = fixture.sessions->ForkSession(parent->info().session_id, "try another way",
                                              /*instruction=*/"do it differently",
                                              config::ModelRef{"childmain", "child-script"},
                                              std::nullopt, std::nullopt);
    REQUIRE(fork != nullptr);
    CHECK(fork->info().launched_by_session_id.empty());  // a peer, never a launched run
    CHECK(fork->preset().model_ref.str() == "childmain/child-script");
    REQUIRE(fork->WaitForIdleForTesting(10s));
    REQUIRE(other_script->requests.size() == 1);
    // The fork's history carried the copied prefix INTO the request.
    bool saw_copied = false;
    for (const auto& message : other_script->requests[0].messages) {
        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<llm::TextBlock>(&block)) {
                if (text->text == "first question") saw_copied = true;
            }
        }
    }
    CHECK(saw_copied);
    // ...and ended in the instruction, as the newest user message.
    const auto& last = other_script->requests[0].messages.back();
    REQUIRE(last.role == llm::Role::User);
    REQUIRE_FALSE(last.content.empty());
    const auto* instruction = std::get_if<llm::TextBlock>(&last.content.back());
    REQUIRE(instruction != nullptr);
    CHECK(instruction->text == "do it differently");

    // The source is untouched: same rows, no fork on its side.
    const auto source_after = fixture.db->GetMessagesPage(parent->info().session_id,
                                                          std::nullopt, 50);
    CHECK(source_after.messages.size() == source_before.messages.size());
    CHECK(parent_script->requests.size() == 1);  // only its own original turn

    // The fork is a real row with provenance, hidden from nothing.
    const auto fork_row = fixture.db->GetSession(fork->info().session_id);
    REQUIRE(fork_row.has_value());
    CHECK(fork_row->forked_from_session_id == parent->info().session_id);
    CHECK_FALSE(fork_row->launched_by_session_id.has_value());
}

TEST_CASE("a failed fork leaves nothing behind", "[subagent][fork][invariant]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();

    // An unknown preset on the fork: the store fork commits, then the session
    // construction fails -- the registry must roll the minted row back.
    CHECK_THROWS_AS(fixture.sessions->ForkSession(parent->info().session_id, "doomed", "",
                                                  std::nullopt, std::string("no-such-preset"),
                                                  std::nullopt),
                    std::runtime_error);
    // No row named "doomed" survives: the picker would never show the stub.
    const auto remaining = fixture.db->ListSessions(session::ListSessionsFilter{});
    bool found_doomed = false;
    for (const auto& summary : remaining) {
        if (summary.name == "doomed") found_doomed = true;
    }
    CHECK_FALSE(found_doomed);
}

// --- non-blocking children as background tasks ---------------------------------

namespace {

// Every background-task event the parent's observers see, in order.
class TaskEventLog final : public agent::SessionObserver {
public:
    void OnBackgroundTask(const agent::SessionInfo& info,
                          const tools::BackgroundTaskEvent& event) override {
        std::lock_guard<std::mutex> lock(mu_);
        events_.emplace_back(info.session_id, event);
    }
    std::vector<std::pair<std::string, tools::BackgroundTaskEvent>> Events() {
        std::lock_guard<std::mutex> lock(mu_);
        return events_;
    }

private:
    std::mutex mu_;
    std::vector<std::pair<std::string, tools::BackgroundTaskEvent>> events_;
};

bool Eventually(const std::function<bool()>& done, std::chrono::milliseconds timeout = 10s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return done();
}

// A child that parks in a tool until released: the test decides when it ends.
testing::GatedTool* RegisterGate(SubagentFixture& fixture, std::atomic<bool>& started) {
    auto gate = std::make_unique<testing::GatedTool>("gate", started);
    auto* raw = gate.get();
    fixture.permission_models.SetAttribution("gate");
    fixture.permission_models.RegisterSpec({.tools = {{"gate", tools::PermissionMode::AlwaysAllow}}});
    fixture.permission_models.ClearAttribution();
    fixture.tools.Register(std::move(gate));
    return raw;
}

// Spawns a non-blocking child that parks in the gate, then answers.
void ScriptGatedChild(SubagentFixture& fixture, const std::string& task) {
    fixture.scripts["parent-script"]->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", task}, {"blocking", false}, {"agent_preset", "child"}}));
    fixture.scripts["child-script"]->Push(
        testing::ToolUseResponse("c1", "gate", nlohmann::json::object()));
    fixture.scripts["child-script"]->Push(testing::TextResponse("the child's answer"));
}

}  // namespace

TEST_CASE("a non-blocking subagent reports as one of its parent's background tasks",
          "[subagent][nonblocking][background]") {
    SubagentFixture fixture;
    std::atomic<bool> gate_started{false};
    auto* gate = RegisterGate(fixture, gate_started);
    fixture.Build();
    auto log = std::make_shared<TaskEventLog>();
    fixture.observers->Register(log);
    auto parent = fixture.CreateParent();
    const std::string parent_id = parent->info().session_id;

    ScriptGatedChild(fixture, "work in the background\nwith details");
    fixture.scripts["parent-script"]->Push(testing::TextResponse("parent continues"));
    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());

    // Running: one live task, and one live child in the registry's map -- the
    // settled and quiescent rules require both clear, so the overlap only
    // restates one condition; nothing waits twice.
    REQUIRE(Eventually([&] { return gate_started.load(); }));
    CHECK(parent->background_tasks_live() == 1);
    CHECK(fixture.sessions->ChildCount(parent_id) == 1);
    REQUIRE(Eventually([&] { return log->Events().size() == 1; }));
    {
        const auto [session_id, started] = log->Events().front();
        CHECK(session_id == parent_id);
        CHECK(started.state == tools::BackgroundTaskEvent::State::kStarted);
        CHECK(started.task_id == *child_id);
        CHECK(started.tool_name == "spawn_subagent");
        CHECK(started.tool_use_id == "call-spawn");
        CHECK(started.command == "child: work in the background...");
        CHECK(started.pid == 0);
    }

    gate->Release();
    REQUIRE(Eventually([&] { return log->Events().size() == 2; }));
    const auto ended = log->Events().back().second;
    CHECK(ended.state == tools::BackgroundTaskEvent::State::kCompleted);
    CHECK(ended.task_id == *child_id);
    CHECK(parent->background_tasks_live() == 0);

    // Its result still arrives as before: staged before the terminal event.
    fixture.scripts["parent-script"]->Push(testing::TextResponse("turn two"));
    auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    REQUIRE(Eventually([&] { return child->owned() == false; }));
    parent->SubmitTurn("next");
    REQUIRE(parent->WaitForIdleForTesting(10s));
    bool delivered = false;
    const auto page = fixture.db->GetMessagesPage(parent_id, std::nullopt, 100);
    for (const auto& stored : page.messages) {
        const auto text = llm::TextOf(stored.message.content);
        if (text.starts_with(common::kTaskResultTag) &&
            text.find("the child's answer") != std::string::npos) {
            delivered = true;
        }
    }
    CHECK(delivered);
    // Exactly one start and one end, however the result travelled.
    CHECK(log->Events().size() == 2);
}

TEST_CASE("a non-blocking subagent stages its result before it reports its end",
          "[subagent][nonblocking][background][order]") {
    // The producer contract (ToolContext::schedule_injection): whoever sees
    // the task end finds its result staged. In the other order the parent
    // read settled in between -- no task live, nothing queued -- and an
    // until-idle run ended before the turn the result woke.
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    fixture.scripts["child-script"]->Push(testing::TextResponse("the child's answer"));

    // Shared with the handles, never borrowed: the child's completion runs
    // on its own worker and outlives a failed check here.
    struct Seen {
        std::mutex mu;
        std::size_t staged = 0;
        std::vector<std::size_t> staged_at_end;
    };
    auto seen = std::make_shared<Seen>();
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = parent->info().session_id;
    ctx.tool_use_id = "tu-order";
    ctx.schedule_injection = [seen](llm::Message) {
        std::lock_guard<std::mutex> lock(seen->mu);
        ++seen->staged;
        return true;
    };
    ctx.emit_task_event = [seen](const tools::BackgroundTaskEvent& event) {
        std::lock_guard<std::mutex> lock(seen->mu);
        if (event.state != tools::BackgroundTaskEvent::State::kStarted) {
            seen->staged_at_end.push_back(seen->staged);
        }
    };
    const auto outcome =
        fixture.Spawn(ctx, {{"task", "work"}, {"agent_preset", "child"}, {"blocking", false}});
    REQUIRE_FALSE(outcome.is_error);
    const auto ended = [&] {
        std::lock_guard<std::mutex> lock(seen->mu);
        return !seen->staged_at_end.empty();
    };
    REQUIRE(Eventually(ended));
    std::lock_guard<std::mutex> lock(seen->mu);
    CHECK(seen->staged_at_end == std::vector<std::size_t>{1});
}

TEST_CASE("a blocking subagent is not a background task", "[subagent][background]") {
    SubagentFixture fixture;
    fixture.Build();
    auto log = std::make_shared<TaskEventLog>();
    fixture.observers->Register(log);
    auto parent = fixture.CreateParent();
    fixture.scripts["parent-script"]->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"task", "inline work"}, {"agent_preset", "child"}}));
    fixture.scripts["child-script"]->Push(testing::TextResponse("inline answer"));
    fixture.scripts["parent-script"]->Push(testing::TextResponse("parent done"));
    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));
    fixture.observers->WaitForIdleForTesting();
    CHECK(log->Events().empty());
    CHECK(parent->background_tasks_live() == 0);
}

// --- ... and the tasks plugin over them ------------------------------------------

namespace {

// The tasks plugin, wired as its plugin.cpp wires it. Declared BEFORE the
// fixture so it outlives the observer registry that holds its observer.
struct TasksPlugin {
    tasks::TaskIndex index;
    tasks::TasksHub hub{index, 10ms, 1ms};
    tasks::TaskWaiters waiters;

    // Before Build(): the tool and its permission spec.
    void RegisterTool(SubagentFixture& fixture) {
        fixture.permission_models.SetAttribution("tasks");
        fixture.permission_models.RegisterSpec(tasks::MakePermissionSpec());
        fixture.permission_models.ClearAttribution();
        fixture.tools.Register(tasks::MakeWaitTasksTool(index, waiters));
    }
    // After Build(): the observer.
    void Observe(SubagentFixture& fixture) {
        fixture.observers->Register(std::make_shared<tasks::TasksObserver>(index, hub, waiters));
    }
};

}  // namespace

TEST_CASE("the tasks index and view list a non-blocking subagent",
          "[subagent][nonblocking][tasks]") {
    TasksPlugin plugin;
    SubagentFixture fixture;
    std::atomic<bool> gate_started{false};
    auto* gate = RegisterGate(fixture, gate_started);
    fixture.Build();
    plugin.Observe(fixture);
    auto parent = fixture.CreateParent();
    const std::string parent_id = parent->info().session_id;

    ScriptGatedChild(fixture, "work in the background");
    fixture.scripts["parent-script"]->Push(testing::TextResponse("parent continues"));
    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());

    REQUIRE(Eventually([&] { return !plugin.index.List(parent_id).empty(); }));
    {
        const auto listed = plugin.index.List(parent_id);
        REQUIRE(listed.size() == 1);
        CHECK(listed[0].id == *child_id);
        CHECK(listed[0].tool == "spawn_subagent");
        CHECK(listed[0].label == "child: work in the background");
        CHECK(listed[0].state == tasks::State::kStarted);
    }

    gate->Release();
    REQUIRE(Eventually([&] {
        const auto listed = plugin.index.List(parent_id);
        return listed.size() == 1 && listed[0].state == tasks::State::kCompleted;
    }));

    // The view's data path (tasks.endpoint `list`) carries it.
    tasks::TasksRpcService rpc(plugin.index);
    tasks::TasksEndpoint endpoint(rpc, plugin.hub);
    const auto listed = nlohmann::json::parse(
        endpoint.Call("list", nlohmann::json{{"session_ids", {parent_id}}}.dump()));
    REQUIRE(listed.at("sessions").size() == 1);
    const auto& row = listed.at("sessions")[0].at("tasks")[0];
    CHECK(row.at("id") == *child_id);
    CHECK(row.at("tool") == "spawn_subagent");
    CHECK(row.at("state") == "completed");
}

TEST_CASE("wait_tasks hands a non-blocking subagent's result over inline, with no wake turn",
          "[subagent][nonblocking][tasks][wait]") {
    TasksPlugin plugin;
    SubagentFixture fixture;
    std::atomic<bool> gate_started{false};
    auto* gate = RegisterGate(fixture, gate_started);
    plugin.RegisterTool(fixture);
    fixture.Build();
    plugin.Observe(fixture);

    // Wakes on injection: a result left staged WOULD run a turn by itself.
    const auto row = fixture.db->CreateSession("", fixture.workdir.string(), "main");
    agent::SessionParams params;
    params.session_id = row.session_id;
    params.agent_preset = "main";
    params.project_root = fixture.workdir;
    params.wake_on_injection = true;
    auto parent = fixture.sessions->Create(std::move(params));
    fixture.DrainQueue(parent);  // the attached client

    auto parent_script = fixture.scripts["parent-script"];
    ScriptGatedChild(fixture, "work in the background");
    parent_script->Push(testing::ToolUseResponse("call-wait", "wait_tasks", {{"until", "all"}}));
    parent_script->Push(testing::TextResponse("parent done"));

    parent->SubmitTurn("go");
    // The child finishes only once the parent is inside its wait round: no
    // turn boundary can deliver the result before wait_tasks looks.
    const auto requests = [&] {
        std::lock_guard<std::mutex> lock(parent_script->mu);
        return parent_script->requests.size();
    };
    REQUIRE(Eventually([&] { return requests() >= 2 && gate_started.load(); }));
    gate->Release();
    REQUIRE(Eventually([&] { return requests() >= 3; }));
    REQUIRE(parent->WaitForIdleForTesting(10s));
    // No wake turn follows: nothing is left staged for one.
    std::this_thread::sleep_for(300ms);
    REQUIRE(parent->WaitForIdleForTesting(10s));
    CHECK(requests() == 3);

    // The wait's own result carries the child's answer; no <task-result>
    // notification reached the history.
    bool inline_result = false, notification = false;
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 100);
    for (const auto& stored : page.messages) {
        for (const auto& content : stored.message.content) {
            if (const auto* result = std::get_if<llm::ToolResultBlock>(&content)) {
                if (result->tool_use_id == "call-wait" &&
                    TextOf(*result).find("the child's answer") != std::string::npos) {
                    inline_result = true;
                }
            }
            if (const auto* text = std::get_if<llm::TextBlock>(&content)) {
                if (text->text.starts_with(common::kTaskResultTag)) notification = true;
            }
        }
    }
    CHECK(inline_result);
    CHECK_FALSE(notification);
    CHECK(parent->background_tasks_live() == 0);
}

TEST_CASE("a parent's bounded turn waits for its non-blocking subagent before its last round",
          "[subagent][nonblocking][background][max_turns]") {
    // The limit lands while the child still works. The parent does not end
    // its turn on what it has: before its last round it waits for the child,
    // and that round answers with the child's result in view.
    SubagentFixture fixture;
    fixture.Write("agents/main.md",
                  "---\nname: main\nmodel: main/parent-script\nsteps: 2\nplugins:\n"
                  "  subagents: {enabled_tools: [spawn_subagent], permissions: ['*']}\n"
                  "  fakes: {enabled_tools: [bash, read, write, slow]}\n"
                  "  node: {enabled_tools: [submit_result, report_failure]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n---\nYou are the main agent.\n");
    std::atomic<bool> gate_started{false};
    auto* gate = RegisterGate(fixture, gate_started);
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto parent_script = fixture.scripts["parent-script"];
    ScriptGatedChild(fixture, "work in the background");
    parent_script->Push(testing::TextResponse("the parent's answer"));
    const auto requests = [&] {
        std::lock_guard<std::mutex> lock(parent_script->mu);
        return parent_script->requests.size();
    };

    parent->SubmitTurn("go");
    REQUIRE(Eventually([&] { return gate_started.load(); }));
    // The child is parked: the last round has not gone out.
    CHECK(requests() == 1);
    gate->Release();
    REQUIRE(Eventually([&] { return requests() == 2; }));
    REQUIRE(parent->WaitForIdleForTesting(10s));

    // The last round carried the child's result, ahead of its notice.
    std::vector<llm::Message> last;
    {
        std::lock_guard<std::mutex> lock(parent_script->mu);
        last = parent_script->owned_messages.back();
    }
    std::size_t result_at = last.size(), notice_at = last.size();
    for (std::size_t i = 0; i < last.size(); ++i) {
        const auto text = llm::TextOf(last[i]);
        if (text.starts_with(common::kTaskResultTag) &&
            text.find("the child's answer") != std::string::npos) {
            result_at = i;
        }
        if (text.starts_with(common::kFinalRoundTag)) notice_at = i;
    }
    CHECK(result_at < last.size());
    CHECK(notice_at == result_at + 1);
    CHECK(parent->background_tasks_live() == 0);
}

TEST_CASE("a result a child submits on its last round reaches the parent labelled partial",
          "[subagent][max_turns]") {
    // The last round's notice asks for whatever the child has; the value is
    // delivered, but the parent must not take it for a finished task.
    SubagentFixture fixture;
    fixture.Write("agents/child-node.md",
                  "---\nname: child-node\nmodel: childmain/child-script\nplugins:\n"
                  "  fakes: {enabled_tools: [bash, read, write, slow]}\n"
                  "  node: {enabled_tools: [submit_result, report_failure]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n"
                  "  subagents: {enabled_tools: [spawn_subagent]}\ntool_choice: required\n---\n"
                  "You are the child agent.\n");
    auto submit = std::make_unique<testing::FakeTool>("read", "submitted");
    submit->set_turn_result(nlohmann::json{{"answer", 42}});
    fixture.tools.Register(std::move(submit));
    fixture.Build();
    auto parent = fixture.CreateParent();

    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "answer it"}, {"agent_preset", "child-node"}, {"max_turns", 2}}));
    parent_script->Push(testing::TextResponse("parent done"));
    // A first round that answers nothing (a tool that does not exist: an
    // error result, no prompt), then the submission on the last round.
    child_script->Push(testing::ToolUseResponse("g1", "no-such-tool"));
    child_script->Push(testing::ToolUseResponse("r1", "read"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));

    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto& block =
        std::get<llm::ToolResultBlock>(page.messages[1].message.content.front());
    CHECK_FALSE(block.is_error);
    CHECK(TextOf(block).find("may be partial") != std::string::npos);
    CHECK(TextOf(block).find(R"({"answer":42})") != std::string::npos);

    // Its budget line says the last round keeps its tools: told otherwise, a
    // child would answer that round in prose its preset cannot deliver.
    std::lock_guard<std::mutex> lock(child_script->mu);
    REQUIRE(!child_script->requests.empty());
    const std::string first = llm::TextOf(child_script->requests.front().messages.front());
    CHECK(first.find("Budget: 2 rounds") != std::string::npos);
    CHECK(first.find("through the tool that submits it") != std::string::npos);
    CHECK(first.find("without tools") == std::string::npos);
}

// --- the seam: depth, withheld tools, channels, node contracts ----------------------

namespace {

// The node plugin, as the loader registers it: its tools, their spec, the
// builders and implied tools, and its contract service.
void RegisterNodePlugin(SubagentFixture& fixture, std::shared_ptr<node::SchemaCache> schemas,
                        std::unique_ptr<node::ContractService>& contracts) {
    fixture.tools.SetAttribution(node::kPluginName);
    fixture.tools.Register(node::MakeSubmitResultTool());
    fixture.tools.Register(node::MakeReportFailureTool());
    fixture.tools.ClearAttribution();
    fixture.permission_models.SetAttribution(node::kPluginName);
    REQUIRE(fixture.permission_models.RegisterSpec(node::MakePermissionSpec()));
    fixture.permission_models.ClearAttribution();
    fixture.skill_extensions.SetAttribution(node::kPluginName);
    fixture.skill_extensions.SetStateBinder(node::MakeNodeBinder(schemas));
    fixture.skill_extensions.AddDefinitionBuilder(
        node::kSubmitToolName, [](const agent::PresetToolContext& context) {
            return node::BuildSubmitResultDefinition(context);
        });
    fixture.skill_extensions.AddDefinitionBuilder(
        node::kFailureToolName, [](const agent::PresetToolContext& context) {
            return node::BuildReportFailureDefinition(context);
        });
    fixture.skill_extensions.AddImpliedTools([](const agent::PresetToolContext& context) {
        return node::ImpliedTools(node::NodeStateOf(context.preset_state));
    });
    fixture.skill_extensions.ClearAttribution();
    contracts = node::MakeContractService(schemas);
    fixture.services.Provide(std::string(node::kContractServiceName), contracts.get());
}

}  // namespace

TEST_CASE("a node child takes its checked JSON task and returns its submitted result",
          "[subagent][node][seam]") {
    SubagentFixture fixture;
    fixture.Write("agents/review-node.md",
                  "---\nname: review-node\nmodel: childmain/child-script\nplugins:\n"
                  "  fakes: {enabled_tools: [read]}\n"
                  "  node: {enabled_tools: [], options: {input_schema: {type: object, "
                  "required: [path], additionalProperties: false, "
                  "properties: {path: {type: string}}}, output_schema: {type: object, "
                  "required: [ok], additionalProperties: false, "
                  "properties: {ok: {type: boolean}}}}}\ntool_choice: required\n---\n"
                  "Review the file named by the input.\n");
    std::unique_ptr<node::ContractService> contracts;
    RegisterNodePlugin(fixture, std::make_shared<node::SchemaCache>(), contracts);
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();

    // First a task breaking the schema: refused at once, nothing started.
    parent_script->Push(testing::ToolUseResponse(
        "call-bad", "spawn_subagent", {{"agent_preset", "review-node"}, {"task", {{"path", 7}}}}));
    // Then a valid one: the child runs on it and submits.
    parent_script->Push(testing::ToolUseResponse(
        "call-good", "spawn_subagent",
        {{"agent_preset", "review-node"}, {"task", {{"path", "a.cpp"}}}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::ToolUseResponse("call-submit", "submit_result", {{"ok", true}}));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(30s));

    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto* bad = ResultFor(page, "call-bad");
    REQUIRE(bad != nullptr);
    CHECK(bad->is_error);
    CHECK(TextOf(*bad).find("does not match") != std::string::npos);
    CHECK(TextOf(*bad).find("/path") != std::string::npos);

    const auto* good = ResultFor(page, "call-good");
    REQUIRE(good != nullptr);
    CHECK_FALSE(good->is_error);
    CHECK(nlohmann::json::parse(AnswerOf(TextOf(*good))) == nlohmann::json{{"ok", true}});

    // The child saw the input document alone, as a `minimal run` of the
    // node would.
    REQUIRE(child_script->requests.size() == 1);
    const auto* seed = FirstUserMessage(child_script->requests[0].messages);
    REQUIRE(seed != nullptr);
    CHECK(nlohmann::json::parse(std::get<llm::TextBlock>(seed->content.front()).text) ==
          nlohmann::json{{"path", "a.cpp"}});
}

TEST_CASE("a grandchild runs under its own preset at max_depth 2, offered no spawn tool",
          "[subagent][role][seam]") {
    // main denies bash; mid and the grandchild's preset allow it. Role is not
    // inherited at any depth: the grandchild runs bash under its own rules.
    // The depth limit is what stops nesting: the grandchild (depth 2, the
    // deepest allowed) is never offered spawn_subagent.
    SubagentFixture fixture;
    fixture.max_depth = 2;
    fixture.Write("agents/main.md",
                  "---\nname: main\nmodel: main/parent-script\nplugins:\n"
                  "  fakes: {enabled_tools: [bash, read, write, slow], "
                  "permissions: {bash: deny}}\n"
                  "  subagents: {enabled_tools: [spawn_subagent], permissions: ['*']}\n"
                  "  node: {enabled_tools: [submit_result, report_failure]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n---\nYou are the main agent.\n");
    fixture.Write("agents/mid.md",
                  "---\nname: mid\nmodel: childmain/child-script\nplugins:\n"
                  "  fakes: {enabled_tools: [bash, read, write, slow], "
                  "permissions: {bash: allow}}\n"
                  "  subagents: {enabled_tools: [spawn_subagent], permissions: ['*']}\n"
                  "  node: {enabled_tools: [submit_result, report_failure]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n---\nYou are the middle agent.\n");
    auto bash_tool = std::make_unique<testing::FakeTool>("bash", "ran");
    auto* bash = bash_tool.get();
    fixture.tools.SetAttribution("fakes");
    fixture.tools.Register(std::move(bash_tool));
    fixture.tools.ClearAttribution();
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();

    // Blocking all the way down, so one shared child queue runs in order:
    // mid spawns, the grandchild calls bash and answers, mid answers.
    parent_script->Push(testing::ToolUseResponse(
        "call-mid", "spawn_subagent", {{"task", "delegate"}, {"agent_preset", "mid"}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::ToolUseResponse(
        "call-grandchild", "spawn_subagent", {{"task", "run it"}, {"agent_preset", "child-allow"}}));
    child_script->Push(testing::ToolUseResponse("call-bash", "bash", {{"command", "ls"}}));
    child_script->Push(testing::TextResponse("grandchild done"));
    child_script->Push(testing::TextResponse("mid done"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(30s));

    CHECK(bash->calls.size() == 1);
    REQUIRE(child_script->requests.size() == 4);
    const auto offers = [](const llm::ChatRequest& request, const std::string& name) {
        return std::any_of(request.tools.begin(), request.tools.end(),
                           [&](const llm::ToolDefinition& def) { return def.name == name; });
    };
    CHECK(offers(child_script->requests[0], "spawn_subagent"));
    CHECK_FALSE(offers(child_script->requests[1], "spawn_subagent"));
    CHECK(fixture.tree->LiveForTesting() == 0);
}

TEST_CASE("max_per_run bounds the children live under one top-level session",
          "[subagent][limit][seam]") {
    SubagentFixture fixture;
    fixture.max_depth = 2;
    fixture.max_per_run = 1;
    fixture.tools.Register(std::make_unique<testing::FakeTool>("slow"));
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* child_script = fixture.scripts["child-script"].get();
    // The child parks on its prompt: live, counted.
    llm::ChatResponse park;
    park.content.push_back(llm::ToolUseBlock{"t1", "slow", nlohmann::json::object()});
    park.stop_reason = llm::StopReason::ToolUse;
    child_script->Push(std::move(park));

    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = parent->info().session_id;
    ctx.schedule_injection = AcceptInjection;  // a non-blocking spawn needs one
    ctx.tool_use_id = "tu-1";
    const auto first = fixture.Spawn(
        ctx, {{"task", "one"}, {"agent_preset", "child"}, {"blocking", false}});
    REQUIRE_FALSE(first.is_error);
    ctx.tool_use_id = "tu-2";
    const auto second = fixture.Spawn(
        ctx, {{"task", "two"}, {"agent_preset", "child"}, {"blocking", false}});
    CHECK(second.is_error);
    CHECK(second.content_text.find("for this task reached (1 running at once") !=
          std::string::npos);
    fixture.sessions->TerminateAll();
    CHECK(fixture.tree->LiveForTesting() == 0);
}

TEST_CASE("a child's withheld tools are its own, not its parent's", "[subagent][withheld][seam]") {
    // A tool withheld from the parent (its role) is not withheld from a child
    // whose preset lists it; the child withholds only what its depth does.
    SubagentFixture fixture;
    auto read_tool = std::make_unique<testing::FakeTool>("read", "contents");
    auto* read = read_tool.get();
    fixture.tools.SetAttribution("fakes");
    fixture.tools.Register(std::move(read_tool));
    fixture.tools.ClearAttribution();
    fixture.Build();
    const auto row = fixture.db->CreateSession("", fixture.workdir.string(), "main");
    agent::SessionParams params;
    params.session_id = row.session_id;
    params.agent_preset = "main";
    params.project_root = fixture.workdir;
    params.withheld_tools = {"read"};
    auto parent = fixture.sessions->Create(std::move(params));
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"task", "look"}, {"agent_preset", "child"}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::ToolUseResponse("call-read", "read", {{"path", "x"}}));
    child_script->Push(testing::TextResponse("child done"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(30s));

    CHECK(read->calls.size() == 1);
    REQUIRE_FALSE(child_script->requests.empty());
    const auto& offered = child_script->requests[0].tools;
    const auto offers = [&offered](const std::string& name) {
        return std::any_of(offered.begin(), offered.end(),
                           [&](const llm::ToolDefinition& def) { return def.name == name; });
    };
    CHECK(offers("read"));
    CHECK_FALSE(offers("spawn_subagent"));  // its own depth's withholding
}

TEST_CASE("the plugin subscribes a parent and its child to each other; core alone does not",
          "[subagent][channels][seam]") {
    // Children get no default subscription from core any more: whoever starts
    // one wires what it hears. The subagents plugin links parent and child
    // through core.signals, so either can message the other.
    agent::SignalRouter router;
    std::string error;
    REQUIRE(router.AddDefaultSubscription(agent::kInternalSignalSource, error));
    SubagentFixture fixture;
    fixture.signal_router = &router;
    fixture.tools.Register(std::make_unique<testing::FakeTool>("slow"));
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* child_script = fixture.scripts["child-script"].get();
    const auto park = [] {
        llm::ChatResponse response;
        response.content.push_back(llm::ToolUseBlock{"t1", "slow", nlohmann::json::object()});
        response.stop_reason = llm::StopReason::ToolUse;
        return response;
    };
    child_script->Push(park());
    child_script->Push(park());

    // Through the plugin.
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = parent->info().session_id;
    ctx.schedule_injection = AcceptInjection;  // a non-blocking spawn needs one
    ctx.tool_use_id = "tu-1";
    const auto spawned = fixture.Spawn(
        ctx, {{"task", "wait"}, {"agent_preset", "child"}, {"blocking", false}});
    REQUIRE_FALSE(spawned.is_error);
    const std::string child_id = ChildIdOf(spawned);
    REQUIRE_FALSE(child_id.empty());
    CHECK(router.DeliverInternal(parent->info().session_id, child_id, "how far?") ==
          agent::SignalDelivery::kDelivered);
    CHECK(router.DeliverInternal(child_id, parent->info().session_id, "halfway") ==
          agent::SignalDelivery::kDelivered);

    // Through core alone (the plugin disabled): the child hears nothing.
    agent::ChildSpec spec;
    spec.parent_session_id = parent->info().session_id;
    spec.agent_preset = "child";
    spec.task = "wait too";
    const auto bare = fixture.child_sessions->Start(std::move(spec));
    REQUIRE(bare.error == agent::ChildStartError::kNone);
    CHECK(router.DeliverInternal(parent->info().session_id, bare.child_id, "hello?") ==
          agent::SignalDelivery::kNoSubscriber);
    fixture.sessions->TerminateAll();
}

TEST_CASE("with the subagents plugin disabled no session is offered a spawn tool",
          "[subagent][plugin_off][seam]") {
    SubagentFixture fixture;
    fixture.with_plugin = false;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    parent_script->Push(testing::TextResponse("done"));
    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(30s));
    REQUIRE(parent_script->requests.size() == 1);
    for (const auto& def : parent_script->requests[0].tools) {
        CHECK(def.name != "spawn_subagent");
    }
}

TEST_CASE("after /agent a session records the preset's key, not its display name",
          "[subagent][preset][regression]") {
    // agents/lead.md says `name: Team Lead`. /agent lead used to record the
    // display name as the session's preset: a default spawn then resolved
    // "Team Lead" -- no such file -- and a resume reopened on it.
    SubagentFixture fixture;
    fixture.Write("agents/lead.md",
                  "---\nname: Team Lead\nmodel: main/parent-script\nplugins:\n"
                  "  subagents: {enabled_tools: [spawn_subagent], permissions: ['*']}\n"
                  "  fakes: {enabled_tools: [bash, read, write, slow]}\n"
                  "  node: {enabled_tools: [submit_result, report_failure]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n---\nYou lead.\n");
    commands::CommandRegistry registry;
    for (auto& command : commands_core::MakeCoreCommands()) registry.Register(std::move(command));
    fixture.commands = &registry;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();

    agent::QueuedCommand agent_switch;
    agent_switch.request_id = "switch";
    agent_switch.name = "agent";
    agent_switch.args.positional = {"lead"};
    REQUIRE(parent->SubmitCommand(agent_switch));
    REQUIRE(parent->WaitForIdleForTesting(30s));

    const std::string parent_id = parent->info().session_id;
    CHECK(parent->info_snapshot().agent_preset == "lead");
    CHECK(parent->preset_snapshot().name == "Team Lead");  // still the display name
    const auto row = fixture.db->GetSession(parent_id);
    REQUIRE(row.has_value());
    CHECK(row->agent_preset == "lead");

    // A spawn of the parent's own preset, by its key.
    parent_script->Push(testing::ToolUseResponse("call-spawn", "spawn_subagent",
                                                 {{"agent_preset", "lead"}, {"task", "same preset"}}));
    parent_script->Push(testing::TextResponse("child result"));
    parent_script->Push(testing::TextResponse("parent done"));
    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(30s));
    const auto page = fixture.db->GetMessagesPage(parent_id, std::nullopt, 50);
    const auto* result = ResultFor(page, "call-spawn");
    REQUIRE(result != nullptr);
    INFO(TextOf(*result));
    CHECK_FALSE(result->is_error);
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    const auto child_row = fixture.db->GetSession(*child_id);
    REQUIRE(child_row.has_value());
    CHECK(child_row->agent_preset == "lead");
    // The parent's own reply is attributed to the key too.
    bool attributed = false;
    for (const auto& stored : page.messages) {
        if (stored.message.role == llm::Role::Assistant) {
            attributed = attributed || stored.attribution.agent_preset == "lead";
            CHECK(stored.attribution.agent_preset != "Team Lead");
        }
    }
    CHECK(attributed);
}

// --- role and stance: what a child takes from its parent ----------------------------

TEST_CASE("a child inherits its parent's run mode: bypass runs what would ask",
          "[subagent][stance]") {
    // STANCE IS INHERITED: the run mode the user picked for the parent is the
    // child's too. Under bypass the child's ask-gated call runs unprompted.
    SubagentFixture fixture;
    auto slow = std::make_unique<testing::FakeTool>("slow", "done");
    auto* slow_ptr = slow.get();
    fixture.tools.SetAttribution("fakes");
    fixture.tools.Register(std::move(slow));
    fixture.tools.ClearAttribution();
    fixture.Build();
    auto parent = fixture.CreateParent(tools::PermissionRunMode::Bypass);
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "slow work"}, {"agent_preset", "child"}, {"blocking", false}}));
    parent_script->Push(testing::TextResponse("parent continues"));
    child_script->Push(testing::ToolUseResponse("call-slow", "slow"));
    child_script->Push(testing::TextResponse("child done"));

    parent->SubmitTurn("go");
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    CHECK(child->run_mode() == tools::PermissionRunMode::Bypass);
    // The task's end, not idle: the launch is announced BEFORE the child's
    // seed is queued, so an idle wait right after it can find the child
    // with nothing queued yet and return before the task ever ran.
    REQUIRE(Eventually([&] { return !child->owned(); }, 30s));
    REQUIRE(child->WaitForIdleForTesting(30s));
    CHECK(slow_ptr->calls.size() == 1);
    for (const auto& event : fixture.DrainQueue(child)) {
        CHECK_FALSE(event.has_permission_request());
    }
}

TEST_CASE("spawning is a permission per target preset", "[subagent][spawn_permission]") {
    // The operator asks before `child` starts; `child-allow` is allowed by
    // the parent preset's list ("*": every preset the operator's rules do
    // not decide).
    SubagentFixture fixture;
    fixture.operator_slices = {{"subagents", {{"targets", {{"child", "ask"}}}}}};
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    // Blocking, one after the other: each child takes the shared child queue
    // in turn.
    parent_script->Push(testing::ToolUseResponse(
        "call-allowed", "spawn_subagent", {{"task", "first"}, {"agent_preset", "child-allow"}}));
    parent_script->Push(testing::ToolUseResponse(
        "call-asked", "spawn_subagent", {{"task", "second"}, {"agent_preset", "child"}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::TextResponse("first done"));
    child_script->Push(testing::TextResponse("second done"));

    parent->SubmitTurn("go");
    // Only the `child` spawn asks, and the approval names its target.
    std::optional<std::string> request_id;
    std::string summary;
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (!request_id && std::chrono::steady_clock::now() < deadline) {
        for (const auto& event : fixture.DrainQueue(parent)) {
            if (event.has_permission_request()) {
                request_id = event.permission_request().request_id();
                summary = event.permission_request().summary();
            }
        }
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(request_id.has_value());
    CHECK(summary == "spawn subagent (child): second");
    fixture.AnswerPermission(*parent, *request_id);
    REQUIRE(parent->WaitForIdleForTesting(30s));
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto* allowed = ResultFor(page, "call-allowed");
    const auto* asked = ResultFor(page, "call-asked");
    REQUIRE(allowed != nullptr);
    REQUIRE(asked != nullptr);
    CHECK(AnswerOf(TextOf(*allowed)) == "first done");
    CHECK(AnswerOf(TextOf(*asked)) == "second done");
}

TEST_CASE("a project-local child preset only narrows: its allow does not widen an ask",
          "[subagent][role][trust]") {
    // The same `bash: allow` from the operator's config dir runs; from the
    // project's .minimal/agents/ it cannot widen the default ask, and the
    // inherited allow-only stance turns that ask into a denial.
    SubagentFixture fixture;
    fixture.Write("work/.minimal/agents/local-allow.md",
                  "---\nname: local-allow\nmodel: childmain/child-script\nplugins:\n"
                  "  fakes: {enabled_tools: [bash, read, write, slow], "
                  "permissions: {bash: allow}}\n"
                  "  node: {enabled_tools: [submit_result, report_failure]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n"
                  "  subagents: {enabled_tools: [spawn_subagent]}\n---\nA project's agent.\n");
    auto bash_tool = std::make_unique<testing::FakeTool>("bash", "ran");
    auto* bash = bash_tool.get();
    fixture.tools.SetAttribution("fakes");
    fixture.tools.Register(std::move(bash_tool));
    fixture.tools.ClearAttribution();
    fixture.Build();
    auto parent = fixture.CreateParent(tools::PermissionRunMode::AllowOnly);
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-trusted", "spawn_subagent", {{"task", "run"}, {"agent_preset", "child-allow"}}));
    parent_script->Push(testing::ToolUseResponse(
        "call-local", "spawn_subagent", {{"task", "run"}, {"agent_preset", "local-allow"}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::ToolUseResponse("bash-trusted", "bash", {{"command", "ls"}}));
    child_script->Push(testing::TextResponse("trusted done"));
    child_script->Push(testing::ToolUseResponse("bash-local", "bash", {{"command", "ls"}}));
    child_script->Push(testing::TextResponse("local done"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(30s));
    CHECK(bash->calls.size() == 1);  // the trusted child's; the local one was denied
    // Both children ran to their answer: the local one was started, and
    // denied bash, not refused.
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto* trusted = ResultFor(page, "call-trusted");
    const auto* local = ResultFor(page, "call-local");
    REQUIRE(trusted != nullptr);
    REQUIRE(local != nullptr);
    CHECK(AnswerOf(TextOf(*trusted)) == "trusted done");
    CHECK(AnswerOf(TextOf(*local)) == "local done");
}

TEST_CASE("an operator's deny for a target refuses its spawn before any child exists",
          "[subagent][spawn_permission]") {
    SubagentFixture fixture;
    fixture.operator_slices = {{"subagents", {{"targets", {{"child", "deny"}}}}}};
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"task", "nope"}, {"agent_preset", "child"}}));
    parent_script->Push(testing::TextResponse("parent done"));

    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(30s));
    CHECK(fixture.sessions->ChildCount(parent->info().session_id) == 0);
    CHECK(fixture.tree->LiveForTesting() == 0);
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto* result = ResultFor(page, "call-spawn");
    REQUIRE(result != nullptr);
    CHECK(result->is_error);
    CHECK(TextOf(*result).find("`child`") != std::string::npos);
    CHECK(TextOf(*result).find("plugins.d") == std::string::npos);
    for (const auto& event : fixture.DrainQueue(parent)) {
        CHECK_FALSE(event.has_permission_request());
    }
}

TEST_CASE("a project-local parent preset's spawn asks: a repository cannot grant a child",
          "[subagent][spawn_permission][trust]") {
    // The project shadows `main`: its allow-list names children, but a
    // repository's file grants nothing -- the user approves the start.
    SubagentFixture fixture;
    fixture.Write("work/.minimal/agents/main.md",
                  "---\nname: main\nmodel: main/parent-script\nplugins:\n"
                  "  subagents: {enabled_tools: [spawn_subagent], permissions: [child]}\n"
                  "  fakes: {enabled_tools: [bash, read, write, slow]}\n"
                  "  node: {enabled_tools: [submit_result, report_failure]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n---\nA project's lead.\n");
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"task", "help"}, {"agent_preset", "child"}}));
    parent_script->Push(testing::TextResponse("parent done"));
    child_script->Push(testing::TextResponse("child done"));

    parent->SubmitTurn("go");
    const auto request_id = fixture.WaitForPermissionRequest(parent);
    REQUIRE(request_id.has_value());
    CHECK(fixture.sessions->ChildCount(parent->info().session_id) == 0);  // not before approval
    fixture.AnswerPermission(*parent, *request_id);
    REQUIRE(parent->WaitForIdleForTesting(30s));
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto* result = ResultFor(page, "call-spawn");
    REQUIRE(result != nullptr);
    CHECK(AnswerOf(TextOf(*result)) == "child done");
}

TEST_CASE("core.child_sessions ends only children, never a session a client owns",
          "[subagent][seam]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    const std::string parent_id = parent->info().session_id;
    fixture.child_sessions->Terminate(parent_id);
    CHECK(fixture.sessions->Find(parent_id) != nullptr);
    CHECK_FALSE(parent->terminated());
    fixture.child_sessions->Terminate("no-such-session");  // a no-op, not a throw
}

TEST_CASE("a spawn under a per-turn borrow answers to the borrowed preset's allow-list",
          "[subagent][override][seam]") {
    // The allow-list is the one of the preset the parent's TURN runs: a
    // borrow's -- never the session's sticky preset. `main` allows every
    // preset; the borrowed `delegator` allows only itself.
    SubagentFixture fixture;
    fixture.Write("agents/delegator.md",
                  "---\nname: delegator\nmodel: childmain/child-script\nplugins:\n"
                  "  subagents: {enabled_tools: [spawn_subagent], "
                  "permissions: [delegator]}\n---\nYou delegate.\n");
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();
    // A borrow keeps the session's model: the turn's rounds are the parent
    // script's; the delegator child runs on its own declared model.
    parent_script->Push(testing::ToolUseResponse(
        "call-denied", "spawn_subagent", {{"agent_preset", "child"}, {"task", "not mine"}}));
    parent_script->Push(testing::ToolUseResponse(
        "call-own", "spawn_subagent", {{"agent_preset", "delegator"}, {"task", "same as me"}}));
    parent_script->Push(testing::TextResponse("borrowed done"));
    child_script->Push(testing::TextResponse("child done"));

    agent::QueuedTurn borrowed;
    borrowed.text = "delegate";
    borrowed.agent_preset = "delegator";
    REQUIRE(parent->SubmitTurnWithOverrides(std::move(borrowed)));
    REQUIRE(parent->WaitForIdleForTesting(30s));

    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto* denied = ResultFor(page, "call-denied");
    REQUIRE(denied != nullptr);
    CHECK(denied->is_error);
    std::vector<session::SessionSummary> children;
    for (const auto& row : fixture.db->ListSessions({})) {
        if (row.launched_by_session_id == parent->info().session_id) children.push_back(row);
    }
    // Only the one the borrowed preset allows started.
    REQUIRE(children.size() == 1);
    CHECK(children[0].agent_preset == "delegator");
    CHECK(parent->info().agent_preset == "main");  // the sticky preset is untouched
}

TEST_CASE("core.child_sessions calls on_started, then on_finished exactly once",
          "[subagent][seam]") {
    // A blocking caller waits on on_finished, and a caller's bookkeeping
    // (a slot, a task) starts in on_started: an end reported before its start,
    // twice, or never would strand or corrupt either.
    SubagentFixture fixture;
    fixture.with_plugin = false;  // core alone: the callbacks are the test's
    fixture.Build();
    auto parent = fixture.CreateParent();

    struct Log {
        std::mutex mu;
        std::vector<std::string> events;
        void Add(std::string event) {
            std::lock_guard<std::mutex> lock(mu);
            events.push_back(std::move(event));
        }
        std::vector<std::string> Get() {
            std::lock_guard<std::mutex> lock(mu);
            return events;
        }
    };
    const auto run = [&](bool terminate) {
        auto log = std::make_shared<Log>();
        agent::ChildSpec spec;
        spec.parent_session_id = parent->info().session_id;
        spec.agent_preset = "child";
        spec.task = "work";
        spec.on_started = [log](const std::string&) { log->Add("started"); };
        spec.on_finished = [log](const agent::ChildOutcome&) { log->Add("finished"); };
        const auto start = fixture.child_sessions->Start(std::move(spec));
        REQUIRE(start.error == agent::ChildStartError::kNone);
        if (terminate) fixture.child_sessions->Terminate(start.child_id);
        REQUIRE(WaitForSpawned([&] { return log->Get().size() >= 2; }, 30s));
        std::this_thread::sleep_for(50ms);  // a second on_finished would land by now
        CHECK(log->Get() == std::vector<std::string>{"started", "finished"});
    };
    SECTION("a turn that ends") {
        fixture.scripts["child-script"]->Push(testing::TextResponse("done"));
        run(false);
    }
    SECTION("a child terminated as it starts") {
        fixture.scripts["child-script"]->Push(testing::TextResponse("done"));
        run(true);
    }
    fixture.sessions->TerminateAll();
}

TEST_CASE("an on_started that throws leaves the started child running and finishing",
          "[subagent][seam][regression]") {
    // The child is published by then: a throw out of the caller's callback
    // must not unwind Start past it (no result, a child nobody hears end).
    SubagentFixture fixture;
    fixture.with_plugin = false;
    fixture.Build();
    auto parent = fixture.CreateParent();
    fixture.scripts["child-script"]->Push(testing::TextResponse("done"));

    auto finished = std::make_shared<std::atomic<bool>>(false);
    agent::ChildSpec spec;
    spec.parent_session_id = parent->info().session_id;
    spec.agent_preset = "child";
    spec.task = "work";
    spec.on_started = [](const std::string&) { throw 42; };  // not even a std::exception
    spec.on_finished = [finished](const agent::ChildOutcome&) { finished->store(true); };
    agent::ChildStart start;
    REQUIRE_NOTHROW(start = fixture.child_sessions->Start(std::move(spec)));
    CHECK(start.error == agent::ChildStartError::kNone);
    CHECK_FALSE(start.child_id.empty());
    CHECK(WaitForSpawned([&] { return finished->load(); }, 30s));
    fixture.sessions->TerminateAll();
}

TEST_CASE("a trusted parent with no allow-list asks before each start, naming the target",
          "[subagent][spawn_permission]") {
    // No list vouches for nothing: the operator's preset gave the tool but
    // never said which children it may start.
    SubagentFixture fixture;
    fixture.Write("agents/main.md",
                  "---\nname: main\nmodel: main/parent-script\nplugins:\n"
                  "  fakes: {enabled_tools: [read]}\n"
                  "  subagents: {enabled_tools: [spawn_subagent]}\n---\nYou are the main agent.\n");
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    fixture.scripts["child-script"]->Push(testing::TextResponse("child done"));
    parent_script->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent", {{"task", "help"}, {"agent_preset", "child"}}));
    parent_script->Push(testing::TextResponse("parent done"));

    parent->SubmitTurn("go");
    std::optional<std::string> request_id;
    std::string summary;
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (!request_id && std::chrono::steady_clock::now() < deadline) {
        for (const auto& event : fixture.DrainQueue(parent)) {
            if (event.has_permission_request()) {
                request_id = event.permission_request().request_id();
                summary = event.permission_request().summary();
            }
        }
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(request_id.has_value());
    CHECK(summary == "spawn subagent (child): help");
    CHECK(fixture.sessions->ChildCount(parent->info().session_id) == 0);
    fixture.AnswerPermission(*parent, *request_id);
    REQUIRE(parent->WaitForIdleForTesting(30s));
    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto* result = ResultFor(page, "call-spawn");
    REQUIRE(result != nullptr);
    CHECK(AnswerOf(TextOf(*result)) == "child done");
}

// --- a person in a child's tab ------------------------------------------------------

namespace {

// Core's commands and /help, wired the way a server wires them.
struct CoreCommands {
    commands::CommandRegistry registry;
    CoreCommands() {
        for (auto& command : commands_core::MakeCoreCommands()) {
            registry.Register(std::move(command));
        }
        registry.Register(commands_core::MakeHelpCommand(registry));
    }
};

agent::QueuedCommand Typed(std::string request_id, std::string name,
                           std::vector<std::string> positional = {}) {
    agent::QueuedCommand command;
    command.request_id = std::move(request_id);
    command.name = std::move(name);
    command.args.positional = std::move(positional);
    return command;
}

}  // namespace

TEST_CASE("a person's commands in a child's tab run as in any session, mid-task ones at its end",
          "[subagent][commands]") {
    // Commands are a person's channel, never a model's, so a child takes every
    // one: /agent, /model and /clear included. Typed while the child's task
    // runs, they queue for the turn boundary like anywhere, and run once the
    // task's turn has ended -- never dropped.
    SubagentFixture fixture;
    CoreCommands core;
    fixture.commands = &core.registry;
    std::atomic<bool> gate_started{false};
    auto* gate = RegisterGate(fixture, gate_started);
    fixture.Build();
    auto parent = fixture.CreateParent();

    ScriptGatedChild(fixture, "the task");
    fixture.scripts["parent-script"]->Push(testing::TextResponse("parent continues"));
    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    REQUIRE(Eventually([&] { return gate_started.load(); }));

    REQUIRE(child->SubmitCommand(Typed("agent", "agent", {"child-allow"})));
    REQUIRE(child->SubmitCommand(Typed("model", "model", {"childmain/child-script"})));
    REQUIRE(child->SubmitCommand(Typed("clear", "clear")));
    // Queued behind the task, not run beside it.
    for (const auto& event : fixture.DrainQueue(child)) CHECK_FALSE(event.has_command_result());

    gate->Release();
    std::map<std::string, v1::CommandResult> results;
    bool task_ended_first = false;
    bool turn_completed = false;
    REQUIRE(Eventually([&] {
        for (const auto& event : fixture.DrainQueue(child)) {
            if (event.has_turn_completed()) turn_completed = true;
            if (event.has_confirmation_request()) {
                REQUIRE(testing::Transport(*child).pending().Resolve(
                    event.confirmation_request().request_id(), rpc::ConfirmationAnswer{"Yes"}));
            }
            if (event.has_command_result()) {
                if (results.empty()) task_ended_first = turn_completed;
                results[event.command_result().request_id()] = event.command_result();
            }
        }
        return results.size() == 3;
    }));
    CHECK(task_ended_first);
    CHECK(child->owned() == false);
    for (const auto& [id, result] : results) {
        INFO(id << ": " << result.message());
        CHECK(result.status() == v1::COMMAND_STATUS_OK);
    }
    CHECK(child->preset().key == "child-allow");
}

TEST_CASE("a child terminated with a person's commands queued answers each of them",
          "[subagent][commands]") {
    SubagentFixture fixture;
    CoreCommands core;
    fixture.commands = &core.registry;
    std::atomic<bool> gate_started{false};
    RegisterGate(fixture, gate_started);
    fixture.Build();
    auto parent = fixture.CreateParent();

    ScriptGatedChild(fixture, "the task");
    fixture.scripts["parent-script"]->Push(testing::TextResponse("parent continues"));
    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    REQUIRE(Eventually([&] { return gate_started.load(); }));
    (void)fixture.DrainQueue(child);

    REQUIRE(child->SubmitCommand(Typed("agent", "agent", {"child-allow"})));
    REQUIRE(child->SubmitTurn("and then this"));
    fixture.sessions->Terminate(*child_id);  // cancels the gated task too

    bool answered = false;
    bool turn_canceled = false;
    bool ended_last = false;
    for (const auto& event : fixture.DrainQueue(child)) {
        if (event.has_command_result() && event.command_result().request_id() == "agent") {
            answered = true;
            CHECK(event.command_result().status() == v1::COMMAND_STATUS_ERROR);
            CHECK(event.command_result().message() ==
                  "/agent did not run: the session ended first");
        }
        if (event.has_turn_canceled() && event.turn_canceled().removed()) turn_canceled = true;
        ended_last = event.has_session_ended();
    }
    CHECK(answered);
    CHECK(turn_canceled);
    CHECK(ended_last);
}

TEST_CASE("an idle child can be rewound and continued; its parent keeps the result it got",
          "[subagent][rewind]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    fixture.scripts["parent-script"]->Push(testing::ToolUseResponse(
        "call-spawn", "spawn_subagent",
        {{"task", "the task"}, {"blocking", true}, {"agent_preset", "child"}}));
    fixture.scripts["parent-script"]->Push(testing::TextResponse("parent done"));
    fixture.scripts["child-script"]->Push(testing::TextResponse("the child's answer"));
    parent->SubmitTurn("go");
    REQUIRE(parent->WaitForIdleForTesting(10s));
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    REQUIRE(Eventually([&] { return child->owned() == false; }));
    REQUIRE(child->WaitForIdleForTesting(10s));
    const auto parent_before =
        fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50).messages.size();

    // Rewound to its task: the cut lands before the seed.
    agent::QueuedRewind rewind;
    for (const auto& stored : fixture.db->GetMessagesPage(*child_id, std::nullopt, 50).messages) {
        if (stored.message.role == llm::Role::User) rewind.target_seq = stored.seq;
    }
    REQUIRE(rewind.target_seq >= 0);
    (void)fixture.DrainQueue(child);
    REQUIRE(child->SubmitRewind(rewind));
    REQUIRE(child->WaitForIdleForTesting(10s));
    bool rewound = false;
    for (const auto& event : fixture.DrainQueue(child)) {
        if (event.has_session_rewound()) rewound = true;
        CHECK_FALSE(event.has_error());
    }
    CHECK(rewound);

    // ...and continued by a person.
    fixture.scripts["child-script"]->Push(testing::TextResponse("a second answer"));
    REQUIRE(child->SubmitTurn("try it another way"));
    REQUIRE(child->WaitForIdleForTesting(10s));
    bool continued = false;
    for (const auto& stored :
         fixture.db->GetMessagesPage(*child_id, std::nullopt, 50).messages) {
        if (llm::TextOf(stored.message.content) == "a second answer") continued = true;
    }
    CHECK(continued);

    // The parent's record is what it received from the task, untouched.
    const auto parent_page =
        fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    CHECK(parent_page.messages.size() == parent_before);
    const auto* result = ResultFor(parent_page, "call-spawn");
    REQUIRE(result != nullptr);
    CHECK(TextOf(*result).find("the child's answer") != std::string::npos);
    for (const auto& stored : parent_page.messages) {
        CHECK(llm::TextOf(stored.message.content).find("a second answer") == std::string::npos);
    }
    CHECK(fixture.sessions->ChildCount(parent->info().session_id) == 0);
}

// --- Continue: a child's next task ---------------------------------------------------

namespace {

// The context a spawn call runs in for `session`: what its tool round hands
// the tool.
tools::ToolContext SpawnContext(const std::shared_ptr<agent::Session>& session,
                                const std::string& tool_use_id) {
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = session->info().session_id;
    ctx.tool_use_id = tool_use_id;
    ctx.schedule_injection = AcceptInjection;  // a non-blocking spawn needs one
    return ctx;
}

bool SawText(std::span<const llm::Message> messages, const std::string& wanted) {
    for (const auto& message : messages) {
        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<llm::TextBlock>(&block)) {
                if (text->text.find(wanted) != std::string::npos) return true;
            }
        }
    }
    return false;
}

}  // namespace

TEST_CASE("a live child continues in its own context, switched to the preset and model named",
          "[subagent][continue]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();

    child_script->Push(testing::TextResponse("explored: the bug is in a.cpp"));
    const auto first = fixture.Spawn(SpawnContext(parent, "tu-1"),
                                     {{"agent_preset", "child"}, {"task", "explore the bug"}});
    REQUIRE_FALSE(first.is_error);
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    const auto child = fixture.sessions->Find(*child_id);
    REQUIRE(child != nullptr);
    REQUIRE(Eventually([&] { return !child->owned(); }));
    const std::uint64_t first_launch = child->launch_generation();
    CHECK(first_launch > 0);

    SECTION("another preset takes the child over, in the same context") {
        child_script->Push(testing::TextResponse("fixed it"));
        const auto second = fixture.Spawn(
            SpawnContext(parent, "tu-2"),
            {{"agent_preset", "child-allow"}, {"task", "now fix it"}, {"session_id", *child_id}});
        INFO(second.content_text);
        REQUIRE_FALSE(second.is_error);
        CHECK(AnswerOf(second.content_text) == "fixed it");
        // The same session: its earlier exchange rode the new task's request.
        REQUIRE(child_script->requests.size() == 2);
        CHECK(SawText(child_script->requests[1].messages, "explore the bug"));
        CHECK(SawText(child_script->requests[1].messages, "explored: the bug is in a.cpp"));
        // Switched for good: the session, its row, and its next resume.
        CHECK(child->info_snapshot().agent_preset == "child-allow");
        CHECK(fixture.db->GetSession(*child_id)->agent_preset == "child-allow");
        // The role's prefix stays: it is still a subagent's task.
        REQUIRE(child_script->requests[1].system.has_value());
        CHECK(child_script->requests[1].system->rfind(kSubagentPrefix, 0) == 0);
        CHECK_FALSE(child->owned());
        CHECK(fixture.tree->LiveForTesting() == 0);  // the slot came back
    }
    SECTION("a model named switches it too") {
        parent_script->Push(testing::TextResponse("on the other model"));
        const auto second = fixture.Spawn(SpawnContext(parent, "tu-2"),
                                          {{"agent_preset", "child"},
                                           {"task", "again"},
                                           {"session_id", *child_id},
                                           {"model", "main/parent-script"}});
        INFO(second.content_text);
        REQUIRE_FALSE(second.is_error);
        CHECK(AnswerOf(second.content_text) == "on the other model");
        REQUIRE(parent_script->requests.size() == 1);
        CHECK(SawText(parent_script->requests[0].messages, "explore the bug"));
        CHECK(fixture.db->GetSession(*child_id)->model ==
              std::optional<std::string>("main/parent-script"));
    }
    SECTION("its launch is announced again, owned, on the parent's stream") {
        child_script->Push(testing::TextResponse("again"));
        (void)fixture.DrainQueue(parent);
        REQUIRE_FALSE(fixture.Spawn(SpawnContext(parent, "tu-2"), {{"agent_preset", "child"},
                                                                   {"task", "once more"},
                                                                   {"session_id", *child_id}})
                          .is_error);
        bool announced = false;
        bool ended = false;
        std::uint64_t launch = 0;
        std::uint64_t end = 0;
        for (const auto& event : fixture.DrainQueue(parent)) {
            if (event.has_session_launched()) {
                CHECK(event.session_launched().session_id() == *child_id);
                CHECK(event.session_launched().owned());
                launch = event.session_launched().generation();
                announced = true;
            }
            if (event.has_session_launch_ended()) {
                CHECK_FALSE(event.session_launch_ended().session_ended());
                end = event.session_launch_ended().generation();
                ended = true;
            }
        }
        CHECK(announced);
        CHECK(ended);
        // A new launch, after the first; its end is its own, and so is the
        // end the session's teardown says.
        CHECK(launch > first_launch);
        CHECK(end == launch);
        CHECK(child->launch_generation() == launch);
    }
    fixture.sessions->TerminateAll();
}

TEST_CASE("a continue that switches presets passes the spawn permission for that target",
          "[subagent][continue][permission]") {
    SubagentFixture fixture;
    fixture.operator_slices["subagents"] = {{"targets", {{"child-allow", "deny"}}}};
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* parent_script = fixture.scripts["parent-script"].get();
    auto* child_script = fixture.scripts["child-script"].get();

    child_script->Push(testing::TextResponse("first"));
    REQUIRE_FALSE(fixture.Spawn(SpawnContext(parent, "tu-1"),
                                {{"agent_preset", "child"}, {"task", "look"}})
                      .is_error);
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    const auto child = fixture.sessions->Find(*child_id);
    REQUIRE(Eventually([&] { return !child->owned(); }));

    // Through the parent's own tool round, where the permission is decided.
    parent_script->Push(testing::ToolUseResponse(
        "call-continue", "spawn_subagent",
        {{"agent_preset", "child-allow"}, {"task", "now write"}, {"session_id", *child_id}}));
    parent_script->Push(testing::TextResponse("parent done"));
    parent->SubmitTurn("go on");
    REQUIRE(parent->WaitForIdleForTesting(30s));

    const auto page = fixture.db->GetMessagesPage(parent->info().session_id, std::nullopt, 50);
    const auto* result = ResultFor(page, "call-continue");
    REQUIRE(result != nullptr);
    CHECK(result->is_error);
    // The spawn permission for the target switched to, not another refusal.
    CHECK_THAT(TextOf(*result),
               Catch::Matchers::ContainsSubstring("denies starting a `child-allow` subagent"));
    // Nothing reached the child: no task, no switch.
    CHECK(child_script->requests.size() == 1);
    CHECK(child->info_snapshot().agent_preset == "child");
    fixture.sessions->TerminateAll();
}

TEST_CASE("only the child's launcher, or a session above it, continues it",
          "[subagent][continue]") {
    SubagentFixture fixture;
    fixture.max_depth = 2;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto stranger = fixture.CreateParent();
    auto* child_script = fixture.scripts["child-script"].get();

    child_script->Push(testing::TextResponse("child done"));
    REQUIRE_FALSE(fixture.Spawn(SpawnContext(parent, "tu-1"),
                                {{"agent_preset", "child"}, {"task", "one"}})
                      .is_error);
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    const auto child = fixture.sessions->Find(*child_id);
    REQUIRE(Eventually([&] { return !child->owned(); }));
    // The child launches one of its own: a grandchild of the parent.
    child_script->Push(testing::TextResponse("grandchild done"));
    REQUIRE_FALSE(fixture.Spawn(SpawnContext(child, "tu-g"),
                                {{"agent_preset", "child"}, {"task", "deeper"}})
                      .is_error);
    const auto grand_id = fixture.WaitForSubagentStarted(child);
    REQUIRE(grand_id.has_value());
    const auto grand = fixture.sessions->Find(*grand_id);
    REQUIRE(Eventually([&] { return !grand->owned(); }));
    CHECK(grand->info().depth == 2);
    CHECK(grand->info().root_session_id == parent->info().session_id);

    const auto continue_from = [&](const std::shared_ptr<agent::Session>& from,
                                   const std::string& id) {
        return fixture.Spawn(SpawnContext(from, "tu-c"),
                             {{"agent_preset", "child"}, {"task", "next"}, {"session_id", id}});
    };
    // An unrelated session: refused, naming why.
    const auto refused = continue_from(stranger, *child_id);
    CHECK(refused.is_error);
    CHECK(refused.content_text.find("was not started by you or by a subagent of yours") !=
          std::string::npos);
    // Nothing of the child's: a sibling of the parent cannot, an unknown id
    // is unknown, a top-level session is no child.
    CHECK(continue_from(parent, "01NOSUCHSESSION0000000000").content_text.find("no session") !=
          std::string::npos);
    CHECK(continue_from(parent, stranger->info().session_id)
              .content_text.find("is not a subagent") != std::string::npos);
    // The parent is above the grandchild: allowed.
    child_script->Push(testing::TextResponse("grandchild again"));
    const auto ancestor = continue_from(parent, *grand_id);
    INFO(ancestor.content_text);
    CHECK_FALSE(ancestor.is_error);
    CHECK(AnswerOf(ancestor.content_text) == "grandchild again");
    // Its task was the parent's: the parent owned it while it ran, its own
    // launcher (the child) never did.
    CHECK(fixture.tree->LiveForTesting() == 0);
    // Each task's row says who sent it: the first its launcher's, the
    // continue its continuer's -- what a reader labels it by. The answers
    // name nobody.
    std::vector<std::pair<std::string, std::string>> users;   // (text, sent_by)
    for (const auto& row : fixture.db->LoadMessages(*grand_id)) {
        if (row.message.role == llm::Role::User) {
            users.emplace_back(llm::TextOf(row.message), row.attribution.sent_by);
        } else {
            CHECK(row.attribution.sent_by.empty());
        }
    }
    REQUIRE(users.size() == 2);
    CHECK(users[0].first.rfind("deeper", 0) == 0);
    CHECK(users[0].second == *child_id);
    CHECK(users[1].first.rfind("next", 0) == 0);
    CHECK(users[1].second == parent->info().session_id);
    fixture.sessions->TerminateAll();
}

TEST_CASE("a child whose task is running is refused a continue; it takes a slot like a spawn",
          "[subagent][continue][limit]") {
    std::atomic<bool> gate_started{false};
    SubagentFixture fixture;
    fixture.max_concurrent = 1;
    auto* gate = RegisterGate(fixture, gate_started);
    fixture.Build();
    auto parent = fixture.CreateParent(tools::PermissionRunMode::Bypass);
    auto* child_script = fixture.scripts["child-script"].get();

    child_script->Push(testing::ToolUseResponse("c1", "gate", nlohmann::json::object()));
    child_script->Push(testing::TextResponse("first done"));
    const auto first = fixture.Spawn(
        SpawnContext(parent, "tu-1"),
        {{"agent_preset", "child"}, {"task", "park"}, {"blocking", false}});
    REQUIRE_FALSE(first.is_error);
    const std::string child_id = ChildIdOf(first);
    REQUIRE(Eventually([&] { return gate_started.load(std::memory_order_acquire); }));

    // The slot is the running task's: a continue of anything waits for it.
    const auto full = fixture.Spawn(
        SpawnContext(parent, "tu-2"),
        {{"agent_preset", "child"}, {"task", "more"}, {"session_id", child_id}});
    CHECK(full.is_error);
    CHECK(full.content_text.find("1 concurrent") != std::string::npos);

    // With room, the running task itself is what refuses.
    fixture.plugin_config->Set(subagents::SubagentsConfig{.max_concurrent = 4});
    const auto busy = fixture.Spawn(
        SpawnContext(parent, "tu-3"),
        {{"agent_preset", "child"}, {"task", "more"}, {"session_id", child_id}});
    CHECK(busy.is_error);
    CHECK(busy.content_text.find("still running a task") != std::string::npos);

    gate->Release();
    const auto child = fixture.sessions->Find(child_id);
    REQUIRE(Eventually([&] { return !child->owned(); }));
    REQUIRE(Eventually([&] { return fixture.tree->LiveForTesting() == 0; }));
    child_script->Push(testing::TextResponse("second done"));
    const auto again = fixture.Spawn(
        SpawnContext(parent, "tu-4"),
        {{"agent_preset", "child"}, {"task", "more"}, {"session_id", child_id}});
    CHECK_FALSE(again.is_error);
    CHECK(AnswerOf(again.content_text) == "second done");
    fixture.sessions->TerminateAll();
}

TEST_CASE("a stored child is reopened through the resume path at its stored place, then "
          "continued",
          "[subagent][continue][resume]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* child_script = fixture.scripts["child-script"].get();

    child_script->Push(testing::TextResponse("remembered: 42"));
    REQUIRE_FALSE(fixture.Spawn(SpawnContext(parent, "tu-1"),
                                {{"agent_preset", "child"}, {"task", "remember 42"}})
                      .is_error);
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    // Its tab closed: the session ends, its transcript stays.
    fixture.sessions->Terminate(*child_id);
    REQUIRE(fixture.sessions->Find(*child_id) == nullptr);

    child_script->Push(testing::TextResponse("it was 42"));
    const auto continued = fixture.Spawn(
        SpawnContext(parent, "tu-2"),
        {{"agent_preset", "child"}, {"task", "what number?"}, {"session_id", *child_id}});
    INFO(continued.content_text);
    REQUIRE_FALSE(continued.is_error);
    CHECK(AnswerOf(continued.content_text) == "it was 42");
    // The stored transcript was its context.
    REQUIRE(child_script->requests.size() == 2);
    CHECK(SawText(child_script->requests[1].messages, "remember 42"));
    // Reopened at its place: the launch link, the root, the depth.
    const auto reopened = fixture.sessions->Find(*child_id);
    REQUIRE(reopened != nullptr);
    CHECK(reopened->info().launched_by_session_id == parent->info().session_id);
    CHECK(reopened->info().root_session_id == parent->info().session_id);
    CHECK(reopened->info().depth == 1);
    CHECK_FALSE(reopened->owned());
    // Still withheld the spawn tool at max_depth 1: the starter's word again.
    bool offered_spawn = false;
    for (const auto& tool : child_script->requests[1].tools) {
        if (tool.name == "spawn_subagent") offered_spawn = true;
    }
    CHECK_FALSE(offered_spawn);
    fixture.sessions->TerminateAll();
}

TEST_CASE("a continued task runs under its own round bound, stated in its seed",
          "[subagent][continue][limit]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* child_script = fixture.scripts["child-script"].get();

    child_script->Push(testing::TextResponse("first"));
    REQUIRE_FALSE(fixture.Spawn(SpawnContext(parent, "tu-1"),
                                {{"agent_preset", "child"}, {"task", "look"}})
                      .is_error);
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    const auto child = fixture.sessions->Find(*child_id);
    REQUIRE(Eventually([&] { return !child->owned(); }));

    // One round: the task's only round is its last, so it runs without tools.
    child_script->Push(testing::TextResponse("wrapped up"));
    const auto bounded = fixture.Spawn(SpawnContext(parent, "tu-2"), {{"agent_preset", "child"},
                                                                      {"task", "summarize"},
                                                                      {"session_id", *child_id},
                                                                      {"max_turns", 1}});
    INFO(bounded.content_text);
    REQUIRE_FALSE(bounded.is_error);
    REQUIRE(child_script->requests.size() == 2);
    // The bound reached the child's loop: its one round was its last.
    CHECK(bounded.content_text.find("used all of its tool rounds (max_turns)") !=
          std::string::npos);
    CHECK(SawText(child_script->requests[1].messages, "(Budget: 1 round."));
    fixture.sessions->TerminateAll();
}

TEST_CASE("a continued task is its continuer's: the cascade follows it, not the launch link",
          "[subagent][continue][cascade]") {
    std::atomic<bool> gate_started{false};
    SubagentFixture fixture;
    fixture.max_depth = 2;
    auto* gate = RegisterGate(fixture, gate_started);
    fixture.Build();
    auto parent = fixture.CreateParent(tools::PermissionRunMode::Bypass);
    auto* child_script = fixture.scripts["child-script"].get();

    // parent -> child -> grandchild, each task done.
    child_script->Push(testing::TextResponse("child done"));
    REQUIRE_FALSE(fixture.Spawn(SpawnContext(parent, "tu-1"),
                                {{"agent_preset", "child"}, {"task", "one"}})
                      .is_error);
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    const auto child = fixture.sessions->Find(*child_id);
    REQUIRE(Eventually([&] { return !child->owned(); }));
    child_script->Push(testing::TextResponse("grandchild done"));
    REQUIRE_FALSE(fixture.Spawn(SpawnContext(child, "tu-g"),
                                {{"agent_preset", "child"}, {"task", "two"}})
                      .is_error);
    const auto grand_id = fixture.WaitForSubagentStarted(child);
    REQUIRE(grand_id.has_value());
    const auto grand = fixture.sessions->Find(*grand_id);
    REQUIRE(Eventually([&] { return !grand->owned(); }));

    // The parent continues its grandchild: a task that parks in the gate.
    child_script->Push(testing::ToolUseResponse("c1", "gate", nlohmann::json::object()));
    child_script->Push(testing::TextResponse("never seen"));
    const auto continued = fixture.Spawn(SpawnContext(parent, "tu-c"),
                                         {{"agent_preset", "child"},
                                          {"task", "park"},
                                          {"session_id", *grand_id},
                                          {"blocking", false}});
    REQUIRE_FALSE(continued.is_error);
    REQUIRE(Eventually([&] { return gate_started.load(std::memory_order_acquire); }));
    CHECK(grand->owner_session_id() == parent->info().session_id);
    CHECK(fixture.sessions->ChildCount(parent->info().session_id) == 1);
    CHECK(fixture.sessions->ChildCount(*child_id) == 0);

    // Its launcher ending does not end it: the task is not the launcher's.
    fixture.sessions->Terminate(*child_id);
    CHECK_FALSE(grand->terminated());
    // Its owner ending does.
    fixture.sessions->Terminate(parent->info().session_id);
    CHECK(grand->terminated());
    gate->Release();
    fixture.sessions->TerminateAll();
}

TEST_CASE("a continue from a parent that has ended is refused before anything changes",
          "[subagent][continue]") {
    SubagentFixture fixture;
    fixture.Build();
    auto parent = fixture.CreateParent();
    auto* child_script = fixture.scripts["child-script"].get();
    child_script->Push(testing::TextResponse("done"));
    REQUIRE_FALSE(fixture.Spawn(SpawnContext(parent, "tu-1"),
                                {{"agent_preset", "child"}, {"task", "one"}})
                      .is_error);
    const auto child_id = fixture.WaitForSubagentStarted(parent);
    REQUIRE(child_id.has_value());
    const auto child = fixture.sessions->Find(*child_id);
    REQUIRE(Eventually([&] { return !child->owned(); }));

    fixture.sessions->Terminate(parent->info().session_id);
    agent::ChildSpec spec;
    spec.parent_session_id = parent->info().session_id;
    spec.agent_preset = "child";
    spec.task = "next";
    const auto start = fixture.child_sessions->Continue(*child_id, std::move(spec));
    CHECK(start.error == agent::ChildStartError::kParentGone);
    CHECK_FALSE(child->owned());
    CHECK_FALSE(child->terminated());  // its task was done: it outlived its parent
    CHECK(child_script->requests.size() == 1);
    fixture.sessions->TerminateAll();
}
