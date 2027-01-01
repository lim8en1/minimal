// Exercises minimal_plugin_register_project_commands: the ONLY fixture that
// exports it. Registers "global-only" through the ordinary startup hook, and
// "shared" and "shared-harness" through BOTH hooks (with different
// summaries). Globally "shared" is a prompt shorthand (a project command may
// shadow it) and "shared-harness" a harness command (it may not -- see
// commands::ProjectMayShadow), so a test can prove both halves of the rule.
// Its replaceable set (minimal_plugin_register_replaceable_commands) holds
// "replaceable-only" and a "global-only" the code already has.
#include <fstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include "minimal/commands/command.hpp"
#include "minimal/commands/command_context.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/commands/replaceable_commands.hpp"
#include "minimal/plugins/plugin_abi.h"

namespace {

template <typename Base>
class FixtureCommandOf : public Base {
public:
    FixtureCommandOf(std::string name, std::string summary)
        : name_(std::move(name)), summary_(std::move(summary)) {}
    std::string_view Name() const override { return name_; }
    std::string_view Summary() const override { return summary_; }
    std::string_view Usage() const override { return name_; }
    bool RunsBesideTurn() const override { return std::is_same_v<Base, minimal::commands::HarnessCommand>; }
    minimal::commands::CommandResult Execute(minimal::commands::CommandContext&,
                                             const minimal::commands::CommandArgs&) override {
        return minimal::commands::CommandResult::Ok(summary_);
    }

private:
    std::string name_;
    std::string summary_;
};

using FixtureCommand = FixtureCommandOf<minimal::commands::HarnessCommand>;
using FixtureShorthand = FixtureCommandOf<minimal::commands::PromptShorthandCommand>;

}  // namespace

extern "C" {
const char* minimal_plugin_abi_tag() { return minimal::common::AbiTag(); }
const char* minimal_plugin_name() { return "fixture-project-commands"; }
const char* minimal_plugin_version() { return "1.0.0"; }

void minimal_plugin_register_commands(minimal::commands::CommandRegistry& registry,
                                      const minimal::plugins::PluginRegistrationContext&) {
    registry.Register(std::make_unique<FixtureCommand>("global-only", "from the global registry"));
    registry.Register(std::make_unique<FixtureShorthand>("shared", "from the global registry"));
    registry.Register(
        std::make_unique<FixtureCommand>("shared-harness", "from the global registry"));
}

void minimal_plugin_register_replaceable_commands(
    minimal::commands::ReplaceableCommands& set,
    const minimal::plugins::PluginRegistrationContext&) {
    std::vector<std::unique_ptr<minimal::commands::Command>> commands;
    commands.push_back(
        std::make_unique<FixtureShorthand>("replaceable-only", "from the replaceable set"));
    commands.push_back(
        std::make_unique<FixtureShorthand>("global-only", "from the replaceable set"));
    (void)set.Replace(std::move(commands));
}

void minimal_plugin_register_project_commands(
    minimal::commands::CommandRegistry& registry, const std::filesystem::path& project_root,
    const minimal::plugins::PluginRegistrationContext&) {
    // Named after the root so a test can tell WHICH root's registry it is
    // looking at without any other bookkeeping.
    registry.Register(std::make_unique<FixtureCommand>(
        "project-only", "from the project registry at " + project_root.string()));
    // A root named "throws" fails the hook half-way, after a registration:
    // the loader must not leave that partial registry behind.
    if (project_root.filename() == "throws") throw std::runtime_error("fixture throws");
    registry.Register(
        std::make_unique<FixtureCommand>("shared", "from the project registry"));
    registry.Register(
        std::make_unique<FixtureCommand>("shared-harness", "from the project registry"));
}

// <root>/fingerprint's contents (empty when absent): a test changes the file
// to make ProjectCommandSource rebuild the root.
void minimal_plugin_project_commands_fingerprint(const std::filesystem::path& project_root,
                                                 std::string& out) {
    std::ifstream in(project_root / "fingerprint");
    std::getline(in, out);
}
}
