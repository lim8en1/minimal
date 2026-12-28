#include "wait_tasks_tool.hpp"

#include <algorithm>
#include <chrono>
#include <utility>
#include <cmath>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "minimal/common/utf8.hpp"
#include "policy.hpp"

namespace minimal::tasks {
namespace {

using Clock = std::chrono::steady_clock;

enum class Mode { kAll, kAny, kTask };

struct Request {
    Mode mode = Mode::kAll;
    std::string task_id;  // kTask
    std::chrono::milliseconds timeout = kDefaultWaitTimeout;
};

// "600s", "0.3s".
std::string Seconds(std::chrono::milliseconds ms) {
    std::ostringstream out;
    out << std::chrono::duration<double>(ms).count() << "s";
    return out.str();
}

// The one optional field both tools take: how long to wait. "number", as
// parsed (ParseWait): a fraction is rounded to ms, and a value past the
// maximum is cut to it rather than rejected.
nlohmann::json WaitField() {
    return {{"type", "number"},
            {"description", "Seconds to wait at most (default " + Seconds(kDefaultWaitTimeout) +
                                ", at most " + Seconds(kMaxWaitTimeout) +
                                "; 0 returns at once). It never stops a task."}};
}

// What both descriptions say about a task's result.
constexpr char kResultsInline[] =
    "A result returned here is not delivered again as a <task-result> message.";

tools::ToolSpec MakeAllSpec() {
    tools::ToolSpec spec;
    spec.name = kWaitToolName;
    spec.definition.name = kWaitToolName;
    spec.definition.description =
        std::string("Wait for this session's background tasks -- {tool:bash} commands and "
                    "{tool:python_exec} code running in the background, subagents started "
                    "without waiting -- and get each finished one's result in this call's "
                    "result. ") +
        kResultsInline +
        " When wait_s runs out you get what finished and the ids still running. With until=all, "
        "a task that never ends by itself (a server, a watcher) holds the wait for all of "
        "wait_s: pass a short one, or wait for one task with {tool:wait_task} if you have it. "
        "With nothing pending it returns at once.";
    nlohmann::json schema = nlohmann::json::object();
    schema["type"] = "object";
    schema["properties"]["until"] = {
        {"type", "string"},
        {"enum", {"all", "any"}},
        {"description", "all: return when none is left running. any: when the first finishes."}};
    schema["properties"]["wait_s"] = WaitField();
    schema["required"] = nlohmann::json::array({"until"});
    schema["additionalProperties"] = false;
    spec.definition.input_schema = std::move(schema);
    return spec;
}

tools::ToolSpec MakeOneSpec() {
    tools::ToolSpec spec;
    spec.name = kWaitOneToolName;
    spec.definition.name = kWaitOneToolName;
    spec.definition.description =
        std::string("Wait for one of this session's background tasks to finish and get its "
                    "result in this call's result. ") +
        kResultsInline +
        " A task that already finished returns at once: its result, or a note saying where "
        "its result went. When wait_s runs out, the task keeps running.";
    nlohmann::json schema = nlohmann::json::object();
    schema["type"] = "object";
    schema["properties"]["task_id"] = {
        {"type", "string"},
        {"description", "The task's id, as its start or its move to the background reported: "
                        "bg-<n> ({tool:bash}), py-<n> ({tool:python_exec}), or a subagent's "
                        "session id. An unknown id is an error listing the running ones."}};
    schema["properties"]["wait_s"] = WaitField();
    schema["required"] = nlohmann::json::array({"task_id"});
    schema["additionalProperties"] = false;
    spec.definition.input_schema = std::move(schema);
    return spec;
}

std::optional<std::string> ParseWait(const nlohmann::json& input, Request& out) {
    if (!input.contains("wait_s") || input.at("wait_s").is_null()) return std::nullopt;
    const auto& value = input.at("wait_s");
    if (!value.is_number()) return std::string("\"wait_s\" must be a number of seconds");
    const double seconds = value.get<double>();
    if (!std::isfinite(seconds) || seconds < 0) return std::string("\"wait_s\" must be 0 or more");
    const double max_seconds = std::chrono::duration<double>(kMaxWaitTimeout).count();
    out.timeout = std::chrono::round<std::chrono::milliseconds>(
        std::chrono::duration<double>(std::min(seconds, max_seconds)));
    return std::nullopt;
}

// wait_tasks: `until` is required and is all or any.
std::optional<std::string> ParseAllRequest(const nlohmann::json& input, Request& out) {
    if (!input.is_object()) return std::string("wait_tasks takes an object");
    const auto until = input.find("until");
    if (until == input.end() || !until->is_string()) {
        return std::string("\"until\" is required: \"all\" or \"any\"");
    }
    if (*until == "all") {
        out.mode = Mode::kAll;
    } else if (*until == "any") {
        out.mode = Mode::kAny;
    } else {
        return "unknown until \"" + until->get<std::string>() + "\": use \"all\" or \"any\"";
    }
    return ParseWait(input, out);
}

// wait_task: `task_id` is required and non-empty.
std::optional<std::string> ParseOneRequest(const nlohmann::json& input, Request& out) {
    if (!input.is_object()) return std::string("wait_task takes an object");
    const auto id = input.find("task_id");
    if (id == input.end() || !id->is_string() || id->get_ref<const std::string&>().empty()) {
        return std::string("\"task_id\" is required: the id the task's start reported");
    }
    out.mode = Mode::kTask;
    out.task_id = id->get<std::string>();
    return ParseWait(input, out);
}

// "bg-1 (bash, completed): make test" -- one line, the label cut.
std::string Describe(const TaskView& task) {
    const std::string_view label = std::string_view(task.label).substr(0, task.label.find('\n'));
    std::string cut = common::TruncateCodePoints(label, kWaitLabelChars);
    if (cut.size() < task.label.size()) cut += "...";
    std::string out = task.id + " (" + task.tool;
    if (task.ended_at) out += std::string(", ") + StateName(task.state);
    out += ")";
    if (!cut.empty()) out += ": " + cut;
    return out;
}

std::string ListRunning(const std::vector<TaskView>& running) {
    std::string out;
    for (const auto& task : running) out += "\n- " + Describe(task);
    return out;
}

struct Claimed {
    TaskView task;
    std::string text;
};

enum class Outcome { kDone, kNothingPending, kUnknownTask, kTimedOut, kCancelled };

// wait_tasks and wait_task: one wait loop, two tools. `one` = wait_task.
class WaitTasksTool final : public tools::Tool {
public:
    WaitTasksTool(TaskIndex& index, TaskWaiters& waiters, bool one)
        : spec_(one ? MakeOneSpec() : MakeAllSpec()), one_(one), index_(index), waiters_(waiters) {}

    const tools::ToolSpec& spec() const override { return spec_; }

    std::string Summary(const nlohmann::json& input) const override {
        const char* field = one_ ? "task_id" : "until";
        if (input.is_object() && input.contains(field) && input.at(field).is_string()) {
            return input.at(field).get<std::string>();
        }
        return {};
    }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        Request request;
        if (auto error = one_ ? ParseOneRequest(input, request) : ParseAllRequest(input, request)) {
            return {.is_error = true, .content_text = *error};
        }
        if (ctx.session_id.empty()) {
            return {.is_error = true, .content_text = spec_.name + " needs a session"};
        }

        // The turn's token: a cancel or the session's end (Terminate fires
        // every token) wakes the wait at once. A context without one (a
        // test, a host that wires none) gets a private token and the poll
        // backstop below.
        const tools::CancelTokenPtr token =
            ctx.cancel_token ? ctx.cancel_token : std::make_shared<tools::CancelToken>();
        const TaskWaiters::Registration registration(waiters_, token);
        const auto cancelled = [&] {
            return token->IsCancelled() || (ctx.is_cancelled && ctx.is_cancelled());
        };

        const auto started = Clock::now();
        const auto deadline = started + request.timeout;
        const auto settle_until = started + kIndexSettle;
        const bool can_claim = static_cast<bool>(ctx.claim_task_result);

        std::vector<Claimed> claimed;
        std::vector<TaskView> running;
        std::vector<TaskView> pending_ids;  // for an unknown-id error
        std::optional<TaskView> target;     // kTask: the task named
        std::string target_note;            // kTask: finished, result not here
        Outcome outcome = Outcome::kDone;

        for (;;) {
            const std::uint64_t generation = waiters_.Generation();
            const auto now = Clock::now();
            running.clear();
            pending_ids.clear();
            target.reset();
            bool awaiting_result = false;  // finished; its result may not be staged yet
            bool target_done = false;

            for (const auto& task : index_.List(ctx.session_id)) {
                if (!task.ended_at) pending_ids.push_back(task);
                // By id alone, though the index keys (tool, id): each
                // producer's ids carry its own prefix (bg-, py-, a subagent's
                // session id), so an id names one task. Were two to collide,
                // the first listed would be the one waited on and claimed.
                if (request.mode == Mode::kTask) {
                    if (task.id != request.task_id || target) continue;
                    target = task;
                }
                if (!task.ended_at) {
                    running.push_back(task);
                    continue;
                }
                if (task.result_claimed) {
                    // Handed to the model by an earlier wait.
                    target_note = Describe(task) +
                                  " finished earlier; its result was already delivered by an "
                                  "earlier wait.";
                    target_done = true;
                    continue;
                }
                if (can_claim) {
                    if (auto text = ctx.claim_task_result(task.tool_use_id)) {
                        index_.MarkResultClaimed(ctx.session_id, task.tool, task.id);
                        claimed.push_back({task, std::move(*text)});
                        target_done = true;
                        continue;
                    }
                    // THE STAGING RACE: the producer reported the end before it
                    // staged the result, and the index may have seen the end
                    // first. Retried until the grace after the end the index
                    // saw (bounded by the deadline below); past it, a result
                    // that is not staged was almost surely delivered at a turn
                    // boundary -- an inference from the grace, so the note
                    // names the message rather than vouching it is above.
                    if (now < *task.ended_at + kResultStagingGrace) {
                        awaiting_result = true;
                        continue;
                    }
                    target_note = Describe(task) +
                                  " finished earlier; its result is not held here: it comes as "
                                  "the <task-result tool_use_id=\"" +
                                  task.tool_use_id + "\"> message (normally already above).";
                } else {
                    target_note = Describe(task) +
                                  " has finished; its result arrives as a <task-result> message.";
                }
                target_done = true;
            }

            // Has the wait been answered?
            bool settling = false;
            if (request.mode == Mode::kTask) {
                if (!target) {
                    if (now < settle_until && now < deadline) {
                        settling = true;
                    } else {
                        outcome = Outcome::kUnknownTask;
                        break;
                    }
                } else if (target_done) {
                    outcome = Outcome::kDone;
                    break;
                }
            } else {
                const bool none_left = running.empty() && !awaiting_result;
                if (none_left && claimed.empty()) {
                    if (now < settle_until && now < deadline) {
                        settling = true;
                    } else {
                        outcome = Outcome::kNothingPending;
                        break;
                    }
                } else if (none_left || (request.mode == Mode::kAny && !claimed.empty())) {
                    outcome = Outcome::kDone;
                    break;
                }
            }
            if (cancelled()) {
                outcome = Outcome::kCancelled;
                break;
            }
            if (now >= deadline) {
                outcome = Outcome::kTimedOut;
                break;
            }

            auto wake = std::min(deadline, now + kCancelPollInterval);
            if (awaiting_result) wake = std::min(wake, now + kResultStagingRetry);
            if (settling) wake = std::min(wake, settle_until);
            std::unique_lock<std::mutex> lock(token->Mu());
            token->Cv().wait_until(lock, wake, [&] {
                return token->IsCancelled() || waiters_.Generation() != generation;
            });
        }

        return Compose(request, outcome, claimed, running, pending_ids, target_note,
                       Clock::now() - started, ctx);
    }

private:
    static tools::ToolResult Compose(const Request& request, Outcome outcome,
                                     const std::vector<Claimed>& claimed,
                                     const std::vector<TaskView>& running,
                                     const std::vector<TaskView>& pending_ids,
                                     const std::string& target_note, Clock::duration waited,
                                     const tools::ToolContext& ctx) {
        if (outcome == Outcome::kUnknownTask) {
            std::string text = "no background task \"" + request.task_id + "\" in this session.";
            if (pending_ids.empty()) {
                text += " None is running.";
            } else {
                text += " Running:" + ListRunning(pending_ids);
            }
            return {true, text, {}};
        }
        if (outcome == Outcome::kNothingPending) {
            return {false,
                    "Nothing pending: no background task is running in this session, and every "
                    "finished one's result has been delivered.",
                    {}};
        }

        std::string text;
        if (!claimed.empty()) {
            text = claimed.size() == 1 ? "1 task finished:\n"
                                       : std::to_string(claimed.size()) + " tasks finished:\n";
            for (const auto& result : claimed) {
                text += "\n" + Describe(result.task) + "\n" + result.text + "\n";
            }
        }
        if (request.mode == Mode::kTask && claimed.empty() && !target_note.empty()) {
            text = target_note + "\n";
        }

        const auto waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(waited);
        switch (outcome) {
            case Outcome::kTimedOut:
                text += "\nTimed out after " + Seconds(waited_ms) + ".";
                if (running.empty()) {
                    // Only a result still being staged held the wait (a
                    // task that ended inside kResultStagingGrace): nothing
                    // runs on, so no "keep running" for it.
                    text += ctx.ResolveToolReferences(
                        " A task that has finished had no result ready yet; it arrives on its "
                        "own, or call " +
                        std::string(request.mode == Mode::kTask ? "{tool:wait_task}"
                                                                : "{tool:wait_tasks}") +
                        " again.");
                } else {
                    text += " Still running:" + ListRunning(running) +
                            ctx.ResolveToolReferences(
                                "\nThey keep running; each result arrives on its own when it "
                                "finishes, or call " +
                                std::string(request.mode == Mode::kTask ? "{tool:wait_task}"
                                                                        : "{tool:wait_tasks}") +
                                " again.");
                }
                break;
            case Outcome::kCancelled:
                text += "\nWait cancelled.";
                if (!running.empty()) text += " Still running:" + ListRunning(running);
                break;
            default:
                if (request.mode != Mode::kTask) {
                    text += running.empty() ? "\nNone left running."
                                            : "\nStill running:" + ListRunning(running);
                }
                break;
        }
        while (!text.empty() && text.front() == '\n') text.erase(text.begin());
        return {false, text, {}};
    }

    tools::ToolSpec spec_;
    bool one_;
    TaskIndex& index_;
    TaskWaiters& waiters_;
};

}  // namespace

std::unique_ptr<tools::Tool> MakeWaitTasksTool(TaskIndex& index, TaskWaiters& waiters) {
    return std::make_unique<WaitTasksTool>(index, waiters, /*one=*/false);
}

std::unique_ptr<tools::Tool> MakeWaitTaskTool(TaskIndex& index, TaskWaiters& waiters) {
    return std::make_unique<WaitTasksTool>(index, waiters, /*one=*/true);
}

}  // namespace minimal::tasks
