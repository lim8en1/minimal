#pragma once

// The core registry behind core.pending_tasks (pending_task_service.hpp):
// the background work that holds the server up. Core owns it because core
// owns the server's lifetime -- the idle exit (rpc::ServerHousekeeping) reads
// HoldingCount(), and shutdown raises CancelAll().
//
// Entries carry what a listing needs (id, name, kind, state, started-at):
// the presence stream (rpc::SessionServiceImpl::Presence) reads Snapshot()
// for the model-metadata fetches a client shows, and the catalog watch
// (rpc::CatalogWatch) hears each of them end (SetEndListener).

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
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
        PendingTaskKind kind = PendingTaskKind::kOther;
        State state = State::kRunning;
        // Wall-clock, for a listing; never earlier than the entry begun
        // before it, even across a clock stepped back.
        std::chrono::system_clock::time_point started_at;
    };

    PendingTasks();
    ~PendingTasks() override;

    PendingTasks(const PendingTasks&) = delete;
    PendingTasks& operator=(const PendingTasks&) = delete;

    std::unique_ptr<PendingTask> Begin(std::string name,
                                       PendingTaskKind kind = PendingTaskKind::kOther) override;

    // Called with the kind of every task that ends from now on, on the
    // thread that ended it, after the task has left the listing and with no
    // lock held. It must be quick and must not block (it runs wherever work
    // drops its handle -- a fetch's own thread, a lookup's caller): signal,
    // never work. One listener; a later call replaces it, an empty one
    // removes it.
    using EndListener = std::function<void(PendingTaskKind)>;
    void SetEndListener(EndListener listener);

    // The tasks pending now, oldest first.
    std::vector<Entry> Snapshot() const;
    std::size_t Count() const;
    // Those that hold the server up: every kind but kModelMetadata, a cache
    // refresh the idle exit does not wait for (pending_task_service.hpp).
    std::size_t HoldingCount() const;

    // Raises the cancel signal of every pending task and of every task begun
    // from now on. Idempotent; never blocks.
    void CancelAll();
    // Whether CancelAll has run: the server is stopping.
    bool cancelled() const;

private:
    struct Shared;
    class Handle;
    std::shared_ptr<Shared> shared_;
};

}  // namespace minimal::lifetime
