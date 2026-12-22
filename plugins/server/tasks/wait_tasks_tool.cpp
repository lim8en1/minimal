#include "wait_tasks_tool.hpp"

#include <algorithm>
#include <chrono>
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

constexpr std::string_view kTaskPrefix = "task:";

// "600s", "0.3s".
std::string Seconds(std::chrono::milliseconds ms) {
    std::ostringstream out;
    out << std::chrono::duration<double>(ms).count() << "s";
    return out.str();
}

tools::ToolSpec MakeSpec() {
    tools::ToolSpec spec;
    spec.name = kWaitToolName;
    spec.definition.name = kWaitToolName;
    spec.definition.description =
        "Wait for this session's background tasks -- {tool:bash} commands run with detach (or "
        "moved to the background), {tool:python_exec} requests run async or moved to the "
        "background, non-blocking subagents -- and get each finished one's <task-result> block "
        "in this call's result instead of as a separate message at a later turn. A result "
        "returned here is not delivered again. mode \"all\" (default) returns when none is left "
        "running; \"any\" when the first one finishes; \"task:<id>\" (e.g. task:bg-1) waits "
        "for that task -- if it already finished, you get its result, or a note that it is not "
        "held here (an earlier {tool:wait_tasks} returned it, or it comes as a <task-result> "
        "message). On timeout you get what finished and the ids still running; they "
        "keep running and report on their own. A task that never ends by itself (a server, a "
        "watcher, tail -f) never finishes a wait: while one runs, \"all\" -- and \"any\" when "
        "nothing else finishes -- waits out the whole timeout, so wait with \"task:<id>\" for "
        "another task or pass a short timeout_s. With nothing pending it returns at once.";
    nlohmann::json schema = nlohmann::json::object();
    schema["type"] = "object";
    schema["properties"]["mode"]["type"] = "string";
    schema["properties"]["mode"]["description"] =
        "\"all\" (default), \"any\", or \"task:<id>\" with the id the launch reported: "
        "bg-<n> for {tool:bash}, py-<n> for {tool:python_exec}, a subagent's session id for "
        "{tool:spawn_subagent}. An id that is not one of this session's tasks is an error "
        "listing the running ones.";
    // "number", as parsed (ParseRequest): a fraction is rounded to ms, and a
    // value past the maximum is cut to it rather than rejected.
    schema["properties"]["timeout_s"]["type"] = "number";
    schema["properties"]["timeout_s"]["description"] =
        "Seconds to wait at most, fractions allowed (rounded to milliseconds). Default " +
        Seconds(kDefaultWaitTimeout) + "; a larger value than " + Seconds(kMaxWaitTimeout) +
        " waits " + Seconds(kMaxWaitTimeout) + "; 0 returns what has finished without waiting.";
    spec.definition.input_schema = std::move(schema);
    return spec;
}

std::optional<std::string> ParseRequest(const nlohmann::json& input, Request& out) {
    if (input.is_null()) return std::nullopt;  // no arguments: the defaults
    if (!input.is_object()) return std::string("wait_tasks takes an object");
    if (input.contains("mode") && !input.at("mode").is_null()) {
        if (!input.at("mode").is_string()) return std::string("\"mode\" must be a string");
        const auto mode = input.at("mode").get<std::string>();
        if (mode == "all" || mode.empty()) {
            out.mode = Mode::kAll;
        } else if (mode == "any") {
            out.mode = Mode::kAny;
        } else if (mode.starts_with(kTaskPrefix) && mode.size() > kTaskPrefix.size()) {
            out.mode = Mode::kTask;
            out.task_id = mode.substr(kTaskPrefix.size());
        } else {
            return "unknown mode \"" + mode + "\": use \"all\", \"any\" or \"task:<id>\"";
        }
    }
    if (input.contains("timeout_s") && !input.at("timeout_s").is_null()) {
        const auto& value = input.at("timeout_s");
        if (!value.is_number()) return std::string("\"timeout_s\" must be a number of seconds");
        const double seconds = value.get<double>();
        if (!std::isfinite(seconds) || seconds < 0) {
            return std::string("\"timeout_s\" must be 0 or more");
        }
        const double max_seconds = std::chrono::duration<double>(kMaxWaitTimeout).count();
        out.timeout = std::chrono::round<std::chrono::milliseconds>(
            std::chrono::duration<double>(std::min(seconds, max_seconds)));
    }
    return std::nullopt;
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

class WaitTasksTool final : public tools::Tool {
public:
    WaitTasksTool(TaskIndex& index, TaskWaiters& waiters)
        : spec_(MakeSpec()), index_(index), waiters_(waiters) {}

    const tools::ToolSpec& spec() const override { return spec_; }

    std::string Summary(const nlohmann::json& input) const override {
        if (input.is_object() && input.contains("mode") && input.at("mode").is_string()) {
            return input.at("mode").get<std::string>();
        }
        return "all";
    }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        Request request;
        if (auto error = ParseRequest(input, request)) return {true, *error, {}};
        if (ctx.session_id.empty()) return {true, "wait_tasks needs a session", {}};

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
                    // Handed to the model by an earlier wait_tasks call.
                    target_note = Describe(task) +
                                  ctx.ResolveToolReferences(
                                      " finished earlier; its result was already delivered by a "
                                      "previous {tool:wait_tasks} call.");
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
                        "own, or call {tool:wait_tasks} again.");
                } else {
                    text += " Still running:" + ListRunning(running) +
                            ctx.ResolveToolReferences(
                                "\nThey keep running; each result arrives on its own when it "
                                "finishes, or call {tool:wait_tasks} again.");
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
    TaskIndex& index_;
    TaskWaiters& waiters_;
};

}  // namespace

std::unique_ptr<tools::Tool> MakeWaitTasksTool(TaskIndex& index, TaskWaiters& waiters) {
    return std::make_unique<WaitTasksTool>(index, waiters);
}

}  // namespace minimal::tasks
