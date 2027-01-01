#pragma once

// Everything a /-command needs, without a session.
//
// CommandContext takes a SessionControl INTERFACE rather than agent::Session
// precisely so this is possible: a command needs a preset, a loop and an
// executor, not a worker thread, a gRPC stream and a SQLite transcript. The loop
// here is REAL, though -- /clear and /compact act on it, and a fake loop would
// only assert that the fake was called.

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "../../plugins/server/commands-core/core_commands.hpp"
#include "../../plugins/server/subagents/model_choices.hpp"
#include "fakes.hpp"
#include "ladder_efforts_hook.hpp"
#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/agent/agent_loop.hpp"
#include "minimal/commands/command_context.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/commands/command_dispatcher.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/mcp/mcps_config.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/mcp/mcp_client_manager.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "mcp_command.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "token_counters.hpp"

namespace minimal::testing {

// Answers whatever it was told to. Empty means "no answer", which is a different
// outcome from "No" and the dispatcher must treat it as one.
class FakeConfirmationBroker : public commands::ConfirmationBroker {
public:
    std::string answer = "Yes";
    bool throws = false;
    int calls = 0;
    commands::ConfirmationRequest last;

    commands::ConfirmationResponse RequestConfirmation(
        const commands::ConfirmationRequest& request) override {
        ++calls;
        last = request;
        if (throws) throw std::runtime_error("broker failed");
        return commands::ConfirmationResponse{answer};
    }
};

class ThrowingCommand : public commands::HarnessCommand {
public:
    std::string_view Name() const override { return "boom"; }
    std::string_view Summary() const override { return "throws"; }
    std::string_view Usage() const override { return "/boom"; }
    commands::CommandResult Execute(commands::CommandContext&,
                                    const commands::CommandArgs&) override {
        throw std::runtime_error("deliberate");
    }
};

// Two presets over two models on ONE provider, which is what lets the precedence
// test distinguish "the preset's model" from "the one the user picked".
class CommandFixture : public commands::SessionControl {
public:
    CommandFixture() {
        Write("providers.json",
              R"({"providers":{"main":{"backend":"fake","url":"http://x/v1",
                   "models":{"fast":{"context_window_tokens":1000},
                             "slow":{"context_window_tokens":2000}}}}})");
        Write("settings.json", R"({"default_model":"main/fast"})");
        Write("prompts/compression.md", "SUMMARIZE.\n");
        Write("prompts/terse.md", "TERSE.\n");
        Write("agents/build.md", "---\nname: build\nmodel: main/fast\n---\nbody\n");
        Write("agents/other.md", "---\nname: other\nmodel: main/fast\n---\nother body\n");

        BuildPresets();
        preset_ = presets_->Resolve("build");

        executor_ = std::make_unique<tools::ToolExecutor>(tools_, checker_, AllowAllPolicy(tools_),
                                                        tools::PermissionModels{},
                                                        tools::PermissionRunMode::Normal);
        agent::SessionContext context{common::DefaultLogger()};
        context.session_id = "s1";
        loop_ = std::make_unique<agent::AgentLoop>(
            provider_, *executor_, tools_, store_, preset_, agent::LoopConfig{.token_counters = &minimal::testing::EstimateTokenCounters()}, std::move(context),
            [] { return false; }, [] { return false; }, [](const llm::StreamEvent&) { return true; },
            // A real-shaped compactor: /compact must actually fold history, not
            // just be dispatched. Returns a summary without a provider call, and
            // records the compression prompt each call carried -- /compact
            // <name> tests assert on it.
            [this](std::span<const llm::Message>, llm::LlmProvider&,
                   const agent::CompactionRequest& request) {
                last_compaction_prompt_ = std::string(request.compression_prompt);
                return agent::CompactionResult{UserText("[summary]"), 42};
            });

        for (auto& command : commands_core::MakeCoreCommands(&services)) {
            registry.Register(std::move(command));
        }
        // The subagents plugin's /subagent-model, beside the core set the
        // way a server loads both (its choice in memory: no plugin storage).
        registry.Register(subagents::MakeSubagentModelCommand(subagent_choices));
        registry.Register(commands_core::MakeHelpCommand(registry));
    }

    // This session's /subagent-model choice, as the plugin stores it.
    std::optional<common::ModelRef> subagent_model_override() const {
        return subagent_choices->Get(session_id());
    }
    std::shared_ptr<subagents::ModelChoices> subagent_choices =
        std::make_shared<subagents::ModelChoices>(nullptr);

    // Gives the loop a history to clear or compact.
    void SeedHistory() {
        provider_.PushResponse(TextResponse("hello"));
        loop_->RunTurn(UserText("hi"));
    }

    commands::CommandResult Run(const std::string& name, std::vector<std::string> positional = {},
                                bool busy = false) {
        return RunIn(registry, name, std::move(positional), busy);
    }

    // Run against another registry (one a test aliased, say) in this session.
    commands::CommandResult RunIn(const commands::CommandRegistry& in, const std::string& name,
                                  std::vector<std::string> positional = {}, bool busy = false) {
        commands::CommandArgs args;
        args.positional = std::move(positional);
        commands::CommandContext context(this, *presets_, confirmations, common::DefaultLogger());
        return commands::Dispatch(in, name, args, context, busy);
    }

    // Wires a real McpClientManager and registers the mcp plugin's /mcp over
    // it, the way the plugin does -- without this call there is no /mcp at
    // all (the plugin disabled). `entries` is an mcps.json-shaped JSON array.
    void SetupMcp(const nlohmann::json& entries) {
        const std::string path = (dir_.path() / "mcps_test.json").string();
        std::ofstream(path) << entries.dump();
        mcp_manager_ = std::make_unique<mcp::McpClientManager>(
            config::LoadMcpsConfig(path), tools_,
            mcp::McpLimits{std::chrono::seconds(5), std::chrono::seconds(5)},
            common::DefaultLogger());
        registry.Register(std::make_unique<mcp::McpCommand>(*mcp_manager_));
    }
    mcp::McpClientManager* mcp_manager() { return mcp_manager_.get(); }

    // Installs a project-trust gate (state file in the fixture's dir) on the preset
    // registry the commands see, the way main() does.
    config::ProjectTrust& UseProjectTrust(config::ProjectLocalMode mode) {
        trust_ = std::make_unique<config::ProjectTrust>(dir_.path() / "trusted_projects.json", mode);
        presets_->SetProjectTrust(trust_.get());
        return *trust_;
    }

    // What the durable store holds, which /clear must never touch.
    std::size_t stored_messages() const { return store_.messages.size(); }

    // The compression prompt the most recent compaction call carried, if any.
    const std::optional<std::string>& last_compaction_prompt() const {
        return last_compaction_prompt_;
    }

    // --- commands::SessionControl ------------------------------------------
    const std::string& session_id() const override { return session_id_; }
    // The fixture's config dir doubles as the project root: no project-local
    // scope beyond what a test writes into it deliberately.
    std::filesystem::path project_root() const override { return dir_.path(); }
    std::optional<std::size_t> CompactNow(std::string_view prompt_override = {}) override {
        return loop_->CompactNow(prompt_override);
    }
    std::size_t ClearHistory() override {
        const std::size_t dropped = loop_->history().size();
        loop_->ClearHistory();
        return dropped;
    }
    tools::PermissionInspector& permissions() override { return *executor_; }
    // Test access to the loop behind the session (not SessionControl).
    agent::AgentLoop& loop() { return *loop_; }
    const agent::AgentPreset& preset() const override { return preset_; }
    agent::AgentPreset preset_snapshot() const override { return preset_; }
    std::string ApplyPreset(agent::AgentPreset preset) override {
        if (!apply_refusal.empty()) return apply_refusal;
        preset_ = std::move(preset);
        loop_->SetPreset(preset_);
        return {};
    }
    // Set: ApplyPreset refuses every switch with this reason, as a session
    // whose new provider cannot be reached does.
    std::string apply_refusal;
    const std::optional<common::ModelRef>& model_override() const override { return override_; }
    void set_model_override(std::optional<common::ModelRef> ref) override {
        override_ = std::move(ref);
    }
    // Records rather than runs: a prompt-shorthand test asserts the text and
    // shape of the submission, and running a real turn here would need a
    // scripted provider response the command itself knows nothing about.
    bool SubmitTurn(std::string text) override {
        submitted_turns_.push_back(std::move(text));
        return true;
    }
    const std::vector<std::string>& submitted_turns() const { return submitted_turns_; }

    // Records the per-turn overrides alongside the text: a command's
    // frontmatter `model:`/`agent:` must reach the submission, and the
    // session's sticky state is untouched by construction here.
    bool SubmitTurnWithOverrides(std::string text, const std::optional<common::ModelRef>& model,
                                 const std::string& agent_preset) override {
        submitted_models_.push_back(model ? model->str() : "");
        submitted_agents_.push_back(agent_preset);
        return SubmitTurn(std::move(text));
    }
    const std::vector<std::string>& submitted_override_models() const {
        return submitted_models_;
    }
    const std::vector<std::string>& submitted_override_agents() const {
        return submitted_agents_;
    }

    // Records rather than renames: a /rename test asserts the name that
    // reached the session and the refusal path, and there is no database
    // behind this fake control to persist into.
    bool RenameSession(const std::string& name) override {
        renamed_to_ = name;
        return rename_ok;
    }
    const std::optional<std::string>& renamed_to() const { return renamed_to_; }
    // Flipped by a test to exercise the failure path (empty name / write
    // error surfaced as a command error).
    bool rename_ok = true;

    // A stored class and the classes there are, for /retention.
    RetentionInfo retention{"keep", "default", -1, false,
                            {{"keep", -1}, {"runs", 7 * 24 * 3600}, {"scratch", 0}}};
    std::optional<RetentionInfo> Retention() const override { return retention; }
    bool SetRetention(const std::string& retention_class, std::string* error) override {
        for (const auto& entry : retention.classes) {
            if (entry.name != retention_class) continue;
            retention.retention_class = retention_class;
            retention.source = "user";
            retention.seconds = entry.seconds;
            return true;
        }
        if (error != nullptr) *error = "unknown retention class '" + retention_class + "'";
        return false;
    }

    // What /reload's session answers: a test sets the outcome to format.
    commands::PromptReload reload;
    int reload_calls = 0;
    commands::PromptReload ReloadPrompt() override {
        ++reload_calls;
        return reload;
    }

    // Set (from any thread) to cancel a running command, the way the
    // session's CancelTurn would.
    std::atomic<bool> cancel_requested{false};
    std::function<bool()> CancelProbe() const override {
        return [this] { return cancel_requested.load(); };
    }

    // Replaces providers.json wholesale -- for tests that exercise discover
    // entries beside the static fixture. Call ReloadPresets() afterwards.
    void WriteProviders(const std::string& contents) {
        Write("providers.json", contents);
    }
    // Likewise for settings.json.
    void WriteSettings(const std::string& contents) {
        Write("settings.json", contents);
    }

    // Rebuilds the preset registry from the config dir and re-resolves the
    // session's preset -- for tests that edit providers.json after
    // construction (the refresh tests edit it to add a discover-entry).
    // `discovery`, when set, is injected before that resolve, as main.cpp
    // does before serving -- for a default only discovery can resolve. Like
    // main.cpp's, it comes AFTER a hookless resolve of the default (the
    // startup sanity check's), whose negative answer it must supersede; the
    // backends' ladder reading comes with it (LadderEffortsHook).
    void ReloadPresets(config::DiscoveryHook discovery = {}) {
        BuildPresets();
        if (discovery) {
            const auto settings = config::LoadSettingsConfig(dir_.path() / "settings.json");
            if (const auto ref = common::SplitModelRef(settings.default_model)) {
                (void)catalog_->Resolve(*ref);
            }
            catalog_->SetDiscoveryHook(std::move(discovery));
            catalog_->SetEffortsHook(LadderEffortsHook());
        }
        preset_ = presets_->Resolve("build");
    }

    // Discovery injection, exactly as main.cpp does after plugin load: on the
    // catalog the registry borrows.
    void SetDiscoveryHook(config::DiscoveryHook hook) { catalog_->SetDiscoveryHook(std::move(hook)); }

    commands::CommandRegistry registry;
    // What /secret import finds its importers in; a test Provides into it
    // (never sealed here) before running the command.
    plugins::ServiceRegistry services;
    FakeConfirmationBroker confirmations;

    // Accessors for tests that build their OWN CommandContext (the sessionless
    // dispatch tests pass a null session ref into the same registries).
    const agent::AgentPresetRegistry& registry_presets_for_test() const { return *presets_; }
    tools::ToolRegistry& tools_for_test() { return tools_; }
    // Swaps the executor's policies the way a preset switch does.
    void SetPoliciesForTest(tools::PermissionPolicy policy) {
        executor_->SetPolicies(std::move(policy), tools::PermissionModels{});
    }
    commands::ConfirmationBroker& registry_confirmations_for_test() { return confirmations; }

private:
    void Write(const std::filesystem::path& relative, const std::string& contents) const {
        const auto path = dir_.path() / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }

    TempDir dir_;
    std::string session_id_ = "s1";
    // Declared before loop_, so it OUTLIVES it: the loop holds a reference.
    std::unique_ptr<tools::ToolExecutor> executor_;
    FakeLlmProvider provider_;
    tools::ToolRegistry tools_;
    // Declared after tools_, so it is destroyed BEFORE it: McpClientManager
    // borrows the registry by reference and must not outlive it. Null unless
    // a test calls SetupMcp().
    std::unique_ptr<mcp::McpClientManager> mcp_manager_;
    AlwaysAllowPermissionChecker checker_;
    InMemoryHistoryStore store_;
    // The one providers.json parse, owned here and borrowed by presets_ --
    // declared first so it outlives the registry.
    std::unique_ptr<config::ProvidersConfig> catalog_;
    std::unique_ptr<agent::AgentPresetRegistry> presets_;
    std::unique_ptr<config::ProjectTrust> trust_;

    void BuildPresets() {
        presets_.reset();  // it borrows the catalog being replaced
        catalog_ = std::make_unique<config::ProvidersConfig>(
            config::LoadProvidersConfig(dir_.path() / "providers.json"));
        presets_ = std::make_unique<agent::AgentPresetRegistry>(
            dir_.path(), config::LoadSettingsConfig(dir_.path() / "settings.json"), *catalog_);
    }
    agent::AgentPreset preset_;
    std::unique_ptr<agent::AgentLoop> loop_;
    std::optional<common::ModelRef> override_;
    std::optional<std::string> renamed_to_;
    std::vector<std::string> submitted_turns_;
    std::vector<std::string> submitted_models_;
    std::vector<std::string> submitted_agents_;
    std::optional<std::string> last_compaction_prompt_;
};

}  // namespace minimal::testing
