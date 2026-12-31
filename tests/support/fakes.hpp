#pragma once

// Hand-written fakes, deliberately without a mocking framework.
//
// The interfaces here are tiny by design -- LlmProvider is two methods,
// PermissionChecker / HistoryStore are one each -- so fakes are cheaper than
// GMock. That is a property worth protecting: an interface that needs a mocking
// framework to test is an interface that grew too big.
//
// Shared across the in-tree suites, server and plugin tests alike (the
// minimal::test_support target, tests/CMakeLists.txt); neither installed nor
// exported.

#include <algorithm>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "minimal/commands/command.hpp"
#include "minimal/commands/command_context.hpp"
#include "minimal/llm/provider.hpp"
#include "minimal/session/history_store.hpp"
#include "minimal/tools/permission.hpp"
#include "minimal/tools/permission_checker.hpp"
#include "minimal/tools/tool.hpp"
#include "minimal/tools/tool_registry.hpp"

namespace minimal::testing {

// Scripted provider. Queue responses (and optionally errors) in the order the
// loop should see them; every ChatRequest is recorded for assertion.
class FakeLlmProvider : public llm::LlmProvider {
public:
    // What BindsThinkingToPrefix reports: off like every non-Claude backend,
    // on to exercise the compaction thinking drop.
    bool binds_thinking = false;
    bool BindsThinkingToPrefix() const override { return binds_thinking; }

    struct Step {
        std::optional<llm::ChatResponse> response{};
        std::optional<llm::LlmError> error{};
        std::vector<llm::StreamEvent> events{};  // emitted through the sink first
        std::function<void()> during{};          // run on the calling thread, before events
        // On a sink abort, return `response`'s content (stop reason
        // Cancelled), as a real provider returns what streamed so far;
        // otherwise an empty response.
        bool partial_on_abort = false;
    };

    void PushResponse(llm::ChatResponse response, std::vector<llm::StreamEvent> events = {}) {
        std::lock_guard<std::mutex> lock(mu_);
        steps_.push_back(Step{std::move(response), std::nullopt, std::move(events)});
    }
    void PushPartialOnAbort(llm::ChatResponse response, std::vector<llm::StreamEvent> events) {
        std::lock_guard<std::mutex> lock(mu_);
        steps_.push_back(Step{std::move(response), std::nullopt, std::move(events), {}, true});
    }
    void PushResponseDuring(llm::ChatResponse response, std::function<void()> during) {
        std::lock_guard<std::mutex> lock(mu_);
        steps_.push_back(Step{std::move(response), std::nullopt, {}, std::move(during)});
    }
    void PushError(llm::LlmError error) {
        std::lock_guard<std::mutex> lock(mu_);
        steps_.push_back(Step{std::nullopt, std::move(error), {}});
    }
    // A stream that fails part-way: `events` reach the sink, then `error`.
    void PushErrorAfter(llm::LlmError error, std::vector<llm::StreamEvent> events) {
        std::lock_guard<std::mutex> lock(mu_);
        steps_.push_back(Step{std::nullopt, std::move(error), std::move(events)});
    }

    // Through the virtual StreamComplete: a subclass intercepts both entry
    // points by overriding that one alone (it must not also override
    // Complete, or it sees each Complete twice).
    llm::ChatResponse Complete(const llm::ChatRequest& request) override {
        return StreamComplete(request, [](const llm::StreamEvent&) { return true; });
    }

    llm::ChatResponse StreamComplete(const llm::ChatRequest& request,
                                      const llm::StreamEventSink& sink) override {
        // ChatRequest::messages is a SPAN, and this outlives the call -- the
        // whole point of recording is to assert after the fact. So the messages
        // are copied into storage this owns and the recorded span is re-pointed
        // at that copy. Storing the request verbatim would dangle the moment the
        // loop's history reallocated, which is every append.
        //
        // A deque, not a vector: recorded spans point INTO the elements, so the
        // container must not move them when it grows.
        //
        // The mutex, not merely paranoia: a Session's worker thread runs the
        // call while the test's main thread spins on call_count() -- the
        // cancel-during-backoff rendezvous -- so the recorded state is written
        // and read from two threads with no other happens-before edge.
        Step step;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto& owned = recorded_messages_.emplace_back(request.messages.begin(),
                                                          request.messages.end());
            llm::ChatRequest copy = request;
            copy.messages = owned;
            requests_.push_back(std::move(copy));
            if (steps_.empty()) {
                throw llm::LlmError(llm::LlmErrorCategory::RequestError,
                                    "FakeLlmProvider: no scripted step remaining");
            }
            step = std::move(steps_.front());
            steps_.pop_front();
        }
        // Something that happens WHILE the model replies (a background result
        // landing mid-request). Outside the lock: it may call back into the
        // session, which reads call_count().
        if (step.during) step.during();

        for (const auto& event : step.events) {
            if (sink && !sink(event)) {
                // Sink asked to abort: mirror a real provider, which returns a
                // partial response rather than throwing.
                llm::ChatResponse cancelled;
                if (step.partial_on_abort && step.response) cancelled = *step.response;
                cancelled.stop_reason = llm::StopReason::Cancelled;
                return cancelled;
            }
        }
        if (step.error) throw *step.error;
        return *step.response;
    }

    std::size_t call_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return requests_.size();
    }

    // Synchronised access ends here. The reference return is read-only, and
    // every caller reads it after the loop (or the session worker, via
    // Terminate) has joined -- thread join is a happens-before edge, so no
    // lock is taken and none may be: the references point into the container.
    const std::vector<llm::ChatRequest>& requests() const { return requests_; }

private:
    mutable std::mutex mu_;
    std::deque<Step> steps_;
    std::deque<std::vector<llm::Message>> recorded_messages_;
    std::vector<llm::ChatRequest> requests_;
};

// Runs beside a turn, so the dispatcher must answer it beside a live one.
class BlockingBesideTurnCommand : public commands::HarnessCommand {
public:
    std::string_view Name() const override { return "peek"; }
    std::string_view Summary() const override { return "answers during a turn"; }
    std::string_view Usage() const override { return "/peek"; }
    bool RunsBesideTurn() const override { return true; }
    commands::CommandResult Execute(commands::CommandContext&,
                                     const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("peeked");
    }
};

// Does NOT run beside a turn, so it must be queued for the worker and land at
// a turn boundary rather than mid-cycle.
// An LLMCommand, which is a DIFFERENT rule from "not beside a turn": a mutating
// HarnessCommand is meant to queue and run at the next turn boundary, while an
// LLMCommand needs the provider and the history to itself and must be refused
// while a turn is in flight. Only the type distinguishes them.
class RecordingLlmCommand : public commands::LLMCommand {
public:
    std::string_view Name() const override { return "llmrecord"; }
    std::string_view Summary() const override { return "an LLM command that records"; }
    std::string_view Usage() const override { return "/llmrecord"; }
    commands::CommandResult Execute(commands::CommandContext&,
                                     const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("llm recorded");
    }
};

// A fencing command that is not an LLMCommand (/reload's shape).
class RecordingFencedCommand : public commands::HarnessCommand {
public:
    std::string_view Name() const override { return "fencerecord"; }
    std::string_view Summary() const override { return "a fencing command that records"; }
    std::string_view Usage() const override { return "/fencerecord"; }
    bool FencesTurn() const override { return true; }
    commands::CommandResult Execute(commands::CommandContext&,
                                    const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("fence recorded");
    }
};

class RecordingCommand : public commands::HarnessCommand {
public:
    std::string_view Name() const override { return "record"; }
    std::string_view Summary() const override { return "records that it ran"; }
    std::string_view Usage() const override { return "/record"; }
    commands::CommandResult Execute(commands::CommandContext&,
                                     const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("recorded");
    }
};

// Shared script for ScriptedProvider. Unlike FakeLlmProvider's per-instance
// queue, every provider instance handed the SAME script consumes one queue in
// real time -- which is what makes multi-session scripting deterministic: a
// blocking subagent reusing its parent's preset consumes the parent's steps
// in the order the sessions actually interleave.
struct ScriptedProviderScript {
    void Push(llm::ChatResponse response, std::vector<llm::StreamEvent> events = {}) {
        std::lock_guard<std::mutex> lock(mu);
        steps.push_back(
            FakeLlmProvider::Step{std::move(response), std::nullopt, std::move(events)});
    }
    void Push(llm::LlmError error) {
        std::lock_guard<std::mutex> lock(mu);
        steps.push_back(FakeLlmProvider::Step{std::nullopt, std::move(error), {}});
    }

    std::mutex mu;
    std::deque<FakeLlmProvider::Step> steps;
    // Recorded requests with owned message storage: ChatRequest::messages is a
    // span into the loop's history, which reallocates on every append. A deque
    // owns the copies because its elements do not move on growth.
    std::deque<std::vector<llm::Message>> owned_messages;
    std::vector<llm::ChatRequest> requests;
};

class ScriptedProvider : public llm::LlmProvider {
public:
    explicit ScriptedProvider(std::shared_ptr<ScriptedProviderScript> script)
        : script_(std::move(script)) {}

    llm::ChatResponse Complete(const llm::ChatRequest& request) override {
        return StreamComplete(request, [](const llm::StreamEvent&) { return true; });
    }

    llm::ChatResponse StreamComplete(const llm::ChatRequest& request,
                                     const llm::StreamEventSink& sink) override {
        FakeLlmProvider::Step step;
        {
            std::lock_guard<std::mutex> lock(script_->mu);
            auto& owned = script_->owned_messages.emplace_back(request.messages.begin(),
                                                               request.messages.end());
            llm::ChatRequest copy = request;
            copy.messages = owned;
            script_->requests.push_back(std::move(copy));
            if (script_->steps.empty()) {
                throw llm::LlmError(llm::LlmErrorCategory::RequestError,
                                    "ScriptedProvider: no scripted step remaining");
            }
            step = std::move(script_->steps.front());
            script_->steps.pop_front();
        }
        for (const auto& event : step.events) {
            if (sink && !sink(event)) {
                llm::ChatResponse cancelled;
                cancelled.stop_reason = llm::StopReason::Cancelled;
                return cancelled;
            }
        }
        if (step.error) throw *step.error;
        return *step.response;
    }

private:
    std::shared_ptr<ScriptedProviderScript> script_;
};

// Configurable tool. Records every invocation; can claim a path so the
// out-of-workdir composition can be exercised.
//
// Thread-safe by construction: parallel dispatch may invoke a parallel-safe
// tool CONCURRENTLY within one round, and a fake that models a parallel-safe
// tool must tolerate that -- the same obligation a real plugin tool takes on
// with parallel_safe() == true (ToolContext is per-invocation; this fake's own
// recording needs the mutex).
class FakeTool : public tools::Tool {
public:
    explicit FakeTool(std::string name, std::string result_text = "ok")
        : result_text_(std::move(result_text)) {
        spec_.name = std::move(name);
        spec_.definition.name = spec_.name;
        spec_.definition.description = "fake tool";
        spec_.definition.input_schema = nlohmann::json::object();
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            calls.push_back(input);
        }
        if (ctx.emit_output) ctx.emit_output(result_text_);
        // A tool opts its own text into reference resolution; the fake opts
        // in its whole result when a test asks it to.
        std::string text =
            resolve_references_ ? ctx.ResolveToolReferences(result_text_) : result_text_;
        return tools::ToolResult{is_error_, std::move(text), display_, turn_result_, turn_failure_};
    }

    bool path_confinement_supported() const override { return path_key_.has_value(); }
    std::optional<std::string> ExtractPath(const nlohmann::json& input) const override {
        if (!path_key_) return std::nullopt;
        if (!input.contains(*path_key_)) return std::nullopt;
        return input.at(*path_key_).get<std::string>();
    }

    // Pattern-subject support, two flavors: command_subject_ mimics bash (the
    // subject is input["command"], not a path); otherwise the base default
    // applies (ExtractPath for confinement tools).
    std::optional<std::string> PatternSubject(const nlohmann::json& input) const override {
        if (!command_subject_) return tools::Tool::PatternSubject(input);
        if (!input.contains("command")) return std::nullopt;
        return input.at("command").get<std::string>();
    }
    void set_command_subject(bool value) { command_subject_ = value; }

    // Stage support, mirroring the command-subject split: when set, stages
    // come from a fixed list (or input["stages"] when present, per-call).
    std::optional<std::vector<std::string>> PatternStages(
        const nlohmann::json& input) const override {
        if (!command_subject_) return tools::Tool::PatternStages(input);
        if (input.contains("stages") && input.at("stages").is_array()) {
            return input.at("stages").get<std::vector<std::string>>();
        }
        if (stages_.has_value()) return *stages_;
        return std::nullopt;
    }
    void set_stages(std::optional<std::vector<std::string>> value) { stages_ = std::move(value); }


    tools::PermissionDisclosure Disclose(const nlohmann::json& input,
                                         const tools::ToolContext& ctx) const override {
        if (!disclosure_) return tools::Tool::Disclose(input, ctx);
        return *disclosure_;
    }

    void set_path_key(std::string key) { path_key_ = std::move(key); }
    void set_description(std::string text) { spec_.definition.description = std::move(text); }
    void set_input_schema(nlohmann::json schema) {
        spec_.definition.input_schema = std::move(schema);
    }
    void set_resolve_references(bool value) { resolve_references_ = value; }
    void set_is_error(bool value) { is_error_ = value; }
    void set_display(nlohmann::json display) { display_ = std::move(display); }
    void set_turn_result(nlohmann::json value) { turn_result_ = std::move(value); }
    void set_turn_failure(std::string reason) { turn_failure_ = std::move(reason); }
    // Declared like a real turn-ending tool: whenever it can end the turn.
    bool ends_turn() const override { return turn_result_.has_value() || turn_failure_.has_value(); }
    void set_disclosure(tools::PermissionDisclosure disclosure) {
        disclosure_ = std::move(disclosure);
    }

    std::vector<nlohmann::json> calls;
    // `calls.size()` read under the lock: for a test asserting on a tool a
    // session worker may still be running.
    std::size_t call_count() {
        std::lock_guard<std::mutex> lock(mu_);
        return calls.size();
    }

private:
    tools::ToolSpec spec_;
    std::string result_text_;
    std::optional<std::string> path_key_;
    bool command_subject_ = false;
    std::optional<std::vector<std::string>> stages_;
    std::optional<tools::PermissionDisclosure> disclosure_;
    bool is_error_ = false;
    bool resolve_references_ = false;
    nlohmann::json display_ = nullptr;
    std::optional<nlohmann::json> turn_result_;
    std::optional<std::string> turn_failure_;
    // Guards `calls` against concurrent executes (parallel dispatch).
    std::mutex mu_;
};

// Parks inside execute() until the test releases it or the turn's cancel
// token fires -- the deterministic rendezvous for "pause/cancel landed
// MID-TOOL" tests: while parked, the worker is provably inside Phase 2, so
// whatever the test does next cannot race the loop's provider call.
class GatedTool : public tools::Tool {
public:
    explicit GatedTool(std::string name, std::atomic<bool>& started) : started_(started) {
        spec_.name = std::move(name);
        spec_.definition.name = spec_.name;
        spec_.definition.description = "parks until released or cancelled";
        spec_.definition.input_schema = nlohmann::json::object();
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::ToolResult execute(const nlohmann::json&, tools::ToolContext& ctx) override {
        started_.store(true, std::memory_order_release);
        std::unique_lock<std::mutex> lock(mu_);
        // wait_for in a polling loop, not a bare wait: Cancel fires the TURN'S
        // cancel token (whose cv this tool does not wait on), so the predicate
        // must be re-polled on the tool's own clock. A bare wait would sleep
        // through the cancel's notify and deadlock the join.
        while (!released_.load(std::memory_order_acquire) &&
               !(ctx.cancel_token != nullptr && ctx.cancel_token->IsCancelled())) {
            cv_.wait_for(lock, std::chrono::milliseconds(5));
        }
        return tools::ToolResult{false, "gated result"};
    }

    void Release() {
        released_.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(mu_);
        cv_.notify_all();
    }

private:
    std::atomic<bool>& started_;
    std::atomic<bool> released_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    tools::ToolSpec spec_;
};

class InMemoryHistoryStore : public session::HistoryStore {
public:
    // Token counts are a persistence concern; the in-memory fake ignores them.
    // Attributions are recorded, parallel to `messages`, so loop tests can
    // assert what a persisted row would carry.
    //
    // MUTEXED, like the real store: a session's worker thread appends while
    // the test's main thread polls `messages` directly (WaitForInTranscript
    // and friends). The unlocked version was a TSan-clean fake that lied --
    // every test racing a live session's appends against a plain vector read
    // reported a data race whose fix belonged in the fake, not the test.
    // Readers copy under the lock (Snapshot) so a concurrent Append cannot
    // invalidate an iteration; a test wanting live contention semantics can
    // still lock mu_ itself.
    void Append(const llm::Message& message, std::optional<int> output_tokens,
                const session::MessageAttribution& attribution) override {
        (void)output_tokens;
        std::lock_guard<std::mutex> lock(mu_);
        if (fail_append_at && messages.size() == *fail_append_at) {
            throw std::runtime_error("simulated store failure");
        }
        messages.push_back(message);
        attributions.push_back(attribution);
    }
    // When set, the append that would become row N throws, as a failed
    // SQLite write does.
    std::optional<std::size_t> fail_append_at;
    // The fake starts empty and never compacts, so position is seq.
    std::int64_t last_appended_seq() const override {
        std::lock_guard<std::mutex> lock(mu_);
        return static_cast<std::int64_t>(messages.size()) - 1;
    }
    // Checkpoint tracking mirrors the real store, so compaction tests can
    // assert what a resume would consume.
    session::CompactionStamp SaveCompactionCheckpoint(
        std::int64_t boundary_seq, const llm::Message& summary,
        const session::CompactionMeta& meta) override {
        std::lock_guard<std::mutex> lock(mu_);
        checkpoint_meta = meta;
        const session::CompactionStamp stamp{static_cast<std::int64_t>(messages.size()) - 1,
                                             ++checkpoint_stamp_ms};
        if (meta.skipped) return stamp;   // a guard's notice, never a checkpoint (as in SQLite)
        checkpoint_boundary = boundary_seq;
        checkpoint_summary = summary;
        checkpoint_cleared = false;
        return stamp;
    }
    void ClearCompactionCheckpoint() override {
        std::lock_guard<std::mutex> lock(mu_);
        checkpoint_cleared = true;
        checkpoint_boundary.reset();
        checkpoint_summary = llm::Message{};
    }
    // Copy-out read: iteration over the live vector races Append; tests
    // polling for a message to land must snapshot instead.
    std::vector<llm::Message> Snapshot() const {
        std::lock_guard<std::mutex> lock(mu_);
        return messages;
    }
    // Direct access is retained for tests that construct the store before any
    // session exists (no concurrency yet); synchronize with mu_ when a session
    // may be running.
    std::vector<llm::Message> messages;
    std::vector<session::MessageAttribution> attributions;   // parallel to messages
    std::optional<std::int64_t> checkpoint_boundary;
    llm::Message checkpoint_summary;
    session::CompactionMeta checkpoint_meta;
    bool checkpoint_cleared = false;
    std::int64_t checkpoint_stamp_ms = 0;   // the fake's created_at clock: strictly increasing
    mutable std::mutex mu_;
};

class AlwaysAllowPermissionChecker : public tools::PermissionChecker {
public:
    tools::PermissionResponse check(const tools::PermissionRequest& request) override {
        seen.push_back(request);
        return {tools::PermissionDecision::Allow, {}};
    }
    std::vector<tools::PermissionRequest> seen;
};

class AlwaysDenyPermissionChecker : public tools::PermissionChecker {
public:
    tools::PermissionResponse check(const tools::PermissionRequest& request) override {
        seen.push_back(request);
        return {tools::PermissionDecision::Deny, {}};
    }
    std::vector<tools::PermissionRequest> seen;
};

// Never consulted; asserting `called` stayed false proves a decision was reached
// without a round-trip (Bypass, AlwaysAllow, AlwaysDeny, or a satisfied grant).
class UnreachablePermissionChecker : public tools::PermissionChecker {
public:
    tools::PermissionResponse check(const tools::PermissionRequest&) override {
        called = true;
        return {tools::PermissionDecision::Allow, {}};
    }
    bool called = false;
};

// Allows, and takes every grant the disclosure offers -- the "operator clicked
// every 'allow ... this session' button" case, which is what makes the
// second-invocation-is-silent behaviour testable.
class GrantingPermissionChecker : public tools::PermissionChecker {
public:
    explicit GrantingPermissionChecker(std::vector<std::string> keys_to_grant = {})
        // grant_all_ reads keys_, not the parameter: the parameter has already
        // been moved from by the time this initialiser runs.
        : keys_(std::move(keys_to_grant)), grant_all_(keys_.empty()) {}

    tools::PermissionResponse check(const tools::PermissionRequest& request) override {
        seen.push_back(request);
        tools::PermissionResponse response{tools::PermissionDecision::Allow, {}};
        for (const auto& offer : request.disclosure.grants) {
            const bool wanted =
                grant_all_ || std::find(keys_.begin(), keys_.end(), offer.key) != keys_.end();
            if (wanted) response.granted_keys.push_back(offer.key);
        }
        return response;
    }

    std::vector<tools::PermissionRequest> seen;

private:
    std::vector<std::string> keys_;
    bool grant_all_;
};

// --- Permission policies -----------------------------------------------------
//
// What a plugin's permission spec produces in production (permission_spec.hpp),
// written directly: one call rule per tool, plus the outside-the-project rule
// every listed tool gets (it only applies to path-bearing tools). A tool with
// no rule ASKS -- the production default for a tool nobody governs.
inline tools::PermissionPolicy Rules(
    std::initializer_list<std::pair<std::string, tools::PermissionMode>> rules,
    tools::PermissionMode outside = tools::PermissionMode::Ask) {
    tools::PermissionPolicy policy;
    for (const auto& [key, mode] : rules) {
        tools::ToolRule rule;
        rule.call.mode = mode;
        rule.call.source = "test";
        rule.outside = tools::ModeRule{outside, {}, "test"};
        policy.tools[key] = std::move(rule);
    }
    return policy;
}

// Adds pattern rules to one tool's call rule (creating it at `mode` first).
inline void AddPatterns(tools::PermissionPolicy& policy, const std::string& key,
                        std::vector<tools::PermissionPatternRule> patterns,
                        tools::PermissionMode mode = tools::PermissionMode::Ask) {
    auto [it, inserted] = policy.tools.try_emplace(key);
    if (inserted) {
        it->second.call = tools::ModeRule{mode, {}, "test"};
        it->second.outside = tools::ModeRule{tools::PermissionMode::Ask, {}, "test"};
    }
    for (auto& pattern : patterns) it->second.call.patterns.push_back(std::move(pattern));
}

// Every tool `keys` names at `mode`, inside the project and out.
inline tools::PermissionPolicy UniformPolicy(const std::vector<std::string>& keys,
                                             tools::PermissionMode mode) {
    tools::PermissionPolicy policy;
    for (const auto& key : keys) {
        tools::ToolRule rule;
        rule.call = tools::ModeRule{mode, {}, "test"};
        rule.outside = tools::ModeRule{mode, {}, "test"};
        policy.tools[key] = std::move(rule);
    }
    return policy;
}

// Every tool registered in `registry` (its permission keys), allowed / denied.
inline tools::PermissionPolicy AllowAllPolicy(const tools::ToolRegistry& registry) {
    return UniformPolicy(registry.PermissionKeys(), tools::PermissionMode::AlwaysAllow);
}
inline tools::PermissionPolicy DenyAllPolicy(const tools::ToolRegistry& registry) {
    return UniformPolicy(registry.PermissionKeys(), tools::PermissionMode::AlwaysDeny);
}

// --- Message construction helpers -------------------------------------------

inline llm::Message UserText(std::string text) {
    return llm::Message{llm::Role::User, {llm::TextBlock{std::move(text)}}};
}

inline llm::ChatResponse TextResponse(std::string text,
                                       llm::StopReason stop = llm::StopReason::EndTurn) {
    llm::ChatResponse response;
    response.content.push_back(llm::TextBlock{std::move(text)});
    response.stop_reason = stop;
    response.usage.input_tokens = 10;
    response.usage.output_tokens = 5;
    return response;
}

inline llm::ChatResponse ToolUseResponse(std::string id, std::string name,
                                          nlohmann::json input = nlohmann::json::object()) {
    llm::ChatResponse response;
    response.content.push_back(llm::ToolUseBlock{std::move(id), std::move(name), std::move(input)});
    response.stop_reason = llm::StopReason::ToolUse;
    response.usage.input_tokens = 10;
    response.usage.output_tokens = 5;
    return response;
}

}  // namespace minimal::testing
