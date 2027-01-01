#pragma once

// Scripted LLM providers, for a plugin test that drives something which
// calls a model: a dialect, a compaction strategy, a command or tool that
// asks the model. Hand-written, deliberately without a mocking framework --
// LlmProvider is two methods, so a fake is cheaper than a mock, and an
// interface that needed a mocking framework would be one that grew too big.
//
// Test SDK (scripts/test_sdk_headers.txt, docs/PLUGINS.md "Testing a plugin"):
// server SDK headers and the standard library only, no test framework.

#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/llm/provider.hpp"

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
