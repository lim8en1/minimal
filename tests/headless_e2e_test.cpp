// The headless client against a real server over a unix socket.
//
// This is the tier ARCHITECTURE.md calls "server plus the headless `minimal
// run` client over a real gRPC channel", and the reason that client was built
// before the TUI: it is the smallest real client, so it is what proves the
// proto is a genuine boundary rather than a TUI-shaped hole.
//
// The SessionClient here is the same one the binary uses. What is not exercised
// is argv parsing and stdout formatting, which the manual run in the milestone's
// verification steps covers.

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <optional>
#include <sstream>
#include <thread>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "child_links.hpp"
#include "minimal/config/policy.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/rpc/session_wiring.hpp"
#include "minimal/client/sdk/utf8.hpp"

#include "bash_session_state.hpp"
#include "bash_settings.hpp"
#include "bash_tool.hpp"

#include "budget_gate.hpp"
#include "../plugins/server/repetition-guard/repetition_guard.hpp"
#include "cost_observer.hpp"
#include "cost_store.hpp"

#include "deadline.hpp"
#include "fakes.hpp"
#include "ladder_efforts_hook.hpp"
#include "log_capture.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/agent/round_gate.hpp"
#include "minimal/agent/round_guard.hpp"
#include "minimal/agent/stream_guard.hpp"
#include "minimal/agent/session_support.hpp"
#include "minimal/agent/turn_gate.hpp"
#include "minimal/commands/command_context.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/client/session_client.hpp"
#include "minimal/hooks/hook_dispatcher.hpp"
#include "minimal/llm/turn_notices.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/agent/child_sessions.hpp"
#include "minimal/common/live_value.hpp"
#include "../plugins/server/subagents/spawn_permission_model.hpp"
#include "../plugins/server/subagents/spawn_tool.hpp"
#include "minimal/rpc/server.hpp"
#include "minimal/rpc/session_service.hpp"
#include "minimal/tools/permission_model.hpp"

#include "auto_naming.hpp"

#include "task_index.hpp"
#include "task_waiters.hpp"
#include "tasks_hub.hpp"
#include "tasks_observer.hpp"
#include "wait_tasks_tool.hpp"
#include "../plugins/server/tasks/permission.hpp"
#include "../plugins/server/node/input_gate.hpp"
#include "../plugins/server/node/node_config.hpp"
#include "minimal/common/json_schema.hpp"
#include "minimal/client/cli_policy.hpp"
#include "../plugins/server/commands-core/core_commands.hpp"

using namespace minimal;
using namespace std::chrono_literals;

namespace {

// A FakeLlmProvider that counts CALLS, release-stored before the scripted step
// is consumed. The store-then-consume order is what lets a test observe "the
// first attempt has failed" and know the server is inside its retry backoff.
// It proves WHEN the turn reached the provider -- not visibility of anything
// the client's turn thread published; that needs its own edge (the handle
// tests below use RunTurn's on_handle publication).
// Every request's wire parameters, as dumped JSON, in order.
struct SentParameters {
    std::mutex mtx;
    std::vector<std::string> dumps;
};

class CountingFakeProvider : public testing::FakeLlmProvider {
public:
    CountingFakeProvider(std::shared_ptr<std::atomic<int>> calls,
                         std::shared_ptr<SentParameters> sent)
        : calls_(std::move(calls)), sent_(std::move(sent)) {}

    // StreamComplete alone: the base's Complete goes through it.
    llm::ChatResponse StreamComplete(const llm::ChatRequest& request,
                                     const llm::StreamEventSink& sink) override {
        Record(request);
        return FakeLlmProvider::StreamComplete(request, sink);
    }

private:
    void Record(const llm::ChatRequest& request) {
        calls_->fetch_add(1, std::memory_order_release);
        std::lock_guard<std::mutex> lock(sent_->mtx);
        sent_->dumps.push_back(request.parameters.dump());
    }

    std::shared_ptr<std::atomic<int>> calls_;
    std::shared_ptr<SentParameters> sent_;
};

// How long one RunTurn/RunCommand may take before the test's watchdog breaks
// it. Generous: a turn here is a scripted fake, done in milliseconds even on
// a loaded CI runner; only a turn that will never end reaches this.
constexpr auto kTurnDeadline = std::chrono::seconds(60);
// How long in-flight RPCs get once the fixture's server is shut down. Short,
// so the watchdog's shutdown cancels a wedged stream promptly (the seam
// rpc::Server documents for exactly this); the production 30s would stretch
// a failing test toward ctest's own timeout.
constexpr auto kServerShutdownGrace = std::chrono::seconds(5);

struct HeadlessFixture {
    HeadlessFixture() {
        // A unique arena per process: catch_discover_tests runs every TEST_CASE
        // as its own ctest entry, so a fixed path would be wiped out from under
        // a concurrent run of this very file (ctest -j).
        dir = tempdir.path();
        std::filesystem::create_directories(dir / "agents");
        std::filesystem::create_directories(dir / "work");

        Write("providers.json",
              nlohmann::json{{"providers",
                              {{"main",
                                {{"backend", "fake"},
                                 {"url", "http://localhost/v1"},
                                 {"models", {{"test-model", nlohmann::json::object()}}}}}}}}
                  .dump());
        Write("settings.json", nlohmann::json{{"default_agent_preset", "main"},
                                              {"default_model", "main/test-model"}}.dump());
        Write("agents/main.md",
              "---\nname: main\nmodel: main/test-model\nplugins:\n"
              "  tools-bash: {enabled_tools: [bash]}\n"
              "  node: {enabled_tools: [submit_result, report_failure]}\n"
              "  tasks: {enabled_tools: [wait_tasks]}\n"
              "  subagents: {enabled_tools: [spawn_subagent]}\n"
              "  test: {enabled_tools: [probe, gate]}\n---\nYou help.\n");
    }

    void Write(const std::filesystem::path& relative, const std::string& contents) const {
        const auto path = dir / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }

    void Script(llm::ChatResponse response, std::vector<llm::StreamEvent> events) {
        steps.push_back({std::move(response), std::move(events), std::nullopt});
    }

    // Set BEFORE Start() to load auto-naming (a real observer, the real
    // plugin source, over a real core-provided SessionSupportService).
    bool title = false;
    // Set BEFORE Start() to register cost-tracker's budget gate (the real
    // plugin source, its run groups answered by the core-provided
    // SessionSupportService) priced by these rates.
    std::optional<nlohmann::json> budget_rates;
    // Set BEFORE Start() to register repetition-guard's stream and round
    // guards (the real plugin source) with this config.
    std::optional<repetition_guard::RepetitionConfig> repetition;
    // The registry's sweep runs every quarter of this; SessionIdleEvent
    // follows the first one that finds the session settled. Set BEFORE Start() to make a test that waits on it quick.
    std::chrono::milliseconds attach_guard = config::kDefaultInitialAttachGuard;
    // The deployment settings sessions launch with (background_wake, ...).
    config::SettingsConfig service_settings;
    // Every session's loop settings; set BEFORE Start() (a test failing a
    // turn on a retryable error drops the retries' backoff).
    agent::LoopConfig loop_config;
    plugins::ServiceRegistry services;
    agent::SessionSupport support{common::DefaultLogger()};

    // A retryable provider failure: the agent loop parks in retry backoff
    // before reaching for the next scripted step.
    void ScriptError(llm::LlmError error) {
        steps.push_back({llm::ChatResponse{}, {}, std::move(error)});
    }
    // A stream that fails part-way, after `events` reached the client.
    void ScriptErrorAfter(llm::LlmError error, std::vector<llm::StreamEvent> events) {
        steps.push_back({llm::ChatResponse{}, std::move(events), std::move(error)});
    }

    // Incremented once per provider CALL (not per provider instance), so a
    // test can rendezvous with a specific attempt -- e.g. "the first attempt
    // has failed, the server is now parked in backoff".
    std::shared_ptr<std::atomic<int>> provider_attempts =
        std::make_shared<std::atomic<int>>(0);
    // The model id of every provider a session built, in order.
    struct BuiltModels {
        std::mutex mtx;
        std::vector<std::string> names;
    };
    std::shared_ptr<BuiltModels> provider_models = std::make_shared<BuiltModels>();
    std::vector<std::string> ProviderModels() const {
        std::lock_guard<std::mutex> lock(provider_models->mtx);
        return provider_models->names;
    }
    std::shared_ptr<SentParameters> sent_parameters = std::make_shared<SentParameters>();
    std::vector<std::string> SentParameterDumps() const {
        std::lock_guard<std::mutex> lock(sent_parameters->mtx);
        return sent_parameters->dumps;
    }
    // The backend kind of every discovery fetch, in order (a test's discovery
    // hook records here; it runs on server threads, never asserts there).
    std::shared_ptr<BuiltModels> discovered_kinds = std::make_shared<BuiltModels>();
    std::vector<std::string> DiscoveredKinds() const {
        std::lock_guard<std::mutex> lock(discovered_kinds->mtx);
        return discovered_kinds->names;
    }

    void Start() {
        if (discovery) {
            // main.cpp's shape: the registry borrows a catalog its owner
            // injects the discovery hook into, AFTER the startup sanity
            // check's hookless resolves (the listed models, the default) --
            // whose negative answers a fresh server must not keep serving.
            catalog = std::make_unique<config::ProvidersConfig>(
                config::LoadProvidersConfig(dir / "providers.json"));
            const auto settings = config::LoadSettingsConfig(dir / "settings.json");
            for (const auto& ref_text : catalog->ModelRefs()) {
                if (const auto ref = common::SplitModelRef(ref_text)) (void)catalog->Resolve(*ref);
            }
            if (const auto ref = common::SplitModelRef(settings.default_model)) {
                (void)catalog->Resolve(*ref);
            }
            catalog->SetDiscoveryHook(discovery);
            catalog->SetEffortsHook(testing::LadderEffortsHook());
            if (!discovery_cache.empty()) catalog->UseDiscoveryCache(discovery_cache);
            presets = std::make_unique<agent::AgentPresetRegistry>(dir, settings, *catalog);
        } else {
            presets = std::make_unique<agent::AgentPresetRegistry>(
                dir, config::LoadSettingsConfig(dir / "settings.json"));
        }
        presets->SetPermissionModels(&permission_models);
        presets->SetExtensions(&preset_extensions);
        auto scripted = std::make_shared<decltype(steps)>(steps);
        auto per_model = std::make_shared<decltype(model_steps)>(model_steps);
        auto attempts = provider_attempts;
        auto built = provider_models;
        auto sent = sent_parameters;
        providers.Register("fake", [scripted, per_model, attempts, built,
                                    sent](const llm::ProviderConfig& config) {
            {
                std::lock_guard<std::mutex> lock(built->mtx);
                built->names.push_back(config.model_name);
            }
            auto provider = std::make_unique<CountingFakeProvider>(attempts, sent);
            const auto own = per_model->find(config.model_name);
            for (const auto& step : own != per_model->end() ? own->second : *scripted) {
                if (step.error && !step.events.empty()) {
                    provider->PushErrorAfter(*step.error, step.events);
                } else if (step.error) {
                    provider->PushError(*step.error);
                } else {
                    provider->PushResponse(step.response, step.events);
                }
            }
            return provider;
        });
        observers = std::make_unique<agent::SessionObserverRegistry>(common::DefaultLogger());
        if (title || budget_rates) {
            // Provided before serving starts, exactly like main.cpp; the
            // plugin resolves it lazily at titling time.
            services.Provide(agent::kSessionSupportServiceName, &support);
        }
        // The cost-tracker plugin's observer, exactly as the plugin registers
        // it: a real SessionObserver over real per-plugin storage. Harmless for
        // the other tests (it only records), and it is what the cost E2E below
        // asserts against.
        plugin_storage = std::make_unique<plugins::PluginStorage>(tempdir.path() / "plugins.db");
        cost_store = std::make_unique<cost_tracker::CostStore>(plugin_storage.get());
        cost_in_flight = std::make_unique<cost_tracker::InFlightUsage>();
        cost_index = std::make_unique<cost_tracker::SessionIndex>(*cost_store);
        observers->Register(std::make_shared<cost_tracker::CostSessionObserver>(
            *cost_store, *cost_in_flight, cost_index.get()));
        if (budget_rates) {
            cost_tracker::RateSources sources;
            sources.config_rates = *budget_rates;
            cost_rates = std::make_unique<cost_tracker::RateTable>(sources, plugin_storage.get());
            round_gates = std::make_unique<agent::RoundGateRegistry>(common::DefaultLogger());
            round_gates->SetAttribution(cost_tracker::kPluginName);
            round_gates->Register(std::make_shared<cost_tracker::BudgetGate>(
                *cost_store, *cost_rates, *cost_in_flight, *cost_index, 0.0,
                cost_tracker::SessionSupportGroups(&services)));
            round_gates->ClearAttribution();
        }
        if (repetition) {
            auto config =
                std::make_shared<common::LiveValue<repetition_guard::RepetitionConfig>>(*repetition);
            stream_guards = std::make_unique<agent::StreamGuardRegistry>(common::DefaultLogger());
            stream_guards->SetAttribution("repetition-guard");
            stream_guards->Register(repetition_guard::MakeRepetitionGuardFactory(config));
            stream_guards->ClearAttribution();
            round_guards = std::make_unique<agent::RoundGuardRegistry>(common::DefaultLogger());
            round_guards->SetAttribution("repetition-guard");
            round_guards->Register(repetition_guard::MakeRoundRepetitionGuardFactory(config));
            round_guards->ClearAttribution();
        }
        db = std::make_unique<session::SessionDatabase>(dir / "sessions.db");
        sessions = std::make_unique<agent::SessionRegistry>(
            *presets, rpc::FinishSessionWiring,
            plugins::HostRegistries{.tools = &tools,
                                    .providers = &providers,
                                    .commands = &commands,
                                    .observers = observers.get(),
                                    .hooks = hook_dispatcher.get(),
                                    .turn_gates = turn_gates.get(),
                                    .stream_guards = stream_guards.get(),
                                    .round_gates = round_gates.get(),
                                    .round_guards = round_guards.get()},
            *db, loop_config, common::DefaultLogger(), attach_guard);
        if (title || budget_rates) support.Wire(*sessions, *db, *presets);
        if (title) {
            auto_naming::AutoNamingConfig naming_config;
            observers->Register(std::make_shared<auto_naming::AutoNamingObserver>(
                naming_config, &services, common::DefaultLogger()));
        }
        // The commands registry and presets reach the service as in main:
        // ListCommands and RunSessionlessCommand (the `minimal run /command` fast path)
        // answer from them.
        rpc::SessionServiceImpl::Options service_options;
        service_options.presets = presets.get();
        service_options.refresh_discovery_in_background = refresh_discovery_in_background;
        service = std::make_unique<rpc::SessionServiceImpl>(
            *sessions, *db, service_settings, common::DefaultLogger(),
            plugins::HostRegistries{.commands = &commands, .round_gates = round_gates.get()},
            std::move(service_options));
        socket = dir / "headless.sock";
        server = std::make_unique<rpc::Server>(*service, socket, kServerShutdownGrace);
        REQUIRE(server->listening());
        client = std::make_unique<client::SessionClient>(rpc::SocketTarget(socket));
        REQUIRE(client->WaitForConnected(30s));
    }

    ~HeadlessFixture() {
        client.reset();
        if (server) server->Shutdown();
        server.reset();
        if (sessions) sessions->TerminateAll();
        // Shut the observers down BEFORE member destruction tears the
        // databases down: a straggler observer task (cost-tracker writing
        // plugins.db) running concurrently with ~SessionDatabase finalizing
        // sessions.db races SQLite's own internals -- and is a lifetime bug
        // regardless of what SQLite does about it. Shutdown, not just a
        // drain of the dispatcher: it also releases the observers, so one
        // with a worker of its own (the titler's, which reads sessions and
        // db) joins it here, while everything it uses is still alive.
        if (observers) observers->Shutdown();
    }

    // RunTurn / RunCommand under the test's watchdog. They carry no deadline
    // of their own (a real turn may run for hours), so a server regression
    // that never ends a turn blocked the test, and the suite, forever. Past
    // kTurnDeadline the watchdog shuts the server down: the stream is
    // cancelled, the call returns, and the status says why. Every test that
    // waits on a turn goes through these.
    template <typename... Args>
    grpc::Status RunTurn(Args&&... args) {
        return UnderWatchdog([&] { return client->RunTurn(std::forward<Args>(args)...); });
    }
    template <typename... Args>
    grpc::Status RunCommand(Args&&... args) {
        return UnderWatchdog([&] { return client->RunCommand(std::forward<Args>(args)...); });
    }

    template <typename Call>
    grpc::Status UnderWatchdog(Call call) {
        testing::Watchdog watchdog(kTurnDeadline, [this] { server->Shutdown(); });
        auto status = call();
        if (watchdog.fired()) {
            return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED,
                                "test watchdog: the call did not return within " +
                                    std::to_string(kTurnDeadline.count()) +
                                    "s; the server was shut down under it");
        }
        return status;
    }

    struct Step {
        llm::ChatResponse response;
        std::vector<llm::StreamEvent> events;
        std::optional<llm::LlmError> error;
    };

    testing::TempDir tempdir;
    std::filesystem::path dir, socket;
    tools::ToolRegistry tools;
    llm::ProviderFactoryRegistry providers;
    // Register /-commands here BEFORE Start().
    commands::CommandRegistry commands;
    // Plugin-owned state for the real bash tool (tools-bash's store type, the
    // way the plugin itself owns one).
    tools_bash::BashSessionStateStore bash_store;
    // Same plugin's background task registry, owned the same way (the plugin
    // holds it at process lifetime; the fixture holds it for the test's).
    tools_bash::BackgroundTaskRegistry background_tasks;
    // Optional hook dispatcher (track O). Set BEFORE Start(); wired through the
    // same SessionRegistry funnel main uses.
    std::unique_ptr<minimal::hooks::HookDispatcher> hook_dispatcher;
    // Optional turn gates (the node plugin's input gate). Set BEFORE Start().
    std::unique_ptr<agent::TurnGateRegistry> turn_gates;
    std::vector<Step> steps;
    // A model's own script, by its wire id, in place of `steps` (a fallback
    // model answering what the main one failed).
    std::map<std::string, std::vector<Step>> model_steps;
    // Set BEFORE Start() to serve providers.json through a discovering
    // catalog (no warm-up: every resolve is a fresh server's first).
    config::DiscoveryHook discovery;
    // With `discovery`: the persisted listings file the catalog serves from
    // (UseDiscoveryCache), as main.cpp's data dir one; empty = none.
    std::filesystem::path discovery_cache;
    // SessionServiceImpl::Options::refresh_discovery_in_background.
    std::function<void()> refresh_discovery_in_background;
    std::unique_ptr<config::ProvidersConfig> catalog;
    // The permission specs every preset resolves against. Empty unless a test
    // registers one BEFORE Start(): then no tool has a rule, so every call asks
    // (what AllowOnly auto-denies). Declared before presets, which borrow it.
    tools::PermissionModelRegistry permission_models;
    // The plugins' preset extensions (the node plugin's state binder). Fill
    // BEFORE Start().
    agent::PresetExtensionRegistry preset_extensions;
    std::unique_ptr<agent::AgentPresetRegistry> presets;
    std::unique_ptr<agent::SessionObserverRegistry> observers;
    std::unique_ptr<plugins::PluginStorage> plugin_storage;
    std::unique_ptr<cost_tracker::CostStore> cost_store;
    std::unique_ptr<cost_tracker::InFlightUsage> cost_in_flight;
    std::unique_ptr<cost_tracker::SessionIndex> cost_index;
    std::unique_ptr<cost_tracker::RateTable> cost_rates;
    std::unique_ptr<agent::RoundGateRegistry> round_gates;
    std::unique_ptr<agent::StreamGuardRegistry> stream_guards;
    std::unique_ptr<agent::RoundGuardRegistry> round_guards;
    std::unique_ptr<session::SessionDatabase> db;
    std::unique_ptr<agent::SessionRegistry> sessions;
    std::unique_ptr<rpc::SessionServiceImpl> service;
    std::unique_ptr<rpc::Server> server;
    std::unique_ptr<client::SessionClient> client;
};

std::vector<llm::StreamEvent> TextStream(const std::string& text, llm::StopReason stop) {
    return {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
            llm::StreamEvent{llm::TextDeltaEvent{0, text}},
            llm::StreamEvent{llm::ContentBlockStopEvent{0}},
            llm::StreamEvent{llm::MessageDeltaEvent{stop}},
            llm::StreamEvent{llm::MessageStopEvent{}}};
}

// A prompt command (commands-md's kind): composes a prompt and submits it as
// the session's turn, answering OK with submitted_turn.
class SubmitsTurnCommand final : public commands::PromptShorthandCommand {
public:
    std::string_view Name() const override { return "ask"; }
    std::string_view Summary() const override { return "submits a turn"; }
    std::string_view Usage() const override { return "/ask"; }
    commands::CommandResult Execute(commands::CommandContext& context,
                                    const commands::CommandArgs&) override {
        if (!context.session().SubmitTurn("what is the answer?")) {
            return commands::CommandResult::Error("could not submit");
        }
        return commands::CommandResult::Ok("submitted 'ask'");
    }
};

// A sessionless command (/help's kind): answers with no session at all, so
// `minimal run /pong` runs it without minting a row.
class PongCommand final : public commands::Sessionless<commands::HarnessCommand> {
public:
    std::string_view Name() const override { return "pong"; }
    std::string_view Summary() const override { return "answers pong"; }
    std::string_view Usage() const override { return "/pong"; }
    bool RunsBesideTurn() const override { return true; }
    commands::CommandResult Execute(commands::CommandContext&,
                                    const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("pong\nsecond line");
    }
};

// A sessionless command the user backs out of: nothing done, reported as
// cancelled (what a declined confirmation is).
class DeclinedCommand final : public commands::Sessionless<commands::HarnessCommand> {
public:
    std::string_view Name() const override { return "declined"; }
    std::string_view Summary() const override { return "backs out"; }
    std::string_view Usage() const override { return "/declined"; }
    bool RunsBesideTurn() const override { return true; }
    commands::CommandResult Execute(commands::CommandContext&,
                                    const commands::CommandArgs&) override {
        return commands::CommandResult::Cancelled("declined; nothing was done");
    }
};

// A command that asks the user first (a /clear's kind): queued for the
// worker, parked there on its confirmation until someone answers.
class ConfirmingCommand final : public commands::HarnessCommand {
public:
    std::string_view Name() const override { return "confirmed"; }
    std::string_view Summary() const override { return "asks first"; }
    std::string_view Usage() const override { return "/confirmed"; }
    bool RequiresConfirmation() const override { return true; }
    commands::CommandResult Execute(commands::CommandContext&,
                                    const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("done");
    }
};

// The real `minimal run`, against the fixture's server: what RunHeadless does
// with the stream (when it stays, when it leaves, its exit code) is only
// observable from the binary. Killed and failed after `timeout`.
struct ClientRun {
    int exit_code = -1;
    std::string out, err;
};

std::string Slurp(const std::filesystem::path& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

ClientRun RunClient(const HeadlessFixture& fixture, const std::vector<std::string>& extra,
                    std::chrono::seconds timeout = 30s,
                    const std::function<void(pid_t, const std::filesystem::path&)>& during = {},
                    const std::filesystem::path& stdin_from = {},
                    const std::vector<std::string>& extra_env = {},
                    const std::vector<std::string>& leading = {},
                    bool common_first = false, bool unwritable_stdout = false) {
    const auto out_path = fixture.dir / "client.out";
    const std::string in_path = stdin_from.empty() ? std::string("/dev/null") : stdin_from.string();
    const auto err_path = fixture.dir / "client.err";
    // `leading` set: a subcommand (`minimal sessions ...`), whose words come
    // first and which takes no --agent. `common_first`: its common flags
    // ahead of it instead (`minimal --server X --no-autospawn sessions ...`).
    std::vector<std::string> args = {MINIMAL_HEADLESS_CLIENT};
    const std::vector<std::string> common = {"--server", fixture.socket.string(),
                                             "--no-autospawn"};
    if (common_first) args.insert(args.end(), common.begin(), common.end());
    args.insert(args.end(), leading.begin(), leading.end());
    if (!common_first) args.insert(args.end(), common.begin(), common.end());
    if (leading.empty()) args.insert(args.end(), {"--agent", "main"});
    args.insert(args.end(), extra.begin(), extra.end());
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);

    std::vector<std::string> env_strings = {
        "MINIMAL_CONFIG_DIR=" + fixture.dir.string(),
        "XDG_DATA_HOME=" + (fixture.dir / "xdg-data").string(),
        "XDG_STATE_HOME=" + (fixture.dir / "xdg-state").string(),
        "XDG_RUNTIME_DIR=" + (fixture.dir / "xdg-run").string(),
        "HOME=" + fixture.dir.string()};
    if (const char* path = std::getenv("PATH")) env_strings.push_back(std::string("PATH=") + path);
    env_strings.insert(env_strings.end(), extra_env.begin(), extra_env.end());
    std::vector<char*> envp;
    for (auto& entry : env_strings) envp.push_back(entry.data());
    envp.push_back(nullptr);

    // fork + exec, not posix_spawn: the client takes its project root from
    // its cwd, and a portable spawn has no chdir. Only async-signal-safe calls
    // run in the child; everything it needs is built above.
    const std::string work = (fixture.dir / "work").string();
    const pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        const int in = open(in_path.c_str(), O_RDONLY);
        // `unwritable_stdout`: a stdout that refuses every write (EBADF),
        // the way a full disk or a gone reader does.
        const int out = unwritable_stdout
                            ? open(out_path.c_str(), O_RDONLY | O_CREAT, 0644)
                            : open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        const int err = open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (in < 0 || out < 0 || err < 0 || chdir(work.c_str()) != 0) _exit(127);
        dup2(in, STDIN_FILENO);
        dup2(out, STDOUT_FILENO);
        dup2(err, STDERR_FILENO);
        execve(argv[0], argv.data(), envp.data());
        _exit(127);
    }

    // Killed and reaped on every way out of here: a failed REQUIRE inside
    // `during` unwinds past the wait below, and used to leave the client
    // running (then a zombie) for the rest of the test process.
    struct ReapOnExit {
        pid_t pid;
        bool reaped = false;
        ~ReapOnExit() {
            if (reaped) return;
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
        }
    } guard{pid};

    if (during) during(pid, out_path);
    ClientRun run;
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (waitpid(pid, &status, WNOHANG) == 0) {
        if (std::chrono::steady_clock::now() > deadline) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            guard.reaped = true;
            FAIL("minimal run did not exit within the timeout:\n" + Slurp(err_path));
        }
        std::this_thread::sleep_for(20ms);
    }
    guard.reaped = true;
    run.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    run.out = Slurp(out_path);
    run.err = Slurp(err_path);
    return run;
}

// Text mode names the session on stderr: "[session <id>]".
std::string SessionIdFrom(const ClientRun& run) {
    const std::string marker = "[session ";
    const auto at = run.err.find(marker);
    if (at == std::string::npos) return {};
    const auto start = at + marker.size();
    return run.err.substr(start, run.err.find(']', start) - start);
}

// Waits until the client's stdout contains `needle` (or the timeout passes).
bool WaitForOutput(const std::filesystem::path& out_path, const std::string& needle,
                   std::chrono::seconds timeout = 20s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (Slurp(out_path).find(needle) != std::string::npos) return true;
        std::this_thread::sleep_for(20ms);
    }
    return false;
}

// What the model was sent back for each tool call, read from the stored
// transcript: tool_use_id -> (the result's text, is_error). The transcript is
// what the next provider request is built from, so this is what the model saw.
struct StoredResult {
    std::string text;
    bool is_error = false;
};
std::map<std::string, StoredResult> StoredToolResults(HeadlessFixture& fixture,
                                                      const std::string& session_id) {
    std::map<std::string, StoredResult> results;
    for (const auto& stored : fixture.db->LoadMessages(session_id)) {
        for (const auto& content : stored.message.content) {
            const auto* result = std::get_if<llm::ToolResultBlock>(&content);
            if (result == nullptr) continue;
            auto& entry = results[result->tool_use_id];
            entry.is_error = result->is_error;
            for (const auto& part : result->content) {
                if (const auto* text = std::get_if<llm::TextBlock>(&part)) entry.text += text->text;
            }
        }
    }
    return results;
}

// For a `during` that must act once the client's first turn is OVER -- not
// merely once its text was printed, which comes before TurnCompletedEvent: the
// session the client named on stderr has been busy and is idle again (between
// turns, its detached work still running). Idle alone is not enough: the
// client names the session before it submits the turn, and the fresh session
// is idle in between. Any busy span counts, so this means the first turn only
// for a run that queues nothing ahead of it; one that does needs a wait that
// names its turn. False on the deadline.
// `err_path`: the client's stderr; RunClient's when empty.
bool WaitForFirstTurnDone(HeadlessFixture& fixture, std::filesystem::path err_path = {}) {
    if (err_path.empty()) err_path = fixture.dir / "client.err";
    std::string session_id;
    return testing::WaitForDeadline(30s, [&] {
        if (session_id.empty()) {
            ClientRun run;
            run.err = Slurp(err_path);
            session_id = SessionIdFrom(run);
            // SessionIdFrom reads up to the ']': a half-written line is not an id.
            if (run.err.find(']', run.err.find("[session ")) == std::string::npos) {
                session_id.clear();
            }
            if (session_id.empty()) return false;
        }
        const auto session = fixture.sessions->Find(session_id);
        // The generation first: idle after a busy span seen means that span ended.
        return session != nullptr && session->busy_generation() > 0 && session->idle();
    }, 20ms);
}

// A byte relay between `minimal run` and the fixture's socket that holds back
// what the server sends from the moment the client's bytes carry `marker`
// (its chat turn's text) until Release(): the client then has read none of
// the turn's events, however the threads are scheduled. The client's own
// bytes always go through. Every connection is relayed; the hold applies to
// all of them.
class HoldingRelay {
public:
    HoldingRelay(const std::filesystem::path& upstream, const std::filesystem::path& path,
                 std::string marker)
        : upstream_(upstream), path_(path), marker_(std::move(marker)) {
        listen_fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        const sockaddr_un address = Address(path_);
        if (listen_fd_ < 0 ||
            bind(listen_fd_, reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0 ||
            listen(listen_fd_, 8) != 0) {
            if (listen_fd_ >= 0) close(listen_fd_);
            throw std::runtime_error("relay: cannot listen");
        }
        acceptor_ = std::thread([this] { AcceptLoop(); });
    }
    ~HoldingRelay() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stopping_ = true;
            held_ = false;
        }
        changed_.notify_all();
        // Each thread polls `stopping_`: none blocks past a poll slice. The
        // acceptor first: it is what adds pumps.
        acceptor_.join();
        for (auto& pump : pumps_) pump.join();
        for (const int fd : fds_) close(fd);
        close(listen_fd_);
    }

    const std::filesystem::path& path() const { return path_; }
    bool held() const {
        std::lock_guard<std::mutex> lock(mu_);
        return held_;
    }
    // Bytes the client sent since the hold began.
    std::size_t client_bytes_since_hold() const {
        std::lock_guard<std::mutex> lock(mu_);
        return held_bytes_;
    }
    void Release() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            held_ = false;
        }
        changed_.notify_all();
    }

private:
    static sockaddr_un Address(const std::filesystem::path& path) {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const std::string text = path.string();
        if (text.size() >= sizeof address.sun_path) throw std::runtime_error("relay: path too long");
        std::copy(text.begin(), text.end(), address.sun_path);
        return address;
    }
    // A peer gone mid-write is an error here, not a SIGPIPE ending the tests.
#ifdef MSG_NOSIGNAL
    static constexpr int kSendFlags = MSG_NOSIGNAL;
#else
    static constexpr int kSendFlags = 0;
#endif
    static void NoSigpipe([[maybe_unused]] int fd) {
#ifdef SO_NOSIGPIPE
        const int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    }
    bool Stopping() const {
        std::lock_guard<std::mutex> lock(mu_);
        return stopping_;
    }
    // Readable within one poll slice; false on a slice that timed out.
    static bool Readable(int fd) {
        pollfd entry{fd, POLLIN, 0};
        return poll(&entry, 1, 50) > 0;
    }
    void AcceptLoop() {
        while (!Stopping()) {
            if (!Readable(listen_fd_)) continue;
            const int client = accept(listen_fd_, nullptr, nullptr);
            if (client < 0) continue;
            const int server = socket(AF_UNIX, SOCK_STREAM, 0);
            const sockaddr_un address = Address(upstream_);
            if (server < 0 ||
                connect(server, reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) {
                close(client);
                if (server >= 0) close(server);
                continue;
            }
            NoSigpipe(client);
            NoSigpipe(server);
            std::lock_guard<std::mutex> lock(mu_);
            fds_.push_back(client);
            fds_.push_back(server);
            pumps_.emplace_back([this, client, server] { Pump(client, server, true); });
            pumps_.emplace_back([this, client, server] { Pump(server, client, false); });
        }
    }
    void Pump(int from, int to, bool from_client) {
        std::string window;   // the client's latest bytes: a marker split across reads
        char buffer[16384];
        while (!Stopping()) {
            if (!Readable(from)) continue;
            const ssize_t n = read(from, buffer, sizeof buffer);
            if (n <= 0) break;
            std::unique_lock<std::mutex> lock(mu_);
            if (from_client) {
                if (held_) held_bytes_ += static_cast<std::size_t>(n);
                if (!hold_begun_) {
                    window.append(buffer, static_cast<std::size_t>(n));
                    // Held BEFORE these bytes reach the server: none of the
                    // turn's events can have been sent on yet.
                    if (window.find(marker_) != std::string::npos) hold_begun_ = held_ = true;
                    if (window.size() > marker_.size()) window.erase(0, window.size() - marker_.size());
                }
            } else {
                changed_.wait(lock, [this] { return !held_ || stopping_; });
            }
            lock.unlock();
            for (ssize_t sent = 0; sent < n;) {
                const ssize_t wrote =
                    send(to, buffer + sent, static_cast<std::size_t>(n - sent), kSendFlags);
                if (wrote <= 0) return;
                sent += wrote;
            }
        }
        shutdown(to, SHUT_WR);
    }

    std::filesystem::path upstream_, path_;
    std::string marker_;
    int listen_fd_ = -1;
    mutable std::mutex mu_;
    std::condition_variable changed_;
    bool stopping_ = false, held_ = false, hold_begun_ = false;
    std::size_t held_bytes_ = 0;
    std::vector<int> fds_;
    std::thread acceptor_;
    std::vector<std::thread> pumps_;   // the acceptor's; joined after it
};

// The real bash tool, allowed: what a detached-work script calls.
void UseBash(HeadlessFixture& fixture) {
    fixture.tools.Register(tools_bash::MakeBashTool(tools_bash::BashSettings{},
                                                    fixture.bash_store, fixture.background_tasks));
    fixture.permission_models.RegisterSpec(tools::PermissionSpec{
        .tools = {{"bash", tools::PermissionMode::AlwaysAllow, tools::PatternSubjectKind::kCommand}}});
}

// A first round that starts `command` in the background.
void ScriptDetach(HeadlessFixture& fixture, const std::string& command) {
    fixture.Script(testing::ToolUseResponse("call-1", "bash",
                                            {{"command", command}, {"detach", true}}),
                   {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                    llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}});
}

// The detached-work script: a turn that starts `command` in the background,
// says "launched", and -- once the result wakes the session -- answers again.
void ScriptDetached(HeadlessFixture& fixture, const std::string& command) {
    UseBash(fixture);
    ScriptDetach(fixture, command);
    fixture.Script(testing::TextResponse("launched"),
                   TextStream("launched", llm::StopReason::EndTurn));
    fixture.Script(testing::TextResponse(" woken"), TextStream(" woken", llm::StopReason::EndTurn));
    fixture.attach_guard = 1s;
}

// ScriptDetached whose task ends only once the returned gate file exists. A
// test that opens it after the first turn gets a result that always wakes a
// turn of its own: a task that ended before the first round's boundary has
// its result answered inside the first turn, with nothing left to wake for.
std::filesystem::path ScriptGatedDetached(HeadlessFixture& fixture) {
    const auto gate = fixture.dir / "gate";
    std::string command = "while [ ! -e '";
    command += gate.string();
    command += "' ]; do sleep 0.01; done; echo finished";
    ScriptDetached(fixture, command);
    return gate;
}

void OpenGate(const std::filesystem::path& gate) { std::ofstream(gate).put('\n'); }

}  // namespace

TEST_CASE("a headless turn returns the model's text", "[headless]") {
    HeadlessFixture fixture;
    fixture.Script(testing::TextResponse("the answer is 42"),
                   TextStream("the answer is 42", llm::StopReason::EndTurn));
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    options.run_mode = v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());
    REQUIRE_FALSE(created.session_id.empty());

    std::string text;
    // The turn's terminal reason is TurnCompletedEvent's, the one headless
    // takes its exit code from -- not the provider's MessageDelta.
    v1::StopReason stop = v1::STOP_REASON_UNSPECIFIED;
    int completed = 0;
    const auto status =
        fixture.RunTurn(created.session_id, "what is the answer?",
                                [&](const v1::ServerEvent& event) {
                                    if (event.has_stream_event()) {
                                        const auto& stream = event.stream_event();
                                        if (stream.has_text_delta()) {
                                            text += stream.text_delta().text();
                                        }
                                    }
                                    if (event.has_turn_completed()) {
                                        ++completed;
                                        stop = event.turn_completed().stop_reason();
                                    }
                                    return true;
                                });

    CHECK(status.ok());
    CHECK(text == "the answer is 42");
    CHECK(completed == 1);
    CHECK(stop == v1::STOP_REASON_END_TURN);
}

TEST_CASE("text deltas stream BEFORE the turn completes", "[headless][streaming]") {
    // Liveness, not correctness: the TUI's mid-turn rendering depends on
    // deltas AND usage events arriving WHILE the turn runs, not batched
    // behind TurnCompleted. The FakeLlmProvider emits its scripted events
    // synchronously inside StreamComplete, so ordering here guards the
    // SERVER's forwarding path (provider sink -> broadcaster -> subscriber
    // stream) against a regression that buffers stream events until the
    // turn ends.
    HeadlessFixture fixture;
    llm::Usage usage;
    usage.input_tokens = 10;
    usage.output_tokens = 5;
    fixture.Script(testing::TextResponse("the answer is 42"),
                   {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                    llm::StreamEvent{llm::TextDeltaEvent{0, "the answer is 42"}},
                    llm::StreamEvent{llm::UsageEvent{usage}},
                    llm::StreamEvent{llm::ContentBlockStopEvent{0}},
                    llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::EndTurn}},
                    llm::StreamEvent{llm::MessageStopEvent{}}});
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    options.run_mode = v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());
    REQUIRE_FALSE(created.session_id.empty());

    bool saw_delta_before_completed = false;
    bool saw_usage_before_completed = false;
    bool saw_completed = false;
    const auto status = fixture.RunTurn(
        created.session_id, "what is the answer?", [&](const v1::ServerEvent& event) {
            if (event.has_stream_event()) {
                if (event.stream_event().has_text_delta()) {
                    saw_delta_before_completed = !saw_completed;
                }
                if (event.stream_event().has_usage()) {
                    saw_usage_before_completed = !saw_completed;
                }
            }
            if (event.has_turn_completed()) saw_completed = true;
            return true;
        });
    CHECK(status.ok());
    CHECK(saw_completed);
    CHECK(saw_delta_before_completed);
    CHECK(saw_usage_before_completed);
}

TEST_CASE("a completed turn lands in the cost tracker's history", "[headless][cost-tracker]") {
    // The observer is the only writer, and this is the only tier that proves
    // the whole push path: RunTurn -> TurnSummary (model included) -> observer
    // dispatch -> PluginStorage. The dispatch is fire-and-forget, so the test
    // polls for the record instead of asserting synchronously.
    HeadlessFixture fixture;
    fixture.Script(testing::TextResponse("the answer is 42"),
                   TextStream("the answer is 42", llm::StopReason::EndTurn));
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    options.run_mode = v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());
    const auto status = fixture.RunTurn(
        created.session_id, "what is the answer?", [](const v1::ServerEvent&) { return true; });
    CHECK(status.ok());

    cost_tracker::SessionHistory history;
    for (int waited_ms = 0; waited_ms < 30000; waited_ms += 10) {
        history = fixture.cost_store->Load(created.session_id);
        if (!history.turns.empty()) break;
        std::this_thread::sleep_for(10ms);
    }
    REQUIRE(history.turns.size() == 1);
    // The request's model id (the preset's), not the fake's -- that is the
    // name a rate is keyed by.
    CHECK(history.turns[0].model == "test-model");
    CHECK(history.turns[0].usage.input_tokens == 10);
    CHECK(history.turns[0].usage.output_tokens == 5);
    CHECK(history.turns[0].usage.usage_reported);
}

TEST_CASE("AllowOnly auto-denies instead of blocking", "[headless]") {
    // The reason PermissionRunMode::AllowOnly exists. There is no human on this
    // stream, so an Ask-gated tool must be refused rather than prompt into the
    // void. THE ASSERTION IS THAT THIS TEST TERMINATES AT ALL -- a regression
    // here is a hang, not a wrong answer.
    HeadlessFixture fixture;
    auto tool = std::make_unique<testing::FakeTool>("bash", "ran");
    auto* bash = tool.get();  // the registry owns it for the fixture's life
    fixture.tools.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "ls"}}),
                   {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                    llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}});
    fixture.Script(testing::TextResponse("I was not allowed to run that"),
                   TextStream("I was not allowed to run that", llm::StopReason::EndTurn));
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    options.run_mode = v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());

    bool prompted = false;
    bool tool_errored = false;
    std::string text;
    const auto status = fixture.RunTurn(
        created.session_id, "list the files", [&](const v1::ServerEvent& event) {
            if (event.has_permission_request()) prompted = true;
            if (event.has_tool_execution() && !event.tool_execution().started()) {
                tool_errored = event.tool_execution().is_error();
            }
            if (event.has_stream_event() && event.stream_event().has_text_delta()) {
                text += event.stream_event().text_delta().text();
            }
            return true;
        });

    CHECK(status.ok());
    // No prompt was ever put on the wire -- not "a prompt that was auto-answered".
    CHECK_FALSE(prompted);
    CHECK(tool_errored);
    CHECK(bash->call_count() == 0);  // refused, not run and then failed
    CHECK(text == "I was not allowed to run that");
}

TEST_CASE("bypass runs an Ask-gated tool without prompting", "[headless]") {
    // --dangerously-bypass, and the honest counterpart to AllowOnly: the tool
    // runs, and still nothing is asked.
    HeadlessFixture fixture;
    auto tool = std::make_unique<testing::FakeTool>("bash", "ran");
    auto* bash = tool.get();  // the registry owns it for the fixture's life
    fixture.tools.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "ls"}}),
                   {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                    llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}});
    fixture.Script(testing::TextResponse("done"), TextStream("done", llm::StopReason::EndTurn));
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    options.run_mode = v1::PERMISSION_RUN_MODE_BYPASS;
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());

    bool prompted = false;
    bool tool_ran_ok = false;
    const auto status = fixture.RunTurn(
        created.session_id, "list the files", [&](const v1::ServerEvent& event) {
            if (event.has_permission_request()) prompted = true;
            if (event.has_tool_execution() && !event.tool_execution().started()) {
                tool_ran_ok = !event.tool_execution().is_error();
            }
            return true;
        });

    CHECK(status.ok());
    CHECK_FALSE(prompted);
    CHECK(tool_ran_ok);
    CHECK(bash->call_count() == 1);
}

TEST_CASE("the terminal stop reason reaches the client", "[headless]") {
    // The headless exit code is derived from this, so max_tokens has to arrive
    // as itself: collapsing it into end_turn would report a truncated answer as
    // a successful one.
    HeadlessFixture fixture;
    fixture.Script(testing::TextResponse("cut off mid-", llm::StopReason::MaxTokens),
                   TextStream("cut off mid-", llm::StopReason::MaxTokens));
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());

    // TurnCompletedEvent's reason: the terminal one, and what headless takes
    // its exit code from. The provider's MessageDelta passing through is not
    // the same claim -- a server that collapsed the turn's reason would pass.
    v1::StopReason stop = v1::STOP_REASON_UNSPECIFIED;
    const auto status = fixture.RunTurn(created.session_id, "write an essay",
                                        [&](const v1::ServerEvent& event) {
                                            if (event.has_turn_completed()) {
                                                stop = event.turn_completed().stop_reason();
                                            }
                                            return true;
                                        });
    CHECK(status.ok());
    CHECK(stop == v1::STOP_REASON_MAX_TOKENS);
}

TEST_CASE("a provider failure reaches the client as an ErrorEvent", "[headless]") {    HeadlessFixture fixture;
    fixture.Start();  // nothing scripted: the fake provider throws

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());

    bool saw_error = false;
    const auto status =
        fixture.RunTurn(created.session_id, "hello", [&](const v1::ServerEvent& event) {
            if (event.has_error()) {
                CHECK_FALSE(event.error().message().empty());
                saw_error = true;
            }
            return true;
        });
    CHECK(status.ok());  // the RPC was fine; the model call was not
    CHECK(saw_error);
}

TEST_CASE("a missing project_root is refused before a session exists", "[headless]") {
    HeadlessFixture fixture;
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.agent_preset = "main";
    const auto created = fixture.client->CreateSession(options);
    CHECK_FALSE(created.status.ok());
    CHECK(created.session_id.empty());
    CHECK(fixture.sessions->size() == 0);
}

TEST_CASE("stopping early still drains the stream", "[headless]") {
    // A caller that stops consuming must not wedge the server: gRPC's sync API
    // blocks in Write() when the peer is not reading, so RunTurn keeps reading
    // after the callback bows out.
    //
    // The turn streams far more than gRPC's flow-control windows hold (a few
    // MiB against a 64 KiB stream window): a client that Finish()ed without
    // draining would leave the server's writer parked in Write() and its own
    // Finish() waiting on that writer -- a deadlock the watchdog turns into a
    // failed status. A handful of small events never filled the window, so
    // that client passed.
    constexpr std::size_t kDeltaBytes = 16 * 1024;
    constexpr int kDeltas = 256;
    std::vector<llm::StreamEvent> flood = {
        llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}}};
    for (int i = 0; i < kDeltas; ++i) {
        flood.push_back(llm::StreamEvent{llm::TextDeltaEvent{0, std::string(kDeltaBytes, 'x')}});
    }
    flood.push_back(llm::StreamEvent{llm::ContentBlockStopEvent{0}});
    flood.push_back(llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::EndTurn}});
    flood.push_back(llm::StreamEvent{llm::MessageStopEvent{}});
    HeadlessFixture fixture;
    // Scripted twice, alike: whichever step the second turn's call takes, it
    // is a flood, and this time the client reads all of it.
    fixture.Script(testing::TextResponse("a longer answer here"), flood);
    fixture.Script(testing::TextResponse("a longer answer here"), std::move(flood));
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());

    int seen = 0;
    const auto status = fixture.RunTurn(created.session_id, "hi",
                                                 [&](const v1::ServerEvent&) {
                                                     ++seen;
                                                     return false;  // stop immediately
                                                 });
    CHECK(status.ok());
    CHECK(seen == 1);

    // S5.2: a bare drop detaches rather than terminates, so the session
    // outlives the stream -- and the turn it dropped out of runs on without
    // it, to the end (its answer stored), and then the session is still
    // served: the next turn runs to its TurnCompletedEvent over the wire,
    // which a writer wedged on the first stream would not allow.
    const auto session = fixture.sessions->Find(created.session_id);
    REQUIRE(session != nullptr);
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        return fixture.db->LoadMessages(created.session_id).size() >= 2 && session->idle();
    }));
    // Counted from this turn's TurnStarted: the attach replays the session's
    // recent backlog (the first turn's completion among it) ahead of it.
    bool completed = false;
    const auto next = fixture.RunTurn(created.session_id, "again",
                                      [&](const v1::ServerEvent& event) {
                                          if (event.has_turn_started()) completed = false;
                                          if (event.has_turn_completed()) completed = true;
                                          return true;
                                      });
    CHECK(next.ok());
    CHECK(completed);
}

TEST_CASE("a stored session resumes headlessly", "[headless][resume]") {
    // The whole point of the B gap fix, exercised through the real client: a
    // transcript survives the server-side termination of its session and
    // becomes the context of the next one.
    HeadlessFixture fixture;
    // Both incarnations build their providers from this snapshot, so each
    // consumes one step -- script them identical.
    fixture.Script(testing::TextResponse("the answer is 42"),
                   TextStream("the answer is 42", llm::StopReason::EndTurn));
    fixture.Script(testing::TextResponse("the answer is 42"),
                   TextStream("the answer is 42", llm::StopReason::EndTurn));
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    options.run_mode = v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());

    std::string first_text;
    REQUIRE(fixture
                .RunTurn(created.session_id, "what is the answer?",
                          [&](const v1::ServerEvent& event) {
                              if (event.has_stream_event() &&
                                  event.stream_event().has_text_delta()) {
                                  first_text += event.stream_event().text_delta().text();
                              }
                              return true;
                          })
                .ok());
    CHECK(first_text == "the answer is 42");

    // RunTurn returning only detaches the stream: the session is still open.
    // Resume closes it itself once it is detached and idle -- no explicit
    // terminate, no waiting out the reaper. The wait covers the instant
    // between TurnCompletedEvent and the worker going idle.
    const auto detached = fixture.sessions->Find(created.session_id);
    REQUIRE(detached != nullptr);
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while ((detached->has_subscribers() || !detached->idle()) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    REQUIRE(detached->idle());

    // Resume it rather than creating a new one.
    client::SessionClient::CreateOptions resume;
    resume.resume_session_id = created.session_id;
    resume.run_mode = v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    const auto resumed = fixture.client->CreateSession(resume);
    REQUIRE(resumed.status.ok());
    CHECK(resumed.session_id == created.session_id);

    std::string second_text;
    REQUIRE(fixture
                .RunTurn(resumed.session_id, "and again?",
                          [&](const v1::ServerEvent& event) {
                              if (event.has_stream_event() &&
                                  event.stream_event().has_text_delta()) {
                                  second_text += event.stream_event().text_delta().text();
                              }
                              return true;
                          })
                .ok());
    CHECK(second_text == "the answer is 42");

    // One transcript across both incarnations: the stored turn, then the resumed
    // turn, contiguous and unduplicated.
    const auto loaded = fixture.db->LoadMessages(created.session_id);
    REQUIRE(loaded.size() == 4);
    CHECK(std::get<llm::TextBlock>(loaded[0].message.content.front()).text ==
          "what is the answer?");
    CHECK(std::get<llm::TextBlock>(loaded[1].message.content.front()).text ==
          "the answer is 42");
    CHECK(std::get<llm::TextBlock>(loaded[2].message.content.front()).text == "and again?");
    CHECK(std::get<llm::TextBlock>(loaded[3].message.content.front()).text ==
          "the answer is 42");
}

TEST_CASE("a headless resume naming a preset reopens a session whose preset was deleted",
          "[headless][resume]") {
    // `minimal run --resume <id> --agent main ...`: the agent rides the resume
    // request (it used to ride only the turn, which never ran -- the session
    // could not even be built on its stored preset).
    HeadlessFixture fixture;
    fixture.Script(testing::TextResponse("back"),
                   TextStream("back", llm::StopReason::EndTurn));
    fixture.Start();
    const auto row = fixture.db->CreateSession("orphaned", (fixture.dir / "work").string(), "deleted");

    client::SessionClient::CreateOptions resume;
    resume.resume_session_id = row.session_id;
    resume.run_mode = v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    CHECK_FALSE(fixture.client->CreateSession(resume).status.ok());

    resume.agent_preset = "main";
    const auto resumed = fixture.client->CreateSession(resume);
    REQUIRE(resumed.status.ok());
    CHECK(resumed.session_id == row.session_id);
    CHECK(fixture.db->GetSession(row.session_id)->agent_preset == "main");
}

TEST_CASE("minimal run naming an unknown preset or model exits 64, on a start and a stored resume",
          "[headless][resume]") {
    HeadlessFixture fixture;
    fixture.Start();
    const auto row = fixture.db->CreateSession("stored", (fixture.dir / "work").string(), "main");
    const auto sessions_before = fixture.db->ListSessions({}).size();
    for (const std::vector<std::string>& flags :
         {std::vector<std::string>{"--agent", "nope"},
          std::vector<std::string>{"--model", "main/nope"}}) {
        INFO(flags.front());
        for (const bool resume : {false, true}) {
            INFO("resume: " << resume);
            std::vector<std::string> args;
            if (resume) args = {"--resume", row.session_id};
            args.push_back("hi");
            args.insert(args.end(), flags.begin(), flags.end());
            // `run` leading: RunClient's own `--agent main` stays out.
            const auto run = RunClient(fixture, args, 30s, {}, {}, {}, {"run"});
            CHECK(run.exit_code == 64);
            CHECK(run.err.find(resume ? "could not resume a session: unknown"
                                      : "could not create a session: unknown") !=
                  std::string::npos);
            CHECK(run.err.find("'" + flags.back() + "'") != std::string::npos);
        }
    }
    // Nothing ran and nothing changed: no new row, the stored one as it was.
    CHECK(fixture.db->ListSessions({}).size() == sessions_before);
    CHECK(fixture.db->LoadMessages(row.session_id).empty());
    const auto after = fixture.db->GetSession(row.session_id);
    REQUIRE(after);
    CHECK(after->agent_preset == "main");
    CHECK_FALSE(after->model);
}

TEST_CASE("a client-side cancel ends the turn with STOP_REASON_CANCELLED",
          "[headless][cancel]") {
    // The wire path the headless client's SIGINT handling depends on: RunTurn's
    // handle writes a CancelTurn ClientEvent on the live stream, and the server
    // ends the turn with its own stop reason instead of dropping the stream.
    // The scripted first step fails retryably, so the cancel lands while the
    // server is parked in retry backoff -- the same window the manual exit-4
    // scenario drives against a real backend. An hour's backoff: the cancel
    // ends it within a poll slice, and however late the cancel comes, no
    // second attempt can run first (the turn watchdog fails a lost cancel).
    HeadlessFixture fixture;
    fixture.loop_config.retry_base_delay = std::chrono::hours(1);
    fixture.loop_config.retry_max_delay = std::chrono::hours(1);
    fixture.ScriptError(llm::LlmError(llm::LlmErrorCategory::Transport, "connection refused"));
    fixture.Script(testing::TextResponse("never delivered"),
                   TextStream("never delivered", llm::StopReason::EndTurn));
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());

    // RunTurn blocks, so it runs on a worker. It publishes its cancel handle
    // through the on_handle callback, on ITS OWN thread, and this test stores
    // it behind a release-store flag: the rendezvous the provider-attempt
    // counter provides (when to cancel -- during the retry backoff) is a
    // server-side edge only, so the handle read needs its own.
    //
    // Joined on every way out, including a failed REQUIRE below (the guard;
    // not std::jthread, which Apple's libc++ still ships as experimental).
    // The join is bounded because the turn is (the fixture's watchdog).
    std::shared_ptr<client::SessionClient::TurnHandle> handle;
    std::atomic<bool> handle_ready{false};
    v1::StopReason stop = v1::STOP_REASON_UNSPECIFIED;
    std::string text;
    grpc::Status status;
    std::thread turn_thread([&] {
        status = fixture.RunTurn(
            created.session_id, "hello",
            [&](const v1::ServerEvent& event) {
                if (event.has_stream_event() && event.stream_event().has_text_delta()) {
                    text += event.stream_event().text_delta().text();
                }
                if (event.has_turn_completed()) {
                    stop = event.turn_completed().stop_reason();
                }
                return true;
            },
            [&](const std::shared_ptr<client::SessionClient::TurnHandle>& published) {
                handle = published;
                handle_ready.store(true, std::memory_order_release);
            });
    });
    struct Joiner {
        std::thread& thread;
        ~Joiner() {
            if (thread.joinable()) thread.join();
        }
    } joiner{turn_thread};

    REQUIRE(testing::WaitForDeadline(30s, [&fixture] {
        return fixture.provider_attempts->load(std::memory_order_acquire) >= 1;
    }));
    // The attempt counter is a server-side edge; the handle is published on
    // the client's worker, and nothing orders the two -- on a loaded CI
    // runner the provider was reached before the callback ran, the REQUIRE
    // failed with the worker still joinable, and the process aborted. Wait
    // for the handle too: the hour's backoff leaves the room.
    REQUIRE(testing::WaitForDeadline(
        30s, [&handle_ready] { return handle_ready.load(std::memory_order_acquire); }));
    handle->Cancel();

    turn_thread.join();
    CHECK(status.ok());
    CHECK(stop == v1::STOP_REASON_CANCELLED);
    CHECK_FALSE(fixture.provider_attempts->load() >= 2);  // no second attempt ran
    CHECK(text.empty());                                  // its answer never arrived
}

TEST_CASE("a parallel tool round streams per-call lifecycle events and answers every call",
          "[headless][parallel]") {
    // Tier 4: the full wire path with two tool_use blocks in one assistant
    // message. The client sees one ToolExecutionEvent pair PER CALL -- the
    // correlation key is tool_use_id, which is what makes interleaved events
    // from concurrent executions renderable -- and the turn ends cleanly.
    HeadlessFixture fixture;
    fixture.tools.Register(std::make_unique<testing::FakeTool>("probe1", "one"));
    fixture.tools.Register(std::make_unique<testing::FakeTool>("probe2", "two"));
    // Both allowed by a spec, so neither parks on a prompt nobody answers.
    fixture.permission_models.SetAttribution("probes");
    fixture.permission_models.RegisterSpec(
        {.tools = {{"probe1", tools::PermissionMode::AlwaysAllow},
                   {"probe2", tools::PermissionMode::AlwaysAllow}}});
    fixture.permission_models.ClearAttribution();

    llm::ChatResponse two_calls;
    two_calls.content.push_back(llm::ToolUseBlock{"call-1", "probe1", nlohmann::json::object()});
    two_calls.content.push_back(llm::ToolUseBlock{"call-2", "probe2", nlohmann::json::object()});
    two_calls.stop_reason = llm::StopReason::ToolUse;
    two_calls.usage.input_tokens = 10;
    two_calls.usage.output_tokens = 5;
    fixture.Script(two_calls,
                   {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                    llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}});
    fixture.Script(testing::TextResponse("both done"),
                   TextStream("both done", llm::StopReason::EndTurn));
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());

    // started=true arrivals in wire order; finish/error flags per call id.
    std::vector<std::string> started_order;
    bool first_finished = false, second_finished = false, any_error = false;
    std::string text;
    const auto status = fixture.RunTurn(
        created.session_id, "run both", [&](const v1::ServerEvent& event) {
            if (event.has_tool_execution()) {
                const auto& execution = event.tool_execution();
                if (execution.started()) {
                    started_order.push_back(execution.tool_use_id());
                } else if (execution.tool_use_id() == "call-1") {
                    first_finished = true;
                } else if (execution.tool_use_id() == "call-2") {
                    second_finished = true;
                }
                if (!execution.started() && execution.is_error()) any_error = true;
            }
            if (event.has_stream_event() && event.stream_event().has_text_delta()) {
                text += event.stream_event().text_delta().text();
            }
            return true;
        });

    CHECK(status.ok());
    CHECK(text == "both done");
    // Both calls bracketed, no error, in a round that executed concurrently
    // server-side (width defaults to 4 for this registry's LoopConfig).
    CHECK(started_order.size() == 2);
    CHECK(first_finished);
    CHECK(second_finished);
    CHECK_FALSE(any_error);
    // Each call's own result went back to the model under its own id -- not
    // two results, nor one result twice, nor the two swapped.
    const auto results = StoredToolResults(fixture, created.session_id);
    CHECK(results.size() == 2);
    REQUIRE(results.contains("call-1"));
    REQUIRE(results.contains("call-2"));
    CHECK(results.at("call-1").text == "one");
    CHECK(results.at("call-2").text == "two");
    CHECK_FALSE(results.at("call-1").is_error);
    CHECK_FALSE(results.at("call-2").is_error);
}

TEST_CASE("a pre_tool_use hook denies a tool call over the wire and the model adapts",
          "[headless][hooks]") {
    // Track O end to end: hooks.json maps a guard script onto core.pre_tool_use;
    // the server runs it in /bin/sh with the payload on stdin; exit 2 becomes an
    // error ToolResultBlock whose reason the model sees and adapts to -- all
    // over a real gRPC channel with a real client, and WITHOUT a permission
    // prompt (the hook fires before the Ask).
    HeadlessFixture fixture;

    // The real bash tool, registered exactly like the plugin registers it: the
    // hook must gate a plugin-registered tool, not a test double.
    fixture.tools.Register(
        tools_bash::MakeBashTool(tools_bash::BashSettings{}, fixture.bash_store,
                                     fixture.background_tasks));

    const auto script = fixture.dir / "guard.sh";
    {
        std::ofstream out(script);
        out << "echo 'no bash in this sandbox'\nexit 2\n";
    }
    ::chmod(script.string().c_str(), 0755);

    minimal::config::HookActionConfig action;
    action.on = minimal::hooks::kPreToolUse;
    action.filter = {{"tool_name", "bash"}};
    action.command = script.string();
    minimal::config::HooksConfig hooks_config;
    hooks_config.hooks.push_back(std::move(action));
    fixture.hook_dispatcher =
        std::make_unique<minimal::hooks::HookDispatcher>(common::DefaultLogger());
    REQUIRE(fixture.hook_dispatcher->Configure(hooks_config).empty());

    // The command leaves a mark if it runs at all: the hook must stop it, not
    // merely fail it afterwards.
    const auto ran_marker = fixture.dir / "bash-ran";
    fixture.Script(testing::ToolUseResponse("call-1", "bash",
                                            {{"command", "touch '" + ran_marker.string() + "'"}}),
                   {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                    llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}});
    fixture.Script(testing::TextResponse("understood, no shell then"),
                   TextStream("understood, no shell then", llm::StopReason::EndTurn));
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    options.run_mode = v1::PERMISSION_RUN_MODE_NORMAL;  // the hook must be the gate, not AllowOnly
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());

    bool prompted = false;
    bool tool_errored = false;
    std::string text;
    const auto status = fixture.RunTurn(
        created.session_id, "run echo hi", [&](const v1::ServerEvent& event) {
            if (event.has_permission_request()) prompted = true;
            if (event.has_tool_execution() && !event.tool_execution().started()) {
                tool_errored = event.tool_execution().is_error();
            }
            if (event.has_stream_event() && event.stream_event().has_text_delta()) {
                text += event.stream_event().text_delta().text();
            }
            return true;
        });

    CHECK(status.ok());
    CHECK(tool_errored);
    CHECK_FALSE(prompted);  // the hook deny suppressed the prompt entirely
    CHECK(text == "understood, no shell then");
    CHECK(fixture.provider_attempts->load() == 2);  // the loop continued after the denial
    CHECK_FALSE(std::filesystem::exists(ran_marker));  // bash never ran
    // The hook's own reason is what the model was told.
    const auto results = StoredToolResults(fixture, created.session_id);
    REQUIRE(results.contains("call-1"));
    CHECK(results.at("call-1").is_error);
    CHECK(results.at("call-1").text.find("no bash in this sandbox") != std::string::npos);
}

TEST_CASE("auto-naming renames a fresh session after its first turn",
          "[headless][auto_naming]") {
    // The full path over a real socket: turn completes, the observer fires, the
    // plugin reads the first user text through SessionSupportService, calls the
    // LLM (consuming the second scripted step from the SAME shared provider
    // instance), and the rename lands in SQLite -- where ListSessions would
    // serve it to the picker.
    HeadlessFixture fixture;
    fixture.title = true;
    fixture.Script(testing::TextResponse("the answer is 42"),
                   TextStream("the answer is 42", llm::StopReason::EndTurn));
    // The title request: same provider, next scripted step.
    fixture.Script(testing::TextResponse("  \"The Answer Question\"  "),
                   TextStream("The Answer Question", llm::StopReason::EndTurn));
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    options.run_mode = v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());
    // Created unnamed, so the free default names it from the first message.
    REQUIRE(fixture.db->GetSession(created.session_id)->name.empty());

    const auto status = fixture.RunTurn(created.session_id, "what is the answer?",
                                        [](const v1::ServerEvent&) { return true; });
    CHECK(status.ok());

    // The rename runs on the plugin's worker thread, after the turn
    // completed; poll with a deadline. A timeout means the feature is broken,
    // and the residual name says which layer failed.
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    std::string name;
    while (std::chrono::steady_clock::now() < deadline) {
        name = fixture.db->GetSession(created.session_id)->name;
        if (name == "The Answer Question") break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(name == "The Answer Question");

    // Two provider calls total -- the turn and the title, nothing more (the
    // title happens once per session).
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(fixture.provider_attempts->load() == 2);
}

TEST_CASE("auto-naming titles a run group from its first session, in the same call",
          "[headless][auto_naming][groups]") {
    // The group half over a real socket: a session created with --group new:
    // is its group's first member, so its title -- one provider call -- is
    // also the group's display title; the group's public name never moves.
    HeadlessFixture fixture;
    fixture.title = true;
    fixture.Script(testing::TextResponse("the answer is 42"),
                   TextStream("the answer is 42", llm::StopReason::EndTurn));
    fixture.Script(testing::TextResponse("The Answer Question"),
                   TextStream("The Answer Question", llm::StopReason::EndTurn));
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    options.run_mode = v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    options.group = "new:answers";
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());
    const auto group_id = fixture.db->GetSession(created.session_id)->group_id;
    REQUIRE(group_id);

    const auto status = fixture.RunTurn(created.session_id, "what is the answer?",
                                        [](const v1::ServerEvent&) { return true; });
    CHECK(status.ok());

    const auto deadline = std::chrono::steady_clock::now() + 30s;
    std::string title;
    while (std::chrono::steady_clock::now() < deadline) {
        title = fixture.db->GetGroup(*group_id)->title;
        if (!title.empty()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(title == "The Answer Question");
    const auto group = fixture.db->GetGroup(*group_id);
    CHECK(group->title_source == "observer");
    CHECK(group->name == "answers");
    CHECK(fixture.db->GetSession(created.session_id)->name == "The Answer Question");
    // The turn and one title call, as above.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(fixture.provider_attempts->load() == 2);
}

// --- a session another client is running -----------------------------------
//
// Helpers for the live-session cases below (a resume, `minimal watch`): a
// turn parked mid-way, so a second client provably joins while it runs.

namespace {

// Parks the turn in a tool until the test opens it: the run is provably
// mid-turn while the watch starts. The cap keeps a broken watch a failed
// assertion rather than a hang -- and is generous, because a gate that opened
// on its own before a slow test thread started watching would fail the test
// for the wrong reason.
class WatchGateTool : public tools::Tool {
public:
    explicit WatchGateTool(std::shared_ptr<std::atomic<bool>> open) : open_(std::move(open)) {
        spec_.name = "gate";
        spec_.definition.name = spec_.name;
        spec_.definition.description = "parks until the test opens it";
        spec_.definition.input_schema = nlohmann::json::object();
    }
    const tools::ToolSpec& spec() const override { return spec_; }
    tools::ToolResult execute(const nlohmann::json&, tools::ToolContext&) override {
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        while (!open_->load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(5ms);
        }
        return tools::ToolResult{false, "gate opened"};
    }

private:
    std::shared_ptr<std::atomic<bool>> open_;
    tools::ToolSpec spec_;
};

// Opens the gate when it goes out of scope, so an unwinding test never leaves
// its turn parked for the gate's whole cap.
struct OpenOnExit {
    std::shared_ptr<std::atomic<bool>> open;
    ~OpenOnExit() { open->store(true); }
};

// A test tool allowed by a spec, so its call never parks on a prompt.
void AllowTool(HeadlessFixture& fixture, const char* name) {
    fixture.permission_models.SetAttribution(name);
    fixture.permission_models.RegisterSpec({.tools = {{name, tools::PermissionMode::AlwaysAllow}}});
    fixture.permission_models.ClearAttribution();
}

client::SessionClient::CreateOptions WatchSessionOptions(const HeadlessFixture& fixture) {
    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    options.run_mode = v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    return options;
}

}  // namespace

// THE BUG: RunCommand stopped delivering at the CommandResult and drained the
// submitted turn's events unseen; the headless client then re-attached to wait
// for a turn_completed that had already gone by, and hung. The turn is now
// followed on the command's own stream, to its TurnCompletedEvent.
TEST_CASE("a prompt command's submitted turn is followed on the command's stream",
          "[headless][command]") {
    HeadlessFixture fixture;
    fixture.commands.Register(std::make_unique<SubmitsTurnCommand>());
    fixture.Script(testing::TextResponse("the answer is 42"),
                   TextStream("the answer is 42", llm::StopReason::EndTurn));
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());

    client::SessionClient::CommandOptions invocation;
    invocation.name = "ask";
    invocation.on_confirm = [](const v1::ConfirmationRequest&) { return std::string(); };
    bool submitted = false;
    bool completed_after_result = false;
    std::string text;
    const auto status = fixture.RunCommand(
        created.session_id, invocation, [&](const v1::ServerEvent& event) {
            if (event.has_command_result()) {
                CHECK(event.command_result().status() == v1::COMMAND_STATUS_OK);
                submitted = event.command_result().submitted_turn();
            }
            if (event.has_stream_event() && event.stream_event().has_text_delta()) {
                text += event.stream_event().text_delta().text();
            }
            if (event.has_turn_completed()) completed_after_result = submitted;
            return true;
        });

    CHECK(status.ok());
    CHECK(submitted);
    CHECK(text == "the answer is 42");
    CHECK(completed_after_result);
}

TEST_CASE("a headless command answers its own confirmation, never another client's",
          "[headless][command][confirmation]") {
    // A confirmation carried no link to the command that put it: a run's
    // RunCommand answered whatever question it saw while no other turn ran
    // -- here declining a command another client was still deciding on.
    HeadlessFixture fixture;
    fixture.commands.Register(std::make_unique<ConfirmingCommand>());
    fixture.commands.Register(std::make_unique<PongCommand>());
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());

    // The other client: its command waits on its human, who answers only
    // once the headless run is over.
    client::SessionClient other(rpc::SocketTarget(fixture.socket));
    REQUIRE(other.WaitForConnected(30s));
    std::promise<void> asked;
    std::promise<void> answer;
    auto answer_now = answer.get_future();
    std::atomic<int> other_status{-1};
    std::thread other_run([&] {
        client::SessionClient::CommandOptions invocation;
        invocation.name = "confirmed";
        invocation.on_confirm = [&](const v1::ConfirmationRequest&) {
            asked.set_value();
            answer_now.wait();
            return std::string("Yes");
        };
        other.RunCommand(created.session_id, invocation, [&](const v1::ServerEvent& event) {
            if (event.has_command_result()) other_status = event.command_result().status();
            return true;
        });
    });
    const bool was_asked = asked.get_future().wait_for(30s) == std::future_status::ready;

    bool answered_foreign = false;
    grpc::Status status;
    if (was_asked) {
        client::SessionClient::CommandOptions invocation;
        invocation.name = "pong";
        // What `minimal run` answers: the safe option -- "No" to this one.
        invocation.on_confirm = [&](const v1::ConfirmationRequest& request) {
            answered_foreign = true;
            return request.safe_option();
        };
        status = fixture.RunCommand(created.session_id, invocation,
                                    [](const v1::ServerEvent&) { return true; });
    } else {
        fixture.server->Shutdown();  // the other run is parked for good
    }
    answer.set_value();
    other_run.join();

    REQUIRE(was_asked);
    CHECK(status.ok());
    CHECK_FALSE(answered_foreign);
    CHECK(other_status.load() == v1::COMMAND_STATUS_OK);
}

TEST_CASE("a prompt command's turn that asks permission is answered, not left parked",
          "[headless][command]") {
    // RunCommand answered only confirmations: a permission in the turn it
    // submitted parked the server's worker, and the run, for good. THE
    // ASSERTION IS THAT THIS TEST TERMINATES AT ALL.
    HeadlessFixture fixture;
    fixture.commands.Register(std::make_unique<SubmitsTurnCommand>());
    auto tool = std::make_unique<testing::FakeTool>("bash", "ran");
    auto* bash = tool.get();
    fixture.tools.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "ls"}}),
                   {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                    llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}});
    fixture.Script(testing::TextResponse("not allowed"),
                   TextStream("not allowed", llm::StopReason::EndTurn));
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";   // the default mode: the bash call asks
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());

    client::SessionClient::CommandOptions invocation;
    invocation.name = "ask";
    invocation.on_confirm = [](const v1::ConfirmationRequest&) { return std::string(); };
    bool prompted = false;
    bool completed = false;
    const auto status = fixture.RunCommand(
        created.session_id, invocation, [&](const v1::ServerEvent& event) {
            if (event.has_permission_request()) prompted = true;
            if (event.has_turn_completed()) completed = true;
            return true;
        });
    CHECK(status.ok());
    CHECK(prompted);
    CHECK(completed);
    CHECK(bash->call_count() == 0);   // denied
}

TEST_CASE("an until-idle run stays for the turn a detached task's result wakes",
          "[headless][background]") {
    // `minimal run` used to end with the first turn: a turn that detached work
    // (a review-lead launching review-nodes) returned exit 0 and nothing,
    // while the result woke the session for a turn nobody saw. An until-idle
    // RunTurn receives that turn, then the server's SessionIdleEvent.
    HeadlessFixture fixture;
    const auto gate = ScriptGatedDetached(fixture);
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    options.run_mode = v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());

    int turns = 0;
    int turns_at_idle = -1;
    bool task_ended = false;
    std::string text;
    const auto status = fixture.RunTurn(
        created.session_id, "run it in the background",
        [&](const v1::ServerEvent& event) {
            if (event.has_background_task() &&
                event.background_task().state() != v1::BackgroundTaskEvent::STARTED) {
                task_ended = true;
            }
            if (event.has_stream_event() && event.stream_event().has_text_delta()) {
                text += event.stream_event().text_delta().text();
            }
            // The task ends after the first turn, so its result wakes a second.
            if (event.has_turn_completed() && ++turns == 1) OpenGate(gate);
            if (event.has_session_idle()) {
                turns_at_idle = turns;
                return false;
            }
            return true;
        },
        nullptr, /*until_idle=*/true);

    CHECK(status.ok());
    CHECK(task_ended);
    CHECK(turns_at_idle == 2);  // idle only once the woken turn is done
    CHECK(text == "launched woken");
}

TEST_CASE("an until-idle command follows its submitted turn's detached work to idle",
          "[headless][background]") {
    // A prompt command's turn is a turn like any: one that starts detached
    // work ended the run at its TurnCompletedEvent, while the result woke the
    // session for a turn nobody saw. An until-idle RunCommand stays for it.
    HeadlessFixture fixture;
    fixture.commands.Register(std::make_unique<SubmitsTurnCommand>());
    const auto gate = ScriptGatedDetached(fixture);
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    options.run_mode = v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());

    client::SessionClient::CommandOptions invocation;
    invocation.name = "ask";
    invocation.on_confirm = [](const v1::ConfirmationRequest&) { return std::string(); };
    int turns = 0;
    int turns_at_idle = -1;
    std::string text;
    const auto status = fixture.RunCommand(
        created.session_id, invocation,
        [&](const v1::ServerEvent& event) {
            if (event.has_stream_event() && event.stream_event().has_text_delta()) {
                text += event.stream_event().text_delta().text();
            }
            // The task ends after the first turn, so its result wakes a second.
            if (event.has_turn_completed() && ++turns == 1) OpenGate(gate);
            if (event.has_session_idle()) {
                turns_at_idle = turns;
                return false;
            }
            return true;
        },
        /*on_handle=*/nullptr, /*until_idle=*/true);

    CHECK(status.ok());
    CHECK(turns_at_idle == 2);  // the command's turn, then the one its result woke
    CHECK(text == "launched woken");
}

TEST_CASE("exit 2 says why on stderr in text mode", "[headless][exit_code]") {
    // A cut-off reply exited 2 with nothing said: it read as a clean run that
    // exited oddly. jsonl carries the stop reason in band and prints nothing.
    HeadlessFixture fixture;
    fixture.Script(testing::TextResponse("cut off mid-", llm::StopReason::MaxTokens),
                   TextStream("cut off mid-", llm::StopReason::MaxTokens));
    fixture.Start();

    const auto run = RunClient(fixture, {"run", "write an essay"});
    CHECK(run.exit_code == 2);
    CHECK(run.out.find("cut off mid-") != std::string::npos);
    CHECK(run.err.find("stopped short: the reply was cut off at the output token limit") !=
          std::string::npos);
}

TEST_CASE("minimal run exits 74 when its output cannot be written", "[headless][exit_code]") {
    // A failed stdout write still exited 0: a script read success with the
    // answer lost. Text and jsonl alike, said on stderr.
    HeadlessFixture fixture;
    for (int run = 0; run < 3; ++run) {   // one step per run below
        fixture.Script(testing::TextResponse("the answer"),
                       TextStream("the answer", llm::StopReason::EndTurn));
    }
    fixture.Start();

    for (const std::vector<std::string>& mode :
         {std::vector<std::string>{"run", "hi"},
          std::vector<std::string>{"run", "hi", "--output-format", "jsonl"}}) {
        const auto run = RunClient(fixture, mode, 30s, {}, {}, {}, {}, false,
                                   /*unwritable_stdout=*/true);
        INFO(run.err);
        CHECK(run.exit_code == 74);
        CHECK(run.err.find("minimal: the output was lost: writing to stdout failed") !=
              std::string::npos);
    }
    // The same run with a stdout that takes it exits 0.
    CHECK(RunClient(fixture, {"run", "hi"}).exit_code == 0);
}

TEST_CASE("minimal --workdir runs the session in that directory", "[headless][workdir]") {
    // For a caller that cannot cd first (an agent's tool call): the session's
    // project root is the --workdir, relative to where minimal was started.
    HeadlessFixture fixture;
    fixture.Script(testing::TextResponse("hello"), TextStream("hello", llm::StopReason::EndTurn));
    fixture.Start();
    const auto task = fixture.dir / "task";
    std::filesystem::create_directories(task);

    const auto run = RunClient(fixture, {"--workdir", "../task", "run", "hi"});

    CHECK(run.exit_code == 0);
    const std::string session_id = SessionIdFrom(run);
    REQUIRE_FALSE(session_id.empty());
    const auto stored = fixture.db->GetSession(session_id);
    REQUIRE(stored.has_value());
    CHECK(std::filesystem::weakly_canonical(stored->project_root) ==
          std::filesystem::weakly_canonical(task));
}

TEST_CASE("minimal --workdir that cannot be entered is a usage error", "[headless][workdir]") {
    HeadlessFixture fixture;
    fixture.Start();

    const auto run = RunClient(fixture, {"--workdir", "no/such/dir", "run", "hi"});

    CHECK(run.exit_code == 64);
    CHECK(run.err.find("--workdir no/such/dir") != std::string::npos);
    CHECK(fixture.provider_attempts->load() == 0);
}

TEST_CASE("minimal --prompt-file sends the file's content as the prompt, verbatim",
          "[headless][prompt_file]") {
    // What the shell would mangle or a command-line checker refuse -- quotes,
    // `$`, ` -f`, a leading '/' (a command, as a run's prompt) -- reaches the session
    // as written.
    HeadlessFixture fixture;
    // One reply per run; each session's provider starts from this snapshot.
    for (int run = 0; run < 3; ++run) {
        fixture.Script(testing::TextResponse("hello"),
                       TextStream("hello", llm::StopReason::EndTurn));
    }
    fixture.Start();
    const std::string brief = "/not-a-command\n{\"intent\": \"read '$HOME' -f -L\"}\n";
    fixture.Write("work/briefs/task.md", brief);
    const auto first_prompt = [&](const std::string& session_id, std::size_t index) {
        const auto loaded = fixture.db->LoadMessages(session_id);
        REQUIRE(loaded.size() > index);
        return std::get<llm::TextBlock>(loaded[index].message.content.front()).text;
    };

    const auto run = RunClient(fixture, {"run", "--prompt-file", "briefs/task.md",
                                         "--output-format", "jsonl"});
    CHECK(run.exit_code == 0);
    const auto first_line = nlohmann::json::parse(run.out.substr(0, run.out.find('\n')));
    const std::string session_id = first_line.value("session_id", "");
    REQUIRE_FALSE(session_id.empty());
    CHECK(first_prompt(session_id, 0) == brief);

    SECTION("a resumed session's next prompt") {
        fixture.Write("work/briefs/next.md", "and again?");
        const auto resumed =
            RunClient(fixture, {"run", "--resume", session_id, "--prompt-file", "briefs/next.md"});
        CHECK(resumed.exit_code == 0);
        CHECK(SessionIdFrom(resumed) == session_id);
        CHECK(first_prompt(session_id, 2) == "and again?");
    }
    SECTION("relative to where minimal started, not --workdir") {
        std::filesystem::create_directories(fixture.dir / "task");
        const auto moved =
            RunClient(fixture, {"run", "--workdir", "../task", "--prompt-file", "briefs/task.md"});
        CHECK(moved.exit_code == 0);
        const std::string moved_id = SessionIdFrom(moved);
        REQUIRE_FALSE(moved_id.empty());
        CHECK(first_prompt(moved_id, 0) == brief);
    }
}

TEST_CASE("a --prompt-file that cannot be the prompt is a usage error, before any turn",
          "[headless][prompt_file]") {
    HeadlessFixture fixture;
    fixture.Start();
    fixture.Write("work/blank.md", " \n\t\n");
    fixture.Write("work/huge.md", std::string(client::kMaxHeadlessPromptBytes + 1, 'x'));
    std::filesystem::create_directories(fixture.dir / "work" / "a-dir");

    const auto usage_error = [&](const std::vector<std::string>& args,
                                 const std::string& message) {
        INFO(args.back());
        const auto run = RunClient(fixture, args);
        CHECK(run.exit_code == 64);
        CHECK(run.err.find(message) != std::string::npos);
    };
    usage_error({"run", "--prompt-file", "missing.md"}, "missing.md: No such file or directory");
    usage_error({"run", "--prompt-file", "a-dir"}, "a-dir: is a directory");
    usage_error({"run", "--prompt-file", "blank.md"}, "blank.md: the file is empty");
    usage_error({"run", "--prompt-file", "huge.md"}, "huge.md: the prompt is larger than 8 MiB");
    usage_error({"run", "--prompt-file", "blank.md", "hi"}, "cannot be combined with a prompt");
    usage_error({"run", "hi", "--prompt-file", "blank.md"}, "cannot be combined with a prompt");
    // Root reads a mode-000 file anyway.
    if (geteuid() != 0) {
        fixture.Write("work/locked.md", "secret");
        std::filesystem::permissions(fixture.dir / "work" / "locked.md",
                                     std::filesystem::perms::none);
        usage_error({"run", "--prompt-file", "locked.md"}, "locked.md: Permission denied");
    }
    CHECK(fixture.provider_attempts->load() == 0);
    CHECK(fixture.db->ListSessions(session::ListSessionsFilter{}).empty());
}

TEST_CASE("the binary's mode line: run's help, refusals that name the mode, the old flag gone",
          "[headless][run]") {
    HeadlessFixture fixture;
    fixture.Start();
    // Run's help is run's: its flags and exit codes, on stdout, exit 0.
    const auto help = RunClient(fixture, {"run", "--help"});
    CHECK(help.exit_code == 0);
    CHECK(help.out.find("usage: minimal run") != std::string::npos);
    CHECK(help.out.find("--max-steps N") != std::string::npos);
    CHECK(help.out.find("Exit codes") != std::string::npos);
    // A run-only flag on the TUI's line: refused before any terminal or
    // server is touched, naming where it belongs, the overview after it.
    const auto tui = RunClient(fixture, {"--max-steps", "3"});
    CHECK(tui.exit_code == 64);
    CHECK(tui.err.find("--max-steps belongs to `minimal run`") != std::string::npos);
    CHECK(tui.err.find("usage: minimal [--resume SESSION_ID]") != std::string::npos);
    // The old prompt flag is an unknown flag like any other.
    const auto old = RunClient(fixture, {"-p", "hi"});
    CHECK(old.exit_code == 64);
    CHECK(old.err.find("unexpected argument: -p") != std::string::npos);
    // A run's own usage error prints run's usage.
    const auto two = RunClient(fixture, {"run", "fix", "the", "parser"});
    CHECK(two.exit_code == 64);
    CHECK(two.err.find("one prompt") != std::string::npos);
    CHECK(two.err.find("usage: minimal run") != std::string::npos);
    CHECK(fixture.provider_attempts->load() == 0);
}

TEST_CASE("stdin (minimal run -) and --prompt-file read the same prompt the same way",
          "[headless][prompt_file]") {
    HeadlessFixture fixture;
    // One reply per run.
    for (int run = 0; run < 2; ++run) {
        fixture.Script(testing::TextResponse("ok"), TextStream("ok", llm::StopReason::EndTurn));
    }
    fixture.Start();
    const auto first_prompt = [&](const ClientRun& run) {
        const std::string session_id = SessionIdFrom(run);
        REQUIRE_FALSE(session_id.empty());
        const auto loaded = fixture.db->LoadMessages(session_id);
        REQUIRE_FALSE(loaded.empty());
        return std::get<llm::TextBlock>(loaded[0].message.content.front()).text;
    };
    // Invalid UTF-8 is repaired on either source (the server would reject
    // it), and a prompt of exactly the cap is not refused.
    const std::string broken = "caf\xff /not-a-command";
    const std::string repaired = common::ScrubUtf8(broken);
    REQUIRE(repaired != broken);
    fixture.Write("work/broken.md", broken);
    std::string at_cap(client::kMaxHeadlessPromptBytes, 'x');
    fixture.Write("work/at-cap.md", at_cap);

    SECTION("stdin") {
        const auto piped = RunClient(fixture, {"run", "-"}, 30s, {}, fixture.dir / "work/broken.md");
        CHECK(piped.exit_code == 0);
        CHECK(first_prompt(piped) == repaired);
        const auto full = RunClient(fixture, {"run", "-"}, 60s, {}, fixture.dir / "work/at-cap.md");
        CHECK(full.exit_code == 0);
        CHECK(first_prompt(full).size() == at_cap.size());
    }
    SECTION("a file") {
        const auto read = RunClient(fixture, {"run", "--prompt-file", "broken.md"});
        CHECK(read.exit_code == 0);
        CHECK(first_prompt(read) == repaired);
        const auto full = RunClient(fixture, {"run", "--prompt-file", "at-cap.md"}, 60s);
        CHECK(full.exit_code == 0);
        CHECK(first_prompt(full).size() == at_cap.size());
    }
}

TEST_CASE("a stdin prompt (minimal run -) that is empty or oversized is refused before any turn",
          "[headless][prompt_file]") {
    HeadlessFixture fixture;
    fixture.Start();
    fixture.Write("work/blank.md", " \n");
    fixture.Write("work/huge.md", std::string(client::kMaxHeadlessPromptBytes + 1, 'x'));

    const auto empty = RunClient(fixture, {"run", "-"});
    CHECK(empty.exit_code == 64);
    CHECK(empty.err.find("minimal run -: stdin was empty") != std::string::npos);
    const auto blank = RunClient(fixture, {"run", "-"}, 30s, {}, fixture.dir / "work/blank.md");
    CHECK(blank.exit_code == 64);
    CHECK(blank.err.find("minimal run -: stdin was empty") != std::string::npos);
    const auto huge = RunClient(fixture, {"run", "-"}, 30s, {}, fixture.dir / "work/huge.md");
    CHECK(huge.exit_code == 64);
    CHECK(huge.err.find("minimal run -: the prompt is larger than 8 MiB") != std::string::npos);
    CHECK(fixture.provider_attempts->load() == 0);
}

TEST_CASE("a node's input gate judges a --prompt-file brief as raw JSON",
          "[headless][prompt_file][node]") {
    HeadlessFixture fixture;
    fixture.turn_gates = std::make_unique<agent::TurnGateRegistry>(common::DefaultLogger());
    fixture.turn_gates->SetAttribution("node");
    fixture.turn_gates->Register(node::MakeInputGate());
    fixture.turn_gates->ClearAttribution();
    fixture.preset_extensions.SetAttribution("node");
    fixture.preset_extensions.SetStateBinder(
        node::MakeNodeBinder(std::make_shared<common::SchemaCache>()));
    fixture.preset_extensions.ClearAttribution();
    fixture.Write("agents/main.md",
                  "---\nname: main\nmodel: main/test-model\nplugins:\n"
                  "  node: {enabled_tools: [submit_result, report_failure], "
                  "options: {input_schema: {type: object, required: [text], "
                  "properties: {text: {type: string}}}}}\n  tools-bash: {enabled_tools: [bash]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n"
                  "  subagents: {enabled_tools: [spawn_subagent]}\n"
                  "  test: {enabled_tools: [probe, gate]}\n---\nYou are a node.\n");
    fixture.Script(testing::TextResponse("ok"), TextStream("ok", llm::StopReason::EndTurn));
    fixture.Start();
    // JSON a command line could not carry unquoted, as a lead writes it.
    fixture.Write("work/good.json", R"({"text": "it's \"quoted\", $HOME -f"})");
    fixture.Write("work/bad.json", R"({"paths": ["src/a.cpp"]})");

    const auto good = RunClient(fixture, {"run", "--prompt-file", "good.json"});
    CHECK(good.exit_code == 0);
    CHECK(good.out.find("ok") != std::string::npos);

    const auto bad = RunClient(fixture, {"run", "--prompt-file", "bad.json"});
    CHECK(bad.exit_code == 65);
    CHECK(bad.err.find("input schema") != std::string::npos);
}

TEST_CASE("minimal run hands a node its input as the preset's input_template renders it",
          "[headless][node][input_template]") {
    HeadlessFixture fixture;
    fixture.turn_gates = std::make_unique<agent::TurnGateRegistry>(common::DefaultLogger());
    fixture.turn_gates->SetAttribution("node");
    fixture.turn_gates->Register(node::MakeInputGate());
    fixture.turn_gates->ClearAttribution();
    fixture.preset_extensions.SetAttribution("node");
    fixture.preset_extensions.SetStateBinder(
        node::MakeNodeBinder(std::make_shared<common::SchemaCache>()));
    fixture.preset_extensions.ClearAttribution();
    // The frontmatter as an operator writes it: a block scalar; `note` is
    // optional, and read only where it is given.
    fixture.Write("agents/main.md",
                  "---\nname: main\nmodel: main/test-model\nplugins:\n"
                  "  node:\n    enabled_tools: [submit_result, report_failure]\n"
                  "    options:\n"
                  "      input_schema:\n        type: object\n        required: [files]\n"
                  "        properties:\n          files: {type: array, items: {type: string}}\n"
                  "          note: {type: string}\n"
                  "      input_template: |\n"
                  "        Review these files:\n"
                  "        {% for f in input.files %}- {{ f }}\n"
                  "        {% endfor %}{{ input.note }}\n"
                  "---\nYou are a node.\n");
    fixture.Script(testing::TextResponse("ok"), TextStream("ok", llm::StopReason::EndTurn));
    fixture.Start();

    const auto good = RunClient(fixture, {"run", R"({"files": ["a.cpp", "b.cpp"], "note": "fast"})"});
    CAPTURE(good.err);
    CHECK(good.exit_code == 0);
    std::string sent;
    for (const auto& stored : fixture.db->LoadMessages(SessionIdFrom(good))) {
        if (stored.message.role != llm::Role::User) continue;
        sent = std::get<llm::TextBlock>(stored.message.content.at(0)).text;
        break;
    }
    CHECK(sent == "Review these files:\n- a.cpp\n- b.cpp\nfast\n");

    // The schema passes it; the template reads what it left out: an input
    // error (exit 65) that says where, before any provider call.
    const int attempts = fixture.provider_attempts->load();
    const auto missing = RunClient(fixture, {"run", R"({"files": ["a.cpp"]})"});
    CHECK(missing.exit_code == 65);
    CHECK(missing.err.find("does not render") != std::string::npos);
    CHECK(missing.err.find("3:") != std::string::npos);
    CHECK(fixture.provider_attempts->load() == attempts);
}

TEST_CASE("an untrusted directory's notice does not fail a minimal run",
          "[headless][trust]") {
    // The notice that project-local content is ignored is information: sent
    // as an error, it made every successful run in such a directory exit 3.
    std::optional<config::ProjectTrust> trust;
    HeadlessFixture fixture;
    // One scripted reply per run.
    fixture.Script(testing::TextResponse("hello"), TextStream("hello", llm::StopReason::EndTurn));
    fixture.Script(testing::TextResponse("hello"), TextStream("hello", llm::StopReason::EndTurn));
    fixture.Start();
    trust.emplace(fixture.dir / "trusted_projects.json", config::ProjectLocalMode::kTrusted);
    fixture.presets->SetProjectTrust(&*trust);
    std::filesystem::create_directories(fixture.dir / "work" / ".minimal" / "agents");
    std::ofstream(fixture.dir / "work" / ".minimal" / "agents" / "local.md")
        << "---\nname: local\n---\nA project agent.\n";

    const auto text = RunClient(fixture, {"run", "hi"});
    CHECK(text.exit_code == 0);
    CHECK(text.out.find("hello") != std::string::npos);
    CHECK(text.err.find("notice: project-local 1 agent") != std::string::npos);
    CHECK(text.err.find("error:") == std::string::npos);

    const auto jsonl = RunClient(fixture, {"run", "hi", "--output-format", "jsonl"});
    CHECK(jsonl.exit_code == 0);
    CHECK(jsonl.out.find(R"("type":"notice")") != std::string::npos);
    CHECK(jsonl.out.find(R"("type":"error")") == std::string::npos);
}

TEST_CASE("minimal run without detached work ends with its turn", "[headless][background]") {
    HeadlessFixture fixture;
    fixture.Script(testing::TextResponse("hello"), TextStream("hello", llm::StopReason::EndTurn));
    fixture.Start();

    const auto started = std::chrono::steady_clock::now();
    const auto run = RunClient(fixture, {"run", "hi"});
    CHECK(run.exit_code == 0);
    CHECK(run.out.find("hello") != std::string::npos);
    // No wait for the sweep: nothing could wake the session.
    CHECK(std::chrono::steady_clock::now() - started < config::kDefaultInitialAttachGuard / 2);
}

TEST_CASE("minimal run stays until the turn a detached result wakes is done",
          "[headless][background]") {
    HeadlessFixture fixture;
    ScriptDetached(fixture, "sleep 1; echo finished");
    fixture.Start();

    const auto run = RunClient(fixture, {"run", "run it in the background"});
    CHECK(run.exit_code == 0);
    CHECK(run.out.find("launched\n woken") != std::string::npos);
    CHECK(fixture.provider_attempts->load() == 3);
}

TEST_CASE("minimal run waits out a detached task whose result wakes nothing",
          "[headless][background]") {
    // background_wake off: the result is staged for a next turn that never
    // comes. The run still ends -- once the task has -- instead of hanging on
    // a wake turn, and makes no provider call for it.
    HeadlessFixture fixture;
    fixture.service_settings.background_wake = false;
    ScriptDetached(fixture, "sleep 1; echo finished");
    fixture.Start();

    const auto run = RunClient(fixture, {"run", "run it in the background"});
    CHECK(run.exit_code == 0);
    CHECK(run.out.find("launched") != std::string::npos);
    CHECK(run.out.find("woken") == std::string::npos);
    CHECK(fixture.provider_attempts->load() == 2);
    CHECK(fixture.background_tasks.CountRunning(SessionIdFrom(run)) == 0);
}

TEST_CASE("minimal run exits 3 when its turn fails", "[headless][failed_turn]") {
    HeadlessFixture fixture;
    fixture.ScriptError(llm::LlmError(llm::LlmErrorCategory::RequestError, "bad request", 400));
    fixture.Start();

    const auto run = RunClient(fixture, {"run", "hi"});
    CHECK(run.exit_code == 3);
    CHECK(run.err.find("error: bad request") != std::string::npos);
}

TEST_CASE("minimal run whose model is unavailable finishes on a fallback and exits 0",
          "[headless][fallback][exit_code]") {
    // The turn is served, so the run succeeded; the notice on stderr and the
    // turn's fallback_model in jsonl are how a script tells it was degraded.
    HeadlessFixture fixture;
    fixture.Write("providers.json",
                  nlohmann::json{{"providers",
                                  {{"main",
                                    {{"backend", "fake"},
                                     {"url", "http://localhost/v1"},
                                     {"models", {{"test-model", nlohmann::json::object()}}}}},
                                   // Its own entry: one instance serves an
                                   // entry's every model.
                                   {"backup",
                                    {{"backend", "fake"},
                                     {"url", "http://localhost:2/v1"},
                                     {"models", {{"spare", nlohmann::json::object()}}}}}}}}
                      .dump());
    fixture.Write("settings.json", nlohmann::json{{"default_agent_preset", "main"},
                                                  {"default_model", "main/test-model"}}
                                       .dump());
    fixture.ScriptError(
        llm::LlmError(llm::LlmErrorCategory::ModelUnavailable, "no such model", 404));
    fixture.ScriptError(
        llm::LlmError(llm::LlmErrorCategory::ModelUnavailable, "no such model", 404));
    fixture.ScriptError(
        llm::LlmError(llm::LlmErrorCategory::ModelUnavailable, "no such model", 404));
    fixture.model_steps["spare"].push_back(
        {testing::TextResponse("from the spare"),
         TextStream("from the spare", llm::StopReason::EndTurn), std::nullopt});
    fixture.model_steps["spare"].push_back(
        {testing::TextResponse("again"), TextStream("again", llm::StopReason::EndTurn),
         std::nullopt});
    fixture.Start();

    // No list: the turn fails on its model's error.
    const auto none = RunClient(fixture, {"run", "hi"});
    CHECK(none.exit_code == 3);
    CHECK(none.err.find("error: no such model") != std::string::npos);

    // /config's live edit (main.cpp's settings slot): the next turn falls back.
    fixture.presets->SetFallbackModels({"backup/spare"});
    const auto text = RunClient(fixture, {"run", "hi"});
    CHECK(text.exit_code == 0);
    CHECK(text.out.find("from the spare") != std::string::npos);
    CHECK(text.err.find("notice: model main/test-model unavailable") != std::string::npos);
    CHECK(text.err.find("this turn continues on backup/spare") != std::string::npos);
    CHECK(text.err.find("error:") == std::string::npos);

    const auto jsonl = RunClient(fixture, {"run", "hi", "--output-format", "jsonl"});
    CHECK(jsonl.exit_code == 0);
    CHECK(jsonl.out.find(R"("to_model":"backup/spare")") != std::string::npos);
    CHECK(jsonl.out.find(R"("fallback_model":"backup/spare")") != std::string::npos);
}

TEST_CASE("minimal run whose wake turn fails and then recovers exits 0 with the answer",
          "[headless][background][failed_turn]") {
    // The reported bug, end to end: the turn answering a detached task's
    // result failed, so the session settled with the result unread and the
    // run exited 3. Now the failed turn wakes another, which answers -- and a
    // run whose last turn succeeded is a run that succeeded.
    HeadlessFixture fixture;
    fixture.loop_config.max_retries = 0;
    fixture.tools.Register(tools_bash::MakeBashTool(tools_bash::BashSettings{},
                                                    fixture.bash_store, fixture.background_tasks));
    fixture.permission_models.RegisterSpec(tools::PermissionSpec{
        .tools = {{"bash", tools::PermissionMode::AlwaysAllow, tools::PatternSubjectKind::kCommand}}});
    fixture.Script(testing::ToolUseResponse("call-1", "bash",
                                            {{"command", "sleep 1; echo finished"}, {"detach", true}}),
                   {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                    llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}});
    fixture.Script(testing::TextResponse("launched"),
                   TextStream("launched", llm::StopReason::EndTurn));
    fixture.ScriptError(llm::LlmError(llm::LlmErrorCategory::ServerError, "overloaded", 529));
    fixture.Script(testing::TextResponse(" woken"), TextStream(" woken", llm::StopReason::EndTurn));
    fixture.attach_guard = 1s;
    fixture.Start();

    const auto run = RunClient(fixture, {"run", "run it in the background"});
    CHECK(run.exit_code == 0);
    CHECK(run.out.find("launched\n woken") != std::string::npos);
    CHECK(run.err.find("error: overloaded") != std::string::npos);  // still reported
    CHECK(fixture.provider_attempts->load() == 4);
}

namespace {

// A turn whose one round detaches a command and submits a structured result,
// ending the turn; the command's result then wakes the session, and the wake
// turn fails `failures` times before (if any steps remain) answering.
void ScriptResultThenFailingWake(HeadlessFixture& fixture, int failures) {
    fixture.loop_config.max_retries = 0;
    fixture.tools.Register(tools_bash::MakeBashTool(tools_bash::BashSettings{},
                                                    fixture.bash_store, fixture.background_tasks));
    auto submit = std::make_unique<testing::FakeTool>("submit_result", "submitted");
    submit->set_turn_result({{"ok", true}});
    fixture.tools.Register(std::move(submit));
    fixture.permission_models.RegisterSpec(tools::PermissionSpec{
        .tools = {{"bash", tools::PermissionMode::AlwaysAllow, tools::PatternSubjectKind::kCommand},
                  {"submit_result", tools::PermissionMode::AlwaysAllow}}});
    llm::ChatResponse round = testing::ToolUseResponse(
        "call-1", "bash", {{"command", "sleep 1; echo finished"}, {"detach", true}});
    round.content.push_back(llm::ToolUseBlock{"call-2", "submit_result", {{"ok", true}}});
    fixture.Script(round, {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                           llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}});
    for (int i = 0; i < failures; ++i) {
        fixture.ScriptError(llm::LlmError(llm::LlmErrorCategory::Transport, "connection reset"));
    }
    fixture.Script(testing::TextResponse("noted"), TextStream("noted", llm::StopReason::EndTurn));
    fixture.attach_guard = 1s;
}

}  // namespace

TEST_CASE("minimal run --output-format result: a failed then recovered wake keeps exit 0",
          "[headless][background][failed_turn]") {
    HeadlessFixture fixture;
    ScriptResultThenFailingWake(fixture, 1);
    fixture.Start();

    const auto run = RunClient(fixture, {"run", "go", "--output-format", "result"});
    CHECK(run.exit_code == 0);
    CHECK(nlohmann::json::parse(run.out) == nlohmann::json{{"ok", true}});
    CHECK(fixture.provider_attempts->load() == 3);
}

TEST_CASE("minimal run --output-format result prints the result even when a later turn failed",
          "[headless][background][failed_turn]") {
    // Every rewake fails too: the run failed, exit 3 -- but the result it
    // produced first is still the output, not dropped behind the verdict.
    HeadlessFixture fixture;
    ScriptResultThenFailingWake(fixture, 1 + agent::kMaxFailedTurnRewakes);
    fixture.Start();

    const auto run = RunClient(fixture, {"run", "go", "--output-format", "result"});
    CHECK(run.exit_code == 3);
    CHECK(nlohmann::json::parse(run.out) == nlohmann::json{{"ok", true}});
    CHECK(fixture.provider_attempts->load() == 2 + agent::kMaxFailedTurnRewakes);
}

TEST_CASE("minimal run: a failure the wake turn then recovers from exits 0 with the result",
          "[headless][background][failed_turn]") {
    // `failure` was latched across turns: a run that stayed for detached
    // work and whose wake turn delivered the result still exited 7 for the
    // first turn's reported failure. The latest structured outcome wins.
    HeadlessFixture fixture;
    fixture.loop_config.max_retries = 0;
    fixture.tools.Register(tools_bash::MakeBashTool(tools_bash::BashSettings{},
                                                    fixture.bash_store, fixture.background_tasks));
    auto fail = std::make_unique<testing::FakeTool>("report_failure", "reported");
    fail->set_turn_failure("the build is still running");
    fixture.tools.Register(std::move(fail));
    auto submit = std::make_unique<testing::FakeTool>("submit_result", "submitted");
    submit->set_turn_result({{"ok", true}});
    fixture.tools.Register(std::move(submit));
    fixture.permission_models.RegisterSpec(tools::PermissionSpec{
        .tools = {{"bash", tools::PermissionMode::AlwaysAllow, tools::PatternSubjectKind::kCommand},
                  {"report_failure", tools::PermissionMode::AlwaysAllow},
                  {"submit_result", tools::PermissionMode::AlwaysAllow}}});
    const std::vector<llm::StreamEvent> tool_round = {
        llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
        llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}};
    llm::ChatResponse first = testing::ToolUseResponse(
        "call-1", "bash", {{"command", "sleep 1; echo finished"}, {"detach", true}});
    first.content.push_back(llm::ToolUseBlock{"call-2", "report_failure", nlohmann::json::object()});
    fixture.Script(first, tool_round);
    fixture.Script(testing::ToolUseResponse("call-3", "submit_result", {{"ok", true}}), tool_round);
    fixture.attach_guard = 1s;
    fixture.Start();

    const auto run = RunClient(fixture, {"run", "go", "--output-format", "result"});
    CHECK(run.exit_code == 0);
    CHECK(nlohmann::json::parse(run.out, nullptr, false) == nlohmann::json{{"ok", true}});
    CHECK(fixture.provider_attempts->load() == 2);
}

TEST_CASE("an interrupted minimal run --output-format result still prints its result",
          "[headless][background][interrupt]") {
    // The turn submitted its result and left detached work; a Ctrl-C while
    // the run waits on it exits cancelled -- but the result was produced,
    // and result mode prints it after any failure, an interrupt included.
    HeadlessFixture fixture;
    // One spec for both tools: specs are one per owner, so a second one
    // (UseBash registers its own) would be refused.
    fixture.tools.Register(tools_bash::MakeBashTool(tools_bash::BashSettings{},
                                                    fixture.bash_store, fixture.background_tasks));
    auto submit = std::make_unique<testing::FakeTool>("submit_result", "submitted");
    submit->set_turn_result({{"ok", true}});
    fixture.tools.Register(std::move(submit));
    fixture.permission_models.RegisterSpec(tools::PermissionSpec{
        .tools = {{"bash", tools::PermissionMode::AlwaysAllow, tools::PatternSubjectKind::kCommand},
                  {"submit_result", tools::PermissionMode::AlwaysAllow}}});
    llm::ChatResponse round = testing::ToolUseResponse(
        "call-1", "bash", {{"command", "sleep 60"}, {"detach", true}});
    round.content.push_back(llm::ToolUseBlock{"call-2", "submit_result", {{"ok", true}}});
    fixture.Script(round, {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                           llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}});
    fixture.attach_guard = 1s;
    fixture.Start();

    const auto run = RunClient(fixture, {"run", "go", "--output-format", "result"}, 60s,
                               [&fixture](pid_t pid, const std::filesystem::path&) {
                                   REQUIRE(WaitForFirstTurnDone(fixture));
                                   kill(pid, SIGINT);
                               });
    CHECK(run.exit_code == 4);
    CHECK(nlohmann::json::parse(run.out, nullptr, false) == nlohmann::json{{"ok", true}});
}

TEST_CASE("a minimal run interrupted before it read its turn's start still prints its result",
          "[headless][background][interrupt]") {
    // A Ctrl-C waited for the turn to report its end only once the client
    // had read its TurnStartedEvent. One ahead of that read ended the
    // session at once, and the TurnCompletedEvent carrying the result --
    // produced server-side already -- went unread: exit 4, empty stdout.
    // The relay holds the server's bytes back from the chat turn on, so the
    // signal lands with nothing of the turn read, whatever the scheduling.
    HeadlessFixture fixture;
    fixture.tools.Register(tools_bash::MakeBashTool(tools_bash::BashSettings{},
                                                    fixture.bash_store, fixture.background_tasks));
    auto submit = std::make_unique<testing::FakeTool>("submit_result", "submitted");
    submit->set_turn_result({{"ok", true}});
    fixture.tools.Register(std::move(submit));
    fixture.permission_models.RegisterSpec(tools::PermissionSpec{
        .tools = {{"bash", tools::PermissionMode::AlwaysAllow, tools::PatternSubjectKind::kCommand},
                  {"submit_result", tools::PermissionMode::AlwaysAllow}}});
    llm::ChatResponse round = testing::ToolUseResponse(
        "call-1", "bash", {{"command", "sleep 60"}, {"detach", true}});
    round.content.push_back(llm::ToolUseBlock{"call-2", "submit_result", {{"ok", true}}});
    fixture.Script(round, {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                           llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}});
    fixture.attach_guard = 1s;
    fixture.Start();
    HoldingRelay relay(fixture.socket, fixture.dir / "relay.sock", "hold-this-turn");
    fixture.socket = relay.path();   // what RunClient passes as --server

    const auto run = RunClient(
        fixture, {"run", "hold-this-turn", "--output-format", "result"}, 60s,
        [&fixture, &relay](pid_t pid, const std::filesystem::path&) {
            // The result exists server-side; the client has read none of it.
            REQUIRE(WaitForFirstTurnDone(fixture));
            REQUIRE(relay.held());
            const std::size_t before = relay.client_bytes_since_hold();
            kill(pid, SIGINT);
            // The client acted on the signal (its cancel is on the wire)
            // before any of the turn's events could reach it.
            REQUIRE(testing::WaitForDeadline(
                30s, [&] { return relay.client_bytes_since_hold() > before; }, 5ms));
            relay.Release();
        });
    CHECK(run.exit_code == 4);
    CHECK(nlohmann::json::parse(run.out, nullptr, false) == nlohmann::json{{"ok", true}});
}

TEST_CASE("an interrupted minimal run ends its session and exits cancelled",
          "[headless][background]") {
    // Ctrl-C while the run waits on detached work: the session is terminated
    // (not merely detached), so the task dies with it, and the exit is 4.
    HeadlessFixture fixture;
    ScriptDetached(fixture, "sleep 60");
    fixture.Start();

    const auto started = std::chrono::steady_clock::now();
    // The SIGINT lands once the turn is over and the run is waiting on its
    // detached work -- the scenario named above -- not on the turn's text,
    // which arrives while the turn may still be running.
    const auto run = RunClient(fixture, {"run", "run it in the background"}, 60s,
                               [&fixture](pid_t pid, const std::filesystem::path& out) {
                                   REQUIRE(WaitForOutput(out, "launched", 30s));
                                   REQUIRE(WaitForFirstTurnDone(fixture));
                                   kill(pid, SIGINT);
                               });
    CHECK(run.exit_code == 4);
    CHECK(std::chrono::steady_clock::now() - started < 50s);  // the task sleeps 60s
    CHECK(fixture.sessions->size() == 0);
    const std::string session_id = SessionIdFrom(run);
    REQUIRE_FALSE(session_id.empty());
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (fixture.background_tasks.CountRunning(session_id) > 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(20ms);
    }
    CHECK(fixture.background_tasks.CountRunning(session_id) == 0);
}

TEST_CASE("an interrupted jsonl run still reports how its turn ended",
          "[headless][background]") {
    // Ctrl-C sent Cancel and Terminate back to back. Terminate half-closes
    // the stream and nothing after it is delivered, so the cancelled turn's
    // TurnCompletedEvent never made the jsonl stream. The run now lets the
    // turn report its end before terminating.
    HeadlessFixture fixture;
    fixture.tools.Register(tools_bash::MakeBashTool(tools_bash::BashSettings{},
                                                    fixture.bash_store, fixture.background_tasks));
    fixture.permission_models.RegisterSpec(tools::PermissionSpec{
        .tools = {{"bash", tools::PermissionMode::AlwaysAllow, tools::PatternSubjectKind::kCommand}}});
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "sleep 60"}}),
                   {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                    llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}});
    fixture.Script(testing::TextResponse("never"), TextStream("never", llm::StopReason::EndTurn));
    fixture.Start();

    const auto run = RunClient(fixture, {"run", "go", "--output-format", "jsonl"}, 60s,
                               [](pid_t pid, const std::filesystem::path& out) {
                                   REQUIRE(WaitForOutput(out, "\"tool_execution\"", 30s));
                                   kill(pid, SIGINT);
                               });
    CHECK(run.exit_code == 4);
    bool completed = false;
    std::istringstream lines(run.out);
    for (std::string line; std::getline(lines, line);) {
        const auto event = nlohmann::json::parse(line, nullptr, false);
        if (event.is_object() && event.value("type", "") == "turn_completed") completed = true;
    }
    CHECK(completed);
    CHECK(fixture.sessions->size() == 0);   // still terminated, not merely detached
}

TEST_CASE("an interrupted minimal run /command ends its session and exits cancelled",
          "[headless][background][command]") {
    // The command path ran without the cancel wiring: Ctrl-C killed the
    // client and left the session, and the work its turn started, running.
    HeadlessFixture fixture;
    fixture.commands.Register(std::make_unique<SubmitsTurnCommand>());
    ScriptDetached(fixture, "sleep 60");
    fixture.Start();

    const auto started = std::chrono::steady_clock::now();
    // The SIGINT lands once the turn is over and the run is waiting on its
    // detached work -- the scenario named above -- not on the turn's text,
    // which arrives while the turn may still be running.
    const auto run = RunClient(fixture, {"run", "/ask"}, 60s,
                               [&fixture](pid_t pid, const std::filesystem::path& out) {
                                   REQUIRE(WaitForOutput(out, "launched", 30s));
                                   REQUIRE(WaitForFirstTurnDone(fixture));
                                   kill(pid, SIGINT);
                               });
    CHECK(run.exit_code == 4);
    CHECK(std::chrono::steady_clock::now() - started < 50s);  // the task sleeps 60s
    CHECK(fixture.sessions->size() == 0);
    const std::string session_id = SessionIdFrom(run);
    REQUIRE_FALSE(session_id.empty());
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (fixture.background_tasks.CountRunning(session_id) > 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(20ms);
    }
    CHECK(fixture.background_tasks.CountRunning(session_id) == 0);
}

TEST_CASE("minimal run /sessionless-command honours --output-format", "[headless][command]") {
    // The sessionless fast path printed the command's prose to stdout in
    // every format: a jsonl consumer's stream was unparseable from its first
    // byte, and result mode wrote prose where only the result belongs.
    HeadlessFixture fixture;
    fixture.commands.Register(std::make_unique<PongCommand>());
    fixture.Start();

    const auto text = RunClient(fixture, {"run", "/pong"});
    CHECK(text.exit_code == 0);
    CHECK(text.out == "pong\nsecond line\n");

    const auto jsonl = RunClient(fixture, {"run", "/pong", "--output-format", "jsonl"});
    CHECK(jsonl.exit_code == 0);
    std::istringstream lines(jsonl.out);
    std::string line;
    int count = 0;
    while (std::getline(lines, line)) {
        const auto parsed = nlohmann::json::parse(line, nullptr, /*allow_exceptions=*/false);
        REQUIRE_FALSE(parsed.is_discarded());
        CHECK(parsed.value("type", "") == "command_result");
        ++count;
    }
    CHECK(count == 1);

    const auto result = RunClient(fixture, {"run", "/pong", "--output-format", "result"});
    CHECK(result.exit_code == 0);
    CHECK(result.out.empty());
    CHECK(result.err.find("pong") != std::string::npos);

    CHECK(fixture.db->ListSessions(session::ListSessionsFilter{}).empty());   // no row minted
}

TEST_CASE("a declined /command exits 4, cancelled, on a session and sessionless",
          "[headless][command][exit_code]") {
    // A decline ran nothing, as an interrupt does: it read as exit 3, an
    // error, beside commands that failed. /trust-directory is the real
    // asker; headless answers its safe option ("Cancel"), as Escape does.
    std::optional<config::ProjectTrust> trust;
    HeadlessFixture fixture;
    for (auto& command : commands_core::MakeCoreCommands()) {
        if (command->Name() == "trust-directory") fixture.commands.Register(std::move(command));
    }
    fixture.commands.Register(std::make_unique<DeclinedCommand>());
    fixture.Start();
    trust.emplace(fixture.dir / "trusted_projects.json", config::ProjectLocalMode::kTrusted);
    fixture.presets->SetProjectTrust(&*trust);
    const auto root = config::ProjectTrust::RootFor(fixture.dir / "work");

    const auto declined = RunClient(fixture, {"run", "/trust-directory"});
    INFO(declined.err);
    CHECK(declined.exit_code == 4);
    CHECK(declined.err.find("nothing was trusted") != std::string::npos);
    CHECK(declined.out.empty());
    CHECK_FALSE(trust->IsTrusted(root));

    const auto jsonl =
        RunClient(fixture, {"run", "/trust-directory", "--output-format", "jsonl"});
    CHECK(jsonl.exit_code == 4);
    CHECK(jsonl.out.find(R"("type":"command_result")") != std::string::npos);

    const auto sessionless = RunClient(fixture, {"run", "/declined"});
    CHECK(sessionless.exit_code == 4);
    CHECK(sessionless.err.find("nothing was done") != std::string::npos);
    CHECK(fixture.db->ListSessions(session::ListSessionsFilter{}).empty());   // none kept

    // --dangerously-bypass says yes: the same command does what it asks.
    const auto confirmed = RunClient(fixture, {"run", "--dangerously-bypass", "/trust-directory"});
    CHECK(confirmed.exit_code == 0);
    CHECK(trust->IsTrusted(root));
}

TEST_CASE("a run that ends with nothing in its new session removes it",
          "[headless][command][node]") {
    // A prompt the input gate refused (exit 65) or an unknown /command
    // (exit 3) left a 0-message "(unnamed)" row in `sessions list` and the
    // picker. A run whose turn failed keeps its session: the prompt is in
    // it, to retry with --resume.
    HeadlessFixture fixture;
    fixture.turn_gates = std::make_unique<agent::TurnGateRegistry>(common::DefaultLogger());
    fixture.turn_gates->SetAttribution("node");
    fixture.turn_gates->Register(node::MakeInputGate());
    fixture.turn_gates->ClearAttribution();
    fixture.preset_extensions.SetAttribution("node");
    fixture.preset_extensions.SetStateBinder(
        node::MakeNodeBinder(std::make_shared<common::SchemaCache>()));
    fixture.preset_extensions.ClearAttribution();
    fixture.Write("agents/main.md",
                  "---\nname: main\nmodel: main/test-model\nplugins:\n"
                  "  node: {enabled_tools: [submit_result, report_failure], "
                  "options: {input_schema: {type: object, required: [text], "
                  "properties: {text: {type: string}}}}}\n  tools-bash: {enabled_tools: [bash]}\n"
                  "  tasks: {enabled_tools: [wait_tasks]}\n"
                  "  subagents: {enabled_tools: [spawn_subagent]}\n"
                  "  test: {enabled_tools: [probe, gate]}\n---\nYou are a node.\n");
    fixture.ScriptError(llm::LlmError(llm::LlmErrorCategory::RequestError, "bad request", 400));
    fixture.Start();
    const auto rows = [&] { return fixture.db->ListSessions(session::ListSessionsFilter{}); };

    const auto rejected = RunClient(fixture, {"run", R"({"paths": []})"});
    CHECK(rejected.exit_code == 65);
    CHECK(rejected.err.find("removed: nothing ran in it") != std::string::npos);
    CHECK(rows().empty());

    const auto unknown = RunClient(fixture, {"run", "/not-a-command", "--output-format", "jsonl"});
    CHECK(unknown.exit_code == 3);
    CHECK(rows().empty());

    const auto failed = RunClient(fixture, {"run", R"({"text": "go"})"});
    CHECK(failed.exit_code == 3);
    CHECK(failed.err.find("removed") == std::string::npos);
    const auto kept = rows();
    REQUIRE(kept.size() == 1);
    CHECK(kept.front().session_id == SessionIdFrom(failed));
}

TEST_CASE("minimal run --resume <id> /sessionless-command runs in the resumed session",
          "[headless][command][resume]") {
    // The fast path returned before CreateSession whatever --resume said: the
    // resume was dropped without a word.
    HeadlessFixture fixture;
    fixture.commands.Register(std::make_unique<PongCommand>());
    fixture.Start();
    const auto row = fixture.db->CreateSession("stored", (fixture.dir / "work").string(), "main");

    const auto run = RunClient(fixture, {"run", "--resume", row.session_id, "/pong"});
    CHECK(run.exit_code == 0);
    CHECK(run.out.find("pong") != std::string::npos);
    CHECK(SessionIdFrom(run) == row.session_id);
}

TEST_CASE("a node that detaches work waits for it inside its one turn", "[headless][background][wait]") {
    // The bug wait_tasks exists for: a preset whose turn ends only through a
    // tool call cannot end it to wait for a detached result, so it polled or
    // submitted early. Here it detaches a command, waits for it in-turn,
    // gets the output inline and submits -- ONE turn, three provider calls,
    // and no wake turn afterwards (background_wake is on: a result left
    // staged would have run a fourth call).
    //
    // The tasks plugin, declared before the fixture so it outlives the
    // observer registry holding its observer.
    tasks::TaskIndex index;
    tasks::TasksHub hub(index, 10ms, 1ms);
    tasks::TaskWaiters waiters;
    HeadlessFixture fixture;
    fixture.Write("agents/main.md",
                  "---\nname: main\nmodel: main/test-model\ntool_choice: final\nplugins:\n"
                  "  tools-bash: {enabled_tools: [bash]}\n  tasks: {enabled_tools: [wait_tasks]}\n"
                  "  node: {enabled_tools: [submit_result]}\n---\nYou are a node.\n");
    fixture.tools.Register(tools_bash::MakeBashTool(tools_bash::BashSettings{},
                                                    fixture.bash_store, fixture.background_tasks));
    fixture.tools.Register(tasks::MakeWaitTasksTool(index, waiters));
    auto submit = std::make_unique<testing::FakeTool>("submit_result", "submitted");
    submit->set_turn_result({{"ok", true}});
    fixture.tools.Register(std::move(submit));
    fixture.permission_models.RegisterSpec(tools::PermissionSpec{
        .tools = {{"bash", tools::PermissionMode::AlwaysAllow, tools::PatternSubjectKind::kCommand},
                  {"submit_result", tools::PermissionMode::AlwaysAllow}}});
    fixture.permission_models.SetAttribution("tasks");
    fixture.permission_models.RegisterSpec(tasks::MakePermissionSpec());
    fixture.permission_models.ClearAttribution();

    const std::vector<llm::StreamEvent> tool_round = {
        llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
        llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}};
    fixture.Script(testing::ToolUseResponse(
                       "call-1", "bash",
                       {{"command", "sleep 1; echo detached-output"}, {"detach", true}}),
                   tool_round);
    fixture.Script(testing::ToolUseResponse("call-2", "wait_tasks", {{"until", "all"}}),
                   tool_round);
    fixture.Script(testing::ToolUseResponse("call-3", "submit_result", {{"ok", true}}),
                   tool_round);
    fixture.attach_guard = 1s;
    fixture.Start();
    fixture.observers->Register(std::make_shared<tasks::TasksObserver>(index, hub, waiters));

    const auto run = RunClient(fixture, {"run", "go", "--output-format", "result"});
    CHECK(run.exit_code == 0);
    CHECK(nlohmann::json::parse(run.out) == nlohmann::json{{"ok", true}});
    // The run is over: nothing was left staged to wake the session.
    std::this_thread::sleep_for(300ms);
    CHECK(fixture.provider_attempts->load() == 3);

    const std::string session_id = SessionIdFrom(run);
    REQUIRE_FALSE(session_id.empty());
    CHECK(fixture.background_tasks.CountRunning(session_id) == 0);
    int turns = 0;
    bool inline_output = false, notification = false;
    const auto page = fixture.db->GetMessagesPage(session_id, std::nullopt, 100);
    for (const auto& stored : page.messages) {
        if (stored.message.role == llm::Role::Assistant) continue;
        for (const auto& content : stored.message.content) {
            if (const auto* result = std::get_if<llm::ToolResultBlock>(&content)) {
                for (const auto& part : result->content) {
                    const auto* text = std::get_if<llm::TextBlock>(&part);
                    if (result->tool_use_id == "call-2" && text != nullptr &&
                        text->text.find("detached-output") != std::string::npos) {
                        inline_output = true;
                    }
                }
            }
            if (const auto* text = std::get_if<llm::TextBlock>(&content)) {
                if (text->text == "go") ++turns;
                if (text->text.starts_with(common::kTaskResultTag)) notification = true;
            }
        }
    }
    CHECK(turns == 1);
    CHECK(inline_output);
    CHECK_FALSE(notification);
}

TEST_CASE("minimal run on a pipe prints a response retried mid-stream once",
          "[headless][retry]") {
    // The failed attempt streamed a fragment before the connection dropped;
    // the retry streams the whole response again. Printed live, stdout got
    // the fragment followed by the full answer.
    HeadlessFixture fixture;
    fixture.ScriptErrorAfter(
        llm::LlmError(llm::LlmErrorCategory::Transport, "connection reset"),
        {llm::StreamEvent{llm::MessageStartEvent{"m-0", "test-model"}},
         llm::StreamEvent{llm::TextDeltaEvent{0, "the answer i"}}});
    fixture.Script(testing::TextResponse("the answer is 42"),
                   TextStream("the answer is 42", llm::StopReason::EndTurn));
    fixture.Start();

    const auto run = RunClient(fixture, {"run", "hi"});

    CHECK(run.exit_code == 0);
    CHECK(run.out == "the answer is 42\n");
    CHECK(run.err.find("notice: model request failed (network): connection reset -- retry 1/")
          != std::string::npos);
}

TEST_CASE("minimal run jsonl announces a retry in band", "[headless][retry]") {
    HeadlessFixture fixture;
    fixture.ScriptError(llm::LlmError(llm::LlmErrorCategory::ServerError, "overloaded", 529));
    fixture.Script(testing::TextResponse("ok"), TextStream("ok", llm::StopReason::EndTurn));
    fixture.Start();

    const auto run = RunClient(fixture, {"run", "hi", "--output-format", "jsonl"});

    CHECK(run.exit_code == 0);
    bool saw_retry = false;
    std::istringstream lines(run.out);
    for (std::string line; std::getline(lines, line);) {
        const auto json = nlohmann::json::parse(line);
        if (json.at("type") != "notice" || !json.contains("retry")) continue;
        saw_retry = true;
        CHECK(json.at("retry").at("attempt") == 1);
        CHECK(json.at("retry").at("http_status") == 529);
        CHECK(json.at("retry").at("category") == "LLM_ERROR_CATEGORY_SERVER_ERROR");
    }
    CHECK(saw_retry);
}

// --- session management: launch links, groups, `minimal sessions|group` -----------

namespace {

// The project the CLI runs in, as its cwd resolves it (macOS: /private/var
// for /var): rows made directly must use the same form to be "this project".
std::string Work(const HeadlessFixture& fixture) {
    return std::filesystem::canonical(fixture.dir / "work").string();
}

void ScriptOk(HeadlessFixture& fixture, int turns = 1) {
    for (int i = 0; i < turns; ++i) {
        fixture.Script(testing::TextResponse("ok"), TextStream("ok", llm::StopReason::EndTurn));
    }
}

std::string MakeLauncher(HeadlessFixture& fixture) {
    client::SessionClient::CreateOptions options;
    options.project_root = Work(fixture);
    options.agent_preset = "main";
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());
    return created.session_id;
}

// The id of the second "[...]" line: "[group <ulid> <name>]".
std::pair<std::string, std::string> GroupLineFrom(const ClientRun& run) {
    const std::string marker = "[group ";
    const auto at = run.err.find(marker);
    if (at == std::string::npos) return {};
    const auto start = at + marker.size();
    const auto end = run.err.find(']', start);
    const std::string body = run.err.substr(start, end - start);
    const auto space = body.find(' ');
    return {body.substr(0, space), body.substr(space + 1)};
}

}  // namespace

TEST_CASE("a run given a session's MINIMAL_* environment links to it and joins its group",
          "[headless][sessions][e2e]") {
    HeadlessFixture fixture;
    ScriptOk(fixture, 6);
    fixture.Start();
    const std::string launcher = MakeLauncher(fixture);
    const std::string server = "MINIMAL_SERVER=" + fixture.socket.string();

    SECTION("the environment links the run; jsonl names the group") {
        session::NewGroup request;
        request.name = "review";
        request.project_root = Work(fixture);
        const auto group = fixture.db->CreateGroup(request);
        const auto run = RunClient(fixture, {"run", "go", "--output-format", "jsonl"}, 30s, {}, {},
                                   {server, "MINIMAL_SESSION_ID=" + launcher,
                                    "MINIMAL_GROUP_ID=" + group.group_id});
        REQUIRE(run.exit_code == 0);
        const auto first = nlohmann::json::parse(run.out.substr(0, run.out.find('\n')));
        CHECK(first["type"] == "session_created");
        CHECK(first["group_id"] == group.group_id);
        CHECK(first["group_name"] == "review");
        const auto row = fixture.db->GetSession(first["session_id"].get<std::string>());
        REQUIRE(row);
        CHECK(row->launched_by_session_id == std::optional<std::string>(launcher));
        CHECK(row->group_id == std::optional<std::string>(group.group_id));
        CHECK(row->retention_class == std::optional<std::string>("runs"));
        CHECK(row->origin == "headless");
    }
    SECTION("an explicit --group outranks MINIMAL_GROUP_ID; the link still comes from the env") {
        session::NewGroup request;
        request.name = "env-group";
        request.project_root = Work(fixture);
        const auto env_group = fixture.db->CreateGroup(request);
        const auto run = RunClient(fixture, {"run", "go", "--group", "new:explicit"}, 30s, {}, {},
                                   {server, "MINIMAL_SESSION_ID=" + launcher,
                                    "MINIMAL_GROUP_ID=" + env_group.group_id});
        REQUIRE(run.exit_code == 0);
        // The session line is unchanged; the group gets its own.
        const std::string id = SessionIdFrom(run);
        REQUIRE_FALSE(id.empty());
        const auto [group_id, group_name] = GroupLineFrom(run);
        CHECK(group_name == "explicit");
        const auto row = fixture.db->GetSession(id);
        CHECK(row->group_id == std::optional<std::string>(group_id));
        CHECK(row->launched_by_session_id == std::optional<std::string>(launcher));
    }
    SECTION("--parent outranks the env, --no-parent drops both variables") {
        const std::string other = MakeLauncher(fixture);
        auto run = RunClient(fixture, {"run", "go", "--parent", other}, 30s, {}, {},
                             {server, "MINIMAL_SESSION_ID=" + launcher});
        REQUIRE(run.exit_code == 0);
        CHECK(fixture.db->GetSession(SessionIdFrom(run))->launched_by_session_id ==
              std::optional<std::string>(other));
        session::NewGroup request;
        request.name = "env-group";
        request.project_root = Work(fixture);
        const auto env_group = fixture.db->CreateGroup(request);
        run = RunClient(fixture, {"run", "go", "--no-parent"}, 30s, {}, {},
                        {server, "MINIMAL_SESSION_ID=" + launcher,
                         "MINIMAL_GROUP_ID=" + env_group.group_id});
        REQUIRE(run.exit_code == 0);
        CHECK_FALSE(fixture.db->GetSession(SessionIdFrom(run))->launched_by_session_id);
        CHECK_FALSE(fixture.db->GetSession(SessionIdFrom(run))->group_id);
        CHECK(fixture.db->GetSession(SessionIdFrom(run))->retention_class ==
              std::optional<std::string>("default"));

        // A resume with --no-parent (a helper passing it on both paths) runs,
        // and keeps the link it was created with.
        const std::string linked = SessionIdFrom(
            RunClient(fixture, {"run", "go"}, 30s, {}, {}, {server, "MINIMAL_SESSION_ID=" + launcher}));
        REQUIRE_FALSE(linked.empty());
        run = RunClient(fixture, {"run", "--resume", linked, "more", "--no-parent"}, 30s, {}, {},
                        {server, "MINIMAL_SESSION_ID=" + other});
        CHECK(run.exit_code == 0);
        CHECK(fixture.db->GetSession(linked)->launched_by_session_id ==
              std::optional<std::string>(launcher));
    }
    SECTION("a link from another server or to an unknown session is dropped with a notice") {
        auto run = RunClient(fixture, {"run", "go"}, 30s, {}, {},
                             {"MINIMAL_SERVER=/elsewhere/server.sock",
                              "MINIMAL_SESSION_ID=" + launcher});
        REQUIRE(run.exit_code == 0);
        CHECK(run.err.find("another server") != std::string::npos);
        CHECK_FALSE(fixture.db->GetSession(SessionIdFrom(run))->launched_by_session_id);
        run = RunClient(fixture, {"run", "go"}, 30s, {}, {},
                        {server, "MINIMAL_SESSION_ID=01ZZZZZZZZZZZZZZZZZZZZZZZZ"});
        REQUIRE(run.exit_code == 0);
        CHECK(run.err.find("not linking this run") != std::string::npos);
        CHECK_FALSE(fixture.db->GetSession(SessionIdFrom(run))->launched_by_session_id);
        // An unknown group, the same: a notice, no membership.
        run = RunClient(fixture, {"run", "go"}, 30s, {}, {},
                        {server, "MINIMAL_GROUP_ID=01ZZZZZZZZZZZZZZZZZZZZZZZZ"});
        REQUIRE(run.exit_code == 0);
        CHECK(run.err.find("not joining group") != std::string::npos);
        CHECK_FALSE(fixture.db->GetSession(SessionIdFrom(run))->group_id);
    }
    SECTION("an unknown explicit --parent is a usage error") {
        const auto run = RunClient(fixture, {"run", "go", "--parent", "01ZZZZZZZZZZZZZZZZZZZZZZZZ"});
        CHECK(run.exit_code == 64);
    }
}

TEST_CASE("a resume with --group: its own group is a no-op, another is exit 64",
          "[headless][sessions][e2e]") {
    HeadlessFixture fixture;
    ScriptOk(fixture, 3);
    fixture.Start();
    auto run = RunClient(fixture, {"run", "plan", "--group", "new:review"});
    REQUIRE(run.exit_code == 0);
    const std::string id = SessionIdFrom(run);
    const auto [group_id, group_name] = GroupLineFrom(run);
    CHECK(group_name == "review");
    session::NewGroup request;
    request.name = "other";
    request.project_root = Work(fixture);
    const auto other = fixture.db->CreateGroup(request);

    run = RunClient(fixture, {"run", "--resume", id, "merge", "--group", other.group_id});
    CHECK(run.exit_code == 64);
    CHECK(run.err.find("one group") != std::string::npos);
    run = RunClient(fixture, {"run", "--resume", id, "merge", "--group", "review"});
    CHECK(run.exit_code == 0);
    CHECK(fixture.db->GetSession(id)->group_id == std::optional<std::string>(group_id));
}

TEST_CASE("`minimal group create|rename` print exactly '<ulid> <name>' or one JSON object",
          "[headless][groups][e2e]") {
    HeadlessFixture fixture;
    fixture.Start();
    const std::string work = Work(fixture);

    auto run = RunClient(fixture, {"--tool", "minimal-review"}, 30s, {}, {}, {}, {"group", "create"});
    REQUIRE(run.exit_code == 0);
    // One line, two fields, nothing else on stdout.
    REQUIRE(std::count(run.out.begin(), run.out.end(), '\n') == 1);
    const auto space = run.out.find(' ');
    const std::string id = run.out.substr(0, space);
    const std::string name = run.out.substr(space + 1, run.out.size() - space - 2);
    CHECK(id.size() == 26);
    CHECK(name.rfind("minimal-review-", 0) == 0);
    CHECK(name.find(' ') == std::string::npos);

    run = RunClient(fixture, {id, "review-feature", "--json"}, 30s, {}, {}, {},
                    {"group", "rename"});
    REQUIRE(run.exit_code == 0);
    REQUIRE(std::count(run.out.begin(), run.out.end(), '\n') == 1);
    const auto renamed = nlohmann::json::parse(run.out);
    CHECK(renamed.size() == 4);
    CHECK(renamed["title"] == "");
    CHECK(renamed["id"] == id);
    CHECK(renamed["name"] == "review-feature");
    CHECK(renamed["project"] == work);

    // A taken name: the notice on stderr, the identity alone on stdout.
    run = RunClient(fixture, {"--name", "review-feature", "--json"}, 30s, {}, {}, {},
                    {"group", "create"});
    REQUIRE(run.exit_code == 0);
    const auto collided = nlohmann::json::parse(run.out);
    CHECK(collided["name"].get<std::string>().rfind("review-feature-", 0) == 0);
    CHECK(run.err.find("taken") != std::string::npos);

    run = RunClient(fixture, {id, "--status", "partial", "--output", "report.md"}, 30s, {}, {}, {},
                    {"group", "finish"});
    REQUIRE(run.exit_code == 0);
    CHECK(fixture.db->GetGroup(id)->status == "partial");
    run = RunClient(fixture, {id, "--status", "done"}, 30s, {}, {}, {}, {"group", "finish"});
    CHECK(run.exit_code == 64);
    const auto groups_before = fixture.db->ListGroups(std::nullopt, true).size();
    run = RunClient(fixture, {"--retention", "forever"}, 30s, {}, {}, {}, {"group", "create"});
    CHECK(run.exit_code == 64);
    CHECK(fixture.db->ListGroups(std::nullopt, true).size() == groups_before);
}

TEST_CASE("`minimal group show` lists the group's members, not their subagents",
          "[headless][groups][e2e][regression]") {
    HeadlessFixture fixture;
    fixture.Start();
    session::NewGroup request;
    request.name = "review-main";
    request.project_root = Work(fixture);
    const auto group = fixture.db->CreateGroup(request);
    session::SessionLinks in_group;
    in_group.group_id = group.group_id;
    const auto member = fixture.db->CreateSession("member", Work(fixture), "main", std::nullopt,
                                                  in_group);
    auto child_links = minimal::testing::ChildOf(member.session_id);
    child_links.group_id = group.group_id;
    const auto child = fixture.db->CreateSession("child", Work(fixture), "main", std::nullopt,
                                                 child_links);

    auto run = RunClient(fixture, {"review-main", "--json"}, 30s, {}, {}, {}, {"group", "show"});
    REQUIRE(run.exit_code == 0);
    const auto shown = nlohmann::json::parse(run.out);
    REQUIRE(shown["sessions"].size() == 1);
    CHECK(shown["sessions"][0]["session_id"] == member.session_id);
    run = RunClient(fixture, {"review-main"}, 30s, {}, {}, {}, {"group", "show"});
    REQUIRE(run.exit_code == 0);
    CHECK(run.out.find(member.session_id) != std::string::npos);
    CHECK(run.out.find(child.session_id) == std::string::npos);
}

TEST_CASE("`minimal group title` sets what lists show; the name stays", "[headless][groups][e2e]") {
    HeadlessFixture fixture;
    fixture.Start();
    session::NewGroup request;
    request.name = "review-main";
    request.project_root = Work(fixture);
    const auto group = fixture.db->CreateGroup(request);

    // Untitled: lists show the name.
    auto run = RunClient(fixture, {"review-main"}, 30s, {}, {}, {}, {"group", "show"});
    REQUIRE(run.exit_code == 0);
    CHECK(run.out.find("review-main · 0 sessions") != std::string::npos);

    run = RunClient(fixture, {"review-main", "  Review of main  "}, 30s, {}, {}, {},
                    {"group", "title"});
    REQUIRE(run.exit_code == 0);
    CHECK(run.out.find("Review of main (review-main) · 0 sessions") != std::string::npos);
    auto stored = fixture.db->GetGroup(group.group_id);
    CHECK(stored->title == "Review of main");  // trimmed
    CHECK(stored->title_source == "explicit");
    CHECK(stored->name == "review-main");
    // The user's title is never replaced by a generated one.
    CHECK_FALSE(fixture.db->SetGroupTitleIfUntitled(group.group_id, "Generated"));

    run = RunClient(fixture, {"--json"}, 30s, {}, {}, {}, {"sessions", "list"});
    REQUIRE(run.exit_code == 0);
    const auto listed = nlohmann::json::parse(run.out);
    REQUIRE(listed["groups"].size() == 1);
    CHECK(listed["groups"][0]["title"] == "Review of main");
    CHECK(listed["groups"][0]["title_source"] == "explicit");
    CHECK(listed["groups"][0]["name"] == "review-main");

    // A rename moves the name only.
    run = RunClient(fixture, {"review-main", "review-2"}, 30s, {}, {}, {}, {"group", "rename"});
    REQUIRE(run.exit_code == 0);
    CHECK(fixture.db->GetGroup(group.group_id)->title == "Review of main");

    // A title is one line, and bounded.
    run = RunClient(fixture, {"review-2", "two\nlines"}, 30s, {}, {}, {}, {"group", "title"});
    CHECK(run.exit_code == 64);
    run = RunClient(fixture, {"review-2", std::string(200, 'x')}, 30s, {}, {}, {},
                    {"group", "title"});
    CHECK(run.exit_code == 64);
    CHECK(fixture.db->GetGroup(group.group_id)->title == "Review of main");
    // "" clears it.
    run = RunClient(fixture, {"review-2", ""}, 30s, {}, {}, {}, {"group", "title"});
    REQUIRE(run.exit_code == 0);
    CHECK(fixture.db->GetGroup(group.group_id)->title.empty());
    CHECK(run.out.find("review-2 · 0 sessions") != std::string::npos);
    run = RunClient(fixture, {"review-2"}, 30s, {}, {}, {}, {"group", "title"});
    CHECK(run.exit_code == 64);  // usage: no title given
}

TEST_CASE("`minimal group create --title` titles the group as the user's, from the start",
          "[headless][groups][e2e]") {
    HeadlessFixture fixture;
    fixture.Start();

    // The plain line stays exactly "<ulid> <name>": the title is not in it.
    auto run = RunClient(fixture, {"--name", "review-main", "--title", "  Review of main  ",
                                   "--key", "k1"},
                         30s, {}, {}, {}, {"group", "create"});
    REQUIRE(run.exit_code == 0);
    REQUIRE(std::count(run.out.begin(), run.out.end(), '\n') == 1);
    const std::string id = run.out.substr(0, run.out.find(' '));
    CHECK(run.out == id + " review-main\n");
    auto stored = fixture.db->GetGroup(id);
    REQUIRE(stored);
    CHECK(stored->title == "Review of main");
    CHECK(stored->title_source == "explicit");
    // A generated title never replaces it.
    CHECK_FALSE(fixture.db->SetGroupTitleIfUntitled(id, "Generated"));

    // The same key: the group as it was, its title kept, and said so.
    run = RunClient(fixture, {"--title", "Something else", "--key", "k1", "--json"}, 30s, {}, {},
                    {}, {"group", "create"});
    REQUIRE(run.exit_code == 0);
    const auto again = nlohmann::json::parse(run.out);
    CHECK(again["id"] == id);
    CHECK(again["title"] == "Review of main");
    CHECK(run.err.find("keeps its title 'Review of main'") != std::string::npos);
    CHECK(fixture.db->GetGroup(id)->title == "Review of main");
    // The same title, or none asked for: nothing to say about it.
    run = RunClient(fixture, {"--title", "Review of main", "--key", "k1"}, 30s, {}, {}, {},
                    {"group", "create"});
    REQUIRE(run.exit_code == 0);
    CHECK(run.err.find("title") == std::string::npos);
    run = RunClient(fixture, {"--key", "k1"}, 30s, {}, {}, {}, {"group", "create"});
    REQUIRE(run.exit_code == 0);
    CHECK(run.err.find("title") == std::string::npos);

    // No --title: untitled, and --json says so.
    run = RunClient(fixture, {"--name", "plain", "--json"}, 30s, {}, {}, {}, {"group", "create"});
    REQUIRE(run.exit_code == 0);
    const auto plain = nlohmann::json::parse(run.out);
    CHECK(plain["title"] == "");
    CHECK(fixture.db->GetGroup(plain["id"].get<std::string>())->title_source.empty());

    // --title "": the user chose none, and a generated one does not replace
    // that either.
    run = RunClient(fixture, {"--name", "none", "--title", "", "--json"}, 30s, {}, {}, {},
                    {"group", "create"});
    REQUIRE(run.exit_code == 0);
    const auto none_id = nlohmann::json::parse(run.out)["id"].get<std::string>();
    CHECK(fixture.db->GetGroup(none_id)->title.empty());
    CHECK(fixture.db->GetGroup(none_id)->title_source == "explicit");
    CHECK_FALSE(fixture.db->SetGroupTitleIfUntitled(none_id, "Generated"));
}

TEST_CASE("auto-naming leaves a title given at create alone", "[headless][auto_naming][groups]") {
    HeadlessFixture fixture;
    fixture.title = true;
    fixture.Script(testing::TextResponse("the answer is 42"),
                   TextStream("the answer is 42", llm::StopReason::EndTurn));
    fixture.Script(testing::TextResponse("The Answer Question"),
                   TextStream("The Answer Question", llm::StopReason::EndTurn));
    fixture.Start();
    session::NewGroup request;
    request.name = "answers";
    request.project_root = (fixture.dir / "work").string();
    request.title = "Mine";
    const auto group = fixture.db->CreateGroup(request);

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    options.run_mode = v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    options.group = group.group_id;
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());
    REQUIRE(fixture
                .RunTurn(created.session_id, "what is the answer?",
                         [](const v1::ServerEvent&) { return true; })
                .ok());

    // The session's own title lands: the pass ran.
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        return fixture.db->GetSession(created.session_id)->name == "The Answer Question";
    }));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto stored = fixture.db->GetGroup(group.group_id);
    CHECK(stored->title == "Mine");
    CHECK(stored->title_source == "explicit");
}

TEST_CASE("`minimal group add` joins sessions all or nothing", "[headless][groups][e2e]") {
    HeadlessFixture fixture;
    fixture.Start();
    const std::string a = MakeLauncher(fixture);
    const std::string b = MakeLauncher(fixture);
    session::NewGroup request;
    request.name = "batch";
    request.project_root = Work(fixture);
    const auto group = fixture.db->CreateGroup(request);
    request.name = "elsewhere";
    const auto other = fixture.db->CreateGroup(request);
    std::vector<std::string> refusals;
    REQUIRE(fixture.db->AddToGroup(other.group_id, {b}, refusals));

    auto run = RunClient(fixture, {"batch", a, b}, 30s, {}, {}, {}, {"group", "add"});
    CHECK(run.exit_code == 64);
    CHECK(run.err.find(b) != std::string::npos);
    CHECK_FALSE(fixture.db->GetSession(a)->group_id);
    run = RunClient(fixture, {"batch", a}, 30s, {}, {}, {}, {"group", "add"});
    CHECK(run.exit_code == 0);
    CHECK(fixture.db->GetSession(a)->group_id == std::optional<std::string>(group.group_id));
}

TEST_CASE("`minimal sessions list|prune` over the wire", "[headless][sessions][e2e]") {
    HeadlessFixture fixture;
    ScriptOk(fixture, 1);
    fixture.Start();
    const std::string launcher = MakeLauncher(fixture);
    const std::string server = "MINIMAL_SERVER=" + fixture.socket.string();
    const auto launched = RunClient(fixture, {"run", "go"}, 30s, {}, {},
                                    {server, "MINIMAL_SESSION_ID=" + launcher});
    REQUIRE(launched.exit_code == 0);
    const std::string run_id = SessionIdFrom(launched);

    auto run = RunClient(fixture, {"--json"}, 30s, {}, {}, {}, {"sessions", "list"});
    REQUIRE(run.exit_code == 0);
    const auto listed = nlohmann::json::parse(run.out);
    // The common flags ahead of `sessions` reach the same server.
    const auto common_first =
        RunClient(fixture, {"--json"}, 30s, {}, {}, {}, {"sessions", "list"}, true);
    CHECK(common_first.exit_code == 0);
    CHECK(common_first.out == run.out);
    // A switch's inline value reads as on the main command line: false is
    // not given, and anything but true or false is refused.
    const auto as_text =
        RunClient(fixture, {"--json=false"}, 30s, {}, {}, {}, {"sessions", "list"});
    CHECK(as_text.exit_code == 0);
    CHECK(as_text.out.rfind("{", 0) != 0);
    // The last one wins, as on the main command line.
    const auto unset =
        RunClient(fixture, {"--json", "--json=false"}, 30s, {}, {}, {}, {"sessions", "list"});
    CHECK(unset.exit_code == 0);
    CHECK(unset.out == as_text.out);
    CHECK(RunClient(fixture, {"--json=maybe"}, 30s, {}, {}, {}, {"sessions", "list"}).exit_code ==
          64);
    // The launched run folds under its launcher, which counts it.
    REQUIRE(listed["sessions"].size() == 1);
    CHECK(listed["sessions"][0]["session_id"] == launcher);
    CHECK(listed["sessions"][0]["child_count"] == 1);
    CHECK(listed["sessions"][0]["retention"] == "keep");

    run = RunClient(fixture, {run_id, "--json"}, 30s, {}, {}, {}, {"sessions", "show"});
    REQUIRE(run.exit_code == 0);
    const auto shown = nlohmann::json::parse(run.out);
    CHECK(shown["launched_by"] == launcher);
    CHECK(shown["retention"] == "runs");
    CHECK(shown["outcome"]["stop_reason"] == "end_turn");
    // As text: counts in the singular when they are one ("1 turns" was),
    // and the class and its source once when they read the same.
    run = RunClient(fixture, {run_id}, 30s, {}, {}, {}, {"sessions", "show"});
    REQUIRE(run.exit_code == 0);
    CHECK(run.out.find("(2 messages, 1 turn)") != std::string::npos);
    run = RunClient(fixture, {launcher}, 30s, {}, {}, {}, {"sessions", "show"});
    REQUIRE(run.exit_code == 0);
    INFO(run.out);
    CHECK(run.out.find("(0 messages, 0 turns)") != std::string::npos);
    CHECK(run.out.find("retention  keep (default) -- kept") != std::string::npos);
    // The default class, by default: said once ("default (default)" was).
    REQUIRE(fixture.db->SetRetention(launcher, "default", "default"));
    run = RunClient(fixture, {launcher}, 30s, {}, {}, {}, {"sessions", "show"});
    REQUIRE(run.exit_code == 0);
    CHECK(run.out.find("retention  default -- ") != std::string::npos);

    // The headless fixture runs no sweeper: prune says the server has none.
    run = RunClient(fixture, {"--dry-run"}, 30s, {}, {}, {}, {"sessions", "prune"});
    CHECK(run.exit_code == 69);
    run = RunClient(fixture, {"--class", "keep"}, 30s, {}, {}, {}, {"sessions", "prune"});
    CHECK(run.exit_code == 64);  // keep needs --yes
    run = RunClient(fixture, {run_id, "keep"}, 30s, {}, {}, {}, {"sessions", "retention"});
    CHECK(run.exit_code == 0);
    CHECK(fixture.db->GetSession(run_id)->retention_class == std::optional<std::string>("keep"));
}

TEST_CASE("`minimal sessions show` survives a damaged row: a far year, a result that does not parse",
          "[headless][sessions][e2e]") {
    HeadlessFixture fixture;
    fixture.Start();
    const auto row = fixture.db->CreateSession("damaged", Work(fixture), "main");
    fixture.db->RecordOutcome(row.session_id, "end_turn", "", "{not json");
    {
        // Year 10000: past what the 17-byte time buffer held.
        sqlite3* raw = nullptr;
        REQUIRE(sqlite3_open((fixture.dir / "sessions.db").string().c_str(), &raw) == SQLITE_OK);
        sqlite3_busy_timeout(raw, 30000);
        REQUIRE(sqlite3_exec(raw, "UPDATE sessions SET updated_at = 253402387200000;", nullptr,
                             nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(raw);
    }
    auto run = RunClient(fixture, {row.session_id, "--json"}, 30s, {}, {}, {}, {"sessions", "show"});
    REQUIRE(run.exit_code == 0);
    const auto shown = nlohmann::json::parse(run.out, nullptr, /*allow_exceptions=*/false);
    REQUIRE_FALSE(shown.is_discarded());
    CHECK(shown["outcome"]["result"] == "{not json");   // shown as the text
    run = RunClient(fixture, {row.session_id}, 30s, {}, {}, {}, {"sessions", "show"});
    REQUIRE(run.exit_code == 0);
    INFO(run.out);
    CHECK(run.out.find("activity   10000-01-0") != std::string::npos);
}

TEST_CASE("`minimal sessions show` prints stored strings stripped and names cut by columns",
          "[headless][sessions][e2e]") {
    HeadlessFixture fixture;
    fixture.Start();
    // 30 CJK characters: 60 columns, 90 bytes.
    std::string wide;
    for (int i = 0; i < 30; ++i) wide += "\xE5\xAD\x97";
    const auto row = fixture.db->CreateSession(wide, Work(fixture), "main");
    fixture.db->RecordOutcome(row.session_id, "end_turn", "boom\x1b]0;owned\x07",
                              "{\"a\":\"\x1b[2J\"}");
    const auto run = RunClient(fixture, {row.session_id}, 30s, {}, {}, {}, {"sessions", "show"});
    REQUIRE(run.exit_code == 0);
    INFO(run.out);
    CHECK(run.out.find('\x1b') == std::string::npos);
    CHECK(run.out.find('\x07') == std::string::npos);
    CHECK(run.out.find("last turn  end_turn: boom]0;owned") != std::string::npos);
    // Cut to the column: 23 wide characters (46 columns) and the ellipsis,
    // within the 48 the list reserves -- not 15, as a byte cut left.
    std::string kept;
    for (int i = 0; i < 23; ++i) kept += "\xE5\xAD\x97";
    CHECK(run.out.find("name       " + kept + "\xE2\x80\xA6\n") != std::string::npos);
}

TEST_CASE("`minimal sessions|group <verb> --help` prints the usage and exits 0",
          "[headless][sessions][e2e]") {
    HeadlessFixture fixture;
    fixture.Start();
    for (const auto& words : std::vector<std::vector<std::string>>{
             {"sessions", "list"}, {"group", "show"}}) {
        INFO(words[0] + " " + words[1]);
        const auto run = RunClient(fixture, {"--help"}, 30s, {}, {}, {}, words);
        CHECK(run.exit_code == 0);
        CHECK(run.out.find("minimal " + words[0]) != std::string::npos);
    }
}

TEST_CASE("`minimal sessions list` shows when a group started and an unfinished run as such",
          "[headless][sessions][groups][e2e]") {
    HeadlessFixture fixture;
    fixture.Start();
    session::NewGroup request;
    request.name = "interrupted";
    request.project_root = Work(fixture);
    const auto interrupted = fixture.db->CreateGroup(request);
    request.name = "finished";
    const auto finished = fixture.db->CreateGroup(request);
    REQUIRE(fixture.db->FinishGroup(finished.group_id, "ok", ""));

    auto run = RunClient(fixture, {}, 30s, {}, {}, {}, {"sessions", "list"});
    REQUIRE(run.exit_code == 0);
    const auto line_of = [&](const std::string& group_id) {
        const auto at = run.out.find("group " + group_id);
        REQUIRE(at != std::string::npos);
        return run.out.substr(at, run.out.find('\n', at) - at);
    };
    // Started just now: today's clock time leads ("group <id>  13:42 · ...")
    // -- or the date, when the run straddled local midnight.
    const std::string open = line_of(interrupted.group_id);
    INFO(open);
    const std::string lead = "group " + interrupted.group_id + "  ";
    const auto tail = open.find(" · interrupted · 0 sessions · unfinished");
    REQUIRE(tail != std::string::npos);
    REQUIRE(tail > lead.size());
    const std::string started = open.substr(lead.size(), tail - lead.size());
    CHECK(((started.size() == 5 && started[2] == ':') ||
           (started.size() == 10 && started[4] == '-' && started[7] == '-')));
    CHECK(line_of(finished.group_id).find(" · finished · 0 sessions · ok") != std::string::npos);

    // Display only: the stored status is what scripts read.
    run = RunClient(fixture, {"--json"}, 30s, {}, {}, {}, {"sessions", "list"});
    REQUIRE(run.exit_code == 0);
    const auto listed = nlohmann::json::parse(run.out);
    bool seen = false;
    for (const auto& group : listed["groups"]) {
        if (group["id"] != interrupted.group_id) continue;
        CHECK(group["status"] == "running");
        seen = true;
    }
    CHECK(seen);
    CHECK(fixture.db->GetGroup(interrupted.group_id)->status == "running");
}

TEST_CASE("`minimal sessions delete` and `group delete` say what goes before they delete",
          "[headless][sessions][e2e]") {
    HeadlessFixture fixture;
    ScriptOk(fixture, 1);
    fixture.Start();
    const std::string launcher = MakeLauncher(fixture);
    const std::string server = "MINIMAL_SERVER=" + fixture.socket.string();
    const auto launched = RunClient(fixture, {"run", "go"}, 30s, {}, {},
                                    {server, "MINIMAL_SESSION_ID=" + launcher});
    REQUIRE(launched.exit_code == 0);
    const std::string run_id = SessionIdFrom(launched);
    fixture.sessions->Terminate(launcher);
    fixture.sessions->Terminate(run_id);

    auto run = RunClient(fixture, {launcher}, 30s, {}, {}, {}, {"sessions", "delete"});
    CHECK(run.exit_code == 64);
    CHECK(run.err.find("1 launched session(s) under it") != std::string::npos);
    CHECK(fixture.db->SessionExists(launcher));
    run = RunClient(fixture, {launcher, "--yes"}, 30s, {}, {}, {}, {"sessions", "delete"});
    CHECK(run.exit_code == 0);
    CHECK_FALSE(fixture.db->SessionExists(launcher));
    CHECK_FALSE(fixture.db->SessionExists(run_id));

    // Child sessions go with a delete too, so they are named before it.
    const auto parent = fixture.db->CreateSession("parent", Work(fixture), "main");
    const auto child = fixture.db->CreateSession("", Work(fixture), "main", std::nullopt,
                                                 minimal::testing::ChildOf(parent.session_id));
    run = RunClient(fixture, {parent.session_id}, 30s, {}, {}, {}, {"sessions", "delete"});
    CHECK(run.exit_code == 64);
    CHECK(run.err.find("its 1 child session(s)") != std::string::npos);
    CHECK(fixture.db->SessionExists(child.session_id));

    session::NewGroup request;
    request.name = "batch";
    request.project_root = Work(fixture);
    const auto group = fixture.db->CreateGroup(request);
    const std::string member = MakeLauncher(fixture);
    std::vector<std::string> refusals;
    REQUIRE(fixture.db->AddToGroup(group.group_id, {member}, refusals));
    fixture.sessions->Terminate(member);
    run = RunClient(fixture, {"batch"}, 30s, {}, {}, {}, {"group", "delete"});
    CHECK(run.exit_code == 64);
    CHECK(fixture.db->SessionExists(member));
    run = RunClient(fixture, {"batch", "--yes"}, 30s, {}, {}, {}, {"group", "delete"});
    CHECK(run.exit_code == 0);
    CHECK_FALSE(fixture.db->SessionExists(member));
}

TEST_CASE("a malformed `minimal sessions|group` exits 64 without dialling a server",
          "[headless][sessions][e2e]") {
    HeadlessFixture fixture;
    fixture.Start();
    // A socket nothing listens on, and no autospawn: reaching for a server
    // would exit 69. Usage is decided first.
    const std::vector<std::vector<std::string>> malformed = {
        {"sessions", "show"},
        {"sessions", "retention", "only-one"},
        {"sessions", "prune", "--older-than", "soon"},
        {"sessions", "prune", "--class", "keep"},
        {"sessions", "list", "-x"},
        {"group", "finish", "g", "--status", "done"},
        {"group", "rename", "g"},
        {"group", "add", "g"},
        {"group", "show", "g@"},
        {"group", "create", "--name="},
        // A title the server would refuse: one line, bounded.
        {"group", "create", "--title", "two\nlines"},
        {"group", "create", "--title", std::string(200, 'x')},
        {"group", "title", "g", "a\tb"},
    };
    for (const auto& words : malformed) {
        std::vector<std::string> leading(words.begin(), words.begin() + 2);
        std::vector<std::string> rest(words.begin() + 2, words.end());
        rest.insert(rest.begin(), {"--server", (fixture.dir / "nobody.sock").string()});
        INFO(words[0] + " " + words[1]);
        const auto run = RunClient(fixture, rest, 30s, {}, {}, {}, leading);
        CHECK(run.exit_code == 64);
    }
}

// --- a discovered model as the default ------------------------------------------

namespace {

// A discover entry the fake backend serves: "twin" is also named in the
// file (a static model whose ladder only the listing advertises), "served"
// only in the listing. "other" is static only -- with two static models no
// only-model fallback can hide a miss.
void UseDiscoveringProvider(HeadlessFixture& fixture, const std::string& default_model) {
    fixture.Write("providers.json",
                  nlohmann::json{{"providers",
                                  {{"disc",
                                    {{"backend", "fake"},
                                     {"url", "http://localhost/v1"},
                                     {"discover", true},
                                     {"models",
                                      {{"twin", nlohmann::json::object()},
                                       {"other", nlohmann::json::object()}}}}}}}}
                      .dump());
    nlohmann::json settings{{"default_agent_preset", "main"}};
    if (!default_model.empty()) settings["default_model"] = default_model;
    fixture.Write("settings.json", settings.dump());
    fixture.Write("agents/main.md", "---\nname: main\nplugins:\n"
                                    "  tools-bash: {enabled_tools: [bash]}\n"
                                    "  node: {enabled_tools: [submit_result, report_failure]}\n"
                                    "  tasks: {enabled_tools: [wait_tasks]}\n"
                                    "  subagents: {enabled_tools: [spawn_subagent]}\n"
                                    "  test: {enabled_tools: [probe, gate]}\n---\nYou help.\n");
    // The hook runs on an RPC server thread, where Catch2 assertions are not
    // safe: the backend kinds asked for are recorded and checked by the test.
    fixture.discovery = [kinds = fixture.discovered_kinds](const std::string& kind,
                                                           const llm::ProviderConfig&) {
        {
            std::lock_guard<std::mutex> lock(kinds->mtx);
            kinds->names.push_back(kind);
        }
        const auto ladder =
            nlohmann::json::parse(R"({"ladder": ["high", "low"]})");
        return config::DiscoveryOutcome{/*catalog_present=*/true, /*ok=*/true, {},
                                        {llm::DiscoveredModel{"twin", 65536, ladder, std::nullopt},
                                         llm::DiscoveredModel{"served", 65536, ladder,
                                                              std::nullopt}}};
    };
    fixture.Script(testing::TextResponse("hello"), TextStream("hello", llm::StopReason::EndTurn));
}

}  // namespace

TEST_CASE("a bare minimal run runs on a discovered default_model", "[headless][discover]") {
    // Regression: on a fresh server -- before any discovery warm-up, which is
    // every autospawned `minimal run` -- a default naming a static model's
    // discovered @effort did not resolve, and the run failed with "no model
    // chosen" while the TUI, on a warm server, worked.
    for (const auto& [default_model, wire_id] :
         std::vector<std::pair<std::string, std::string>>{{"disc/twin@high", "twin"},
                                                          {"disc/served", "served"},
                                                          {"disc/served@low", "served"}}) {
        INFO(default_model);
        HeadlessFixture fixture;
        UseDiscoveringProvider(fixture, default_model);
        fixture.Start();

        const auto run = RunClient(fixture, {"run", "hi"});

        CHECK(run.exit_code == 0);
        CHECK(run.err.find("no model chosen") == std::string::npos);
        CHECK(run.out.find("hello") != std::string::npos);
        const auto built = fixture.ProviderModels();
        REQUIRE_FALSE(built.empty());
        CHECK(built.front() == wire_id);
        // A headless run starts from what is cached -- here nothing, so the
        // default is taken on trust -- and fetches no catalog at all.
        CHECK(fixture.DiscoveredKinds().empty());
    }
}

TEST_CASE("a cold server's default @effort session runs the variant, not its base",
          "[headless][discover]") {
    // The wire id of a variant is its base's, so a run's provider model alone
    // cannot tell a variant from a silent downgrade to the base: the session's
    // preset must carry the variant's ref and its derived wire parameters.
    for (const auto& [default_model, effort] : std::vector<std::pair<std::string, std::string>>{
             {"disc/twin@high", "high"}, {"disc/served@low", "low"}}) {
        INFO(default_model);
        HeadlessFixture fixture;
        UseDiscoveringProvider(fixture, default_model);
        fixture.Start();

        client::SessionClient::CreateOptions options;
        options.project_root = (fixture.dir / "work").string();
        options.agent_preset = "main";
        const auto created = fixture.client->CreateSession(options);
        REQUIRE(created.status.ok());
        const auto session = fixture.sessions->Find(created.session_id);
        REQUIRE(session != nullptr);
        CHECK(session->preset().model_ref.str() == default_model);
        REQUIRE(session->preset().parameters.contains("reasoning_effort"));
        CHECK(session->preset().parameters.at("reasoning_effort") == effort);
    }
}

TEST_CASE("minimal --model names a discovered model before any warm-up", "[headless][discover]") {
    for (const auto& [model, wire_id] : std::vector<std::pair<std::string, std::string>>{
             {"disc/twin@low", "twin"}, {"disc/served@high", "served"}}) {
        INFO(model);
        HeadlessFixture fixture;
        UseDiscoveringProvider(fixture, "");
        fixture.Start();

        const auto run = RunClient(fixture, {"--model", model, "run", "hi"});

        CHECK(run.exit_code == 0);
        CHECK(run.err.find("unknown model") == std::string::npos);
        const auto built = fixture.ProviderModels();
        REQUIRE_FALSE(built.empty());
        CHECK(built.front() == wire_id);
    }
}

TEST_CASE("a remembered pick of a discovered model is kept, not dropped for the default",
          "[headless][discover]") {
    // A remembered pick that does not resolve is dropped in favour of the
    // default -- so one the cold catalog failed to resolve was silently
    // replaced by default_model.
    HeadlessFixture fixture;
    UseDiscoveringProvider(fixture, "disc/served");
    fixture.Start();

    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    options.model = "disc/twin@high";
    options.remembered_selection = true;
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());
    CHECK(created.summary.model() == "disc/twin@high");
    const auto session = fixture.sessions->Find(created.session_id);
    REQUIRE(session != nullptr);
    CHECK(session->preset().model_ref.str() == "disc/twin@high");
    CHECK(session->preset().parameters.value("reasoning_effort", "") == "high");
}

// --- starting from the discovery cache, never a fetch -----------------------------

namespace {

// What an earlier server persisted: the fixture's providers.json listed once
// by UseDiscoveringProvider's catalog, written to `path`.
void PersistListing(HeadlessFixture& fixture, const std::filesystem::path& path) {
    auto earlier = config::LoadProvidersConfig(fixture.dir / "providers.json");
    earlier.SetDiscoveryHook(fixture.discovery);
    earlier.SetEffortsHook(testing::LadderEffortsHook());
    earlier.UseDiscoveryCache(path);
    for (const auto& outcome : earlier.RefreshDiscovery()) REQUIRE(outcome.ok);
    REQUIRE(std::filesystem::exists(path));
    // The earlier server's fetch is not this one's.
    std::lock_guard<std::mutex> lock(fixture.discovered_kinds->mtx);
    fixture.discovered_kinds->names.clear();
}

}  // namespace

TEST_CASE("a headless server with a warm discovery cache fetches no catalog",
          "[headless][discover][discovery_cache]") {
    // The measured bug: every cold start re-fetched discovery before it could
    // resolve a discovered default -- seconds per `minimal run` against a slow
    // /models. The persisted listing serves it at once, window included.
    HeadlessFixture fixture;
    UseDiscoveringProvider(fixture, "disc/served");
    fixture.discovery_cache = fixture.dir / "data" / "model-discovery.json";
    PersistListing(fixture, fixture.discovery_cache);
    fixture.Start();

    const auto run = RunClient(fixture, {"run", "hi"});
    CHECK(run.exit_code == 0);
    client::SessionClient::CreateOptions options;
    options.project_root = (fixture.dir / "work").string();
    options.agent_preset = "main";
    const auto created = fixture.client->CreateSession(options);
    REQUIRE(created.status.ok());
    const auto session = fixture.sessions->Find(created.session_id);
    REQUIRE(session != nullptr);
    REQUIRE(session->preset().context_window_tokens.has_value());
    CHECK(*session->preset().context_window_tokens == 65536);  // the cached listing's
    const auto listed = fixture.client->ListModels({});
    REQUIRE(listed.status.ok());
    CHECK(fixture.DiscoveredKinds().empty());
}

TEST_CASE("headless --model with an id no cache lists is sent as-is; a refusal is a model error",
          "[headless][discover]") {
    HeadlessFixture fixture;
    UseDiscoveringProvider(fixture, "");
    fixture.steps.clear();
    fixture.ScriptError(llm::LlmError(llm::LlmErrorCategory::ModelUnavailable,
                                      "the model 'nope' does not exist", 404));
    fixture.Start();

    const auto run = RunClient(fixture, {"--model", "disc/nope", "run", "hi"});

    CHECK(run.exit_code == 3);  // kModelError
    CHECK(run.err.find("the model 'nope' does not exist") != std::string::npos);
    const auto built = fixture.ProviderModels();
    REQUIRE_FALSE(built.empty());
    CHECK(built.front() == "nope");
    CHECK(fixture.DiscoveredKinds().empty());
}

TEST_CASE("headless --model <m>@<effort> on a cold server sends the effort without a fetch",
          "[headless][discover]") {
    // The ladder only says which words a model takes; the request needs none
    // of it, so a known effort word is sent in the backend's own spelling.
    for (const auto& [model, effort] : std::vector<std::pair<std::string, std::string>>{
             {"disc/served@high", "high"}, {"disc/twin@low", "low"}}) {
        INFO(model);
        HeadlessFixture fixture;
        UseDiscoveringProvider(fixture, "");
        fixture.Start();

        const auto run = RunClient(fixture, {"--model", model, "run", "hi"});

        CHECK(run.exit_code == 0);
        CHECK(fixture.DiscoveredKinds().empty());
        const auto sent = fixture.SentParameterDumps();
        REQUIRE_FALSE(sent.empty());
        const auto parameters = nlohmann::json::parse(sent.front());
        REQUIRE(parameters.contains("reasoning_effort"));
        CHECK(parameters.at("reasoning_effort") == effort);
    }
    // A word outside the effort vocabulary is still refused locally.
    HeadlessFixture fixture;
    UseDiscoveringProvider(fixture, "");
    fixture.Start();
    const auto run = RunClient(fixture, {"--model", "disc/served@sideways", "run", "hi"});
    CHECK(run.exit_code != 0);
    CHECK(run.err.find("unknown model") != std::string::npos);
    CHECK(fixture.DiscoveredKinds().empty());
}

TEST_CASE("a session on one provider never waits on another provider's catalog",
          "[headless][discover]") {
    HeadlessFixture fixture;
    fixture.Write("providers.json",
                  nlohmann::json{{"providers",
                                  {{"a",
                                    {{"backend", "fake"},
                                     {"url", "http://a.invalid/v1"},
                                     {"discover", true}}},
                                   {"b",
                                    {{"backend", "fake"},
                                     {"url", "http://b.invalid/v1"},
                                     {"discover", true}}}}}}
                      .dump());
    // B's default would be resolved by a session that did not honour --model.
    fixture.Write("settings.json",
                  nlohmann::json{{"default_agent_preset", "main"}, {"default_model", "b/slow"}}
                      .dump());
    fixture.Write("agents/main.md", "---\nname: main\nplugins:\n"
                                    "  tools-bash: {enabled_tools: [bash]}\n"
                                    "  node: {enabled_tools: [submit_result, report_failure]}\n"
                                    "  tasks: {enabled_tools: [wait_tasks]}\n"
                                    "  subagents: {enabled_tools: [spawn_subagent]}\n"
                                    "  test: {enabled_tools: [probe, gate]}\n---\nYou help.\n");
    fixture.discovery = [kinds = fixture.discovered_kinds](const std::string&,
                                                           const llm::ProviderConfig& connection) {
        {
            std::lock_guard<std::mutex> lock(kinds->mtx);
            kinds->names.push_back(connection.base_url);
        }
        if (connection.base_url.find("b.invalid") != std::string::npos) {
            std::this_thread::sleep_for(std::chrono::seconds(3));  // a dead catalog's timeout
        }
        config::DiscoveryOutcome outcome;
        outcome.catalog_present = true;
        outcome.ok = true;
        return outcome;
    };
    fixture.Script(testing::TextResponse("hello"), TextStream("hello", llm::StopReason::EndTurn));
    fixture.Start();

    const auto run = RunClient(fixture, {"--model", "a/m", "run", "hi"});

    CHECK(run.exit_code == 0);
    // Neither A's catalog nor B's was asked -- so nothing waited on B's
    // timeout. Said by what was fetched, not by a stopwatch: a slow runner
    // takes seconds with no fetch at all.
    CHECK(fixture.DiscoveredKinds().empty());
}

TEST_CASE("ListModels fetches nothing; only an interactive start asks for a refresh",
          "[headless][discover]") {
    HeadlessFixture fixture;
    UseDiscoveringProvider(fixture, "disc/twin@high");
    std::atomic<int> background_requests{0};
    fixture.refresh_discovery_in_background = [&background_requests] { ++background_requests; };
    fixture.Start();

    // Cold: a static twin with no window would once have been resolved --
    // and so fetched -- for its row, and the default resolved through a
    // fetch. The listing reads what is built; the default stands as set.
    const auto cold = fixture.client->ListModels({});
    REQUIRE(cold.status.ok());
    CHECK(cold.response.default_model() == "disc/twin@high");
    std::vector<std::string> refs;
    for (const auto& model : cold.response.models()) refs.push_back(model.ref());
    CHECK(std::find(refs.begin(), refs.end(), "disc/twin") != refs.end());
    CHECK(std::find(refs.begin(), refs.end(), "disc/served") == refs.end());  // not listed yet
    CHECK(fixture.DiscoveredKinds().empty());
    CHECK(background_requests == 0);

    // The TUI's start: asked for, not awaited.
    REQUIRE(fixture.client->ListModels({.refresh_discovery_in_background = true}).status.ok());
    CHECK(background_requests == 1);
    CHECK(fixture.DiscoveredKinds().empty());

    // ctrl+r fetches, and the next listing serves it.
    REQUIRE(fixture.client->ListModels({.refresh_discovery = true}).status.ok());
    CHECK(fixture.DiscoveredKinds().size() == 1);
    const auto warm = fixture.client->ListModels({});
    refs.clear();
    for (const auto& model : warm.response.models()) refs.push_back(model.ref());
    CHECK(std::find(refs.begin(), refs.end(), "disc/served") != refs.end());
    CHECK(std::find(refs.begin(), refs.end(), "disc/twin@high") != refs.end());
}

// A plugin's stop in a jsonl run: the error and turn_completed lines both
// carry `stop_code`, and the turn ended guarded.
void CheckJsonlStop(const ClientRun& run, const std::string& stop_code) {
    bool error = false;
    bool completed = false;
    std::istringstream lines(run.out);
    for (std::string text; std::getline(lines, text);) {
        const auto line = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
        REQUIRE_FALSE(line.is_discarded());
        if (line.value("type", "") == "error") {
            CHECK(line.value("stop_code", "") == stop_code);
            error = true;
        } else if (line.value("type", "") == "turn_completed") {
            CHECK(line.value("stop_reason", "") == "STOP_REASON_GUARDED");
            CHECK(line.value("stop_code", "") == stop_code);
            completed = true;
        }
    }
    CHECK(error);
    CHECK(completed);
}

TEST_CASE("a group's budget, set on the group, stops a member's run with exit 8",
          "[headless][groups][cost-tracker][e2e]") {
    HeadlessFixture fixture;
    // A turn's 5 output tokens cost $2; its input next to nothing.
    fixture.budget_rates = nlohmann::json{{"test-model", {{"input", 1.0}, {"output", 400000.0}}}};
    ScriptOk(fixture, 3);
    fixture.Start();

    auto run = RunClient(fixture,
                         {"--name", "research", "--plugin-option", "cost-tracker.group_max_usd=1"},
                         60s, {}, {}, {}, {"group", "create"});
    REQUIRE(run.exit_code == 0);
    const std::string group_id = run.out.substr(0, run.out.find(' '));
    CHECK(fixture.db->GetGroup(group_id)->plugin_options ==
          nlohmann::json{{"cost-tracker", {{"group_max_usd", 1}}}});
    run = RunClient(fixture, {"research"}, 60s, {}, {}, {}, {"group", "show"});
    REQUIRE(run.exit_code == 0);
    CHECK(run.out.find("option cost-tracker.group_max_usd=1") != std::string::npos);
    // Refused like a run's: nothing loaded takes options for 'nobody'.
    run = RunClient(fixture, {"research", "nobody.x=1"}, 60s, {}, {}, {}, {"group", "options"});
    CHECK(run.exit_code == 64);
    CHECK(run.err.find("no loaded plugin of that name takes run options") != std::string::npos);
    CHECK(fixture.db->GetGroup(group_id)->plugin_options ==
          nlohmann::json{{"cost-tracker", {{"group_max_usd", 1}}}});

    // Nothing spent yet: the first member runs, and spends $2.
    run = RunClient(fixture, {"run", "go", "--group", "research"}, 60s);
    REQUIRE(run.exit_code == 0);
    const std::string first = SessionIdFrom(run);
    REQUIRE_FALSE(first.empty());
    // The observer records it on its own thread.
    for (int waited_ms = 0; waited_ms < 20000; waited_ms += 20) {
        if (!fixture.cost_store->Load(first).turns.empty()) break;
        std::this_thread::sleep_for(20ms);
    }
    REQUIRE(fixture.cost_store->Load(first).turns.size() == 1);

    // The next member is stopped before its request: the group spent $2 of $1.
    run = RunClient(fixture, {"run", "go", "--group", "research"}, 60s);
    CHECK(run.exit_code == 8);
    CHECK(run.err.find("group budget reached: $2.0000 of $1.0000 spent by group 'research'") !=
          std::string::npos);
    // The stable half: its own line, beside the prose.
    CHECK(run.err.find("\n[stopped cost-tracker.group_budget]\n") != std::string::npos);
    run = RunClient(fixture, {"run", "go", "--group", "research", "--output-format", "jsonl"}, 60s);
    CHECK(run.exit_code == 8);
    CheckJsonlStop(run, "cost-tracker.group_budget");

    // The run's own budget: the first member, resumed with $1 of its own
    // after spending $2.
    run = RunClient(fixture, {"run", "--resume", first, "more", "--plugin-option",
                              "cost-tracker.max_usd=1"},
                    60s);
    CHECK(run.exit_code == 8);
    CHECK(run.err.find("\n[stopped cost-tracker.run_budget]\n") != std::string::npos);
    run = RunClient(fixture, {"run", "--resume", first, "more", "--plugin-option",
                              "cost-tracker.max_usd=1", "--output-format", "jsonl"},
                    60s);
    CHECK(run.exit_code == 8);
    CheckJsonlStop(run, "cost-tracker.run_budget");

    // A run's own option outranks its group's: no group budget for this one.
    run = RunClient(fixture,
                    {"run", "go", "--group", "research", "--plugin-option",
                     "cost-tracker.group_max_usd=0"},
                    60s);
    CHECK(run.exit_code == 0);

    // Raised on the group, it reaches the next member's run.
    run = RunClient(fixture, {"research", "cost-tracker.group_max_usd=100"}, 60s, {}, {}, {},
                    {"group", "options"});
    REQUIRE(run.exit_code == 0);
    CHECK(run.out == "cost-tracker.group_max_usd=100\n");
    run = RunClient(fixture, {"run", "go", "--group", "research"}, 60s);
    CHECK(run.exit_code == 0);
    // With nothing to change, `options` prints what is set; --unset removes it.
    run = RunClient(fixture, {"research", "--json"}, 60s, {}, {}, {}, {"group", "options"});
    REQUIRE(run.exit_code == 0);
    CHECK(nlohmann::json::parse(run.out) ==
          nlohmann::json{{"cost-tracker", {{"group_max_usd", 100}}}});
    run = RunClient(fixture, {"research", "--unset", "cost-tracker.group_max_usd"}, 60s, {}, {},
                    {}, {"group", "options"});
    REQUIRE(run.exit_code == 0);
    CHECK(run.out.empty());
    CHECK(fixture.db->GetGroup(group_id)->plugin_options == nlohmann::json::object());
}

TEST_CASE("repetition-guard's stops reach `minimal run` as stable codes",
          "[headless][repetition_guard][e2e]") {
    HeadlessFixture fixture;
    repetition_guard::RepetitionConfig config;
    config.min_repeats = 4;
    config.min_bytes = 64;
    config.max_period_bytes = 64;
    config.min_repeated_rounds = 2;
    config.min_repeated_failed_rounds = 2;
    fixture.repetition = config;

    SECTION("a response repeating one block: repeated_response") {
        // The same block, over and over: cut off once the tail repeats.
        std::vector<llm::StreamEvent> loop = {
            llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}}};
        for (int i = 0; i < 40; ++i) {
            loop.push_back(llm::StreamEvent{llm::TextDeltaEvent{0, "Let me run it now. "}});
        }
        loop.push_back(llm::StreamEvent{llm::ContentBlockStopEvent{0}});
        loop.push_back(llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::EndTurn}});
        loop.push_back(llm::StreamEvent{llm::MessageStopEvent{}});
        fixture.Script(testing::TextResponse("Let me run it now."), loop);
        fixture.Script(testing::TextResponse("Let me run it now."), loop);
        fixture.Start();

        auto run = RunClient(fixture, {"run", "go"}, 60s);
        CHECK(run.exit_code == 8);
        CHECK(run.err.find("\n[stopped repetition-guard.repeated_response]\n") !=
              std::string::npos);
        run = RunClient(fixture, {"run", "go", "--output-format", "jsonl"}, 60s);
        CHECK(run.exit_code == 8);
        CheckJsonlStop(run, "repetition-guard.repeated_response");
    }
    SECTION("rounds repeating the same call and result: repeated_round") {
        fixture.tools.Register(std::make_unique<testing::FakeTool>("probe", "same"));
        fixture.permission_models.RegisterSpec(tools::PermissionSpec{
            .tools = {{"probe", tools::PermissionMode::AlwaysAllow}}});
        const std::vector<llm::StreamEvent> tool_round = {
            llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
            llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}};
        for (int i = 0; i < 4; ++i) {
            fixture.Script(testing::ToolUseResponse("call-" + std::to_string(i), "probe"),
                           tool_round);
        }
        fixture.Start();

        auto run = RunClient(fixture, {"run", "go"}, 60s);
        CHECK(run.exit_code == 8);
        CHECK(run.err.find("\n[stopped repetition-guard.repeated_round]\n") != std::string::npos);
        run = RunClient(fixture, {"run", "go", "--output-format", "jsonl"}, 60s);
        CHECK(run.exit_code == 8);
        CheckJsonlStop(run, "repetition-guard.repeated_round");
    }
}

namespace {

// subagents' spawn_subagent, its permission model and a `main` preset allowed
// to spawn itself: set BEFORE Start(). The test wires core.child_sessions
// after it, and terminates every session before that service goes.
void RegisterSpawnTool(HeadlessFixture& fixture, int max_depth) {
    fixture.Write("agents/main.md", "---\nname: main\nmodel: main/test-model\nplugins:\n"
                                    "  subagents: {enabled_tools: [spawn_subagent], "
                                    "permissions: [main]}\n"
                                    "  tools-bash: {enabled_tools: [bash]}\n"
                                    "  node: {enabled_tools: [submit_result, report_failure]}\n"
                                    "  tasks: {enabled_tools: [wait_tasks]}\n"
                                    "  test: {enabled_tools: [probe, gate]}\n---\nYou help.\n");
    fixture.permission_models.SetAttribution("subagents");
    fixture.permission_models.Register(subagents::MakeSpawnPermissionModel());
    fixture.permission_models.ClearAttribution();
    subagents::SpawnDeps deps;
    deps.services = &fixture.services;
    subagents::SubagentsConfig limits;
    limits.max_depth = max_depth;
    deps.config = std::make_shared<common::LiveValue<subagents::SubagentsConfig>>(limits);
    deps.tree = std::make_shared<subagents::SpawnTree>();
    deps.choices = std::make_shared<subagents::ModelChoices>(nullptr);
    fixture.tools.SetAttribution("subagents");
    fixture.tools.Register(subagents::MakeSpawnTool(std::move(deps)));
    fixture.tools.ClearAttribution();
}

}  // namespace

TEST_CASE("headless follows a grandchild: every owned run below it is announced on its stream",
          "[headless][subagent]") {
    // root -> child -> grandchild, each blocking. The grandchild's launch
    // reaches the ROOT's stream too (the server tells every session above a
    // run in its unit), so `minimal run` attaches it as it attaches the
    // child -- and its events show up in the run's output.
    HeadlessFixture fixture;
    RegisterSpawnTool(fixture, /*max_depth=*/2);
    // One model, so one shared provider: the blocking chain consumes it in
    // order -- root, child, grandchild, then back up.
    const auto spawn = [](const char* id, const char* task) {
        return testing::ToolUseResponse(id, "spawn_subagent",
                                        {{"agent_preset", "main"}, {"task", task}});
    };
    const std::vector<llm::StreamEvent> tool_stream = {
        llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
        llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}};
    fixture.Script(spawn("call-root", "level one"), tool_stream);
    fixture.Script(spawn("call-child", "level two"), tool_stream);
    fixture.Script(testing::TextResponse("deep answer"),
                   TextStream("deep answer", llm::StopReason::EndTurn));
    fixture.Script(testing::TextResponse("child answer"),
                   TextStream("child answer", llm::StopReason::EndTurn));
    fixture.Script(testing::TextResponse("all done"),
                   TextStream("all done", llm::StopReason::EndTurn));
    fixture.Start();
    agent::ChildSessions children(common::DefaultLogger());
    children.Wire(*fixture.sessions, *fixture.db, *fixture.presets, {});
    fixture.services.Provide(agent::kChildSessionServiceName,
                             static_cast<agent::ChildSessionService*>(&children));

    const auto run = RunClient(fixture, {"run", "go", "--output-format", "jsonl"}, 60s);
    INFO(run.out);
    INFO(run.err);
    CHECK(run.exit_code == 0);
    std::string root, child, grand;
    std::map<std::string, int> turns_completed;  // per session, as printed
    std::istringstream lines(run.out);
    for (std::string line; std::getline(lines, line);) {
        const auto event = nlohmann::json::parse(line, nullptr, /*allow_exceptions=*/false);
        if (!event.is_object()) continue;
        if (root.empty()) root = event.value("session_id", "");
        if (event.value("type", "") == "session_launched") {
            CHECK(event.value("session_id", "") == root);  // one stream reports them all
            CHECK(event.value("owned", false));
            const int depth = event.value("depth", 0);
            (depth == 1 ? child : grand) = event.value("launched_session_id", "");
            CHECK(event.value("root", "") == root);
        } else if (event.value("type", "") == "turn_completed") {
            ++turns_completed[event.value("session_id", "")];
        }
    }
    REQUIRE_FALSE(child.empty());
    REQUIRE_FALSE(grand.empty());
    // Each attached and followed to its task's end: the grandchild too.
    // Printed once each, though announced on two streams.
    CHECK(turns_completed[child] == 1);
    CHECK(turns_completed[grand] == 1);
    const auto grand_row = fixture.db->GetSession(grand);
    REQUIRE(grand_row);
    CHECK(grand_row->depth == 2);
    CHECK(grand_row->launched_by_session_id == std::optional<std::string>(child));
    // Before `children` goes: no session may reach the service it provides.
    fixture.sessions->TerminateAll();
}

// --- `--resume` on a session another client has open; `minimal watch` ---------

namespace {

// A client process started now and awaited later: two of them may run at
// once (each with its own output files), unlike RunClient's.
struct SpawnedClient {
    pid_t pid = -1;
    std::filesystem::path out, err;
    bool reaped = false;
    ~SpawnedClient() {
        if (pid <= 0 || reaped) return;
        kill(pid, SIGKILL);
        waitpid(pid, nullptr, 0);
    }
};

// `words` follow the binary, then --server/--no-autospawn (unless
// `leading_subcommand`, whose word must come first; not at all without
// `common_flags`, for a subcommand that takes none), then `extra`. No
// --agent: a run on a live session switches to a named preset first.
std::unique_ptr<SpawnedClient> StartClient(const HeadlessFixture& fixture, const std::string& tag,
                                           const std::vector<std::string>& extra,
                                           const std::string& subcommand = {},
                                           bool common_flags = true) {
    auto spawned = std::make_unique<SpawnedClient>();
    spawned->out = fixture.dir / (tag + ".out");
    spawned->err = fixture.dir / (tag + ".err");
    std::vector<std::string> args = {MINIMAL_HEADLESS_CLIENT};
    if (!subcommand.empty()) args.push_back(subcommand);
    if (common_flags) {
        args.insert(args.end(), {"--server", fixture.socket.string(), "--no-autospawn"});
    }
    args.insert(args.end(), extra.begin(), extra.end());
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    std::vector<std::string> env_strings = {
        "MINIMAL_CONFIG_DIR=" + fixture.dir.string(),
        "XDG_DATA_HOME=" + (fixture.dir / "xdg-data").string(),
        "XDG_STATE_HOME=" + (fixture.dir / "xdg-state").string(),
        "XDG_RUNTIME_DIR=" + (fixture.dir / "xdg-run").string(),
        "HOME=" + fixture.dir.string()};
    if (const char* path = std::getenv("PATH")) env_strings.push_back(std::string("PATH=") + path);
    std::vector<char*> envp;
    for (auto& entry : env_strings) envp.push_back(entry.data());
    envp.push_back(nullptr);
    const std::string work = (fixture.dir / "work").string();
    const std::string out_path = spawned->out.string();
    const std::string err_path = spawned->err.string();
    const pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        const int in = open("/dev/null", O_RDONLY);
        const int out = open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        const int err = open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (in < 0 || out < 0 || err < 0 || chdir(work.c_str()) != 0) _exit(127);
        dup2(in, STDIN_FILENO);
        dup2(out, STDOUT_FILENO);
        dup2(err, STDERR_FILENO);
        execve(argv[0], argv.data(), envp.data());
        _exit(127);
    }
    spawned->pid = pid;
    return spawned;
}

ClientRun AwaitClient(SpawnedClient& spawned, std::chrono::seconds timeout = 30s) {
    ClientRun run;
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (waitpid(spawned.pid, &status, WNOHANG) == 0) {
        if (std::chrono::steady_clock::now() > deadline) {
            kill(spawned.pid, SIGKILL);
            waitpid(spawned.pid, &status, 0);
            spawned.reaped = true;
            FAIL("the client did not exit within the timeout:\n" + Slurp(spawned.err));
        }
        std::this_thread::sleep_for(20ms);
    }
    spawned.reaped = true;
    run.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    run.out = Slurp(spawned.out);
    run.err = Slurp(spawned.err);
    return run;
}

// A TUI stand-in: one driver stream attached to the session, recording what
// it is sent. The callback runs on the stream's reader thread, so it only
// records; the test thread asserts.
struct WatchingDriver {
    std::mutex mu;
    std::vector<v1::ServerEvent> events;
    std::shared_ptr<client::SessionClient::Stream> stream;

    WatchingDriver(client::SessionClient& client, const std::string& session_id) {
        stream = client.MakeStream([this](const v1::ServerEvent& event) {
            std::lock_guard<std::mutex> lock(mu);
            events.push_back(event);
        });
        stream->Attach(session_id);   // a driver, like a tab this TUI started
        stream->Resume();
    }
    ~WatchingDriver() { stream->Detach(); }

    int Count(v1::ServerEvent::PayloadCase payload) {
        std::lock_guard<std::mutex> lock(mu);
        return static_cast<int>(std::count_if(events.begin(), events.end(),
                                              [payload](const v1::ServerEvent& event) {
                                                  return event.payload_case() == payload;
                                              }));
    }
    std::string Text() {
        std::lock_guard<std::mutex> lock(mu);
        std::string text;
        for (const auto& event : events) {
            if (event.has_stream_event() && event.stream_event().has_text_delta()) {
                text += event.stream_event().text_delta().text();
            }
        }
        return text;
    }
};

std::string NewLiveSession(HeadlessFixture& fixture) {
    const auto created = fixture.client->CreateSession(WatchSessionOptions(fixture));
    REQUIRE(created.status.ok());
    return created.session_id;
}

// The session's first turn parks in the gate; the TUI stand-in submits it.
void ParkFirstTurn(HeadlessFixture& fixture, const std::shared_ptr<std::atomic<bool>>& open) {
    fixture.Script(testing::ToolUseResponse("t1", "gate", nlohmann::json::object()), {});
    fixture.Script(testing::TextResponse("first done"),
                   TextStream("first done", llm::StopReason::EndTurn));
    fixture.tools.Register(std::make_unique<WatchGateTool>(open));
    AllowTool(fixture, "gate");
}

// Until the first turn has left the queue and runs, parked in the gate.
// Not !idle(): that holds from the moment the turn is queued, so a
// QueuedTurns() read right after it could still count the first turn itself
// -- and a test would act on a client whose own turn was not queued yet.
void AwaitFirstTurnRunning(HeadlessFixture& fixture) {
    REQUIRE(testing::WaitForDeadline(30s, [&fixture] {
        return fixture.provider_attempts->load(std::memory_order_acquire) >= 1;
    }));
}

void SubmitFromDriver(WatchingDriver& driver, const std::string& session_id,
                      const std::string& text) {
    v1::ClientEvent turn;
    turn.set_session_id(session_id);
    turn.mutable_chat_turn()->set_text(text);
    REQUIRE(driver.stream->Send(turn));
}

}  // namespace

TEST_CASE("a resume of a session another client has open attaches and runs its turn there",
          "[headless][resume][live]") {
    HeadlessFixture fixture;
    fixture.Script(testing::TextResponse("second"), TextStream("second", llm::StopReason::EndTurn));
    fixture.Start();
    const std::string session_id = NewLiveSession(fixture);
    WatchingDriver tui(*fixture.client, session_id);
    const auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    REQUIRE(testing::WaitForDeadline(30s, [&] { return session->has_subscribers(); }));

    auto spawned = StartClient(fixture, "live", {"run", "--resume", session_id, "continue"});
    const auto run = AwaitClient(*spawned);
    CHECK(run.exit_code == 0);
    CHECK(run.out.find("second") != std::string::npos);
    CHECK(run.err.find("[session " + session_id + ", attached]") != std::string::npos);

    // The other client saw the turn, is still attached, and the session is
    // the one it had: not ended, not reopened.
    CHECK(testing::WaitForDeadline(30s, [&] {
        return tui.Count(v1::ServerEvent::kTurnCompleted) == 1;
    }));
    CHECK(tui.Text() == "second");
    CHECK(fixture.sessions->Find(session_id) == session);
    CHECK_FALSE(session->terminated());
    CHECK(session->has_subscribers());
    CHECK(tui.Count(v1::ServerEvent::kSessionEnded) == 0);
}

TEST_CASE("a resume of a busy session queues its turn and reports that turn alone",
          "[headless][resume][live]") {
    HeadlessFixture fixture;
    auto open = std::make_shared<std::atomic<bool>>(false);
    const OpenOnExit opener{open};
    ParkFirstTurn(fixture, open);
    fixture.Script(testing::TextResponse("second done"),
                   TextStream("second done", llm::StopReason::EndTurn));
    fixture.Start();
    const std::string session_id = NewLiveSession(fixture);
    WatchingDriver tui(*fixture.client, session_id);
    const auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    SubmitFromDriver(tui, session_id, "first");
    AwaitFirstTurnRunning(fixture);

    auto spawned = StartClient(fixture, "queued",
                               {"run", "--resume", session_id, "second", "--output-format", "jsonl"});
    // Queued behind the parked turn -- not steered into it.
    REQUIRE(testing::WaitForDeadline(30s, [&] { return session->QueuedTurns().size() == 1; }));
    CHECK_FALSE(session->QueuedTurns().front().steered);
    open->store(true);
    const auto run = AwaitClient(*spawned);
    CHECK(run.exit_code == 0);
    // Its own turn's output, not the other client's.
    CHECK(run.out.find("second done") != std::string::npos);
    CHECK(run.out.find("first done") == std::string::npos);
    CHECK(run.out.find("\"attached\":true") != std::string::npos);
    CHECK(testing::WaitForDeadline(30s, [&] {
        return tui.Count(v1::ServerEvent::kTurnCompleted) == 2;
    }));
    CHECK_FALSE(session->terminated());
    CHECK(session->has_subscribers());
}

TEST_CASE("a live session's --model switches it before the turn; start-only options are refused",
          "[headless][resume][live]") {
    HeadlessFixture fixture;
    fixture.Write("providers.json",
                  nlohmann::json{{"providers",
                                  {{"main",
                                    {{"backend", "fake"},
                                     {"url", "http://localhost/v1"},
                                     {"models", {{"test-model", nlohmann::json::object()},
                                                 {"other-model", nlohmann::json::object()}}}}}}}}
                      .dump());
    fixture.Script(testing::TextResponse("on the other"),
                   TextStream("on the other", llm::StopReason::EndTurn));
    fixture.Start();
    const std::string session_id = NewLiveSession(fixture);
    WatchingDriver tui(*fixture.client, session_id);
    const auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    REQUIRE(testing::WaitForDeadline(30s, [&] { return session->has_subscribers(); }));

    SECTION("--model is applied") {
        auto spawned = StartClient(fixture, "model", {"run", "--resume", session_id, "hi", "--model",
                                                      "main/other-model"});
        const auto run = AwaitClient(*spawned);
        CHECK(run.exit_code == 0);
        CHECK(run.out.find("on the other") != std::string::npos);
        // The turn ran on it: its answer is attributed to the model.
        const auto stored = fixture.db->LoadMessages(session_id);
        REQUIRE(stored.size() == 2);
        CHECK(stored.back().attribution.model == "main/other-model");
        // Durably: the row says so, and the other client was told.
        const auto row = fixture.db->GetSession(session_id);
        REQUIRE(row);
        CHECK(row->model.value_or("") == "main/other-model");
        CHECK(testing::WaitForDeadline(30s, [&] {
            std::lock_guard<std::mutex> lock(tui.mu);
            return std::any_of(tui.events.begin(), tui.events.end(), [](const auto& event) {
                return event.has_session_metadata() &&
                       event.session_metadata().model() == "main/other-model";
            });
        }));
    }
    SECTION("an unknown preset or model is a usage error, and no turn runs") {
        // The resume checks what it names before it finds the session open,
        // so the refusal is the request's own (64), never "no server" (69).
        for (const std::vector<std::string>& flags :
             {std::vector<std::string>{"--agent", "nope"},
              std::vector<std::string>{"--model", "main/nope"}}) {
            INFO(flags.front());
            std::vector<std::string> args = {"run", "--resume", session_id, "hi"};
            args.insert(args.end(), flags.begin(), flags.end());
            auto spawned = StartClient(fixture, "unknown", args);
            const auto run = AwaitClient(*spawned);
            CHECK(run.exit_code == 64);
            CHECK(run.err.find("could not resume a session: unknown") != std::string::npos);
            CHECK(run.err.find("'" + flags.back() + "'") != std::string::npos);
        }
        CHECK(fixture.db->LoadMessages(session_id).empty());
        CHECK(fixture.sessions->Find(session_id) == session);  // still the one it was
    }
    SECTION("what only a session's start takes is refused, never dropped") {
        for (const std::vector<std::string>& flags :
             {std::vector<std::string>{"--max-steps", "3"},
              std::vector<std::string>{"--dangerously-bypass"}}) {
            std::vector<std::string> args = {"run", "--resume", session_id, "hi"};
            args.insert(args.end(), flags.begin(), flags.end());
            auto spawned = StartClient(fixture, "refused", args);
            const auto run = AwaitClient(*spawned);
            CHECK(run.exit_code == 64);
            CHECK(run.err.find("another client has it open") != std::string::npos);
            // The reason names what was refused.
            CHECK(run.err.find(flags.front()) != std::string::npos);
        }
        CHECK(fixture.db->LoadMessages(session_id).empty());
    }
    CHECK_FALSE(session->terminated());
}

TEST_CASE("two concurrent resumes of one live session both attach and run in order",
          "[headless][resume][live]") {
    HeadlessFixture fixture;
    auto open = std::make_shared<std::atomic<bool>>(false);
    const OpenOnExit opener{open};
    ParkFirstTurn(fixture, open);
    fixture.Script(testing::TextResponse("reply two"),
                   TextStream("reply two", llm::StopReason::EndTurn));
    fixture.Script(testing::TextResponse("reply three"),
                   TextStream("reply three", llm::StopReason::EndTurn));
    fixture.Start();
    const std::string session_id = NewLiveSession(fixture);
    WatchingDriver tui(*fixture.client, session_id);
    const auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    SubmitFromDriver(tui, session_id, "first");
    AwaitFirstTurnRunning(fixture);

    auto a = StartClient(fixture, "a", {"run", "--resume", session_id, "same words"});
    auto b = StartClient(fixture, "b", {"run", "--resume", session_id, "same words"});
    REQUIRE(testing::WaitForDeadline(30s, [&] { return session->QueuedTurns().size() == 2; }));
    open->store(true);
    const auto run_a = AwaitClient(*a);
    const auto run_b = AwaitClient(*b);
    CHECK(run_a.exit_code == 0);
    CHECK(run_b.exit_code == 0);
    // Each its own turn's reply -- the same prompt text cannot confuse them --
    // and never the other's, nor the first turn's.
    const auto has = [](const ClientRun& run, const char* text) {
        return run.out.find(text) != std::string::npos;
    };
    CHECK(has(run_a, "reply two") != has(run_a, "reply three"));
    CHECK(has(run_b, "reply two") != has(run_b, "reply three"));
    CHECK(has(run_a, "reply two") != has(run_b, "reply two"));
    CHECK_FALSE(has(run_a, "first done"));
    CHECK_FALSE(has(run_b, "first done"));
    CHECK(testing::WaitForDeadline(30s, [&] {
        return tui.Count(v1::ServerEvent::kTurnCompleted) == 3;
    }));
    CHECK_FALSE(session->terminated());
}

TEST_CASE("a delete closes a finished run nobody has open, and refuses an open one plainly",
          "[headless][sessions][groups][e2e]") {
    // A finished `minimal run` stays open, detached and idle, until the
    // reaper's TTL: `group delete --yes` on its group exited 1 with "is
    // open; close it" -- and nothing a user can run closes it.
    HeadlessFixture fixture;
    ScriptOk(fixture, 2);
    fixture.Start();
    auto run = RunClient(fixture, {"run", "go", "--group", "new:batch"});
    REQUIRE(run.exit_code == 0);
    const std::string finished = SessionIdFrom(run);
    REQUIRE(fixture.sessions->Find(finished) != nullptr);   // still open, detached
    run = RunClient(fixture, {"batch", "--yes"}, 30s, {}, {}, {}, {"group", "delete"});
    CHECK(run.exit_code == 0);
    CHECK_FALSE(fixture.db->SessionExists(finished));
    CHECK(fixture.sessions->Find(finished) == nullptr);

    // One a client has open is not deleted: refused, saying why, and the
    // group keeps it.
    run = RunClient(fixture, {"run", "go", "--group", "new:held"});
    REQUIRE(run.exit_code == 0);
    const std::string held = SessionIdFrom(run);
    {
        WatchingDriver driver(*fixture.client, held);
        REQUIRE(testing::WaitForDeadline(10s, [&] {
            const auto session = fixture.sessions->Find(held);
            return session != nullptr && session->has_subscribers();
        }));
        run = RunClient(fixture, {"held", "--yes"}, 30s, {}, {}, {}, {"group", "delete"});
        CHECK(run.exit_code == 1);
        CHECK(run.err.find("open in a client or still working") != std::string::npos);
        CHECK(run.err.find("never takes an open session") != std::string::npos);
        CHECK(fixture.db->SessionExists(held));
        run = RunClient(fixture, {"--json"}, 30s, {}, {}, {}, {"group", "show", "held"});
        CHECK(run.exit_code == 0);
    }
    REQUIRE(testing::WaitForDeadline(10s, [&] {
        const auto session = fixture.sessions->Find(held);
        return session == nullptr || !session->has_subscribers();
    }));
    run = RunClient(fixture, {held}, 30s, {}, {}, {}, {"sessions", "delete"});
    CHECK(run.exit_code == 0);
    CHECK_FALSE(fixture.db->SessionExists(held));
}

TEST_CASE("a run waiting on its detached work reports its own turns, not a joining client's",
          "[headless][resume][live][background]") {
    // The acceptance bug: A's run waited on its background task while B's
    // `minimal run --resume` ran a turn in A's session, and A printed B's
    // turn ("ALPHABRAVOBRAVO"). A's output, exit code and jsonl are its own
    // turn and the wake its own task brings; B's turn -- answered or failed
    // -- is B's alone.
    for (const bool jsonl : {false, true}) {
        INFO("jsonl: " << jsonl);
        HeadlessFixture fixture;
        UseBash(fixture);
        // Ends once the test opens the gate: after B's turn, never before.
        ScriptDetach(fixture, "while [ ! -e gate ]; do sleep 0.05; done; echo finished");
        fixture.Script(testing::TextResponse("ALPHA"), TextStream("ALPHA", llm::StopReason::EndTurn));
        if (jsonl) {
            // B's turn fails: still not A's exit code.
            fixture.ScriptError(
                llm::LlmError(llm::LlmErrorCategory::RequestError, "bad request", 400));
        } else {
            fixture.Script(testing::TextResponse("BRAVO"),
                           TextStream("BRAVO", llm::StopReason::EndTurn));
        }
        fixture.Script(testing::TextResponse("woken"), TextStream("woken", llm::StopReason::EndTurn));
        fixture.attach_guard = 1s;
        fixture.Start();

        std::vector<std::string> a_args = {"run", "go"};
        if (jsonl) a_args.insert(a_args.end(), {"--output-format", "jsonl"});
        auto a = StartClient(fixture, "a", a_args);
        std::string session_id;
        REQUIRE(testing::WaitForDeadline(30s, [&] {
            const auto err = Slurp(a->err);
            const auto out = Slurp(a->out);
            if (jsonl) {
                const auto line = out.substr(0, out.find('\n'));
                if (line.size() == out.size()) return false;
                session_id = nlohmann::json::parse(line).value("session_id", "");
            } else {
                ClientRun run;
                run.err = err;
                if (err.find(']', err.find("[session ")) == std::string::npos) return false;
                session_id = SessionIdFrom(run);
            }
            const auto session = fixture.sessions->Find(session_id);
            return session != nullptr && session->idle() &&
                   fixture.background_tasks.CountRunning(session_id) == 1;
        }, 20ms));

        const auto b = RunClient(fixture, {"run", "--resume", session_id, "continue"});
        CHECK(b.err.find("[session " + session_id + ", attached]") != std::string::npos);
        if (jsonl) {
            CHECK(b.exit_code == 3);
        } else {
            CHECK(b.exit_code == 0);
            CHECK(b.out.find("BRAVO") != std::string::npos);
        }

        std::ofstream(fixture.dir / "work" / "gate") << "open\n";
        const auto run = AwaitClient(*a);
        CHECK(run.exit_code == 0);
        if (!jsonl) {
            // Its two turns, each on a line of its own, and nothing of B's.
            CHECK(run.out == "ALPHA\nwoken\n");
            continue;
        }
        int completed = 0;
        std::istringstream lines(run.out);
        for (std::string text; std::getline(lines, text);) {
            const auto line = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
            REQUIRE_FALSE(line.is_discarded());
            CHECK(line.value("type", "") != "error");
            CHECK(text.find("continue") == std::string::npos);   // B's prompt
            if (line.value("type", "") == "turn_completed") ++completed;
        }
        CHECK(completed == 2);
        CHECK(run.out.find("woken") != std::string::npos);
    }
}

TEST_CASE("minimal watch takes --no-autospawn=true|false and nothing else", "[headless][watch]") {
    HeadlessFixture fixture;
    fixture.Start();
    const auto run = RunClient(fixture, {"01ID", "--no-autospawn=maybe"}, 30s, {}, {}, {},
                               {"watch"});
    CHECK(run.exit_code == 64);
    CHECK(run.err.find("--no-autospawn= expects true or false") != std::string::npos);
}

TEST_CASE("an empty --server is refused by watch, sessions and group too", "[headless][regression]") {
    // ResolveServerTarget reads "" as the default socket: each read a typo
    // as a request for some other server.
    HeadlessFixture fixture;
    fixture.Start();
    for (const auto& [args, words] :
         std::vector<std::pair<std::vector<std::string>, std::vector<std::string>>>{
             {{"01ID", "--server", ""}, {"watch"}},
             {{"--server", ""}, {"sessions", "list"}},
             {{"g", "--server", ""}, {"group", "show"}}}) {
        INFO(words[0]);
        const auto run = RunClient(fixture, args, 30s, {}, {}, {}, words);
        CHECK(run.exit_code == 64);
        CHECK(run.err.find("--server needs a target") != std::string::npos);
    }
}

TEST_CASE("minimal watch streams a session read-only and exits when it ends",
          "[headless][watch]") {
    HeadlessFixture fixture;
    fixture.Script(testing::TextResponse("watched reply"),
                   TextStream("watched reply", llm::StopReason::EndTurn));
    fixture.Start();
    const std::string session_id = NewLiveSession(fixture);
    WatchingDriver tui(*fixture.client, session_id);
    const auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    REQUIRE(testing::WaitForDeadline(30s, [&] { return session->has_subscribers(); }));

    auto watch = StartClient(fixture, "watch", {session_id, "--output-format", "jsonl"}, "watch");
    // Attached once its first event (the metadata every attach gets) is out.
    REQUIRE(WaitForOutput(watch->out, "\"session_metadata\""));
    SubmitFromDriver(tui, session_id, "go");
    REQUIRE(WaitForOutput(watch->out, "\"turn_completed\""));
    tui.stream->Detach(client::EndSessionMode::kTerminate);
    const auto run = AwaitClient(*watch);
    CHECK(run.exit_code == 0);
    CHECK(run.out.find("watched reply") != std::string::npos);
    CHECK(run.out.find("\"session_ended\"") != std::string::npos);
}

TEST_CASE("a watcher never blocks a resume: it follows the resumed run, and Ctrl-C leaves",
          "[headless][watch][resume]") {
    HeadlessFixture fixture;
    // Each run: the gate, then the same reply, which the watcher -- attached
    // after the first run -- can only see from the second. The first run's
    // gate is open.
    auto open = std::make_shared<std::atomic<bool>>(true);
    const OpenOnExit opener{open};
    for (int run = 0; run < 2; ++run) {
        fixture.Script(testing::ToolUseResponse("t" + std::to_string(run), "gate",
                                                nlohmann::json::object()),
                       {});
        fixture.Script(testing::TextResponse("a reply"),
                       TextStream("a reply", llm::StopReason::EndTurn));
    }
    fixture.tools.Register(std::make_unique<WatchGateTool>(open));
    AllowTool(fixture, "gate");
    fixture.Start();
    // A finished headless run: its client gone, the session open and idle.
    auto first = StartClient(fixture, "first", {"run", "go"});
    const auto first_run = AwaitClient(*first);
    REQUIRE(first_run.exit_code == 0);
    const std::string session_id = SessionIdFrom(first_run);
    REQUIRE_FALSE(session_id.empty());
    const auto first_instance = fixture.sessions->Find(session_id);
    REQUIRE(first_instance != nullptr);
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        return !first_instance->has_subscribers() && first_instance->idle();
    }));

    auto watch = StartClient(fixture, "watch", {session_id}, "watch");
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        // Its presence and its stream: the server is held by the watcher alone.
        return fixture.service->attached_clients() >= 2;
    }));
    CHECK_FALSE(first_instance->has_subscribers());

    // Resumed as usual -- released, reopened -- not attached. The watcher
    // joins the new instance only once it is open, so the resumed turn waits
    // at its gate until the server moved the watcher's stream: a turn quicker
    // than the follow went by unseen, and the reply below never came.
    open->store(false);
    testing::LogCapture log;
    auto resumed = StartClient(fixture, "resumed", {"run", "--resume", session_id, "again"});
    CHECK(testing::WaitForDeadline(30s, [&log] {
        return log.Count("an observer's stream followed it onto its resumed instance") == 1;
    }));
    open->store(true);
    const auto resumed_run = AwaitClient(*resumed);
    CHECK(resumed_run.exit_code == 0);
    CHECK(resumed_run.err.find("[session " + session_id + "]") != std::string::npos);
    CHECK(fixture.sessions->Find(session_id) != first_instance);
    // The watcher followed the session onto its new instance.
    CHECK(WaitForOutput(watch->out, "a reply"));

    kill(watch->pid, SIGINT);
    const auto watch_run = AwaitClient(*watch);
    CHECK(watch_run.exit_code == 0);
    // Joined an idle session with a turn behind it, and followed before the
    // resumed turn ran: nothing to catch up on, so no note.
    CHECK(watch_run.err.find("ran before the watch joined") == std::string::npos);
    // Leaving ended nothing.
    const auto reopened = fixture.sessions->Find(session_id);
    REQUIRE(reopened != nullptr);
    CHECK_FALSE(reopened->terminated());
}

TEST_CASE("a watcher that follows a resume late says how many turns ran before it joined",
          "[headless][watch][resume]") {
    // The follow joins the resumed instance only once the stream's writer
    // has delivered everything before the old instance's end. A watcher far
    // behind -- here stopped, with one reply too large for the transport's
    // buffers in flight -- joins after the resumed turn is over: its words
    // never reach the watch, which must say so rather than read as if
    // nothing ran.
    HeadlessFixture fixture;
    auto open = std::make_shared<std::atomic<bool>>(false);
    const OpenOnExit opener{open};
    const std::string large(16 * 1024 * 1024, 'x');
    fixture.Script(testing::ToolUseResponse("t0", "gate", nlohmann::json::object()), {});
    fixture.Script(testing::TextResponse(large), TextStream(large, llm::StopReason::EndTurn));
    fixture.Script(testing::TextResponse("missed reply"),
                   TextStream("missed reply", llm::StopReason::EndTurn));
    fixture.tools.Register(std::make_unique<WatchGateTool>(open));
    AllowTool(fixture, "gate");
    fixture.Start();

    // The first run parks in its gate; the watch joins it mid-turn.
    auto first = StartClient(fixture, "first", {"run", "go"});
    REQUIRE(WaitForOutput(first->err, "[session "));
    const std::string session_id = SessionIdFrom(ClientRun{0, "", Slurp(first->err)});
    REQUIRE_FALSE(session_id.empty());
    auto watch = StartClient(fixture, "watch", {session_id}, "watch");
    REQUIRE(WaitForOutput(watch->err, "[joined mid-turn"));

    // Stopped, it reads nothing: the large reply holds its stream's writer.
    REQUIRE(kill(watch->pid, SIGSTOP) == 0);
    open->store(true);
    const auto first_run = AwaitClient(*first, 60s);
    REQUIRE(first_run.exit_code == 0);
    const auto first_instance = fixture.sessions->Find(session_id);
    REQUIRE(first_instance != nullptr);
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        return !first_instance->has_subscribers() && first_instance->idle();
    }));
    // Resumed and finished while the watcher cannot follow yet.
    auto resumed = StartClient(fixture, "resumed", {"run", "--resume", session_id, "again"});
    const auto resumed_run = AwaitClient(*resumed);
    REQUIRE(resumed_run.exit_code == 0);
    CHECK(resumed_run.out.find("missed reply") != std::string::npos);
    CHECK(fixture.sessions->Find(session_id) != first_instance);

    REQUIRE(kill(watch->pid, SIGCONT) == 0);
    REQUIRE(WaitForOutput(watch->err, "ran before the watch joined", 60s));
    kill(watch->pid, SIGINT);
    const auto watched = AwaitClient(*watch, 60s);
    INFO(watched.err);
    CHECK(watched.exit_code == 0);
    const std::string said = "[1 turn ran before the watch joined: see the transcript]\n";
    const auto note = watched.err.find(said);
    REQUIRE(note != std::string::npos);
    CHECK(watched.err.find("ran before the watch joined", note + said.size()) ==
          std::string::npos);   // said once
    // Said once for the first join, never for the follow: no turn was running.
    const auto mid_turn = watched.err.find("[joined mid-turn");
    CHECK(watched.err.find("[joined mid-turn", mid_turn + 1) == std::string::npos);
    CHECK(watched.out.find("missed reply") == std::string::npos);
    CHECK(watched.out.find("> again") == std::string::npos);
}

TEST_CASE("minimal watch's text: the words, a mid-turn join said, and the errors",
          "[headless][watch]") {
    HeadlessFixture fixture;
    auto open = std::make_shared<std::atomic<bool>>(false);
    const OpenOnExit opener{open};
    ParkFirstTurn(fixture, open);
    fixture.ScriptError(llm::LlmError(llm::LlmErrorCategory::RequestError, "bad request", 400));
    fixture.Start();
    const std::string session_id = NewLiveSession(fixture);
    WatchingDriver tui(*fixture.client, session_id);
    SubmitFromDriver(tui, session_id, "first");
    REQUIRE(testing::WaitForDeadline(30s, [&fixture] {
        return fixture.provider_attempts->load(std::memory_order_acquire) >= 1;
    }));

    // Joined while the first turn is parked in its tool: its prompt went by.
    auto watch = StartClient(fixture, "watch", {session_id}, "watch");
    auto dropped = StartClient(fixture, "dropped", {session_id}, "watch");
    REQUIRE(WaitForOutput(watch->err, "[joined mid-turn"));
    REQUIRE(WaitForOutput(dropped->err, "[joined mid-turn"));
    // A watcher leaving mid-turn is something the run never notices.
    kill(dropped->pid, SIGINT);
    CHECK(AwaitClient(*dropped).exit_code == 0);
    open->store(true);
    REQUIRE(testing::WaitForDeadline(30s, [&tui] {
        return tui.Count(v1::ServerEvent::kTurnCompleted) == 1;
    }));
    CHECK(tui.Text() == "first done");
    // The turn's words, its line ended as the turn does -- not held back
    // until the next turn's output.
    REQUIRE(WaitForOutput(watch->out, "first done\n"));
    SubmitFromDriver(tui, session_id, "second");
    REQUIRE(WaitForOutput(watch->err, "error: bad request"));
    tui.stream->Detach(client::EndSessionMode::kTerminate);
    const auto run = AwaitClient(*watch);
    INFO(run.err);
    CHECK(run.exit_code == 0);
    CHECK(run.out.find("> first") == std::string::npos);
    CHECK(run.out.find("> second\n") != std::string::npos);
    const auto note = run.err.find("[joined mid-turn: its earlier output is in the transcript]\n");
    CHECK(note != std::string::npos);
    CHECK(run.err.find("[joined mid-turn", note + 1) == std::string::npos);   // said once
    CHECK(run.err.find("[session " + session_id + " ended]") != std::string::npos);
}

TEST_CASE("minimal watch of a session that is not running exits 69, saying so",
          "[headless][watch]") {
    HeadlessFixture fixture;
    fixture.Start();
    auto watch = StartClient(fixture, "watch", {"01NOSUCHSESSION"}, "watch");
    const auto run = AwaitClient(*watch);
    CHECK(run.exit_code == 69);
    CHECK(run.err.find("session 01NOSUCHSESSION is not running here") != std::string::npos);
    CHECK(run.out.empty());
}

TEST_CASE("minimal watch's text names each run started under the session, to watch it by",
          "[headless][watch][subagent]") {
    HeadlessFixture fixture;
    RegisterSpawnTool(fixture, /*max_depth=*/1);
    auto open = std::make_shared<std::atomic<bool>>(false);
    const OpenOnExit opener{open};
    fixture.tools.Register(std::make_unique<WatchGateTool>(open));
    AllowTool(fixture, "gate");
    const std::vector<llm::StreamEvent> tool_stream = {
        llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
        llm::StreamEvent{llm::MessageDeltaEvent{llm::StopReason::ToolUse}}};
    // One provider, in order: the root parks in the gate, then spawns; the
    // child answers; the root ends.
    fixture.Script(testing::ToolUseResponse("call-gate", "gate", nlohmann::json::object()), {});
    fixture.Script(testing::ToolUseResponse("call-spawn", "spawn_subagent",
                                            {{"agent_preset", "main"}, {"task", "look"}}),
                   tool_stream);
    fixture.Script(testing::TextResponse("child answer"),
                   TextStream("child answer", llm::StopReason::EndTurn));
    fixture.Script(testing::TextResponse("all done"),
                   TextStream("all done", llm::StopReason::EndTurn));
    fixture.Start();
    agent::ChildSessions children(common::DefaultLogger());
    children.Wire(*fixture.sessions, *fixture.db, *fixture.presets, {});
    fixture.services.Provide(agent::kChildSessionServiceName,
                             static_cast<agent::ChildSessionService*>(&children));

    // The run's own client attaches its child, as the protocol asks.
    auto driver = StartClient(fixture, "run", {"run", "go"});
    REQUIRE(WaitForOutput(driver->err, "[session "));
    REQUIRE(testing::WaitForDeadline(30s, [&fixture] {
        return fixture.provider_attempts->load(std::memory_order_acquire) >= 1;
    }));
    const std::string session_id = SessionIdFrom(ClientRun{0, "", Slurp(driver->err)});
    REQUIRE_FALSE(session_id.empty());
    auto watch = StartClient(fixture, "watch", {session_id}, "watch");
    REQUIRE(WaitForOutput(watch->err, "[joined mid-turn"));
    open->store(true);
    const auto run = AwaitClient(*driver);
    INFO(run.err);
    CHECK(run.exit_code == 0);
    REQUIRE(WaitForOutput(watch->out, "all done"));
    kill(watch->pid, SIGINT);
    const auto watched = AwaitClient(*watch);
    INFO(watched.err);
    CHECK(watched.exit_code == 0);

    // The id the run's own client named, the same way.
    const std::string marker = "[subagent ";
    const auto at = run.err.find(marker);
    REQUIRE(at != std::string::npos);
    const std::string child_id =
        run.err.substr(at + marker.size(), run.err.find(' ', at + marker.size()) - at - marker.size());
    CHECK(watched.err.find("\n[subagent " + child_id + " started]\n") != std::string::npos);
    // The child's words are its own session's, not this stream's.
    CHECK(watched.out.find("child answer") == std::string::npos);
    // Before `children` goes: no session may reach the service it provides.
    fixture.sessions->TerminateAll();
}

TEST_CASE("Ctrl-C of a run queued on a live session withdraws its turn and leaves the session",
          "[headless][resume][live]") {
    HeadlessFixture fixture;
    auto open = std::make_shared<std::atomic<bool>>(false);
    const OpenOnExit opener{open};
    ParkFirstTurn(fixture, open);
    fixture.Start();
    const std::string session_id = NewLiveSession(fixture);
    WatchingDriver tui(*fixture.client, session_id);
    const auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    SubmitFromDriver(tui, session_id, "first");
    AwaitFirstTurnRunning(fixture);

    auto spawned = StartClient(fixture, "withdrawn", {"run", "--resume", session_id, "never mind"});
    // Its own turn queued: the client is past its exec and has its SIGINT
    // handler. A signal sent earlier lands in the forked test image.
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        const auto queued = session->QueuedTurns();
        return queued.size() == 1 && queued.front().text == "never mind";
    }));
    kill(spawned->pid, SIGINT);
    const auto run = AwaitClient(*spawned);
    CHECK(run.exit_code == 4);
    // Withdrawn, not left to run unobserved; the other client's turn and the
    // session go on.
    CHECK(testing::WaitForDeadline(30s, [&] { return session->QueuedTurns().empty(); }));
    open->store(true);
    CHECK(testing::WaitForDeadline(30s, [&] {
        return tui.Count(v1::ServerEvent::kTurnCompleted) == 1 && session->idle();
    }));
    CHECK(tui.Count(v1::ServerEvent::kTurnStarted) == 1);
    CHECK_FALSE(session->terminated());
    CHECK(session->has_subscribers());
}

TEST_CASE("minimal status-bar refuses a --width past any terminal", "[headless][status_bar]") {
    HeadlessFixture fixture;
    // A typo's huge width was allocated as a gap string: bad_alloc, exit 70.
    auto spawned = StartClient(fixture, "status-bar", {"--width", "2000000000"}, "status-bar",
                               /*common_flags=*/false);
    const auto run = AwaitClient(*spawned);
    CHECK(run.exit_code == 64);
    CHECK(run.err.find("--width wants a number from 1 to") != std::string::npos);
}
