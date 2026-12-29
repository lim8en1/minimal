// /memory -- the operator's view of what is saved. A command belongs to the
// plugin that owns the state it touches (the /restart-shell precedent).
//
//   /memory          opens the memory view (the memory-view client plugin)
//   /memory status   the same facts as text, for frontends without the view
//
// Sessionless AND RunsBesideTurn, the /mcp precedent: it reads files and touches no
// session state, so it answers beside a live turn instead of queueing behind
// it. Deleting is the view's job (through the endpoint), where the operator
// sees what goes.

#include <sstream>

#include "memory_runtime.hpp"
#include "minimal/commands/command_context.hpp"

namespace minimal::memory {
namespace {

class MemoryCommand final : public commands::Sessionless<commands::HarnessCommand> {
public:
    explicit MemoryCommand(std::shared_ptr<MemoryRuntime> runtime) : runtime_(std::move(runtime)) {}

    std::string_view Name() const override { return "memory"; }
    std::string_view Summary() const override { return "saved facts and skills, and their budget"; }
    std::string_view Usage() const override { return "/memory [status]"; }
    bool RunsBesideTurn() const override { return true; }

    commands::CommandDisplay Display() const override { return commands::CommandDisplay::kView; }
    std::string_view ViewHint() const override { return "memory"; }
    commands::CommandDisplay DisplayFor(const commands::CommandArgs& args) const override {
        return args.positional.empty() ? commands::CommandDisplay::kView
                                       : commands::CommandDisplay::kStatus;
    }
    std::string_view ViewHintFor(const commands::CommandArgs& args) const override {
        return args.positional.empty() ? ViewHint() : std::string_view{};
    }

    commands::CommandResult Execute(commands::CommandContext& context,
                                    const commands::CommandArgs& args) override {
        if (!args.positional.empty() && args.positional != std::vector<std::string>{"status"}) {
            return commands::CommandResult::Error(std::string("usage: ") + std::string(Usage()));
        }
        // The text doubles as the fallback a client without the view shows.
        const std::filesystem::path root =
            context.has_session() ? context.session().project_root() : std::filesystem::path();
        return commands::CommandResult::Ok(Status(root));
    }

private:
    std::string Status(const std::filesystem::path& session_root) const {
        const Locations where = runtime_->LocationsFor(session_root);
        std::size_t not_loaded = 0;
        const auto entries = ScanVisible(where, &not_loaded);
        int facts = 0, pinned = 0, skills = 0, broken = 0;
        for (const auto& entry : entries) {
            if (!entry.error.empty()) ++broken;
            else if (entry.type == EntryType::kSkill) ++skills;
            else if (entry.pinned) ++pinned;
            else ++facts;
        }
        std::ostringstream out;
        out << "memory: " << TotalTokens(entries) << " of " << runtime_->Settings()->budget_tokens
            << " tokens used; " << facts << " fact(s), " << pinned << " pinned, " << skills
            << " skill(s)";
        if (broken > 0) out << ", " << broken << " unreadable";
        if (not_loaded > 0) out << ", " << not_loaded << " not loaded (too many to read)";
        if (where.project_root.empty()) {
            out << "\n  no session: global entries only";
        } else if (!where.project_trusted) {
            // Said only when there is something it keeps from loading.
            if (const std::size_t count = CountProjectEntries(where.project_root)) {
                out << "\n  project not trusted: its " << count
                    << " saved fact(s) are not loaded (/trust-directory)";
            }
        }
        return out.str();
    }

    std::shared_ptr<MemoryRuntime> runtime_;
};

}  // namespace

std::unique_ptr<commands::Command> MakeMemoryCommand(std::shared_ptr<MemoryRuntime> runtime) {
    return std::make_unique<MemoryCommand>(std::move(runtime));
}

}  // namespace minimal::memory

namespace minimal::memory {
namespace {

// /memory when the plugin could not start (its config is invalid): says why
// and does nothing else, so the operator is not left with a silent absence.
class MemoryUnavailableCommand final : public commands::Sessionless<commands::HarnessCommand> {
public:
    explicit MemoryUnavailableCommand(std::string reason) : reason_(std::move(reason)) {}
    std::string_view Name() const override { return "memory"; }
    std::string_view Summary() const override { return "memory is disabled (says why)"; }
    std::string_view Usage() const override { return "/memory"; }
    bool RunsBesideTurn() const override { return true; }
    commands::CommandResult Execute(commands::CommandContext&, const commands::CommandArgs&) override {
        return commands::CommandResult::Error("memory is disabled for this run: " + reason_);
    }

private:
    std::string reason_;
};

}  // namespace

std::unique_ptr<commands::Command> MakeMemoryUnavailableCommand(std::string reason) {
    return std::make_unique<MemoryUnavailableCommand>(std::move(reason));
}

}  // namespace minimal::memory
