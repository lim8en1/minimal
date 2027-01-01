#include "schedule_tools.hpp"

#include <chrono>
#include <optional>
#include <sstream>
#include <utility>

#include <nlohmann/json.hpp>

#include "local_time.hpp"
#include "minimal/agent/policy.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/tools/arguments.hpp"
#include "policy.hpp"

namespace minimal::scheduler {

namespace {

tools::ToolResult Error(std::string message) { return tools::ToolResult{true, std::move(message)}; }

// The longest delay, in the unit the tool takes.
const std::int64_t kMaxDelayMinutes = kMaxHorizon.count();

// What every scheduling tool says about the prompt it sets.
constexpr char kArrives[] =
    " It arrives as <signal source=\"scheduler\" ... schedule=\"<id>\"> around your prompt, "
    "even with nobody attached: an idle session wakes for it, a busy one reads it between its "
    "steps, a paused one when resumed. The result names the schedule's id, for "
    "{tool:cancel_schedule}.";

nlohmann::json PromptField() {
    return {{"type", "string"},
            {"description", "What to do then, written to yourself: it is read later, with this "
                            "conversation as its only context."}};
}

nlohmann::json Schema(const char* when_field, nlohmann::json when_schema) {
    nlohmann::json schema = {{"type", "object"},
                             {"properties",
                              {{when_field, std::move(when_schema)}, {"prompt", PromptField()}}},
                             {"required", nlohmann::json::array({when_field, "prompt"})}};
    schema["additionalProperties"] = false;
    return schema;
}

// One line, control characters (C1 included) and bad UTF-8 out, capped: the
// operator's permission prompt.
std::string OneLine(const std::string& raw) {
    std::string text = common::FoldControls(raw);
    if (common::CountCodePoints(text) > agent::kPermissionPreviewChars) {
        text = common::TruncateCodePoints(text, agent::kPermissionPreviewChars) + "...";
    }
    return text;
}

std::string Field(const nlohmann::json& input, const char* key) {
    const auto it = input.is_object() ? input.find(key) : input.end();
    if (it == input.end()) return {};
    return it->is_string() ? it->get<std::string>() : it->dump();
}

std::string NowLine(const Clock& clock) {
    return "local time; now " + FormatLocalMinute(clock.NowMillis());
}

// A scheduling tool: its own "when" field, the prompt, and the scheduler.
class ScheduleTool : public tools::Tool {
public:
    ScheduleTool(Scheduler& scheduler, const Clock& clock, std::string unavailable)
        : scheduler_(scheduler), clock_(clock), unavailable_(std::move(unavailable)) {}

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::PermissionDisclosure Disclose(const nlohmann::json& input,
                                         const tools::ToolContext& /*ctx*/) const override {
        tools::PermissionDisclosure disclosure;
        disclosure.summary = OneLine("schedule a prompt (" + WhenSummary(input) +
                                     "): " + Field(input, "prompt"));
        disclosure.preview = Field(input, "prompt");
        return disclosure;
    }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        if (!unavailable_.empty()) return Error(unavailable_);
        if (auto problems = tools::CheckArguments(spec_.name, spec_.definition.input_schema, input);
            !problems.empty()) {
            return Error(problems);
        }
        const std::string prompt = input.at("prompt").get<std::string>();
        std::string error;
        const Scheduler::Added added = Add(input, ctx.session_id, prompt, error);
        if (!added.schedule) return Error(added.error.empty() ? error : added.error);
        return {false, "Scheduled " + added.schedule->id + ": " + WhenLine(*added.schedule) +
                           " (" + NowLine(clock_) + ")."};
    }

protected:
    // The schedule from this tool's "when" field; a refusal in `error` or
    // the result's own.
    virtual Scheduler::Added Add(const nlohmann::json& input, const std::string& session_id,
                                 const std::string& prompt, std::string& error) = 0;
    // The "when" field as the permission prompt shows it.
    virtual std::string WhenSummary(const nlohmann::json& input) const = 0;

    Scheduler& scheduler_;
    const Clock& clock_;
    tools::ToolSpec spec_;

private:
    std::string unavailable_;
};

class ScheduleAfterTool final : public ScheduleTool {
public:
    ScheduleAfterTool(Scheduler& scheduler, const Clock& clock, std::string unavailable)
        : ScheduleTool(scheduler, clock, std::move(unavailable)) {
        spec_.name = kScheduleAfterTool;
        spec_.definition.name = spec_.name;
        spec_.definition.description =
            std::string("Schedule a prompt to arrive in this session once, after a delay.") +
            kArrives;
        spec_.definition.input_schema = Schema(
            "delay_minutes",
            {{"type", "integer"},
             {"description", "Whole minutes from now, 1 to " + std::to_string(kMaxDelayMinutes) +
                                 " (a year)."}});
    }

private:
    Scheduler::Added Add(const nlohmann::json& input, const std::string& session_id,
                         const std::string& prompt, std::string& error) override {
        const std::int64_t minutes = tools::IntegerArgument(input.at("delay_minutes"));
        if (minutes < 1 || minutes > kMaxDelayMinutes) {
            error = "delay_minutes is 1 to " + std::to_string(kMaxDelayMinutes) +
                    " (a year), not " + std::to_string(minutes);
            return {};
        }
        const std::int64_t due =
            clock_.NowMillis() +
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::minutes(minutes))
                .count();
        return scheduler_.AddOnce(session_id, due, prompt);
    }
    std::string WhenSummary(const nlohmann::json& input) const override {
        return "in " + Field(input, "delay_minutes") + " min";
    }
};

class ScheduleAtTool final : public ScheduleTool {
public:
    ScheduleAtTool(Scheduler& scheduler, const Clock& clock, std::string unavailable)
        : ScheduleTool(scheduler, clock, std::move(unavailable)) {
        spec_.name = kScheduleAtTool;
        spec_.definition.name = spec_.name;
        spec_.definition.description =
            std::string("Schedule a prompt to arrive in this session once, at a local date and "
                        "time.") +
            kArrives;
        spec_.definition.input_schema =
            Schema("time", {{"type", "string"},
                            {"description", "Local \"YYYY-MM-DD HH:MM\", in the future and at "
                                            "most a year away. {tool:list_schedules} shows the "
                                            "local time now."}});
    }

private:
    Scheduler::Added Add(const nlohmann::json& input, const std::string& session_id,
                         const std::string& prompt, std::string& error) override {
        const auto due = ParseLocalMinute(input.at("time").get<std::string>(), error);
        if (!due) return {};
        return scheduler_.AddOnce(session_id, *due, prompt);
    }
    std::string WhenSummary(const nlohmann::json& input) const override {
        return "at " + Field(input, "time");
    }
};

class ScheduleRecurringTool final : public ScheduleTool {
public:
    ScheduleRecurringTool(Scheduler& scheduler, const Clock& clock, std::string unavailable)
        : ScheduleTool(scheduler, clock, std::move(unavailable)) {
        spec_.name = kScheduleRecurringTool;
        spec_.definition.name = spec_.name;
        spec_.definition.description =
            std::string("Schedule a prompt to arrive in this session on a cron schedule, until "
                        "cancelled. Each run is a turn: run no more often than the task "
                        "needs.") +
            kArrives +
            " A run missed while the server was down arrives once when it is back, marked late.";
        spec_.definition.input_schema = Schema(
            "cron", {{"type", "string"},
                     {"description", "5 fields, local time: minute hour day-of-month month "
                                     "day-of-week. \"0 9 * * 1-5\" is 9:00 on weekdays, "
                                     "\"*/30 * * * *\" every half hour."}});
    }

private:
    Scheduler::Added Add(const nlohmann::json& input, const std::string& session_id,
                         const std::string& prompt, std::string& /*error*/) override {
        return scheduler_.AddRecurring(session_id, input.at("cron").get<std::string>(), prompt);
    }
    std::string WhenSummary(const nlohmann::json& input) const override {
        return "cron " + Field(input, "cron");
    }
};

class ListSchedulesTool final : public tools::Tool {
public:
    ListSchedulesTool(Scheduler& scheduler, const Clock& clock, std::string unavailable)
        : scheduler_(scheduler), clock_(clock), unavailable_(std::move(unavailable)) {
        spec_.name = kListTool;
        spec_.definition.name = spec_.name;
        spec_.definition.description =
            "List this session's scheduled prompts: each one's id, next run and the start of "
            "its prompt, with the local time now.";
        spec_.definition.input_schema = {{"type", "object"},
                                         {"properties", nlohmann::json::object()}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::ToolResult execute(const nlohmann::json& /*input*/, tools::ToolContext& ctx) override {
        if (!unavailable_.empty()) return Error(unavailable_);
        const auto schedules = scheduler_.ListFor(ctx.session_id);
        std::ostringstream out;
        out << "Now " << FormatLocalMinute(clock_.NowMillis()) << " (local time).";
        if (schedules.empty()) {
            out << " This session has no scheduled prompts.";
            return {false, out.str()};
        }
        for (const auto& schedule : schedules) {
            out << '\n'
                << schedule.id << "  " << WhenLine(schedule) << "  "
                << PromptPreview(schedule.prompt);
        }
        return {false, out.str()};
    }

private:
    Scheduler& scheduler_;
    const Clock& clock_;
    std::string unavailable_;
    tools::ToolSpec spec_;
};

class CancelScheduleTool final : public tools::Tool {
public:
    CancelScheduleTool(Scheduler& scheduler, std::string unavailable)
        : scheduler_(scheduler), unavailable_(std::move(unavailable)) {
        spec_.name = kCancelTool;
        spec_.definition.name = spec_.name;
        spec_.definition.description = "Cancel one of this session's scheduled prompts.";
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
             {{"schedule_id",
               {{"type", "string"},
                {"description", "The id scheduling returned, or {tool:list_schedules} shows: "
                                "sch-<n>."}}}}},
            {"required", nlohmann::json::array({"schedule_id"})}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::PermissionDisclosure Disclose(const nlohmann::json& input,
                                         const tools::ToolContext& /*ctx*/) const override {
        tools::PermissionDisclosure disclosure;
        disclosure.summary = OneLine("cancel scheduled prompt " + Field(input, "schedule_id"));
        return disclosure;
    }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        if (!unavailable_.empty()) return Error(unavailable_);
        if (auto problems = tools::CheckArguments(spec_.name, spec_.definition.input_schema, input);
            !problems.empty()) {
            return Error(problems);
        }
        const std::string id = input.at("schedule_id").get<std::string>();
        switch (scheduler_.Cancel(id, &ctx.session_id)) {
            case Scheduler::Cancelled::kCancelled:
                return {false, "Cancelled " + id + "."};
            case Scheduler::Cancelled::kUnknown:
            case Scheduler::Cancelled::kNotThisSession:
                break;
        }
        return Error("this session has no schedule " + id +
                     " (it fired, was cancelled, or is another session's)");
    }

private:
    Scheduler& scheduler_;
    std::string unavailable_;
    tools::ToolSpec spec_;
};

}  // namespace

std::vector<std::unique_ptr<tools::Tool>> MakeScheduleTools(Scheduler& scheduler,
                                                            const Clock& clock,
                                                            std::string unavailable) {
    std::vector<std::unique_ptr<tools::Tool>> out;
    out.push_back(std::make_unique<ScheduleAfterTool>(scheduler, clock, unavailable));
    out.push_back(std::make_unique<ScheduleAtTool>(scheduler, clock, unavailable));
    out.push_back(std::make_unique<ScheduleRecurringTool>(scheduler, clock, unavailable));
    out.push_back(std::make_unique<ListSchedulesTool>(scheduler, clock, unavailable));
    out.push_back(std::make_unique<CancelScheduleTool>(scheduler, std::move(unavailable)));
    return out;
}

}  // namespace minimal::scheduler
