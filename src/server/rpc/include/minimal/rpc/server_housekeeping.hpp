#pragma once

// The server's own periodic duties, on one thread: the idle exit and the
// session database's WAL checkpoint. Kept out of SessionRegistry, whose
// reaper is about sessions; this is about the process.
//
// THE IDLE EXIT. The server is needed while
//   - a call is in flight (CallGate): a client's presence stream, a session
//     stream, a plugin subscription, any unary call;
//   - something else holds it (`holds`: attached clients, a live session --
//     SessionRegistry::AnySessionHolds);
//   - a task is pending (lifetime::PendingTasks) -- a model-metadata fetch
//     aside, a cache refresh nobody waits on -- "awaiting first client"
//     among them: registered at construction, it ends with the first call,
//     once the client that spawned the server is gone without one, or after
//     first_client_wait, so a server whose spawner never connects still goes
//     away.
// Once none of that has been true for idle_grace -- any call admitted since
// the last tick restarts it -- the drain runs (CallGate, and the spawn lock
// of common/server_handover.hpp):
//   1. BeginDrain: nothing may be in flight; a call arriving from here on
//      cancels the drain.
//   2. The spawn lock, without waiting: a client holding it is reaching or
//      starting a server right now, so this one stays.
//   3. CommitDrain: refused (the lock let go) if a call cancelled the drain
//      or something began to hold meanwhile.
//   4. on_exit (Server::RequestShutdown), which only asks: Server::Wait's
//      shutdown thread closes the listener, and Wait removes the socket file
//      once it has; calls reaching the closed gate meanwhile are refused with
//      DrainingStatus.
// A throw before the commit gives the drain up (gate serving, lock let go)
// and propagates; once committed, on_exit runs whatever else throws, and is
// asked again on the next tick if it throws itself.
// The lock stays taken until the process is gone: a client turned away as
// draining waits for it, and must not start the next server while this one
// still holds the stores' locks.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

#include "minimal/common/periodic_task.hpp"
#include "minimal/config/policy.hpp"
#include "minimal/lifetime/pending_tasks.hpp"
#include "minimal/rpc/call_gate.hpp"
#include "minimal/rpc/policy.hpp"

namespace minimal::rpc {

// The pending task a starting server holds until its first call arrives.
inline constexpr std::string_view kAwaitingFirstClientTask = "server: awaiting first client";

class ServerHousekeeping {
public:
    struct Config {
        // How long the server stays once nothing needs it. 0 = never exit
        // (daemon deployment).
        std::chrono::milliseconds idle_grace = config::kDefaultIdleGrace;
        // The calls in flight and the drain. Null: the server never exits.
        CallGate* gate = nullptr;
        // Pending tasks hold the server (HoldingCount); "awaiting first
        // client" is one. Null: no tasks, and no first-client wait.
        lifetime::PendingTasks* tasks = nullptr;
        std::chrono::milliseconds first_client_wait = kFirstClientWait;
        // Whether the client that spawned this server has let go of it (its
        // end of the liveness pipe is closed: it exited, or it holds the
        // server by a call by now). Ends the first-client wait early when no
        // call came: nobody is coming. Empty: no spawner (a server started
        // by hand), and the wait runs first_client_wait.
        std::function<bool()> spawner_gone;
        // Anything else that holds the server (attached clients, live
        // sessions). Empty: nothing.
        std::function<bool()> holds;
        // The spawn lock: take it without waiting (true when taken), and let
        // it go when the drain does not commit -- which must be a no-op once
        // a shutdown by signal holds it for good. Both or neither (the
        // constructor refuses one alone: a lock taken and never let go).
        // Empty: no lock.
        std::function<bool()> take_spawn_lock;
        std::function<void()> release_spawn_lock;
        // Fired once the exit is committed, from the housekeeping thread;
        // must not block (production: Server::RequestShutdown). From then on
        // a tick does nothing (the committing tick skips its checkpoint too):
        // the server is going. A throw is logged and the call made again on
        // the next tick. Empty: no idle exit at all, and no first-client
        // wait -- as with a null gate or idle_grace 0.
        std::function<void()> on_exit;
        // Called every tick, after the idle check. Empty: no periodic work.
        std::function<void()> periodic_checkpoint;
        std::chrono::milliseconds tick = kHousekeepingTick;
        // Test seams at the drain's two racy points: once the drain has
        // begun (a call arriving here must cancel it), and once it has
        // committed (a call arriving here must be refused as draining).
        std::function<void()> on_drain_begun;
        std::function<void()> on_drain_committed;
    };

    // Starts ticking immediately; "awaiting first client" starts now.
    // Throws std::invalid_argument for a spawn lock that is taken but never
    // let go (take_spawn_lock without release_spawn_lock, or the reverse).
    explicit ServerHousekeeping(Config config);
    ~ServerHousekeeping();

    ServerHousekeeping(const ServerHousekeeping&) = delete;
    ServerHousekeeping& operator=(const ServerHousekeeping&) = delete;

    // Idempotent. After it returns no callback runs again -- call it before
    // tearing down anything the callbacks capture.
    void Stop();

    // One tick at `now`. Public so tests can drive the clock.
    void Tick(std::chrono::steady_clock::time_point now);

    // Whether the exit was committed. Any thread.
    bool exiting() const { return exiting_.load(std::memory_order_acquire); }

private:
    bool ExitEnabled() const;
    bool Holds() const;
    void TryExit();
    void RequestExit();  // on_exit, a throw logged; exit_requested_ once it returned

    Config config_;
    std::unique_ptr<lifetime::PendingTask> awaiting_first_client_;
    std::chrono::steady_clock::time_point first_client_deadline_;
    std::uint64_t admitted_seen_ = 0;
    std::optional<std::chrono::steady_clock::time_point> idle_since_;
    std::atomic<bool> exiting_{false};
    bool exit_requested_ = false;  // the tick thread's own, like idle_since_
    std::unique_ptr<common::PeriodicTask> task_;  // last: its thread reads the above
};

}  // namespace minimal::rpc
