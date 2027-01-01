#pragma once

// core.pending_tasks: background work that holds the server up while it runs.
//
// The server exits once nothing needs it -- no attached client, no live
// session, no pending task (a model-metadata fetch aside: PendingTaskKind) --
// after a short grace (ARCHITECTURE.md, "Server lifetime"). Work on a thread
// of its own (a download at startup, a refresh, a pass over a store)
// registers here for exactly as long as it runs, so the process neither
// exits under it nor waits on a guess of how long it takes.
// Interface only, header-only: core implements it (lifetime::PendingTasks)
// and Provides it before any plugin loads, so a registration hook can Begin
// work straight away -- before the server listens, so no idle exit can slip
// in ahead of it.
//
// THE HANDLE IS THE TASK. Begin registers it; destroying the handle ends it.
// Hold it while the work runs and no longer: a thread that idles between
// passes begins one task per pass, never one for its whole life, or the
// server would never exit. A wait the server was ASKED for is work: the
// scheduler plugin holds one task while any schedule is pending, as a
// starting server holds "awaiting first client".
//
// SHUTDOWN IS COOPERATIVE. Once the server has stopped serving -- after a
// signal, or the idle exit -- every task's cancel signal is raised, before
// the rest of the teardown. Work checks
// cancel_requested() between steps, or sleeps in WaitForCancel, stops early
// and drops the handle. Nothing is interrupted, and the owner still joins its
// own thread.
//
// Thread-safe. A handle may be destroyed on any thread, and may outlive the
// service object (the state it reaches is shared).

#include <chrono>
#include <memory>
#include <string>

namespace minimal::lifetime {

inline constexpr const char* kPendingTaskServiceName = "core.pending_tasks";

// What a task is, where core reads more into it than "the server waits for
// it". kModelMetadata: a fetch of what the model catalog is built from -- a
// provider's model listing, a metadata catalog's download, a price list.
// While one runs, an interactive client shows that model metadata is being
// fetched; when one ends, core re-resolves what the catalog answers (the
// model list, the live sessions' limits), since what it fetched may have
// changed them. It does NOT hold the server by itself: it refreshes a cache
// for whoever is looking, and once no client, session or other task needs
// the server, the idle exit goes ahead and cancels it -- the next start
// fetches again. (A fetch a call or a session waits on is held by that.)
enum class PendingTaskKind {
    kOther,
    kModelMetadata,
};

class PendingTask {
public:
    virtual ~PendingTask() = default;  // ends the task

    // Whether the server asked the work to stop.
    virtual bool cancel_requested() const = 0;
    // Waits up to `wait` for the cancel signal; true once it is raised. For
    // work that pauses between steps: the pause ends when shutdown begins.
    virtual bool WaitForCancel(std::chrono::milliseconds wait) const = 0;
};

class PendingTaskService {
public:
    virtual ~PendingTaskService() = default;

    // Registers `name` -- what an operator reads in a listing, "<plugin>:
    // <what>" by convention -- as pending until the handle is destroyed.
    // Never null. Begun once shutdown has started, the task is born
    // cancelled.
    virtual std::unique_ptr<PendingTask> Begin(std::string name,
                                               PendingTaskKind kind = PendingTaskKind::kOther) = 0;
};

}  // namespace minimal::lifetime
