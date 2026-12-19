#pragma once

// Wakes wait_tasks calls when the index changes. A waiter parks on its turn's
// CancelToken cv -- so a turn cancel or the session's end wakes it with no
// second mechanism -- and registers that token here; the observer calls
// Notify() after every change it folds into the index.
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
#include <utility>
#include <vector>

#include "minimal/tools/cancel_token.hpp"

namespace minimal::tasks {

class TaskWaiters {
public:
    // Unregisters on destruction.
    class Registration {
    public:
        Registration(TaskWaiters& waiters, tools::CancelTokenPtr token)
            : waiters_(waiters), token_(std::move(token)) {
            std::lock_guard<std::mutex> lock(waiters_.mu_);
            waiters_.tokens_.push_back(token_);
        }
        ~Registration() {
            std::lock_guard<std::mutex> lock(waiters_.mu_);
            const auto it = std::find(waiters_.tokens_.begin(), waiters_.tokens_.end(), token_);
            if (it != waiters_.tokens_.end()) waiters_.tokens_.erase(it);
        }
        Registration(const Registration&) = delete;
        Registration& operator=(const Registration&) = delete;

    private:
        TaskWaiters& waiters_;
        tools::CancelTokenPtr token_;
    };

    std::uint64_t Generation() const { return generation_.load(std::memory_order_acquire); }

    void Notify() {
        generation_.fetch_add(1, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& token : tokens_) token->Notify();
    }

private:
    std::atomic<std::uint64_t> generation_{0};
    std::mutex mu_;
    std::vector<tools::CancelTokenPtr> tokens_;
};

}  // namespace minimal::tasks
