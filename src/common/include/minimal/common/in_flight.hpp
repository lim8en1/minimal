#pragma once

// Counts work that can outlive the call that began it -- a detached thread, a
// call its waiter gave up on -- so the work's owner can wait for it, bounded,
// before what the work touches goes: a plugin's state, the host's objects, the
// process statics a log line goes through (spdlog's registry; a thread still
// logging when the exit destroys it crashes the exit).
//
// Held by shared_ptr, and each Hold keeps it alive: work still running past
// its owner's bound counts down into a live object, never a destroyed one.

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <utility>

namespace minimal::common {

class InFlight {
public:
    // One unit of work, counted from its construction to its Release (or its
    // destruction). Taken BEFORE the work can start, so a wait beside the
    // launch never reads zero while the work is still to come; given back as
    // the work's very last act, after everything it touches. Release is not
    // synchronized: one thread releases a Hold (one shared by pointer, as
    // TaskRegistry's, is released by its work). Built from a null count it
    // counts nothing (an owner with no one to report to: a test).
    class Hold {
    public:
        Hold() = default;
        explicit Hold(std::shared_ptr<InFlight> count) : count_(std::move(count)) {
            if (!count_) return;
            std::lock_guard<std::mutex> lock(count_->mu_);
            ++count_->live_;
        }
        Hold(Hold&& other) noexcept : count_(std::move(other.count_)) {}
        Hold& operator=(Hold&& other) noexcept {
            if (this != &other) {
                Release();
                count_ = std::move(other.count_);
            }
            return *this;
        }
        Hold(const Hold&) = delete;
        Hold& operator=(const Hold&) = delete;
        ~Hold() { Release(); }

        // Idempotent.
        void Release() {
            if (!count_) return;
            const std::shared_ptr<InFlight> count = std::move(count_);
            std::lock_guard<std::mutex> lock(count->mu_);
            --count->live_;
            count->cv_.notify_all();
        }

    private:
        std::shared_ptr<InFlight> count_;
    };

    // True once nothing is in flight; false when something still is at `bound`.
    bool WaitIdle(std::chrono::milliseconds bound) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, bound, [this] { return live_ == 0; });
    }

    std::size_t count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return live_;
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::size_t live_ = 0;
};

}  // namespace minimal::common
