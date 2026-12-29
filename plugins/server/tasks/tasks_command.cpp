#include "tasks_command.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <sstream>
#include <string>

#include "minimal/commands/command_context.hpp"

namespace minimal::tasks {

namespace {

// The longest state name, so the elapsed column lines up.
const std::size_t kStateColumnWidth = std::strlen(StateName(State::kTimedOut));

std::string FormatElapsed(std::int64_t elapsed_ms) {
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::milliseconds(elapsed_ms));
    const auto minutes = std::chrono::duration_cast<std::chrono::minutes>(elapsed);
    if (minutes.count() == 0) return std::to_string(elapsed.count()) + "s";
    return std::to_string(minutes.count()) + "m" + std::to_string((elapsed - minutes).count()) +
           "s";
}

}  // namespace

commands::CommandResult TasksCommand::Execute(commands::CommandContext& context,
                                              const commands::CommandArgs&) {
    const auto tasks = index_.List(context.session().session_id());
    if (tasks.empty()) return commands::CommandResult::Ok("no background tasks in this session");

    std::ostringstream out;
    for (const auto& task : tasks) {
        std::string state = StateName(task.state);
        state.resize(std::max(state.size(), kStateColumnWidth), ' ');
        out << task.id << "  " << state << "  " << FormatElapsed(task.elapsed_ms) << "  "
            << task.tool;
        if (task.pid > 0) out << "  pid " << task.pid;
        // One row a task: a multi-line command or brief would break the list.
        out << "  " << LabelLine(task.label) << '\n';
    }
    return commands::CommandResult::Ok(out.str());
}

}  // namespace minimal::tasks
