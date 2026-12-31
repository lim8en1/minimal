#pragma once

// The person's commands: /schedules lists every schedule on this server,
// whichever session set it; /unschedule <id> cancels one, and tells the
// session that set it (Scheduler::Cancel). Both run beside a turn and
// without a session (they touch only the scheduler), so any tab -- the
// welcome view's included -- reaches them.

#include <memory>
#include <vector>

#include "minimal/commands/command.hpp"
#include "scheduler.hpp"

namespace minimal::scheduler {

// Borrowed, process lifetime.
std::vector<std::unique_ptr<commands::Command>> MakeScheduleCommands(Scheduler& scheduler,
                                                                     const Clock& clock);

}  // namespace minimal::scheduler
