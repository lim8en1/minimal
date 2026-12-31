#include "schedule_commands.hpp"

#include <sstream>
#include <string>

#include "local_time.hpp"
#include "minimal/commands/command_context.hpp"

namespace minimal::scheduler {

namespace {

class SchedulesCommand final : public commands::Sessionless<commands::HarnessCommand> {
public:
    SchedulesCommand(Scheduler& scheduler, const Clock& clock)
        : scheduler_(scheduler), clock_(clock) {}

    std::string_view Name() const override { return "schedules"; }
    std::string_view Summary() const override { return "List the scheduled prompts"; }
    std::string_view Usage() const override { return "/schedules"; }
    bool RunsBesideTurn() const override { return true; }

    commands::CommandResult Execute(commands::CommandContext& context,
                                    const commands::CommandArgs& /*args*/) override {
        const auto schedules = scheduler_.List();
        const std::string now = FormatLocalMinute(clock_.NowMillis());
        if (schedules.empty()) {
            return commands::CommandResult::Ok("no scheduled prompts (now " + now + ")");
        }
        const std::string here =
            context.has_session() ? context.session().session_id() : std::string();
        std::ostringstream out;
        out << schedules.size() << " scheduled prompt" << (schedules.size() == 1 ? "" : "s")
            << " (now " << now << ", local time); /unschedule <id> cancels one";
        for (const auto& schedule : schedules) {
            out << '\n'
                << schedule.id << "  " << WhenLine(schedule) << "  session "
                << (schedule.session_id == here ? std::string("(this one)") : schedule.session_id)
                << "  " << PromptPreview(schedule.prompt);
        }
        return commands::CommandResult::Ok(out.str());
    }

private:
    Scheduler& scheduler_;
    const Clock& clock_;
};

class UnscheduleCommand final : public commands::Sessionless<commands::HarnessCommand> {
public:
    explicit UnscheduleCommand(Scheduler& scheduler) : scheduler_(scheduler) {}

    std::string_view Name() const override { return "unschedule"; }
    std::string_view Summary() const override { return "Cancel a scheduled prompt"; }
    std::string_view Usage() const override { return "/unschedule <id>"; }
    bool RunsBesideTurn() const override { return true; }

    commands::CommandResult Execute(commands::CommandContext& /*context*/,
                                    const commands::CommandArgs& args) override {
        if (args.positional.size() != 1) {
            return commands::CommandResult::Error("usage: /unschedule <id> (/schedules lists them)");
        }
        const std::string& id = args.positional.front();
        if (scheduler_.Cancel(id, nullptr) == Scheduler::Cancelled::kCancelled) {
            return commands::CommandResult::Ok("cancelled " + id);
        }
        return commands::CommandResult::Error("no schedule " + id + " (/schedules lists them)");
    }

private:
    Scheduler& scheduler_;
};

}  // namespace

std::vector<std::unique_ptr<commands::Command>> MakeScheduleCommands(Scheduler& scheduler,
                                                                     const Clock& clock) {
    std::vector<std::unique_ptr<commands::Command>> out;
    out.push_back(std::make_unique<SchedulesCommand>(scheduler, clock));
    out.push_back(std::make_unique<UnscheduleCommand>(scheduler));
    return out;
}

}  // namespace minimal::scheduler
