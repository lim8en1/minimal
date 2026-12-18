#include "minimal/startup/startup_deadline.hpp"

#include <unistd.h>

#include <utility>

namespace minimal::startup {

StartupDeadline::StartupDeadline(std::chrono::milliseconds budget, Expired on_expired) {
    if (!on_expired) {
        // Formatted now, written with write(2) then: the stuck thread may hold
        // stdio's or the allocator's lock.
        const std::string line =
            "minimal-server: FATAL: startup did not finish within " +
            std::to_string(std::chrono::duration_cast<std::chrono::seconds>(budget).count()) +
            "s; exiting so the next start is not locked out (see the log above for the "
            "last step reached)\n";
        on_expired = [line] {
            [[maybe_unused]] const ssize_t written =
                ::write(STDERR_FILENO, line.data(), line.size());
            ::_exit(1);
        };
    }
    thread_ = std::thread([this, budget, on_expired = std::move(on_expired)] {
        std::unique_lock lock(mu_);
        if (cv_.wait_for(lock, budget, [this] { return disarmed_; })) return;
        lock.unlock();
        on_expired();
    });
}

StartupDeadline::~StartupDeadline() { Disarm(); }

void StartupDeadline::Disarm() {
    {
        std::lock_guard lock(mu_);
        disarmed_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

}  // namespace minimal::startup
