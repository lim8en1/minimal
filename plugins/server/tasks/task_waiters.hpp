#pragma once

// Wakes wait_tasks calls when the index changes. A waiter parks on its turn's
// CancelToken cv -- so a turn cancel or the session's end wakes it with no
// second mechanism -- and registers that token here, with its session; the
// observer calls Notify(session) after every change it folds into the index,
// which wakes that session's waiters only.
//
// Lost wakeups: Notify bumps the generation BEFORE notifying, and a waiter
// snapshots the generation before it reads the index and parks with the
// predicate "generation moved" under the token's mutex. A change landing
// between its read and its park is therefore seen by the predicate.
//
// Lock order: mu_ -> a token's mutex (Notify), never the reverse: a waiter
// holds only its token's mutex while parked, and registers/unregisters
// without it.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "minimal/tools/cancel_token.hpp"

namespace minimal::tasks {

class TaskWaiters {
public:
    // Unregisters on destruction.
    class Registration {
    public:
        Registration(TaskWaiters& waiters, std::string session_id, tools::CancelTokenPtr token)
            : waiters_(waiters), session_id_(std::move(session_id)), token_(std::move(token)) {
            std::lock_guard<std::mutex> lock(waiters_.mu_);
            waiters_.tokens_.emplace_back(session_id_, token_);
        }
        ~Registration() {
            std::lock_guard<std::mutex> lock(waiters_.mu_);
            // The pair this registered: one token may wait for two sessions.
            const auto it = std::find_if(
                waiters_.tokens_.begin(), waiters_.tokens_.end(), [this](const auto& entry) {
                    return entry.first == session_id_ && entry.second == token_;
                });
            if (it != waiters_.tokens_.end()) waiters_.tokens_.erase(it);
        }
        Registration(const Registration&) = delete;
        Registration& operator=(const Registration&) = delete;

    private:
        TaskWaiters& waiters_;
        std::string session_id_;
        tools::CancelTokenPtr token_;
    };

    std::uint64_t Generation() const { return generation_.load(std::memory_order_acquire); }

    // Wakes the waiters of `session_id` only: a wait lists its own session's
    // tasks, and another session's change cannot answer it. The generation
    // stays global -- a waiter it lets through early only re-lists.
    void Notify(const std::string& session_id) {
        generation_.fetch_add(1, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& [session, token] : tokens_) {
            if (session == session_id) token->Notify();
        }
    }

private:
    std::atomic<std::uint64_t> generation_{0};
    std::mutex mu_;
    std::vector<std::pair<std::string, tools::CancelTokenPtr>> tokens_;
};

}  // namespace minimal::tasks
