#pragma once

// The model's tools: schedule a prompt (after a delay, at a time, or on a
// cron schedule -- three tools, one way of saying "when" each), list this
// session's schedules, cancel one. A schedule belongs to the session that set
// it: it fires there, and only that session's model sees or cancels it.

#include <memory>
#include <string>
#include <vector>

#include "minimal/tools/tool.hpp"
#include "scheduler.hpp"

namespace minimal::scheduler {

inline constexpr const char* kScheduleAfterTool = "schedule_prompt_after";
inline constexpr const char* kScheduleAtTool = "schedule_prompt_at";
inline constexpr const char* kScheduleRecurringTool = "schedule_recurring_prompt";
inline constexpr const char* kListTool = "list_schedules";
inline constexpr const char* kCancelTool = "cancel_schedule";

// Borrowed, process lifetime. `unavailable` non-empty: every tool refuses
// with it (the host cannot deliver a schedule's prompt).
std::vector<std::unique_ptr<tools::Tool>> MakeScheduleTools(Scheduler& scheduler,
                                                            const Clock& clock,
                                                            std::string unavailable);

}  // namespace minimal::scheduler
