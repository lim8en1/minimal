#pragma once

// A reader/writer lock that admits its callers in arrival order: a reader
// waits behind a writer that came first, a writer behind the readers that
// came first, and readers queued back to back share. std::shared_mutex
// leaves that order to the library -- libc++'s admits a waiting writer ahead
// of every waiting reader, glibc's lets a reader in beside another while a
// writer waits -- so a busy side can hold the other off for as long as it
// stays busy: overlapping reads (the totals, /cost, the spend view, the
// budget gate) stalling the observer thread's appends, or the reverse.
//
// Blocking forms only (lock/unlock, lock_shared/unlock_shared): what the
// store's std::unique_lock and std::shared_lock call. No try_ or timed
// forms. The waits cannot throw: condition_variable::wait throws nothing,
// and the predicates throw nothing.

#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace minimal::cost_tracker {

class FairSharedMutex {
public:
    void lock() {
        std::unique_lock<std::mutex> guard(mu_);
        const std::uint64_t ticket = next_ticket_++;
        cv_.wait(guard, [&] { return serving_ == ticket && !writing_ && readers_ == 0; });
        writing_ = true;
        ++serving_;
    }

    void unlock() {
        {
            const std::lock_guard<std::mutex> guard(mu_);
            writing_ = false;
        }
        cv_.notify_all();
    }

    void lock_shared() {
        std::unique_lock<std::mutex> guard(mu_);
        const std::uint64_t ticket = next_ticket_++;
        cv_.wait(guard, [&] { return serving_ == ticket && !writing_; });
        ++readers_;
        ++serving_;
        guard.unlock();
        // The next in line may be a reader that shares with this one.
        cv_.notify_all();
    }

    void unlock_shared() {
        bool last = false;
        {
            const std::lock_guard<std::mutex> guard(mu_);
            last = --readers_ == 0;
        }
        if (last) cv_.notify_all();
    }

    // Callers waiting to be admitted; for tests that need a waiter in place
    // before they release the lock.
    std::uint64_t queued_for_testing() const {
        const std::lock_guard<std::mutex> guard(mu_);
        return next_ticket_ - serving_;
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::uint64_t next_ticket_ = 0;  // the ticket the next caller takes
    std::uint64_t serving_ = 0;      // the ticket at the head of the queue
    std::uint64_t readers_ = 0;
    bool writing_ = false;
};

}  // namespace minimal::cost_tracker
