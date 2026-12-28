#pragma once

#include <string_view>

#include "minimal/commands/command.hpp"
#include "task_index.hpp"

namespace minimal::tasks {

// /tasks -- the session's background tasks, whichever tool started them. A
// client with the tasks-view plugin opens its panel (display=View,
// view_hint "tasks.panel"); every other client -- headless, a frontend
// without the view -- gets the same listing as the message.
//
// RunsBesideTurn: it touches nothing, so it answers while a turn is in flight --
// which is exactly when the operator wants to check on a task.
class TasksCommand : public commands::HarnessCommand {
public:
    // Borrowed; process lifetime.
    explicit TasksCommand(const TaskIndex& index) : index_(index) {}

    std::string_view Name() const override { return "tasks"; }
    std::string_view Summary() const override { return "Show this session's background tasks"; }
    std::string_view Usage() const override { return "/tasks"; }
    bool RunsBesideTurn() const override { return true; }
    commands::CommandDisplay Display() const override { return commands::CommandDisplay::kView; }
    std::string_view ViewHint() const override { return "tasks.panel"; }

    commands::CommandResult Execute(commands::CommandContext& context,
                                    const commands::CommandArgs&) override;

private:
    const TaskIndex& index_;
};

}  // namespace minimal::tasks
