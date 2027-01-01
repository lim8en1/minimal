// commands::ReplaceableCommands -- a plugin's /-command set replaced whole
// while the server runs (commands-md's global commands/ directory).

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "commands_core_fixture.hpp"
#include "minimal/commands/command_dispatcher.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/commands/replaceable_commands.hpp"

using namespace minimal;
using minimal::testing::CommandFixture;

namespace {

// A prompt shorthand by name; `alive`, when given, is cleared as it is
// destroyed, so a test can see how long a replaced set lives.
class NamedCommand : public commands::PromptShorthandCommand {
public:
    explicit NamedCommand(std::string name, std::shared_ptr<bool> alive = nullptr)
        : name_(std::move(name)), alive_(std::move(alive)) {
        if (alive_) *alive_ = true;
    }
    ~NamedCommand() override {
        if (alive_) *alive_ = false;
    }
    std::string_view Name() const override { return name_; }
    std::string_view Summary() const override { return "a replaceable command"; }
    std::string_view Usage() const override { return name_; }
    commands::CommandResult Execute(commands::CommandContext&,
                                    const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("ran " + name_);
    }

private:
    std::string name_;
    std::shared_ptr<bool> alive_;
};

// A code command, the kind the registry itself holds.
class CodeCommand : public commands::HarnessCommand {
public:
    explicit CodeCommand(std::string name) : name_(std::move(name)) {}
    std::string_view Name() const override { return name_; }
    std::string_view Summary() const override { return "a code command"; }
    std::string_view Usage() const override { return name_; }
    commands::CommandResult Execute(commands::CommandContext&,
                                    const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("code " + name_);
    }

private:
    std::string name_;
};

std::vector<std::unique_ptr<commands::Command>> Commands(const std::vector<std::string>& names) {
    std::vector<std::unique_ptr<commands::Command>> out;
    for (const auto& name : names) out.push_back(std::make_unique<NamedCommand>(name));
    return out;
}

std::vector<std::string> CatalogNames(const commands::CommandRegistry& registry) {
    std::vector<std::string> names;
    for (const auto& entry : commands::EffectiveCatalog(registry, registry.Snapshot(), nullptr)) {
        names.push_back(entry.surface);
    }
    return names;
}

}  // namespace

TEST_CASE("a replaceable set reports what it added and removed, and lookups follow it",
          "[commands][replaceable]") {
    commands::CommandRegistry registry;
    auto& set = registry.OpenReplaceable("commands-md");

    auto change = set.Replace(Commands({"ship", "review"}));
    CHECK(change.added == std::vector<std::string>{"review", "ship"});
    CHECK(change.removed.empty());
    CHECK(change.conflicts.empty());
    CHECK(commands::FindEffective(registry, registry.Snapshot(), nullptr, "ship") != nullptr);

    change = set.Replace(Commands({"review", "deploy"}));
    CHECK(change.added == std::vector<std::string>{"deploy"});
    CHECK(change.removed == std::vector<std::string>{"ship"});
    CHECK(commands::FindEffective(registry, registry.Snapshot(), nullptr, "ship") == nullptr);
    CHECK(CatalogNames(registry) == std::vector<std::string>{"deploy", "review"});
    // The registry's own lookup stays the code's.
    CHECK(registry.Find("deploy") == nullptr);
}

TEST_CASE("a code command keeps its name over a replaceable one, reported as a conflict",
          "[commands][replaceable]") {
    commands::CommandRegistry registry;
    registry.SetAttribution("commands-core");
    registry.Register(std::make_unique<CodeCommand>("help"));
    registry.ClearAttribution();
    registry.Register(std::make_unique<CodeCommand>("quit"));  // core's own
    auto& set = registry.OpenReplaceable("commands-md");

    const auto change = set.Replace(Commands({"help", "quit", "ship"}));
    REQUIRE(change.conflicts.size() == 2);
    CHECK(change.conflicts[0].surface == "help");
    CHECK(change.conflicts[0].holder == "commands-core");
    CHECK(change.conflicts[1].surface == "quit");
    CHECK(change.conflicts[1].holder.empty());
    CHECK(change.added == std::vector<std::string>{"ship"});
    CHECK(set.conflicts().size() == 2);

    const auto replaceable = registry.Snapshot();
    const commands::Command* help = commands::FindEffective(registry, replaceable, nullptr, "help");
    REQUIRE(help != nullptr);
    CHECK(help->Summary() == "a code command");
    CHECK(CatalogNames(registry) == std::vector<std::string>{"help", "quit", "ship"});
}

TEST_CASE("the set opened first keeps a name two sets claim", "[commands][replaceable]") {
    commands::CommandRegistry registry;
    auto& first = registry.OpenReplaceable("first");
    auto& second = registry.OpenReplaceable("second");
    (void)first.Replace(Commands({"ship"}));
    const auto change = second.Replace(Commands({"ship", "deploy"}));
    REQUIRE(change.conflicts.size() == 1);
    CHECK(change.conflicts[0].holder == "first");
    CHECK(change.added == std::vector<std::string>{"deploy"});
}

TEST_CASE("a replaceable set applies plugins.json aliases to its own commands",
          "[commands][replaceable]") {
    commands::CommandRegistry registry;
    registry.SetAliases({{"commands-md.ship", "deploy"}});
    auto& set = registry.OpenReplaceable("commands-md");
    const auto change = set.Replace(Commands({"ship"}));
    CHECK(change.added == std::vector<std::string>{"deploy"});
    const auto replaceable = registry.Snapshot();
    CHECK(commands::FindEffective(registry, replaceable, nullptr, "deploy") != nullptr);
    CHECK(commands::FindEffective(registry, replaceable, nullptr, "ship") == nullptr);
}

TEST_CASE("a replaced set lives while a snapshot holds it", "[commands][replaceable]") {
    commands::CommandRegistry registry;
    auto& set = registry.OpenReplaceable("commands-md");
    auto alive = std::make_shared<bool>(false);
    std::vector<std::unique_ptr<commands::Command>> one;
    one.push_back(std::make_unique<NamedCommand>("ship", alive));
    (void)set.Replace(std::move(one));

    auto held = registry.Snapshot();
    (void)set.Replace({});
    CHECK(*alive);
    CHECK(commands::FindEffective(registry, held, nullptr, "ship") != nullptr);
    CHECK(commands::FindEffective(registry, registry.Snapshot(), nullptr, "ship") == nullptr);
    held.clear();
    CHECK_FALSE(*alive);
}

namespace {

// Replaces its own set while it runs -- another session's start rescanning
// the directory mid-command -- then reads its own state.
class SelfReplacingCommand : public commands::PromptShorthandCommand {
public:
    SelfReplacingCommand(commands::ReplaceableCommands& set, std::shared_ptr<bool> alive,
                         bool& alive_after_swap)
        : set_(set), alive_(std::move(alive)), alive_after_swap_(alive_after_swap) {
        *alive_ = true;
    }
    ~SelfReplacingCommand() override { *alive_ = false; }
    std::string_view Name() const override { return "ship"; }
    std::string_view Summary() const override { return "replaces its set"; }
    std::string_view Usage() const override { return "/ship"; }
    commands::CommandResult Execute(commands::CommandContext&,
                                    const commands::CommandArgs&) override {
        (void)set_.Replace({});
        alive_after_swap_ = *alive_;
        return commands::CommandResult::Ok(message_);
    }

private:
    commands::ReplaceableCommands& set_;
    std::shared_ptr<bool> alive_;
    bool& alive_after_swap_;
    std::string message_ = "finished";
};

}  // namespace

TEST_CASE("a command in flight keeps its set across a replace", "[commands][replaceable]") {
    CommandFixture fixture;
    commands::CommandRegistry registry;
    auto& set = registry.OpenReplaceable("commands-md");
    auto alive = std::make_shared<bool>(false);
    bool alive_after_swap = false;
    std::vector<std::unique_ptr<commands::Command>> one;
    one.push_back(std::make_unique<SelfReplacingCommand>(set, alive, alive_after_swap));
    (void)set.Replace(std::move(one));

    const auto result = fixture.RunIn(registry, "ship");
    CHECK(result.status == commands::CommandResult::Status::kOk);
    CHECK(result.message == "finished");
    CHECK(alive_after_swap);  // its set outlived the swap while it ran
    CHECK_FALSE(*alive);      // and went when the dispatch let go of it
    // Dispatched again, it is gone.
    const auto again = fixture.RunIn(registry, "ship");
    CHECK(again.status == commands::CommandResult::Status::kError);
    CHECK(again.message.rfind("unknown command: /ship", 0) == 0);
}

TEST_CASE("a rolled-back plugin's set is closed: it answers nothing and takes no more",
          "[commands][replaceable]") {
    commands::CommandRegistry registry;
    auto& set = registry.OpenReplaceable("commands-md");
    (void)set.Replace(Commands({"ship"}));
    registry.RemoveByAttribution("commands-md");
    CHECK(set.Current()->size() == 0);
    const auto change = set.Replace(Commands({"deploy"}));
    CHECK(change.added.empty());
    CHECK(CatalogNames(registry).empty());
}
