#pragma once

// The core registry behind core.pending_tasks (pending_task_service.hpp):
// the background work that holds the server up. Core owns it because core
// owns the server's lifetime -- the idle exit (rpc::ServerHousekeeping) reads
// Count(), and shutdown raises CancelAll().
//
// Entries carry what a listing needs (id, name, state, started-at), so an
// operator-facing listing can read Snapshot() as it is; none exists yet.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "minimal/lifetime/pending_task_service.hpp"

namespace minimal::lifetime {

class PendingTasks final : public PendingTaskService {
public:
    enum class State {
        kRunning,
        kCancelling,  // the cancel signal is up; the work has not finished yet
    };
    struct Entry {
        std::uint64_t id = 0;  // in Begin order
        std::string name;
        State state = State::kRunning;
        // Wall-clock, for a listing; never earlier than the entry begun
        // before it, even across a clock stepped back.
        std::chrono::system_clock::time_point started_at;
    };

    PendingTasks();
    ~PendingTasks() override;

    PendingTasks(const PendingTasks&) = delete;
    PendingTasks& operator=(const PendingTasks&) = delete;

    std::unique_ptr<PendingTask> Begin(std::string name) override;

    // The tasks pending now, oldest first.
    std::vector<Entry> Snapshot() const;
    std::size_t Count() const;

    // Raises the cancel signal of every pending task and of every task begun
    // from now on. Idempotent; never blocks.
    void CancelAll();

private:
    struct Shared;
    class Handle;
    std::shared_ptr<Shared> shared_;
};

}  // namespace minimal::lifetime
