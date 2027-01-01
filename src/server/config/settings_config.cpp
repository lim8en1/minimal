#include "minimal/config/settings_config.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>

#include "minimal/common/clock.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/json_config_loader.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/config/permission_codec.hpp"
#include "minimal/config/policy.hpp"
#include "minimal/common/units.hpp"
#include "minimal/common/model_ref.hpp"

namespace minimal::config {

namespace {

constexpr std::int64_t kIntMax = std::numeric_limits<int>::max();

CompactionTriggerSettings ParseCompactionTrigger(Reader& compaction) {
    CompactionTriggerSettings result;
    // Read through an empty object when absent, so the schema the /config
    // form edits from still records the three fields.
    const bool present = compaction.Has("context_compaction_trigger");
    Reader trigger = compaction.Object("context_compaction_trigger");
    trigger.Describe("percent", {.doc = "Compact once the context is this full, in percent of "
                                        "the model's window (1-100)."});
    trigger.Describe("tokens", {.doc = "Compact once the context holds this many tokens."});
    trigger.Describe("buffer_tokens",
                     {.doc = "Compact once fewer than this many tokens of the window are left."});
    int kinds = 0;
    if (const auto percent = trigger.MaybeInt("percent", 1, 100)) {
        ++kinds;
        result.kind = CompactionTriggerSettings::Kind::PercentOfWindow;
        result.percent = static_cast<int>(*percent);
    }
    if (const auto tokens = trigger.MaybeInt("tokens", 1)) {
        ++kinds;
        result.kind = CompactionTriggerSettings::Kind::FixedTokens;
        result.tokens = *tokens;
    }
    if (const auto buffer = trigger.MaybeInt("buffer_tokens", 1)) {
        ++kinds;
        result.kind = CompactionTriggerSettings::Kind::WindowBuffer;
        result.buffer_tokens = *buffer;
    }
    trigger.Finish();
    if (!present) return result;
    if (kinds != 1) {
        compaction.Fail("context_compaction_trigger",
                        "must set exactly one of \"percent\", \"tokens\", \"buffer_tokens\"");
    }
    return result;
}

CompactionSettings ParseCompaction(Reader& root) {
    CompactionSettings result;
    Reader compaction = root.Object("compaction");
    result.auto_compact = compaction.Bool("auto_compact", result.auto_compact);
    result.context_compaction_trigger = ParseCompactionTrigger(compaction);
    result.compaction_keep_recent_tokens = compaction.Int(
        "compaction_keep_recent_tokens", result.compaction_keep_recent_tokens, 0);
    result.compaction_replace_percent = static_cast<int>(
        compaction.Int("compaction_replace_percent", result.compaction_replace_percent, 1,
                       100));  // NOLINT(readability-magic-numbers): a percentage
    // Live: new sessions take it at once, a running one at its /reload
    // (SessionRegistry::SetCompactionStrategy); /config refuses a name no
    // plugin registered.
    compaction.Describe("compaction_strategy",
                        {.doc = "How a compaction summarizes: summarize (free text) or a "
                                "strategy a plugin registers (structured). New sessions use it "
                                "at once; a running one after /reload. An agent's own choice "
                                "still comes first.",
                         .apply = ApplyPolicy::kLive});
    result.compaction_strategy = compaction.String("compaction_strategy",
                                                   result.compaction_strategy,
                                                   /*allow_empty=*/false);
    // Removed: a zero-usage round is counted by the token counter now, and
    // tokens.counter "" is the opt-out.
    if (compaction.Has("estimate_zero_usage")) {
        compaction.Fail("estimate_zero_usage",
                        "was removed: a round the backend reports no usage for is counted by the "
                        "token counter (settings.json tokens.counter; \"\" counts nothing) (run "
                        "`minimal-server --migrate-config`)");
    }
    result.compaction_model = compaction.String("compaction_model", result.compaction_model);
    compaction.Finish();
    return result;
}

TokensSettings ParseTokens(Reader& root) {
    TokensSettings result;
    Reader tokens = root.Object("tokens");
    tokens.Describe("counter",
                    {.doc = "The token counter for every model whose providers.json entry names "
                            "none: \"estimate\" (the tokens-estimate plugin's bytes-per-token "
                            "guess), a counter a plugin registers, or \"\" to count nothing "
                            "(the context is then known only from what the backend reports).",
                     .empty_label = "count nothing"});
    result.counter = tokens.String("counter", result.counter);
    tokens.Finish();
    return result;
}

ToolsSettings ParseTools(Reader& root) {
    ToolsSettings result;
    Reader tools = root.Object("tools");
    result.max_parallel_tool_calls = static_cast<int>(tools.Int(
        "max_parallel_tool_calls", result.max_parallel_tool_calls, 1, kMaxParallelToolCalls));
    result.max_input_bytes = tools.Int("max_input_bytes", result.max_input_bytes, 0);
    result.max_result_bytes = tools.Int("max_result_bytes", result.max_result_bytes, 0);
    result.max_result_window_percent =
        tools.Int("max_result_window_percent", result.max_result_window_percent, 0,
                  100);  // NOLINT(readability-magic-numbers): a percentage
    result.max_display_bytes = tools.Int("max_display_bytes", result.max_display_bytes, 0);
    // Seconds, bounded where a deadline built from them stays representable.
    const std::int64_t max_seconds = common::MillisToSeconds(common::kMaxDeadline.count());
    result.auto_detach = std::chrono::seconds(
        tools.Int("auto_detach_s", result.auto_detach.count(), 0, max_seconds));
    result.max_runtime = std::chrono::seconds(
        tools.Int("max_runtime_s", result.max_runtime.count(), 0, max_seconds));
    tools.Finish();
    return result;
}

ToolsViewSettings ParseToolsView(Reader& root) {
    ToolsViewSettings result;
    Reader view = root.Object("tools_view");
    result.stdout_buffer_lines =
        view.Int("stdout_buffer_lines", result.stdout_buffer_lines, 0, kIntMax);
    view.Finish();
    return result;
}

ProjectLocalSettings ParseProjectLocal(Reader& root) {
    ProjectLocalSettings result;
    Reader section = root.Object("project_local");
    const std::string mode = section.Enum("mode", "trusted", {"trusted", "all", "none"});
    if (mode == "all") {
        result.mode = ProjectLocalMode::kAll;
    } else if (mode == "none") {
        result.mode = ProjectLocalMode::kNone;
    }
    section.Finish();
    return result;
}

ContextContributorSettings ParseContextContributors(Reader& root) {
    ContextContributorSettings result;
    Reader cc = root.Object("context_contributors");
    // Removed, not renamed: a plugin's sections go with the plugin.
    if (cc.Has("disabled")) {
        cc.Fail("disabled", "was removed: disable a plugin to drop its context, core's is not "
                            "optional (run `minimal-server --migrate-config`)");
    }
    result.max_bytes_per_section =
        cc.Int("max_bytes_per_section", result.max_bytes_per_section, 0);
    cc.Finish();
    return result;
}

LoggingSettings ParseLogging(Reader& root) {
    LoggingSettings result;
    Reader logging = root.Object("logging");
    result.level = logging.Enum("level", result.level,
                                {"trace", "debug", "info", "warn", "error", "critical", "off"});
    result.path = logging.String("path", result.path);
    // 0 MB would rotate on every message; 0 files keeps nothing. The size is
    // multiplied out to bytes, which must fit.
    result.max_size_mb = logging.Int(
        "max_size_mb", result.max_size_mb, 1,
        std::numeric_limits<std::int64_t>::max() / static_cast<std::int64_t>(common::kMiB));
    result.max_files = logging.Int("max_files", result.max_files, 1, common::kMaxLogMaxFiles);
    logging.Finish();
    return result;
}

// Session lifetime policy. 0 is meaningful ("never") for the two timeout-shaped
// keys. `initial_attach_guard_seconds` is a safety-net window against a
// non-conforming client, not an optional feature, so 0 has no "never" reading:
// it would terminate every session before a client could attach, and
// SessionRegistry's reaper polls at a quarter of it, so 0 would also spin
// that thread at 100% CPU.
SessionSettings ParseSessions(Reader& root) {
    SessionSettings result;
    Reader sessions = root.Object("sessions");
    // Bounded as tools' durations are: a deadline built from them must stay
    // representable.
    const std::int64_t max_seconds = common::MillisToSeconds(common::kMaxDeadline.count());
    result.detached_idle_ttl_seconds = sessions.Int(
        "detached_idle_ttl_seconds", result.detached_idle_ttl_seconds, 0, max_seconds);
    result.unattended_prompt_timeout_seconds =
        sessions.Int("unattended_prompt_timeout_seconds",
                     result.unattended_prompt_timeout_seconds, 0, max_seconds);
    result.initial_attach_guard_seconds = sessions.Int(
        "initial_attach_guard_seconds", result.initial_attach_guard_seconds, 1, max_seconds);
    result.scrollback_page_size =
        sessions.Int("scrollback_page_size", result.scrollback_page_size, 0, kIntMax);

    // Named durations: the shipped classes, overridden or added to. `keep`
    // is the one class with no duration, so redefining it is refused rather
    // than silently ignored.
    sessions.Describe("retention_classes",
                      {.doc = "Named retention classes: a class name -> how long a stored "
                              "session in it is kept after its last activity (\"0\" = purged "
                              "when it ends; 90m, 12h, 30d, 2w). The transcript is purged and a "
                              "run record kept. \"keep\" is built in (forever)."});
    if (auto classes = sessions.MaybeObject("retention_classes")) {
        const nlohmann::json& node = classes->node();
        for (auto it = node.begin(); it != node.end(); ++it) {
            const std::string& name = it.key();
            if (IsCommentKey(name)) continue;
            if (name == kRetentionKeep) {
                classes->Fail(name, "\"keep\" is built in (kept forever) and cannot be redefined");
            }
            if (!IsRetentionClassName(name) || ParseRetentionDuration(name)) {
                classes->Fail(name, "a class name is lowercase letters, digits, '.', '_' and '-', "
                                    "starting with a letter or digit, and not a duration "
                                    "(a preset names it, so \"7d\" would read as one)");
            }
            const std::string text = classes->RequireString(name);
            // Bounded here, not by the parser: a name shaped like any
            // duration still reads as one (above).
            const auto seconds = ParseRetentionDuration(text);
            if (!seconds || *seconds > kMaxRetentionDuration.count()) {
                classes->Fail(name, "must be \"0\" or a whole number with m, h, d or w (e.g. "
                                    "\"7d\"), at most 36500d (\"keep\" is forever), got \"" +
                                    text + "\"");
            }
            result.retention.classes[name] = *seconds;
        }
        classes->Finish();
    }
    {
        // Described per leaf: a Describe() of the section as well recorded it
        // as a "json" field of its own beside its three fields.
        Reader defaults = sessions.Object("retention_defaults");
        const auto read = [&](std::string_view key, std::string& slot) {
            defaults.Describe(key, {.doc = "The retention class a new " + std::string(key) +
                                           " session gets when no flag, preset or group named "
                                           "one (interactive: the TUI; headless: minimal run; "
                                           "launched: a run another session's process "
                                           "started)."});
            slot = defaults.String(key, slot, /*allow_empty=*/false);
            if (!result.retention.Defines(slot)) {
                defaults.Fail(key, "names no retention class \"" + slot + "\"; defined are " +
                                       result.retention.Describe());
            }
        };
        read("interactive", result.retention.interactive_default);
        read("headless", result.retention.headless_default);
        read("launched", result.retention.launched_default);
        defaults.Finish();
    }
    sessions.Finish();
    return result;
}

ServerSettings ParseServer(Reader& root) {
    ServerSettings result;
    Reader server = root.Object("server");
    // Refused, with the way out: --migrate-config rewrites both.
    if (server.Has("idle_shutdown_seconds")) {
        server.Fail("idle_shutdown_seconds",
                    "was replaced by idle_grace_ms (run `minimal-server --migrate-config`)");
    }
    if (server.Has("discovery_warmup_timeout_seconds")) {
        server.Fail("discovery_warmup_timeout_seconds",
                    "was removed: the warm-up has no budget now, and \"discovery_warmup\": false "
                    "is what turns it off (run `minimal-server --migrate-config`)");
    }
    result.idle_grace_ms =
        server.Int("idle_grace_ms", result.idle_grace_ms, 0, common::kMaxDeadline.count());
    result.discovery_warmup = server.Bool("discovery_warmup", result.discovery_warmup);
    server.Finish();
    return result;
}

// A base delay of 0 retries without waiting (a Retry-After still holds); a
// ceiling below the base would make the base meaningless, so it is refused
// rather than silently swapped.
ProviderRetrySettings ParseProviderRetry(Reader& root) {
    ProviderRetrySettings result;
    Reader section = root.Object("provider_retry");
    section.Describe("max_retries",
                     {.doc = "How many times a model request that failed retryably (network, "
                             "408, 429, 5xx) is retried before the turn fails. 0: never retry."});
    result.max_retries = static_cast<int>(
        section.Int("max_retries", result.max_retries, 0, kMaxProviderMaxRetries));
    section.Describe("base_delay_ms",
                     {.doc = "The wait before the first retry; it doubles per retry up to "
                             "max_delay_ms. A Retry-After from the provider outranks it."});
    result.base_delay_ms = section.Int("base_delay_ms", result.base_delay_ms, 0,
                                       common::kMaxDeadline.count());
    section.Describe("max_delay_ms", {.doc = "The longest computed wait between two retries."});
    result.max_delay_ms = section.Int("max_delay_ms", result.max_delay_ms, 0,
                                      common::kMaxDeadline.count());
    section.Finish();
    if (result.max_delay_ms < result.base_delay_ms) {
        section.Fail("max_delay_ms", "must not be below base_delay_ms (" +
                                         std::to_string(result.base_delay_ms) + ")");
    }
    return result;
}

PermissionSettings ParsePermissions(Reader& root) {
    PermissionSettings result;
    Reader section = root.Object("permissions");
    section.Describe("default_run_mode",
                     {.doc = "The run mode a new session starts in: normal asks, bypass approves "
                             "every prompt, allow-only denies every prompt. shift+tab changes it "
                             "for one session."});
    section.Default("default_run_mode", std::string(tools::run_mode_name(result.default_run_mode)));
    if (const auto mode = section.MaybeEnum("default_run_mode", tools::run_mode_names())) {
        result.default_run_mode = ParsePermissionRunMode(*mode);
    }
    section.Describe("advisor",
                     {.doc = "The plugin whose advisor answers prompts before you do; whatever it "
                             "is unsure of still reaches you. Unset: every prompt reaches you.",
                      .empty_label = "no advisor: every prompt reaches you"});
    result.advisor = section.MaybeString("advisor", /*allow_empty=*/false);
    section.Describe("advisor_inherit",
                     {.doc = "Subagents use the advisor too. Off: a subagent's prompts reach you "
                             "even when its parent is advised."});
    result.advisor_inherit = section.Bool("advisor_inherit", result.advisor_inherit);
    section.Describe("advisor_timeout_ms",
                     {.doc = "How long the advisor gets to answer one prompt before you are asked "
                             "instead. 0: no limit beyond the advisor's own."});
    result.advisor_timeout_ms = static_cast<int>(
        section.Int("advisor_timeout_ms", result.advisor_timeout_ms, 0,
                    std::min<std::int64_t>(std::numeric_limits<int>::max(),
                                           common::kMaxDeadline.count())));
    section.Finish();
    return result;
}

}  // namespace

SettingsConfig ParseSettingsConfig(const nlohmann::json& doc) {
    SettingsConfig config;
    Reader root(doc, "settings.json");
    // Live: the preset registry takes both from /config without a restart
    // (AgentPresetRegistry::SetDefaults); a session already running keeps
    // what it started with.
    root.Describe("default_agent_preset",
                  {.doc = "The agent a new session starts with when none was picked. A pick "
                          "you made for this project (remembered per project) still comes "
                          "first.",
                   .apply = ApplyPolicy::kLive,
                   .empty_label = "the only agent there is; else you pick"});
    config.default_agent_preset = root.String("default_agent_preset", config.default_agent_preset);
    root.Describe("default_model",
                  {.doc = "The model a new session starts on when none was picked (/model "
                          "default returns to it). A pick you made for this project "
                          "(remembered per project) still comes first.",
                   .apply = ApplyPolicy::kLive,
                   .format = FieldFormat::kModelRef,
                   .empty_label = "the only model there is; else you pick"});
    config.default_model = root.String("default_model", config.default_model);
    // Live: sessions read the list when a turn falls back (AgentPresetRegistry::
    // SetFallbackModels), so a running one takes an edit at its next fallback.
    root.Describe("fallback_models",
                  {.doc = "Models a turn moves to, in order, when its model is unavailable "
                          "(down, rate limited or overloaded past its retries, gone, or out of "
                          "quota). Only that turn: the next one tries its own model again. An "
                          "agent's own fallback_models replace this list.",
                   .apply = ApplyPolicy::kLive,
                   .empty_label = "no fallback: the turn fails"});
    config.fallback_models = root.StringList("fallback_models");
    if (config.fallback_models.size() > kMaxFallbackModels) {
        root.Fail("fallback_models", "has " + std::to_string(config.fallback_models.size()) +
                                         " entries; at most " +
                                         std::to_string(kMaxFallbackModels));
    }
    for (const auto& entry : config.fallback_models) {
        if (!common::SplitModelRef(entry)) {
            root.Fail("fallback_models",
                      "'" + entry + "' must be <provider>/<model>, e.g. local/qwen4");
        }
    }
    // Renamed, not dropped: the error names the new key and the migration
    // that moves it.
    if (root.Has("small_model")) {
        root.Fail("small_model", "was renamed compaction.compaction_model (run `minimal-server "
                                 "--migrate-config`)");
    }
    if (root.Has("memory")) {
        root.Fail("memory", "was renamed compaction, and its scrollback_page_size moved to "
                            "sessions (run `minimal-server --migrate-config`)");
    }
    // Moved to the subagents plugin's own file (plugins.d/subagents.json).
    for (const auto& [key, replacement] :
         {std::pair<const char*, const char*>{"max_concurrent_subagents", "max_concurrent"},
          std::pair<const char*, const char*>{"default_subagent_model", "default_model"}}) {
        if (root.Has(key)) {
            root.Fail(key, std::string("moved to plugins.d/subagents.json \"") + replacement +
                               "\" (run `minimal-server --migrate-config`)");
        }
    }
    config.background_wake = root.Bool("background_wake", config.background_wake);
    config.pause_auto_resume_on_submit =
        root.Bool("pause_auto_resume_on_submit", config.pause_auto_resume_on_submit);
    config.compaction = ParseCompaction(root);
    config.tokens = ParseTokens(root);
    config.tools = ParseTools(root);
    config.tools_view = ParseToolsView(root);
    config.permissions = ParsePermissions(root);
    config.provider_retry = ParseProviderRetry(root);
    config.project_local = ParseProjectLocal(root);
    config.context_contributors = ParseContextContributors(root);
    config.sessions = ParseSessions(root);
    config.server = ParseServer(root);
    config.session_db_path = root.String("session_db_path", config.session_db_path);
    config.logging = ParseLogging(root);
    root.Finish();
    return config;
}

nlohmann::json DescribeSettingsConfig() {
    return DescribeConfig("settings.json",
                          [](const nlohmann::json& doc) { (void)ParseSettingsConfig(doc); });
}

std::string ValidateSettingsConfig(const nlohmann::json& doc) {
    return ValidateConfig([](const nlohmann::json& d) { (void)ParseSettingsConfig(d); }, doc);
}

SettingsConfig LoadSettingsConfig(const std::filesystem::path& path) {
    return LoadJsonConfig<SettingsConfig>(path, "settings.json", AbsencePolicy::kThrow,
                                          EmptyFilePolicy::kTreatAsMalformed, ParseSettingsConfig);
}

}  // namespace minimal::config
