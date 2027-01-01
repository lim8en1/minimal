#include "core_commands.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

#include "minimal/agent/agent_preset.hpp"
#include "minimal/commands/command_context.hpp"
#include "minimal/commands/session_selection.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/store/file_lock.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/config/permission_codec.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/config/secret_importer.hpp"
#include "minimal/config/secrets.hpp"
#include "minimal/common/atomic_write.hpp"
#include "minimal/common/env.hpp"
#include "minimal/llm/json_depth.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/permission_inspector.hpp"
#include "minimal/tools/tool.hpp"
#include "dotenv.hpp"
#include "policy.hpp"
#include "minimal/tools/permission.hpp"
#include "minimal/tools/permission_spec.hpp"

namespace minimal::commands_core {
namespace {

using minimal::commands::Command;
using minimal::commands::CommandArgs;
using minimal::commands::CommandContext;
using minimal::commands::CommandResult;
using minimal::commands::HarnessCommand;
using minimal::commands::LLMCommand;
using minimal::commands::Sessionless;

// The registry is reached through the context rather than captured at
// construction, so /help lists what is registered NOW -- including commands from
// plugins that loaded after this one.
//
// Sessionless<HarnessCommand>: /help reads only the registry, so it executes
// with a null session ref -- that is what lets it answer on the TUI's
// sessionless tabs (a tab with no session yet) instead of forcing one into
// existence just to list commands.
class HelpCommand : public Sessionless<HarnessCommand> {
public:
    explicit HelpCommand(const minimal::commands::CommandRegistry& registry)
        : registry_(registry) {}

    std::string_view Name() const override { return "help"; }
    std::string_view Summary() const override { return "List commands, or explain one"; }
    std::string_view Usage() const override { return "/help [command]"; }
    bool RunsBesideTurn() const override { return true; }

    // Over the EFFECTIVE catalog: this session's project commands included,
    // with the same shadowing rule dispatch applies -- so /help never lists a
    // command that would not run, nor misses one that would. Sessionless (no
    // project scope yet), project_commands() is null and this is the global
    // registry alone.
    CommandResult Execute(CommandContext& context, const CommandArgs& args) override {
        const minimal::commands::CommandRegistry* project = context.project_commands();
        const minimal::commands::ReplaceableSnapshot replaceable = registry_.Snapshot();
        if (!args.positional.empty()) {
            const std::string& wanted = args.positional.front();
            const Command* command =
                minimal::commands::FindEffective(registry_, replaceable, project, wanted);
            if (command == nullptr) {
                return CommandResult::Error("unknown command: /" + wanted);
            }
            std::ostringstream out;
            out << command->Usage() << "\n  " << command->Summary();
            if (command->RequiresConfirmation()) out << "\n  (asks for confirmation first)";
            return CommandResult::Ok(out.str());
        }

        std::ostringstream out;
        for (const auto& entry :
             minimal::commands::EffectiveCatalog(registry_, replaceable, project)) {
            out << "/" << entry.surface << "  -  " << entry.command->Summary() << "\n";
        }
        return CommandResult::Ok(out.str());
    }

private:
    const minimal::commands::CommandRegistry& registry_;
};

std::string JoinNames(const std::vector<std::string>& names) {
    std::string out;
    for (const auto& name : names) {
        if (!out.empty()) out += ", ";
        out += name;
    }
    return out;
}

// /reload's answer: what changed, what it costs, what did not load, and the
// sessions it left alone.
CommandResult FormatReload(const minimal::commands::PromptReload& reload) {
    std::string problems;
    for (const auto& cache : reload.caches) {
        for (const auto& problem : cache.problems) {
            problems += "\n  " + cache.name + ": " + problem;
        }
    }
    std::string launched;
    if (!reload.launched_sessions.empty()) {
        launched = "\nnot reloaded (sessions this one launched; /reload in their tabs): " +
                   JoinNames(reload.launched_sessions);
    }
    if (!reload.error.empty()) {
        return CommandResult::Error("reload failed: " + reload.error +
                                    (reload.partial
                                         ? "; the session is left part-way between its old and "
                                           "new prompt and tools"
                                         : "; the session keeps its previous prompt and tools") +
                                    (problems.empty() ? "" : "\nalso:" + problems) + launched);
    }

    std::string out;
    if (!reload.request_changed()) {
        out = "this session's prompt and tools are unchanged; the prompt cache is kept";
    } else {
        out = "reloaded:";
        if (reload.system_changed) {
            out += "\n  system prompt: " + std::to_string(reload.system_bytes_before) + " -> " +
                   std::to_string(reload.system_bytes_after) + " bytes";
        }
        if (!reload.sections_changed.empty()) {
            out += "\n  context sections changed: " + JoinNames(reload.sections_changed);
        }
        if (!reload.sections_added.empty()) {
            out += "\n  context sections added: " + JoinNames(reload.sections_added);
        }
        if (!reload.sections_removed.empty()) {
            out += "\n  context sections removed: " + JoinNames(reload.sections_removed);
        }
        if (!reload.tools_added.empty()) out += "\n  tools added: " + JoinNames(reload.tools_added);
        if (!reload.tools_removed.empty()) {
            out += "\n  tools removed: " + JoinNames(reload.tools_removed);
        }
        if (!reload.tools_changed.empty()) {
            out += "\n  tool definitions changed: " + JoinNames(reload.tools_changed);
        }
        if (reload.next_request_tokens) {
            out += "\nthe next request re-sends about " +
                   std::to_string(*reload.next_request_tokens) + " tokens without the prompt cache";
        } else {
            out += "\nthe next request re-sends it all without the prompt cache";
        }
    }
    // Not part of the request -- the summarizer's own -- so it never costs
    // the cache, but it is news.
    if (reload.compression_prompt_changed) out += "\ncompaction prompt: re-read";
    if (reload.compaction_strategy_before != reload.compaction_strategy_after) {
        const auto name = [](const std::string& strategy) {
            return strategy.empty() ? std::string("built-in") : strategy;
        };
        out += "\ncompaction strategy: " + name(reload.compaction_strategy_before) + " -> " +
               name(reload.compaction_strategy_after);
    }
    for (const auto& cache : reload.caches) {
        for (const auto& change : cache.changed) out += "\n" + cache.name + ": " + change;
    }
    if (!problems.empty()) out += "\nnot loaded:" + problems;
    return CommandResult::Ok(out + launched);
}

// /reload: the session's prompt and tools rebuilt from the files on disk.
// FENCED -- typed mid-turn it pauses the turn at its next tool-call return,
// applies everything at once there, and lets the turn continue: a reload
// waiting for a long turn to end would land after the moment it was asked
// for. The model is not told; the answer tells the person what it cost.
class ReloadCommand : public HarnessCommand {
public:
    std::string_view Name() const override { return "reload"; }
    std::string_view Summary() const override {
        return "Re-read this session's agent preset, prompts, skills and commands from disk";
    }
    std::string_view Usage() const override { return "/reload"; }
    bool FencesTurn() const override { return true; }

    CommandResult Execute(CommandContext& context, const CommandArgs& args) override {
        if (!args.positional.empty()) return CommandResult::Error("usage: /reload");
        return FormatReload(context.session().ReloadPrompt());
    }
};

class CompactCommand : public LLMCommand {
public:
    std::string_view Name() const override { return "compact"; }
    std::string_view Summary() const override {
        return "Summarize the older half of the conversation";
    }
    std::string_view Usage() const override { return "/compact [prompt]"; }

    CommandResult Execute(CommandContext& context, const CommandArgs& args) override {
        if (args.positional.size() > 1) {
            return CommandResult::Error("usage: /compact [prompt]");
        }
        // A named prompt is resolved by the registry -- same bare-filename rule
        // and same prompts/ directory a preset frontmatter `compression_prompt:`
        // value uses -- so a miss or a traversal is a clean command error, not a
        // half-configured compaction. The override rides THIS invocation only.
        std::string prompt;
        if (!args.positional.empty()) {
            try {
                prompt = context.presets().ResolveCompressionPrompt(args.positional.front());
            } catch (const std::exception& error) {
                return CommandResult::Error(error.what());
            }
            if (prompt.empty()) {
                // An empty body would short-circuit compact_messages into
                // disabling compaction; saying so here is the honest answer.
                return CommandResult::Error(
                    "compression prompt '" + args.positional.front() + "' is empty");
            }
        }
        const auto folded = context.session().CompactNow(prompt);
        if (!folded) {
            // The reason is already in the log at the point it was decided --
            // repeating a guess here would be a second, possibly wrong, story.
            return CommandResult::Error(
                "nothing to compact (too little history, no compaction prompt, or the summarizer "
                "already failed this turn -- see the log)");
        }
        return CommandResult::Ok("compacted the oldest " + std::to_string(*folded) +
                                 " messages into one summary");
    }
};

class ClearCommand : public HarnessCommand {
public:
    std::string_view Name() const override { return "clear"; }
    std::string_view Summary() const override {
        return "Forget the conversation so far (the transcript is kept)";
    }
    std::string_view Usage() const override { return "/clear"; }
    // Destroys context the user cannot get back into the model, so it asks --
    // even though the durable record survives.
    bool RequiresConfirmation() const override { return true; }

    CommandResult Execute(CommandContext& context, const CommandArgs&) override {
        const auto dropped = context.session().ClearHistory();
        // The store is untouched, the same rule compaction follows: what the
        // model sees and what scrollback shows are different things.
        return CommandResult::Ok("cleared " + std::to_string(dropped) +
                                 " messages from context; the transcript is unchanged");
    }
};

// The "bare form opens a picker, argument form acts" shape shared by /agent,
// /model (the mcp plugin's /mcp and the subagents plugin's /subagent-model
// follow it too). The
// catalog sees the command AS A WHOLE as view-capable (Display()/
// ViewHint()); each INVOCATION opens the picker
// only when it has no arguments -- the argument form is a direct action with
// nothing to show, and before DisplayFor existed a successful switch
// re-opened the picker it was just answered from. `PickerView()` is the one
// place the client view id is written.
template <typename Base>
class PickerCommand : public Base {
public:
    virtual std::string_view PickerView() const = 0;

    minimal::commands::CommandDisplay Display() const final {
        return minimal::commands::CommandDisplay::kView;
    }
    std::string_view ViewHint() const final { return PickerView(); }
    minimal::commands::CommandDisplay DisplayFor(const CommandArgs& args) const final {
        return args.positional.empty() ? minimal::commands::CommandDisplay::kView
                                       : minimal::commands::CommandDisplay::kStatus;
    }
    std::string_view ViewHintFor(const CommandArgs& args) const final {
        return args.positional.empty() ? PickerView() : std::string_view{};
    }
    // The bare form only asks the client to open its picker -- it touches no
    // session state, so it answers beside a live turn instead of queueing
    // behind it. The argument form keeps the command's own RunsBesideTurn().
    bool RunsBesideTurnFor(const CommandArgs& args) const final {
        return args.positional.empty() || this->RunsBesideTurn();
    }
};

// The hint a miss gets here: the picker this plugin's bare /model opens.
constexpr std::string_view kModelListHint = " (run /model with no arguments for the list)";

// Switches THIS session to `ref` through core's switch (the one the wire's
// SetModel runs too): recorded as the session's own choice, so a later /agent
// keeps it. `ok_message` replaces core's on success.
CommandResult SwitchModel(CommandContext& context, const minimal::common::ModelRef& ref,
                          std::string ok_message) {
    auto result = minimal::commands::SelectModel(context.session(), context.presets(), ref);
    if (result.status != CommandResult::Status::kOk) {
        result.message += kModelListHint;
        return result;
    }
    return CommandResult::Ok(std::move(ok_message));
}

// Bare `/agent` opens the picker (display=View, view_hint="agents"), same
// shape as SessionsCommand below: the command itself carries no data, the
// client fetches the preset list itself over ListAgentPresets. With a name it
// switches, exactly as before. RunsBesideTurn() stays false (the default): it
// describes the command as a whole, and the by-name branch mutates session
// state via ApplyPreset. The bare form answers beside a live turn anyway, via
// PickerCommand's RunsBesideTurnFor -- it touches nothing.
class AgentCommand : public PickerCommand<HarnessCommand> {
public:
    std::string_view Name() const override { return "agent"; }
    std::string_view Summary() const override { return "Switch agent preset, or open the picker"; }
    std::string_view Usage() const override { return "/agent [name|default]"; }
    std::string_view PickerView() const override { return "agents"; }

    CommandResult Execute(CommandContext& context, const CommandArgs& args) override {
        if (args.positional.empty()) {
            return CommandResult::Ok("agent list requested");
        }
        if (args.positional.size() > 1) {
            return CommandResult::Error("usage: /agent [name|default]");
        }
        std::string name = args.positional.front();
        if (name == "default") {
            // The preset a new session here starts on now, as /model default
            // takes the default model: "default" names the default, as it
            // does for /model.
            const auto resolved =
                context.presets().DefaultAgentPreset(context.session().project_root());
            if (!resolved) {
                return CommandResult::Error("there is no default agent (settings.json "
                                            "default_agent_preset is unset or does not resolve, "
                                            "and there is no single preset to fall back on) -- "
                                            "pick one with /agent");
            }
            name = *resolved;
        }
        // Core's switch, the one a client's picker applies over the wire:
        // switching agents never switches models -- the session's chosen
        // model (or the one it runs) carries over.
        return minimal::commands::SelectAgentPreset(context.session(), context.presets(), name);
    }
};

// Bare /model opens the client's model picker (display=View, view_hint
// "models"), the same shape as AgentCommand's bare form: the command itself
// carries no data, the client fetches the model list itself over ListModels.
// "/model <provider>/<model>" is a direct switch, unchanged. RunsBesideTurn() stays
// false for the same reason AgentCommand's does; the bare form still answers
// beside a live turn (PickerCommand::RunsBesideTurnFor).
class ModelCommand : public PickerCommand<HarnessCommand> {
public:
    std::string_view Name() const override { return "model"; }
    std::string_view Summary() const override {
        return "Switch model, or open the model picker";
    }
    std::string_view Usage() const override { return "/model [provider/model|default]"; }
    std::string_view PickerView() const override { return "models"; }

    CommandResult Execute(CommandContext& context, const CommandArgs& args) override {
        if (args.positional.empty()) {
            return CommandResult::Ok("model list requested");
        }
        if (args.positional.size() > 1) {
            return CommandResult::Error("usage: /model [provider/model|default]");
        }
        const std::string& text = args.positional.front();
        if (text == "default") {
            // Back to the default model: the session's own choice is cleared,
            // so a later /agent keeps following the default.
            auto result =
                minimal::commands::SelectModel(context.session(), context.presets(), std::nullopt);
            if (result.status != CommandResult::Status::kOk) {
                result.message += " -- pick one with /model";
            }
            return result;
        }
        const auto ref = minimal::common::SplitModelRef(text);
        if (!ref) {
            return CommandResult::Error("'" + text +
                                        "' must be <provider>/<model> (e.g. local/qwen4) or "
                                        "'default' (or run /model with no arguments)");
        }
        return SwitchModel(context, *ref, "model: " + text);
    }
};

// The effort-variant switcher (docs/CONFIGURATION.md's "reasoning-effort
// variants"): `<model>@<name>` siblings are declared in providers.json or
// synthesized by discovery, and /think flips the CURRENT session between them
// without re-picking a model. Reads the session's current model ref, strips any
// existing @suffix at the LAST '@' (SplitVariantSuffix -- the same rule Resolve
// applies), and rebuilds the ref against the base. "/think off" drops the
// suffix entirely (back to the base model); "/think <name>" resolves
// <provider>/<base>@<name>, which is a MISS for an undeclared name -- reported
// with the declared list, the DescribeModels habit, never a guess.
//
// Persistence: when a /model choice is in force the variant replaces it,
// through core's model switch as /model does, and survives /agent;
// otherwise only the running preset's model changes, and a later /agent
// resolves its own model as usual (see SwitchTo). There is
// deliberately no picker form: the bare /think answer is the list, and a
// session's variants are a short hand-written set -- a client picker would be
// surface ahead of need.
class ThinkCommand : public HarnessCommand {
public:
    std::string_view Name() const override { return "think"; }
    std::string_view Summary() const override {
        return "Switch reasoning-effort variant of the current model";
    }
    std::string_view Usage() const override { return "/think [variant|off]"; }

    CommandResult Execute(CommandContext& context, const CommandArgs& args) override {
        if (args.positional.size() > 1) return CommandResult::Error("usage: /think [variant|off]");
        const config::ModelRef current = context.session().preset_snapshot().model_ref;
        if (current.provider.empty() || current.model.empty()) {
            return CommandResult::Error("no model is active for this session yet");
        }

        const auto [base_id, current_variant] =
            config::SplitVariantSuffix(current.model);
        const std::vector<std::string> declared =
            context.providers().VariantsOf(config::ModelRef{current.provider, base_id});

        if (args.positional.empty()) {
            if (declared.empty()) {
                return CommandResult::Ok(
                    "model '" + current.str() +
                    "' declares no reasoning variants; declare them with a \"variants\" "
                    "block in providers.json (or discovery may supply them)");
            }
            std::string list;
            for (const auto& name : declared) {
                list += std::string(name == current_variant ? " *" : "  ") + name;
                list += name == current_variant ? " (current)" : "";
                list += "\n";
            }
            return CommandResult::Ok("variants of " + current.provider + "/" + base_id +
                                     ":\n" + list + "/think <variant> to switch, /think off "
                                     "for the base model");
        }

        const std::string& wanted = args.positional.front();
        // "off" is the hardcoded reset UNLESS the model's own providers.json
        // "variants" list declares a variant actually NAMED "off" -- an
        // unusual but valid free-form name, and the declared list wins over
        // the built-in meaning so it stays reachable by name.
        const bool declares_off =
            std::find(declared.begin(), declared.end(), "off") != declared.end();
        if (wanted == "off" && !declares_off) {
            if (current_variant.empty()) {
                return CommandResult::Ok("reasoning variant: none (base model already active)");
            }
            return SwitchTo(context, config::ModelRef{current.provider, base_id},
                            "reasoning variant: off (base model " + base_id + ")");
        }

        if (!declared.empty() &&
            std::find(declared.begin(), declared.end(), wanted) == declared.end()) {
            std::string list;
            for (const auto& name : declared) list += " " + name;
            return CommandResult::Error("unknown variant '" + wanted + "' for " +
                                        current.provider + "/" + base_id +
                                        " (declared:" + list + ")");
        }
        // An undeclared name on a model with no declared variants at all still
        // goes through Resolve: the error comes back from the config with the
        // model-listing suggestion, which is honest for a discover-entry whose
        // variants live behind a lazy fetch.
        return SwitchTo(context, config::ModelRef{current.provider, base_id + "@" + wanted},
                        "reasoning variant: " + wanted);
    }

private:
    // Pins only what was already pinned. With a /model choice in force the
    // variant replaces it (it IS that choice, at another effort) -- recorded.
    // Without one the preset's model is swapped in place and nothing is
    // recorded: no /model choice is invented. A later /agent carries the
    // current model over either way (switching agents never switches
    // models), and subagents inherit it: spawn falls back to the parent's
    // preset().model_ref.
    static CommandResult SwitchTo(CommandContext& context, const config::ModelRef& ref,
                                  std::string ok_message) {
        if (context.session().model_override()) {
            return SwitchModel(context, ref, std::move(ok_message));
        }
        const auto model = context.providers().Resolve(ref);
        if (model == nullptr) {
            return CommandResult::Error("unknown model '" + ref.str() + "'" +
                                        std::string(kModelListHint));
        }
        auto preset = context.session().preset();
        minimal::agent::ApplyModel(preset, *model);
        // As core's switch checks: a provider ApplyPreset could not reach
        // keeps the previous model, and the user is told why.
        if (const std::string refusal = context.session().ApplyPreset(std::move(preset));
            !refusal.empty()) {
            return CommandResult::Error("model '" + ref.str() + "' could not be applied (" +
                                        refusal + "); the session keeps '" +
                                        context.session().preset().model_ref.str() + "'");
        }
        return CommandResult::Ok(std::move(ok_message));
    }
};

// The result is the interface: display=View with view_hint="sessions" tells the
// client to open its session picker, which fetches its own list over
// ListSessions -- the command itself carries no data to show. RunsBesideTurn because
// it touches nothing, so it answers beside a live turn. The message exists for
// a client with no picker (headless): display only governs WHERE a result
// surfaces, never whether it is answered.
//
// Sessionless<HarnessCommand>: the point of /sessions is exactly that it needs
// no session -- the demonstrated "0-message junk session" bug was the TUI
// creating one just to run this command on the empty welcome app. With the
// Sessionless<> mixin it dispatches sessionless instead.
class SessionsCommand : public Sessionless<HarnessCommand> {
public:
    std::string_view Name() const override { return "sessions"; }
    std::string_view Summary() const override { return "Open the session picker"; }
    std::string_view Usage() const override { return "/sessions"; }
    bool RunsBesideTurn() const override { return true; }
    minimal::commands::CommandDisplay Display() const override {
        return minimal::commands::CommandDisplay::kView;
    }
    std::string_view ViewHint() const override { return "sessions"; }

    CommandResult Execute(CommandContext&, const CommandArgs&) override {
        return CommandResult::Ok("session list requested");
    }
};

// /rename <name>: renames THIS session (RunsBesideTurn: it runs on the
// command pool, beside a live turn -- the name is the stored row's, not the
// turn's). The name is the raw tail verbatim, so it may contain spaces. The
// session persists the name first (name_source='explicit' -- a USER rename
// wins over any previous name and makes a later titler pass skip the session),
// then notifies attached clients via a partial SessionMetadataEvent; the tab
// label refresh needs nothing from this result beyond the acknowledgement.
class RenameCommand : public HarnessCommand {
public:
    std::string_view Name() const override { return "rename"; }
    std::string_view Summary() const override { return "Rename this session's tab"; }
    std::string_view Usage() const override { return "/rename <name>"; }
    bool RunsBesideTurn() const override { return true; }

    CommandResult Execute(CommandContext& context, const CommandArgs& args) override {
        // raw is everything after the command name, verbatim (CommandArgs):
        // splitting positional tokens would collapse the whitespace a name may
        // legitimately contain. Trim the edges only.
        const char* whitespace = " \t";
        const std::string& raw = args.raw;
        const auto first = raw.find_first_not_of(whitespace);
        if (first == std::string::npos) {
            return CommandResult::Error("usage: /rename <name>");
        }
        const auto last = raw.find_last_not_of(whitespace);
        const std::string name = raw.substr(first, last - first + 1);
        if (!context.session().RenameSession(name)) {
            return CommandResult::Error("rename failed (the session may be gone -- see the log)");
        }
        return CommandResult::Ok("renamed to: " + name);
    }
};

// /retention [CLASS]: how long this session's transcript is kept. Bare, it
// names the class, where it came from and the classes there are; with a
// class, it sets it -- a child session's own (it took its root's class when it
// started, then keeps its own). RunsBesideTurn like /rename: it changes the
// stored row, not the turn, so it runs beside one.
class RetentionCommand : public HarnessCommand {
public:
    std::string_view Name() const override { return "retention"; }
    std::string_view Summary() const override {
        return "Show or set how long this session is kept";
    }
    std::string_view Usage() const override { return "/retention [class]"; }
    bool RunsBesideTurn() const override { return true; }

    CommandResult Execute(CommandContext& context, const CommandArgs& args) override {
        auto& session = context.session();
        if (args.positional.size() > 1) return CommandResult::Error("usage: /retention [class]");
        if (args.positional.size() == 1) {
            std::string error;
            if (!session.SetRetention(args.positional[0], &error)) {
                return CommandResult::Error("retention not changed: " + error);
            }
        }
        const auto info = session.Retention();
        if (!info) return CommandResult::Error("retention is not available for this session");
        std::string text = "kept under '" + info->retention_class + "' (" +
                           Describe(info->seconds, info->unknown) + "; set by " +
                           (info->source.empty() ? std::string("default") : info->source) + ")";
        if (args.positional.empty()) {
            text += "\nclasses:";
            for (const auto& entry : info->classes) {
                text += "\n  " + entry.name + "  " + Describe(entry.seconds, false);
            }
            text += "\nchange it with /retention <class>";
        }
        return CommandResult::Ok(text);
    }

private:
    static std::string Describe(std::int64_t seconds, bool unknown) {
        if (unknown) return "not defined any more: kept until it is";
        if (seconds < 0) return "kept forever";
        if (seconds == 0) return "purged when the session ends";
        return "purged " + Span(seconds) + " after its last activity";
    }
    static std::string Span(std::int64_t seconds) {
        // NOLINTBEGIN(readability-magic-numbers) -- the calendar's units.
        constexpr std::int64_t kMinute = 60;
        constexpr std::int64_t kHour = 60 * kMinute;
        constexpr std::int64_t kDay = 24 * kHour;
        // NOLINTEND(readability-magic-numbers)
        if (seconds % kDay == 0) return std::to_string(seconds / kDay) + "d";
        if (seconds % kHour == 0) return std::to_string(seconds / kHour) + "h";
        return std::to_string((seconds + kMinute - 1) / kMinute) + "m";
    }
};

// Bare /subagents opens the client's subagent picker (display=View, view_hint
// "subagents"), the same shape as /sessions: the command carries no data, the
// client fetches the FOCUSED session's runs over ListSessions(children_of).
// RunsBesideTurn so it
// answers beside a live turn and on a nested subagent's tab (listing that
// child's own spawns).
class SubagentsCommand : public HarnessCommand {
public:
    std::string_view Name() const override { return "subagents"; }
    std::string_view Summary() const override { return "List this session's subagents"; }
    std::string_view Usage() const override { return "/subagents"; }
    bool RunsBesideTurn() const override { return true; }
    minimal::commands::CommandDisplay Display() const override {
        return minimal::commands::CommandDisplay::kView;
    }
    std::string_view ViewHint() const override { return "subagents"; }

    CommandResult Execute(CommandContext&, const CommandArgs&) override {
        return CommandResult::Ok("subagent list requested");
    }
};

// /permissions -- what gates THIS session, and why. Bare: the effective
// policy (run mode, category modes, per-tool rules, pattern counts, MCP) and
// the grants held for the run (every session of the unit shares them).
// `revoke <key>|all` drops grants, for the whole unit. `check <tool>
// <json-input>` is a dry run through the real gate (ToolExecutor::Explain):
// the mode, the rule that decided it, and whether held grants would answer
// an Ask -- no prompt, no hook, nothing executed.
//
// Not RunsBesideTurn: the grant set and the policy belong to the session worker
// (Prepare mutates grants, ApplyPreset swaps the policy), so every branch
// runs there, at a turn boundary.
class PermissionsCommand : public HarnessCommand {
public:
    std::string_view Name() const override { return "permissions"; }
    std::string_view Summary() const override {
        return "Show this session's permission rules and grants; revoke grants; dry-run a call";
    }
    std::string_view Usage() const override {
        return "/permissions [revoke <key>|all] [check <tool> <json-input>]";
    }

    CommandResult Execute(CommandContext& context, const CommandArgs& args) override {
        auto& executor = context.session().permissions();
        if (args.positional.empty()) return CommandResult::Ok(Describe(executor));

        const std::string& verb = args.positional.front();
        if (verb == "revoke") {
            if (args.positional.size() != 2) {
                return CommandResult::Error("usage: /permissions revoke <key>|all");
            }
            if (args.positional[1] == "all") {
                return CommandResult::Ok("revoked " + std::to_string(executor.RevokeAllGrants()) +
                                         " grant(s)");
            }
            if (!executor.RevokeGrant(args.positional[1])) {
                return CommandResult::Error("no such grant held: " + args.positional[1]);
            }
            return CommandResult::Ok("revoked " + args.positional[1]);
        }
        if (verb == "check") return Check(context, executor, args);
        return CommandResult::Error("usage: " + std::string(Usage()));
    }

private:
    static std::string Describe(const minimal::tools::PermissionInspector& executor) {
        using minimal::tools::mode_name;
        const auto& policy = executor.policy();
        std::ostringstream out;
        out << "run mode: " << minimal::config::ToString(executor.run_mode()) << "\n";
        // Every spec-governed tool's rule, with where its mode came from (a
        // plugin's default, plugins.d, the preset).
        for (const auto& line : minimal::tools::DescribeRules(policy.tools)) out << line << "\n";
        if (policy.operator_only) {
            out << "(project preset: may only narrow the operator's rules)\n";
        }
        // Each permission model describes its own layer; core knows none of
        // their shapes.
        for (const auto& bound : executor.permission_models()) {
            const std::string line = bound.model->Describe(bound.layer.get());
            if (!line.empty()) out << bound.name << ": " << line << "\n";
        }
        const auto grants = executor.granted_keys();
        out << "grants for this run, every session in it (" << grants.size() << ")";
        for (const auto& key : grants) out << "\n  " << key;
        return out.str();
    }

    static CommandResult Check(CommandContext& context, minimal::tools::PermissionInspector& executor,
                               const CommandArgs& args) {
        if (args.positional.size() < 2) {
            return CommandResult::Error("usage: /permissions check <tool> <json-input>");
        }
        const std::string& tool = args.positional[1];
        // The input is everything after the tool name. JSON carries spaces the
        // tokenizer split on, so the raw tail is authoritative; rejoining the
        // positional tokens is the fallback for callers that set no raw.
        std::string tail;
        if (!args.raw.empty()) {
            constexpr std::string_view kCheck = "check";
            auto at = args.raw.find(kCheck);
            at = at == std::string::npos ? std::string::npos
                                         : args.raw.find(tool, at + kCheck.size());
            if (at != std::string::npos) tail = args.raw.substr(at + tool.size());
        }
        // No raw tail, or one the tool name could not be found in (quoted
        // differently): rejoin the tokens rather than check an empty input.
        if (tail.empty()) {
            for (std::size_t i = 2; i < args.positional.size(); ++i) {
                tail += " " + args.positional[i];
            }
        }
        nlohmann::json input = nlohmann::json::object();
        if (tail.find_first_not_of(" \t") != std::string::npos) {
            // Recursive descent with no depth limit of its own: a deep enough
            // input would overflow the worker's stack.
            if (!llm::JsonDepthWithinLimit(tail)) {
                return CommandResult::Error("input is not JSON: nested too deeply");
            }
            try {
                input = nlohmann::json::parse(tail);
            } catch (const std::exception& error) {
                return CommandResult::Error(std::string("input is not JSON: ") + error.what());
            }
        }
        minimal::tools::ToolContext ctx(context.logger());
        ctx.session_id = context.session().session_id();
        ctx.project_root = context.session().project_root();
        // A rule whose subject is a preset (a spawn's target) reads its
        // key, and a rule or a disclosure may read the state the preset
        // bound for the tool's plugin, as the live gate hands it.
        const auto preset = context.session().preset_snapshot();
        ctx.preset_key = preset.key;
        bool grants_satisfy = false;
        std::optional<minimal::tools::PermissionVerdict> verdict;
        try {
            verdict = executor.Explain(tool, input, ctx, &grants_satisfy, &preset.plugin_states);
        } catch (const std::exception& error) {
            return CommandResult::Error(std::string("the tool rejected this input: ") +
                                        error.what());
        }
        if (!verdict) return CommandResult::Error("no such tool: " + tool);
        std::string answer = tool + ": " + std::string(minimal::tools::mode_name(verdict->mode)) +
                             " -- " + verdict->reason;
        if (grants_satisfy) answer += " (held grants answer it: runs without a prompt)";
        if (verdict->mode == minimal::tools::PermissionMode::Ask && !verdict->ask_grantable) {
            answer += " (no grant answers it: always prompts, grants or not)";
        }
        return CommandResult::Ok(answer);
    }
};

// /secret set <name> <value> [--host H]... | import [--type F] <path> | list |
// delete <name> -- the operator's named secrets in <data dir>/secrets.json
// (config/secrets.hpp), referenced from any key field as "secret:<name>". Core
// never writes config; a command plugin writing the SECRETS file outside the
// seeded config dir is the sanctioned shape. The resolver reads the file per
// use, so a change reaches the next request with no restart.
//
// `import` reads a credential file a service handed out and stores what the
// importer for its format returns (config/secret_importer.hpp). The formats are
// plugins' SecretImporters, Provided as core.secret_import.<type> and found
// per invocation, so an importer from a plugin loaded after this one counts.
//
// Sessionless AND RunsBesideTurn: storing a key is exactly what a user does
// BEFORE any session exists, and it never touches the conversation path, so
// it needs no turn boundary -- it still writes a file: the
// read-modify-write runs inline on the RPC thread under its own cross-process
// lock, the same shape any read-only catalog fetch on the RPC thread uses.
// Without the RunsBesideTurn answer, DispatchSessionless refuses a Sessionless
// command with the session-required wording.
class SecretCommand : public Sessionless<HarnessCommand> {
public:
    // `services` (nullable: a test, a host without the seam) is where the
    // importers are Provided; read at use time, after plugin load.
    explicit SecretCommand(const plugins::ServiceRegistry* services) : services_(services) {}

    std::string_view Name() const override { return "secret"; }
    std::string_view Summary() const override {
        return "Store, import, list or delete a named secret (referenced as secret:<name>)";
    }
    std::string_view Usage() const override {
        return "/secret set <name> <value> [--host <host[:port] | v6 | [v6][:port]>]... | "
               "import [--type <format>] <path> | list | delete <name>";
    }
    bool RunsBesideTurn() const override { return true; }
    bool SensitiveArgs() const override { return true; }

    CommandResult Execute(CommandContext& context, const CommandArgs& args) override {
        const auto& words = args.positional;
        const std::string verb = words.empty() ? "" : words[0];
        if (verb == "list" && words.size() == 1) return List();
        if (verb == "import") return Import(context, args);
        if (verb == "set" && words.size() >= 3) {
            std::vector<std::string> hosts;
            for (std::size_t i = 3; i < words.size(); i += 2) {
                if (words[i] != "--host" || i + 1 >= words.size() || words[i + 1].empty()) {
                    return CommandResult::Error("usage: " + std::string(Usage()));
                }
                if (!ValidHost(words[i + 1])) {
                    return CommandResult::Error("--host takes host, host:port, an IPv6 "
                                                "address (bare or [v6]) or [v6]:port (not a "
                                                "URL): '" +
                                                config::QuotedForMessage(words[i + 1]) + "'");
                }
                hosts.push_back(words[i + 1]);
            }
            if (!ValidName(words[1]) || words[2].empty()) {
                return CommandResult::Error(
                    "invalid secret name or value (a name is non-empty, without ':', spaces or "
                    "control characters, and does not start with //)");
            }
            return Store(words[1], words[2], hosts, [&](bool) {
                return std::string("stored secret '") + words[1] + "'" +
                       (hosts.empty() ? "" : " (bound to its hosts)") +
                       " -- reference it as secret:" + words[1];
            });
        }
        if (verb == "delete" && words.size() == 2) {
            const std::string& name = words[1];
            // A // key is the file's comment, not a secret.
            // Echoed on one line whatever was typed (a hand-made name may
            // hold control bytes ValidName now refuses).
            const std::string shown = common::FoldControls(name);
            if (name.starts_with("//")) return CommandResult::Error("no secret '" + shown + "'");
            std::optional<std::string> missing;
            auto result = Update(name, [&](nlohmann::json& doc) {
                if (doc.erase(name) == 0) missing = "no secret '" + shown + "'";
                return "deleted secret '" + shown + "'";
            });
            if (missing && result.status == CommandResult::Status::kOk) {
                return CommandResult::Error(*missing);
            }
            return result;
        }
        return CommandResult::Error("usage: " + std::string(Usage()));
    }

private:
    struct NamedImporter {
        std::string type;  // the service name's suffix: what --type takes
        const config::SecretImporter* importer = nullptr;
    };

    // No control byte: the name is echoed in results and /secret list. Not a
    // "//" comment key either, which the store keeps but nothing reads.
    static bool ValidName(const std::string& name) {
        return !name.empty() && !name.starts_with("//") &&
               std::none_of(name.begin(), name.end(), [](unsigned char c) {
                   return c == ':' || std::isspace(c) != 0 || std::iscntrl(c) != 0;
               });
    }

    // host or host:port only: a URL here would never match a destination, and
    // every use of the secret would be refused.
    // No whitespace or control byte either: the host is printed back in the
    // result, where a newline would forge a line.
    // The store's own rule (config::ValidHostSpec): a spec it would refuse
    // to load must not be written.
    static bool ValidHost(const std::string& host) { return config::ValidHostSpec(host); }

    static std::string Join(const std::vector<std::string>& items) {
        std::string out;
        for (const auto& item : items) out += (out.empty() ? "" : ", ") + item;
        return out;
    }

    std::vector<NamedImporter> Importers() const {
        std::vector<NamedImporter> out;
        if (services_ == nullptr) return out;
        const std::string_view prefix = config::kSecretImporterServicePrefix;
        for (const auto& name : services_->NamesWithPrefix(prefix)) {
            out.push_back({name.substr(prefix.size()),
                           static_cast<const config::SecretImporter*>(services_->Find(name))});
        }
        return out;
    }

    // The path as typed: everything after the first `skip` words, so a path
    // with spaces survives (the client splits on whitespace and keeps the raw
    // tail). Without a raw tail (a caller that sets none), the words rejoined.
    static std::string PathArgument(const CommandArgs& args, std::size_t skip) {
        if (args.raw.empty()) {
            std::string out;
            for (std::size_t i = skip; i < args.positional.size(); ++i) {
                out += (out.empty() ? "" : " ") + args.positional[i];
            }
            return out;
        }
        const std::string& raw = args.raw;
        const auto is_space = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
        std::size_t at = 0;
        for (std::size_t word = 0; word <= skip; ++word) {
            while (at < raw.size() && is_space(raw[at])) ++at;
            if (word == skip) break;
            while (at < raw.size() && !is_space(raw[at])) ++at;
        }
        std::size_t end = raw.size();
        while (end > at && is_space(raw[end - 1])) --end;
        return raw.substr(at, end - at);
    }

    // Resolved the way the file tools resolve a path: `~/` is $HOME, a
    // relative path is under the session's project directory. The command runs
    // in the server, whose own working directory means nothing to the user, so
    // a relative path on a tab with no session is refused, not guessed.
    static std::optional<std::filesystem::path> ResolvePath(CommandContext& context,
                                                           const std::string& given,
                                                           std::string& error) {
        std::string text = given;
        if (text == "~" || text.rfind("~/", 0) == 0) {
            const auto home = common::LookupEnv("HOME");
            if (!home) {
                error = "HOME is not set, so '" + common::FoldControls(given) +
                        "' cannot be resolved; give an absolute path";
                return std::nullopt;
            }
            text = *home + text.substr(1);
        }
        std::filesystem::path path(text);
        if (path.is_relative()) {
            const std::filesystem::path root =
                context.has_session() ? context.session().project_root() : std::filesystem::path();
            if (root.empty()) {
                error = "'" + common::FoldControls(given) +
                        "' is relative and there is no session directory to resolve it against; "
                        "give an absolute or ~/ path";
                return std::nullopt;
            }
            path = root / path;
        }
        return path.lexically_normal();
    }

    CommandResult Import(CommandContext& context, const CommandArgs& args) const {
        const auto& words = args.positional;
        std::size_t next = 1;
        std::optional<std::string> type;
        if (words.size() > next && words[next] == "--type") {
            if (words.size() <= next + 1) return CommandResult::Error("usage: " + std::string(Usage()));
            type = words[next + 1];
            next += 2;
        }
        if (words.size() <= next) return CommandResult::Error("usage: " + std::string(Usage()));
        // A trailing --type with no format after it: not part of the path.
        if (!type && words.size() > next + 1 && words.back() == "--type") {
            return CommandResult::Error("usage: " + std::string(Usage()));
        }
        std::string given = PathArgument(args, next);
        // `--type <format>` after the path, too: taken off the path's end
        // rather than read as part of a file name.
        if (!type && words.size() >= next + 3 && words[words.size() - 2] == "--type") {
            type = words.back();
            const auto at = given.rfind("--type");
            if (at != std::string::npos && at > 0) {
                given.erase(at);
                while (!given.empty() && std::isspace(static_cast<unsigned char>(given.back())) != 0) {
                    given.pop_back();
                }
            }
        }

        // Before the file is touched: with no format to read it as, whether
        // it exists is beside the point.
        const auto importers = Importers();
        if (importers.empty()) {
            return CommandResult::Error(
                "no loaded plugin imports secret files, so there is no format to read " +
                common::FoldControls(given) +
                " as; store the key with /secret set");
        }
        std::vector<std::string> known;
        for (const auto& named : importers) known.push_back(named.type);
        const NamedImporter* chosen = nullptr;
        if (type) {
            for (const auto& named : importers) {
                if (named.type == *type) chosen = &named;
            }
            if (chosen == nullptr) {
                return CommandResult::Error("unknown format '" + common::FoldControls(*type) +
                                            "' (known: " + Join(known) + ")");
            }
        }

        std::string error;
        const auto path = ResolvePath(context, given, error);
        if (!path) return CommandResult::Error(error);
        // Echoed on one line whatever the name holds.
        const std::string shown = common::FoldControls(path->string());

        // What goes wrong reading the file is said in our words, never the
        // parser's: nlohmann's message quotes the text it read last, and in a
        // credential file that is the key.
        const common::ReadFileResult file = common::ReadFile(*path, kMaxSecretImportBytes);
        switch (file.status) {
            case common::ReadFileResult::Status::kOk: break;
            case common::ReadFileResult::Status::kNotFound:
                return CommandResult::Error("no such file: " + shown);
            case common::ReadFileResult::Status::kTooLarge:
                return CommandResult::Error(
                    shown + " is over " + std::to_string(kMaxSecretImportBytes / common::kKiB) +
                    " KiB, too large for a credential file");
            // The reader's text names the path: folded like `shown`.
            default: return CommandResult::Error(common::FoldControls(file.error));
        }
        // JSON when it opens like JSON, so a broken export is told where it
        // broke; anything else is read as dotenv (KEY=VALUE lines) into the
        // flat object of strings the importers read. No JSON value that
        // opens otherwise (a bare string, a number) is a credential file.
        std::string_view body = file.contents;
        if (body.starts_with(common::kUtf8Bom)) body.remove_prefix(common::kUtf8Bom.size());
        const auto first = body.find_first_not_of(" \t\r\n");
        const bool json_like = first != std::string_view::npos &&
                               (body[first] == '{' || body[first] == '[');
        nlohmann::json document;
        if (json_like) {
            if (!llm::JsonDepthWithinLimit(file.contents)) {
                return CommandResult::Error(shown + " is not valid JSON (nested too deeply)");
            }
            try {
                document = nlohmann::json::parse(file.contents);
            } catch (const nlohmann::json::parse_error& parse_error) {
                return CommandResult::Error(shown + " is not valid JSON (at byte " +
                                            std::to_string(parse_error.byte) + ")");
            }
        } else {
            std::string dotenv_error;  // a line number and a key, never a value
            auto parsed = ParseDotenv(file.contents, dotenv_error);
            if (!parsed) {
                return CommandResult::Error(shown + " is neither JSON nor dotenv (" +
                                            dotenv_error + ")");
            }
            document = std::move(*parsed);
        }

        if (chosen == nullptr) {
            std::vector<const NamedImporter*> matches;
            std::vector<std::string> matched;
            for (const auto& named : importers) {
                bool detected = false;
                try {
                    detected = named.importer->Detect(document);
                } catch (...) {
                    // Detect must not throw; one that does, with anything, is
                    // no match -- and the other importers still get asked.
                }
                if (detected) {
                    matches.push_back(&named);
                    matched.push_back(named.type);
                }
            }
            if (matches.size() != 1) {
                std::string message = "Could not automatically detect the format of the file.\n";
                message += matched.empty()
                               ? "Known formats: " + Join(known) + ".\n"
                               : "The following formats were found compatible: " + Join(matched) +
                                     ".\n";
                message += "Please use /secret import --type <selected-format> " +
                           common::FoldControls(given) +
                           " to import this configuration";
                return CommandResult::Error(message);
            }
            chosen = matches.front();
        }

        config::ImportedSecret secret;
        try {
            secret = chosen->importer->Import(document);
        } catch (const config::SecretImportError& import_error) {
            // The contract's refusal, worded for the user.
            return CommandResult::Error("could not import " + shown + " as " + chosen->type +
                                        ": " + import_error.what());
        } catch (...) {
            // Anything else is the importer failing, and its text is nobody's
            // promise: a parser's message may quote the file, key and all.
            return CommandResult::Error("could not import " + shown + " as " + chosen->type +
                                        ": the importer failed; nothing was stored");
        }
        if (!ValidName(secret.name) || secret.value.empty() ||
            !std::all_of(secret.hosts.begin(), secret.hosts.end(), ValidHost)) {
            return CommandResult::Error("the " + chosen->type +
                                        " importer returned an invalid secret name, value or "
                                        "host; nothing was stored");
        }
        // The result is shown to every client of the session: a next step
        // quoting the key would show it. A value too short to be told from
        // the words a next step is made of ("json", "basic") is not checked:
        // it would refuse a valid token by coincidence, and the importer's
        // own rule (next steps are built from non-secret fields) still holds.
        if (secret.value.size() >= kMinQuotedSecretCheckBytes &&
            std::any_of(secret.next_steps.begin(), secret.next_steps.end(), [&](const auto& line) {
                return line.find(secret.value) != std::string::npos;
            })) {
            return CommandResult::Error("the " + chosen->type +
                                        " importer's next steps quote the secret; nothing was "
                                        "stored");
        }
        return Store(secret.name, secret.value, secret.hosts, [&](bool replaced) {
            std::string message = "imported " + shown + " as " + chosen->type +
                                   ": stored secret '" + secret.name + "'" +
                                   (replaced ? " (replacing the previous one)" : "") +
                                   " -- reference it as secret:" + secret.name;
            message += secret.hosts.empty() ? "\nbound to no hosts: it may be sent anywhere"
                                            : "\nbound to hosts: " + Join(secret.hosts);
            for (const auto& line : secret.next_steps) message += "\n" + line;
            return message;
        });
    }

    // /secret set and /secret import both store through here, so an import
    // follows set's rule: an entry of the same name is replaced whole, its
    // binding included. `message(replaced)` is the success line.
    template <typename Message>
    static CommandResult Store(const std::string& name, const std::string& value,
                               const std::vector<std::string>& hosts, Message message) {
        return Update(name, [&](nlohmann::json& doc) {
            const bool replaced = doc.contains(name);
            nlohmann::json entry{{"value", value}};
            if (!hosts.empty()) entry["hosts"] = hosts;
            doc[name] = std::move(entry);
            return message(replaced);
        });
    }

    static CommandResult List() {
        const auto path = config::SecretStorePath();
        const common::ReadFileResult file = common::ReadFile(path);
        if (file.status == common::ReadFileResult::Status::kNotFound) {
            return CommandResult::Ok("no secrets stored (" + path.string() + ")");
        }
        if (!file.ok()) return CommandResult::Error(common::FoldControls(file.error));
        std::vector<std::pair<std::string, config::SecretEntry>> entries;
        try {
            entries = config::ParseSecretStore(file.contents);
        } catch (const std::exception& e) {
            return CommandResult::Error(common::FoldControls(e.what()));
        }
        if (entries.empty()) return CommandResult::Ok("no secrets stored (" + path.string() + ")");
        // Names and host bindings only -- never a value; folded, as a
        // hand-edited store's keys can hold control bytes.
        std::string out = path.string() + ":";
        for (const auto& [name, entry] : entries) {
            out += "\n  " + common::FoldControls(name);
            if (!entry.hosts.empty()) {
                out += "  hosts:";
                for (const auto& host : entry.hosts) out += " " + common::FoldControls(host);
            }
        }
        return CommandResult::Ok(out);
    }

    // The whole read-modify-write runs under a cross-process exclusive lock:
    // two sessions storing concurrently would otherwise race (both read, both
    // merge, last writer wins) and one secret would silently vanish.
    // ExclusiveFileLock throws when the lock is held -- the command surface
    // has no exception handler, so the refusal is converted to a command
    // error. The lock and the save are caught separately: a failure writing
    // the file (a value that is not valid UTF-8 cannot be dumped as JSON; the
    // data dir cannot be created) is not a lock problem.
    template <typename Edit>
    static CommandResult Update(const std::string& name, Edit edit) {
        const auto path = config::SecretStorePath();
        std::optional<store::ExclusiveFileLock> lock;
        try {
            // The lock file lives beside the store: on a fresh install the
            // data dir does not exist yet.
            std::filesystem::create_directories(path.parent_path());
            lock.emplace(path);
        } catch (const std::exception& e) {
            return CommandResult::Error("could not lock " + path.string() +
                                        " for update: " + e.what());
        }
        try {
            return Save(path, edit);
        } catch (const std::exception& e) {
            return CommandResult::Error("could not update secret '" + name + "' in " +
                                        path.string() + ": " + e.what());
        }
    }

    template <typename Edit>
    static CommandResult Save(const std::filesystem::path& path, Edit& edit) {
        nlohmann::json doc = nlohmann::json::object();
        {   // merge into whatever is already stored
            std::ifstream in(path);
            if (in) {
                const std::string contents{std::istreambuf_iterator<char>(in), {}};
                // Empty reads as no secrets, as ParseSecretStore has it.
                if (!contents.empty()) doc = nlohmann::json::parse(contents, nullptr, false);
                if (!doc.is_object()) {
                    return CommandResult::Error(path.string() +
                                                " is malformed; fix or remove it first");
                }
            }
        }
        const nlohmann::json before = doc;
        const std::string message = edit(doc);
        // An edit that changed nothing (a delete of a name not stored) writes
        // nothing: no empty store appears where there was none.
        if (doc == before) return CommandResult::Ok(message);
        // Owner-only whatever mode an existing store had: the new inode is
        // 0600 before it holds a key, with no chmod by path after the rename.
        const common::WriteOutcome written =
            common::write_owner_only_file(path, doc.dump() + "\n");
        if (!written.ok) {
            return CommandResult::Error("could not write " + path.string() + ": " +
                                        written.error);
        }
        return CommandResult::Ok(message);
    }

    const plugins::ServiceRegistry* services_;
};

}  // namespace

// /trust-directory and /untrust-directory: the operator's answer for a
// project's own agents, skills and commands (settings.json project_local.mode)
// -- the same answer the TUI's startup question records. It covers the
// project's git root, so it holds for every session started anywhere inside
// the repository. /untrust-directory records a "no", so the startup question
// is not asked again. It takes effect for what is resolved from now on
// (/agent, a new session, the next listing); the session's current preset is not
// swapped underneath it.
class TrustDirectoryCommand : public HarnessCommand {
public:
    std::string_view Name() const override { return "trust-directory"; }
    std::string_view Summary() const override {
        return "Load this project's own agents, skills and commands";
    }
    std::string_view Usage() const override { return "/trust-directory"; }

    CommandResult Execute(CommandContext& context, const CommandArgs&) override {
        minimal::config::ProjectTrust* trust = context.presets().project_trust();
        if (trust == nullptr) return CommandResult::Error("project trust is not configured");
        if (trust->mode() == minimal::config::ProjectLocalMode::kAll) {
            return CommandResult::Ok(
                "project_local.mode is \"all\": every project's own agents, skills and "
                "commands already load, nothing to trust");
        }
        if (trust->mode() == minimal::config::ProjectLocalMode::kNone) {
            return CommandResult::Error(
                "project_local.mode is \"none\": project-local content never loads. Set it to "
                "\"trusted\" in settings.json to use /trust-directory");
        }
        const std::filesystem::path root =
            minimal::config::ProjectTrust::RootFor(context.session().project_root());
        if (root.empty()) return CommandResult::Error("this session has no project directory");
        if (trust->IsTrusted(root)) {
            return CommandResult::Ok(root.string() + " is already trusted");
        }

        const auto inventory = trust->Inspect(root);
        minimal::commands::ConfirmationRequest request;
        request.kind = "command_confirmation";
        request.title = "Trust " + root.string() + "?";
        request.detail =
            "Its own agents, skills and commands will load in every session under this "
            "directory (found now: " +
            inventory.Describe() +
            "). Repository content can steer the model; trust only code you would run.";
        request.options = {"Trust", "Cancel"};
        request.safe_option = "Cancel";
        const auto answer = context.confirmations().RequestConfirmation(request);
        // No answer is the turn cancelled or the session going away, reported;
        // a declined prompt is the user's choice, not a success.
        if (!answer.answered()) return CommandResult::Error("/trust-directory was not confirmed");
        if (answer.chosen_option != "Trust") {
            return CommandResult::Cancelled("/trust-directory cancelled; nothing was trusted");
        }

        std::string error;
        if (!trust->Trust(root, error)) {
            return CommandResult::Error("could not record the trust: " + error);
        }
        return CommandResult::Ok("trusted " + root.string() + " (" + inventory.Describe() +
                                 " now load; use /agent to pick up its agents)");
    }
};

class UntrustDirectoryCommand : public HarnessCommand {
public:
    std::string_view Name() const override { return "untrust-directory"; }
    std::string_view Summary() const override {
        return "Stop loading this project's own agents, skills and commands";
    }
    std::string_view Usage() const override { return "/untrust-directory"; }

    CommandResult Execute(CommandContext& context, const CommandArgs&) override {
        minimal::config::ProjectTrust* trust = context.presets().project_trust();
        if (trust == nullptr) return CommandResult::Error("project trust is not configured");
        // A recorded "no" changes nothing under either of these modes.
        if (trust->mode() == minimal::config::ProjectLocalMode::kAll) {
            return CommandResult::Error(
                "project_local.mode is \"all\": every project's own agents, skills and "
                "commands load whatever is recorded. Set it to \"trusted\" in settings.json "
                "to use /untrust-directory");
        }
        if (trust->mode() == minimal::config::ProjectLocalMode::kNone) {
            return CommandResult::Ok(
                "project_local.mode is \"none\": project-local content never loads, nothing "
                "to untrust");
        }
        const std::filesystem::path root =
            minimal::config::ProjectTrust::RootFor(context.session().project_root());
        if (root.empty()) return CommandResult::Error("this session has no project directory");
        const bool was_trusted = trust->IsTrusted(root);
        std::string error;
        if (!trust->Decline(root, error)) {
            return CommandResult::Error("could not record the change: " + error);
        }
        return CommandResult::Ok(was_trusted ? "no longer trusting " + root.string()
                                             : root.string() + " was not trusted (recorded as not trusted)");
    }
};

std::vector<std::unique_ptr<Command>> MakeCoreCommands(
    const minimal::plugins::ServiceRegistry* services) {
    // /help needs the registry to list it, but it is being built to go INTO that
    // registry -- so the registry reference is bound at register time by the
    // plugin entry point, not here. Everything else is self-contained.
    std::vector<std::unique_ptr<Command>> out;
    out.push_back(std::make_unique<CompactCommand>());
    out.push_back(std::make_unique<ReloadCommand>());
    out.push_back(std::make_unique<ClearCommand>());
    out.push_back(std::make_unique<AgentCommand>());
    out.push_back(std::make_unique<ModelCommand>());
    out.push_back(std::make_unique<ThinkCommand>());
    out.push_back(std::make_unique<SessionsCommand>());
    out.push_back(std::make_unique<SubagentsCommand>());
    out.push_back(std::make_unique<RenameCommand>());
    out.push_back(std::make_unique<RetentionCommand>());
    out.push_back(std::make_unique<SecretCommand>(services));
    out.push_back(std::make_unique<PermissionsCommand>());
    out.push_back(std::make_unique<TrustDirectoryCommand>());
    out.push_back(std::make_unique<UntrustDirectoryCommand>());
    return out;
}

std::unique_ptr<Command> MakeHelpCommand(const minimal::commands::CommandRegistry& registry) {
    return std::make_unique<HelpCommand>(registry);
}

}  // namespace minimal::commands_core
