#pragma once

// `wait_tasks` and `wait_task`: wait, inside the turn, for the calling
// session's background tasks (detached or moved bash, python_exec code
// running on, non-blocking subagents -- whatever the index holds) and get
// their results inline. wait_tasks waits for all or any of them (`until`,
// required), wait_task for one (`task_id`, required): two tools, because one
// `mode` string that packed the id into "task:<id>" could neither require
// nor type it.
//
// WHY: a preset whose turn may only end through a tool call (a node's
// `tool_choice: final`/`required`) cannot end its turn to wait for a result
// that arrives at the next turn boundary; it polled, or submitted early. This
// tool waits in the call instead, and takes each result it returns out of the
// session's injection queue (ToolContext::claim_task_result), so the result
// is delivered once and wakes no turn afterwards.
//
// The index says WHICH tasks to wait for and when one ends; the claim says
// whether its result is still undelivered. See policy.hpp for the two timing
// windows (result staging, index lag) the loop covers.

#include <memory>

#include "minimal/tools/tool.hpp"

#include "task_index.hpp"
#include "task_waiters.hpp"

namespace minimal::tasks {

inline constexpr char kWaitToolName[] = "wait_tasks";
inline constexpr char kWaitOneToolName[] = "wait_task";

// `index` and `waiters` are borrowed; process lifetime.
std::unique_ptr<tools::Tool> MakeWaitTasksTool(TaskIndex& index, TaskWaiters& waiters);
std::unique_ptr<tools::Tool> MakeWaitTaskTool(TaskIndex& index, TaskWaiters& waiters);

}  // namespace minimal::tasks
