#include "model_choices.hpp"

#include <exception>
#include <string_view>
#include <utility>

#include "minimal/commands/command_context.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/providers_config.hpp"
#include "subagents_config.hpp"

namespace minimal::subagents {
namespace {

// Keys are namespaced so the plugin's storage can hold other state later.
std::string KeyOf(const std::string& session_id) { return "subagent-model/" + session_id; }

using commands::CommandArgs;
using commands::CommandContext;
using commands::CommandResult;

class SubagentModelCommand final : public commands::HarnessCommand {
public:
    explicit SubagentModelCommand(std::shared_ptr<ModelChoices> choices)
        : choices_(std::move(choices)) {}

    std::string_view Name() const override { return "subagent-model"; }
    std::string_view Summary() const override {
        return "Set the model for spawned subagents, or open its picker";
    }
    std::string_view Usage() const override { return "/subagent-model [provider/model|inherit]"; }

    // The bare form only asks the client to open its picker -- it touches no
    // session state, so it answers beside a live turn; the argument form is a
    // direct action with nothing to show.
    commands::CommandDisplay Display() const override { return commands::CommandDisplay::kView; }
    std::string_view ViewHint() const override { return kView; }
    commands::CommandDisplay DisplayFor(const CommandArgs& args) const override {
        return args.positional.empty() ? commands::CommandDisplay::kView
                                       : commands::CommandDisplay::kStatus;
    }
    std::string_view ViewHintFor(const CommandArgs& args) const override {
        return args.positional.empty() ? kView : std::string_view{};
    }
    bool RunsBesideTurnFor(const CommandArgs& args) const override {
        return args.positional.empty() || RunsBesideTurn();
    }

    CommandResult Execute(CommandContext& context, const CommandArgs& args) override {
        if (args.positional.empty()) return CommandResult::Ok("subagent model list requested");
        if (args.positional.size() > 1) {
            return CommandResult::Error("usage: /subagent-model [provider/model|inherit]");
        }
        const std::string& text = args.positional.front();
        const std::string& session_id = context.session().session_id();
        if (text == "inherit") {
            // Back to the default order: the child preset's own model, else
            // the plugin's default_model, else the parent's.
            if (!choices_->Set(session_id, std::nullopt)) return NotSaved();
            return CommandResult::Ok(
                "subagent model: inherit (the child preset's model, else the configured default, "
                "else this session's)");
        }
        const auto ref = common::SplitModelRef(text);
        if (!ref) {
            return CommandResult::Error("'" + text +
                                        "' must be <provider>/<model> or 'inherit' "
                                        "(or run /subagent-model with no arguments)");
        }
        if (context.providers().Resolve(*ref) == nullptr) {
            return CommandResult::Error("unknown model '" + text +
                                        "' (run /subagent-model with no arguments for the "
                                        "list)");
        }
        // This session's choice for ITS children; read at spawn time.
        if (!choices_->Set(session_id, *ref)) return NotSaved();
        return CommandResult::Ok("subagent model: " + text);
    }

private:
    static CommandResult NotSaved() {
        return CommandResult::Error(
            "the subagent model could not be saved (see the server log); it is unchanged");
    }

    static constexpr std::string_view kView = "subagent-models";
    std::shared_ptr<ModelChoices> choices_;
};

}  // namespace

std::optional<common::ModelRef> ModelChoices::Get(const std::string& session_id) const {
    std::optional<std::string> stored;
    if (storage_ != nullptr) {
        try {
            stored = storage_->Get(kPluginName, KeyOf(session_id));
        } catch (const std::exception& e) {
            common::DefaultLogger().warn("subagents: reading the subagent model of {}: {}",
                                         session_id, e.what());
        }
    } else {
        std::lock_guard<std::mutex> lock(mu_);
        if (const auto it = memory_.find(session_id); it != memory_.end()) stored = it->second;
    }
    // Re-validated: whatever the row holds, a malformed one is no choice.
    return stored ? common::SplitModelRef(*stored) : std::nullopt;
}

bool ModelChoices::Set(const std::string& session_id, const std::optional<common::ModelRef>& ref) {
    if (storage_ != nullptr) {
        try {
            if (ref) {
                storage_->Set(kPluginName, KeyOf(session_id), ref->str());
            } else {
                storage_->Delete(kPluginName, KeyOf(session_id));
            }
            return true;
        } catch (const std::exception& e) {
            common::DefaultLogger().warn("subagents: saving the subagent model of {}: {}",
                                         session_id, e.what());
            return false;
        }
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (ref) {
        memory_[session_id] = ref->str();
    } else {
        memory_.erase(session_id);
    }
    return true;
}

std::unique_ptr<commands::Command> MakeSubagentModelCommand(std::shared_ptr<ModelChoices> choices) {
    return std::make_unique<SubagentModelCommand>(std::move(choices));
}

}  // namespace minimal::subagents
