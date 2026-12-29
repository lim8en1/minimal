#pragma once

// The skeleton every "ask the client and block" call shares:
// WirePermissionChecker, WireConfirmationBroker and WirePluginPromptBroker each
// own one
// WirePrompt and keep only their own event construction and answer filtering.
//
// Ask() registers the request id and publishes in one step under the pending
// lock -- the client can answer the instant the event is written, so the slot
// must exist first or a fast answer arrives with nowhere to go; and an attach
// replaying open prompts must not see the slot before its broadcast is queued. It then awaits and narrows the typed
// PendingAnswer to the caller's alternative. nullopt covers every fail-closed
// case alike: cancelled, terminating, timed out, or an answer of another
// broker's type delivered against this id (structurally unreadable here, not
// something a caller has to detect).
//
// Free of gRPC beyond building the event, so it is testable in-process.

#include <atomic>
#include <chrono>
#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <variant>

#include "minimal/rpc/event_broadcaster.hpp"
#include "minimal/rpc/pending_requests.hpp"
#include "minimal/rpc/policy.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::rpc {

class WirePrompt {
public:
    // `id_prefix` ("perm-", "confirm-", "prompt-") is a diagnostic for logs only;
    // the typed answer narrowing is the safety mechanism. A zero
    // `unattended_timeout` waits forever. `turn_scoped`: a question asked on
    // behalf of the running turn, refused once it is cancelled (see
    // PendingRequests::Register).
    WirePrompt(std::string session_id, EventBroadcaster& queue, PendingRequests& pending,
               std::chrono::milliseconds unattended_timeout, std::string id_prefix,
               bool turn_scoped)
        : session_id_(std::move(session_id)),
          queue_(queue),
          pending_(pending),
          unattended_timeout_(unattended_timeout),
          id_prefix_(std::move(id_prefix)),
          turn_scoped_(turn_scoped) {}

    // `build(event, request_id)` fills in the event's payload; the session id
    // is already set. Blocks until an answer, cancellation, termination or the
    // unattended timeout. `on_open(request_id)`, when given, runs once the
    // question is out, unless the turn is already over: what a caller that
    // may answer it itself (Answer) needs to know which one is open. A throw
    // from it withdraws the question, then propagates.
    template <typename Answer, typename Build>
    std::optional<Answer> Ask(Build&& build,
                              const std::function<void(const std::string&)>& on_open = {}) {
        return AskDetailed<Answer>(std::forward<Build>(build), on_open).answer;
    }

    // Answers an open question on the waiter's behalf, as a client's answer
    // would: the first answer wins, and the PromptResolved broadcast drops it
    // from every client. False when it was answered already, withdrawn or
    // never open. Any thread.
    bool Answer(const std::string& request_id, PendingAnswer answer) {
        return pending_.Resolve(request_id, std::move(answer),
                                [&] { PublishResolved(request_id); });
    }

    // Ask() plus WHY there is no answer, for a caller that reports it (the
    // plugin prompt tells the model "timed out" apart from "cancelled").
    // timed_out is inferred: no answer, the session not shut down, and the
    // configured unattended timeout fully elapsed.
    template <typename Answer>
    struct Detailed {
        std::optional<Answer> answer;
        bool timed_out = false;
    };
    template <typename Answer, typename Build>
    Detailed<Answer> AskDetailed(Build&& build,
                                 const std::function<void(const std::string&)>& on_open = {}) {
        const std::string request_id =
            id_prefix_ + std::to_string(next_id_.fetch_add(1, std::memory_order_relaxed));
        v1::ServerEvent event;
        event.set_session_id(session_id_);
        std::forward<Build>(build)(event, request_id);
        // Registered WITH the event: the slot keeps it for replay to a stream
        // that attaches while the worker is still parked here. Published under
        // the same lock (see PendingRequests::Register): a replay racing it
        // would otherwise queue the prompt twice, or a fast answer's
        // PromptResolved ahead of the prompt, stranding a modal. Publish never
        // blocks: a full subscriber drops its own oldest. Every attached
        // subscriber gets the prompt; the first answer wins.
        auto registration = pending_.Register(
            request_id, event, PendingAnswer{std::in_place_type<Answer>}.index(),
            [&] { queue_.Publish(std::move(event)); }, turn_scoped_);
        if (on_open && !registration.Abandoned()) {
            // A throw leaves no prompt on a client that nothing waits on.
            try {
                on_open(request_id);
            } catch (...) {
                registration.Withdraw([&] { PublishResolved(request_id); });
                throw;
            }
        }

        // THE UNATTENDED BOUND counts only time with no client attached that
        // can answer (an observer cannot, so it does not count): a user who
        // is attached but away from the keyboard is exactly who the prompt is
        // waiting for, and auto-denying their work is worse than waiting. The
        // wait runs in slices so attachment can be re-read; a client attaching
        // resets the clock (and, via prompt replay, sees the prompt).
        const bool bounded = unattended_timeout_ > std::chrono::milliseconds::zero();
        std::optional<PendingAnswer> answer;
        bool timed_out = false;
        if (!bounded) {
            answer = registration.AwaitResponse(std::nullopt);
        } else {
            const auto slice = std::min(unattended_timeout_, kUnattendedPollSlice);
            std::chrono::milliseconds unattended{0};
            auto last = std::chrono::steady_clock::now();
            while (true) {
                answer = registration.AwaitResponse(slice);
                if (answer || registration.Abandoned()) break;
                const auto now = std::chrono::steady_clock::now();
                if (queue_.subscriber_count() > 0) {
                    unattended = std::chrono::milliseconds::zero();
                } else {
                    unattended += std::chrono::duration_cast<std::chrono::milliseconds>(now - last);
                    if (unattended >= unattended_timeout_) {
                        timed_out = true;
                        break;
                    }
                }
                last = now;
            }
        }
        if (!answer) {
            // The waiter gave up (timeout, cancel): dismiss the modal on every
            // attached client, which would otherwise keep offering a question
            // nobody is waiting on. Withdraw closes the slot first, so no later
            // attach replays it.
            registration.Withdraw([&] { PublishResolved(request_id); });
            return {std::nullopt, timed_out};
        }
        const auto* typed = std::get_if<Answer>(&*answer);
        if (typed == nullptr) return {};
        return {*typed, false};
    }

private:
    // The dismissal of `request_id`'s modal, on every attached client.
    void PublishResolved(const std::string& request_id) {
        v1::ServerEvent resolved;
        resolved.set_session_id(session_id_);
        resolved.mutable_prompt_resolved()->set_request_id(request_id);
        queue_.Publish(std::move(resolved));
    }

    std::string session_id_;
    EventBroadcaster& queue_;
    PendingRequests& pending_;
    std::chrono::milliseconds unattended_timeout_;
    std::string id_prefix_;
    bool turn_scoped_;
    std::atomic<std::uint64_t> next_id_{0};
};

}  // namespace minimal::rpc
