#pragma once

// A bounded job queue with one worker thread, for the unary gRPC calls the TUI
// used to make ON THE LOOP THREAD -- some of them inside a Renderer lambda
// (see app.cpp's frame-assembly comment). RefreshScrollback (2s), SuggestPaths
// (250ms), CreateSession (5s), ListSessions/DeleteSession (2s) all blocked the
// whole UI for up to their deadline on a merely-slow server; two of them ran
// on every frame that changed the transcript version or every keystroke after
// '@'.
//
// This mirrors SessionClient::Stream's own writer thread (session_client.cpp):
// a bounded std::deque, a condition_variable, one worker draining it in order.
// One worker gives FIFO ordering for free, which is why a queued delete can
// never race ahead of a list that was queued after it -- there is no pool to
// reorder them.
//
// Jobs run arbitrary work (typically a blocking unary RPC) off the loop
// thread and are expected to publish their result into AppState/SessionState
// themselves, under those types' own mutexes, and call BumpUiVersion() (or a
// mutator that already does) so the pump's next tick redraws from it -- the
// same contract the reader threads already satisfy. This queue has no
// opinion about what a job does; it only guarantees ordered, off-thread
// execution and a clean join at teardown.

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include "minimal/client/rpc_policy.hpp"

namespace minimal::client {

class RpcQueue {
public:
    using Job = std::function<void()>;

    // `capacity` bounds the backlog: a queue whose worker is stuck behind a
    // wedged server (no per-job deadline is enforced here -- each job is
    // expected to carry its own, the way every unary call already does) must
    // not grow client memory without limit. A full queue drops the OLDEST
    // droppable job rather than refusing the newest: a stale @-mention query
    // is worthless once a newer one is queued behind it (must-run jobs are
    // never dropped -- see Submit), and dropping one keeps Submit()
    // from ever blocking the loop thread -- the one thing this class exists
    // to prevent.
    // `drain_on_stop`: Stop() runs every job still queued before joining,
    // instead of discarding them -- for queues whose jobs are obligations
    // (the stream closer: a queued Detach IS the server's goodbye), not
    // requests whose answer nobody will read after shutdown.
    explicit RpcQueue(std::size_t capacity = kRpcQueueCapacity, bool drain_on_stop = false);
    ~RpcQueue();

    RpcQueue(const RpcQueue&) = delete;
    RpcQueue& operator=(const RpcQueue&) = delete;

    // Enqueues `job` for the worker thread. Never blocks. A no-op after
    // Stop() (or during ~RpcQueue), so a straggling Submit from a callback
    // mid-teardown is silently dropped rather than resurrecting the worker.
    //
    // `must_run` marks a job the drop-oldest eviction may NEVER drop. Jobs
    // that resolve a latch -- a scrollback refresh (clears the refresh
    // machine's refresh_pending via its refresh_seq bump), an older-page
    // fetch (clears the load-older latch inside the job), an ConnectSlot
    // or sessionless command (resolves queued user actions), a
    // command-catalog fetch (clears its slot's in-flight flag) -- strand
    // that latch forever when evicted: the setter already fired and the job
    // was the only clearer. Keystroke-class jobs (@-mention suggestions)
    // stay droppable (the default): their slot asks an unanswered query
    // again (MentionQuerySlots), so an eviction costs a retry, not the
    // list. A queue full of must-run
    // jobs cannot be evicted into; it is allowed to overrun capacity
    // rather than strand one -- bounded in practice by the handful of
    // per-tab latches that exist.
    // Returns false when the job was refused (the queue is stopping).
    bool Submit(Job job, bool must_run = false);

    // Wakes the worker with no more work coming and joins it. Idempotent,
    // and every call returns only once the worker is joined: a second,
    // concurrent Stop() -- the destructor's or any other -- waits for the
    // first one's join.
    // Jobs still queued when Stop() runs are DISCARDED unless the queue was
    // constructed with drain_on_stop. The TUI's is not -- the
    // caller state they'd mutate (AppState/SessionState) may already be
    // torn down by the time Stop() is reachable (RunTui calls it right
    // after the pump joins, before CloseAllTabs).
    //
    // Stop()'s join is UNBOUNDED against whatever job is currently
    // executing (a blocking gRPC call with its own multi-second deadline,
    // typically): by the time RunTui calls this the terminal has already
    // been restored, so a job still in flight makes the process sit with no
    // output for up to that long, looking hung rather than merely slow.
    // There is no cancellation hook into an arbitrary job's own
    // grpc::ClientContext (a larger change, not undertaken here) -- Busy()
    // below exists so the caller can at least say something before joining.
    // A job that makes several calls (the multi-page scrollback refresh)
    // checks Stopping() between them, so the wait is one call's deadline,
    // not the sum of them.
    void Stop();

    // True once Stop() has begun: a job running several RPCs in a row stops
    // before its next one, since nobody will read its answer.
    bool Stopping() const;

    // True if a job is queued or currently executing. Racy by construction
    // (the answer can change the instant after this returns) -- meant only
    // to decide whether to print a "waiting..." notice before Stop()'s
    // unbounded join, not to make a correctness decision.
    bool Busy() const;

private:
    void WorkerMain();

    // A queued job plus its eviction class (see Submit). must_run jobs are
    // skipped by drop-oldest: they resolve latches whose only clearer is
    // the job itself.
    struct Item {
        Job job;
        bool must_run;
    };

    std::size_t capacity_;
    bool drain_on_stop_ = false;
    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<Item> queue_;
    bool stopping_ = false;
    bool running_job_ = false;   // guarded by mtx_; true only while WorkerMain is inside job()
    std::mutex join_mtx_;        // serializes Stop()'s join (never taken under mtx_)
    std::thread worker_;
};

}  // namespace minimal::client
