#include "minimal/llm/turn_notices.hpp"
#include "minimal/sidecar/task_registry.hpp"

#include <algorithm>
#include <exception>
#include <memory>
#include <thread>
#include <utility>

namespace minimal::sidecar {

namespace {

using tools::BackgroundTaskEvent;

bool StateIsRunning(BackgroundTaskEvent::State state) {
    return state == BackgroundTaskEvent::State::kStarted;
}

// The run time first, then the state (release): a reader that sees the
// terminal state sees how long the task ran.
void StoreTerminal(TaskRegistry::TaskState& task, BackgroundTaskEvent::State state) {
    task.ran_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - task.started_at)
                          .count(),
                      std::memory_order_relaxed);
    task.state.store(static_cast<int>(state), std::memory_order_release);
}

}  // namespace

void TaskRegistry::EmitEvent(const WatchHandles& h, const TaskState& task,
                             BackgroundTaskEvent::State state) {
    if (!h.emit_task_event) return;
    // Deliberately UNGUARDED: a throwing handle callback escapes to the
    // caller, which decides what it means. A body's own call escapes to the
    // containment wrapper, which degrades it to a failed task; Finish's
    // terminal emission is contained in Finish (the result it staged already
    // says how the task ended). The FAILURE paths guard their own emissions,
    // below and in Start, because an exception there would escape a catch or
    // a thread body.
    BackgroundTaskEvent event;
    event.task_id = task.id;
    event.tool_use_id = h.tool_use_id;
    event.command = task.label;
    event.pid = task.pid;
    event.state = state;
    h.emit_task_event(event);
}

void TaskRegistry::Finish(TaskState& task, const WatchHandles& handles,
                          BackgroundTaskEvent::State final_state,
                          const std::string& result_text, bool is_error) {
    // The result first, then the lifecycle event: whoever sees the task end
    // (the session's live count, the loop's wait for the turn's work, a
    // wait_tasks claim) finds its result already staged -- there is no
    // instant where the task is over and its result is nowhere.
    // kKilled means the session is gone; do not bother staging a message its
    // session will refuse (Push would return false -- skipping is equivalent,
    // just quieter).
    // A throw out of the injection is contained HERE: the terminal event must
    // still go out, or the task would read running in its session forever.
    if (final_state != BackgroundTaskEvent::State::kKilled && handles.schedule_injection) {
        // Logged where it is known, never copied: a copy can throw too.
        const auto dropped = [&](const char* why) {
            if (!handles.logger) return;
            try {
                handles.logger->warn("{}[{}] task {}: result dropped; {}", "task",
                                     task.session_id, task.id, why);
            } catch (...) {
            }
        };
        bool staged = false;
        try {
            staged = handles.schedule_injection(
                llm::MakeTaskResultMessage(handles.tool_use_id, is_error, result_text));
            if (!staged) dropped("the session is terminating or its queue is full");
        } catch (const std::exception& e) {
            try {
                if (handles.logger) {
                    handles.logger->warn("{}[{}] task {}: result dropped; staging it threw: {}",
                                         "task", task.session_id, task.id, e.what());
                }
            } catch (...) {
            }
        } catch (...) {
            dropped("staging it threw");
        }
    }

    // A throw out of the event sink is contained here too, and the end is
    // sent once more with the SAME outcome: the result staged above already
    // says how the task ended, and the containment wrapper's kFailed would
    // contradict it. A repeat of the same terminal state is harmless (the
    // session and the tasks index key tasks by id); one never sent would
    // leave the task reading running.
    const auto resend = [&](const char* what) {
        try {
            if (handles.logger) {
                handles.logger->warn("{}[{}] task {}: reporting its end threw ({}); sending it "
                                     "again",
                                     "task", task.session_id, task.id, what);
            }
        } catch (...) {
        }
        try {
            EmitEvent(handles, task, final_state);
        } catch (...) {
        }
    };
    try {
        EmitEvent(handles, task, final_state);
    } catch (const std::exception& e) {
        resend(e.what());
    } catch (...) {
        resend("unknown exception");
    }

    // THE terminal state is stored LAST -- after the injection and the
    // lifecycle event, never before. That makes "state is terminal" a quiescence
    // guarantee for every waiter on it (CountRunning, the tests' joins): once
    // it reads terminal, this thread will write nothing else.
    StoreTerminal(task, final_state);
}

void TaskRegistry::PruneFinishedLocked(std::vector<std::shared_ptr<TaskState>>& tasks) {
    std::size_t finished = 0;
    for (const auto& task : tasks) {
        if (!StateIsRunning(
                static_cast<BackgroundTaskEvent::State>(task->state.load(std::memory_order_acquire)))) {
            ++finished;
        }
    }
    std::size_t excess = finished > kMaxFinishedTaskRecordsPerSession
                             ? finished - kMaxFinishedTaskRecordsPerSession
                             : 0;
    if (excess == 0) return;
    tasks.erase(std::remove_if(tasks.begin(), tasks.end(),
                               [&excess](const std::shared_ptr<TaskState>& task) {
                                   if (excess == 0 ||
                                       StateIsRunning(static_cast<BackgroundTaskEvent::State>(
                                           task->state.load(std::memory_order_acquire)))) {
                                       return false;
                                   }
                                   --excess;
                                   return true;
                               }),
                tasks.end());
}

std::optional<std::string> TaskRegistry::Start(StartArgs args, std::string* error) {
    // Over the limit is an ERROR THE MODEL ADAPTS TO, not a queue it blocks
    // in. start_mutex_ closes the check-then-act gap: the check and the push
    // below span the registration, and two concurrent Starts could both pass
    // the check before either pushed. (A task FINISHING between the two only
    // lowers the count -- the safe direction -- so this lock suffices.)
    //
    // The lock covers ONLY the check + registration. The STARTED emission and
    // the watcher's creation run outside it: both are plugin-seam or
    // allocation work that can block or take real time, and holding a
    // process-wide start gate across them would wedge every other session's
    // Start -- including its refusals -- behind one slow callback.
    // The watcher is counted from here, before anything of the task exists:
    // a WaitForWatchers beside this Start must not read zero while a watcher
    // is still to come. The slot goes to the watcher, which gives it back as
    // its very last act; every other way out of Start gives it back on the
    // way.
    class WatcherSlot {
    public:
        explicit WatcherSlot(std::shared_ptr<Watchers> watchers)
            : watchers_(std::move(watchers)) {
            std::lock_guard<std::mutex> lock(watchers_->mu);
            ++watchers_->live;
        }
        WatcherSlot(WatcherSlot&&) noexcept = default;
        WatcherSlot& operator=(WatcherSlot&&) = delete;
        ~WatcherSlot() { Release(); }
        void Release() {
            if (!watchers_) return;
            const std::shared_ptr<Watchers> watchers = std::move(watchers_);
            std::lock_guard<std::mutex> lock(watchers->mu);
            --watchers->live;
            watchers->cv.notify_all();
        }

    private:
        std::shared_ptr<Watchers> watchers_;
    };
    WatcherSlot slot(watchers_);

    std::shared_ptr<TaskState> task;
    bool refused = false;
    {
        std::lock_guard<std::mutex> start_lock(start_mutex_);
        if (args.max_running > 0 && CountRunning(args.session_id) >= args.max_running) {
            if (error != nullptr) {
                *error = "background task limit reached (" + std::to_string(args.max_running) +
                         " running); wait for one to finish";
            }
            refused = true;
        } else {
            task = std::make_shared<TaskState>();
            task->id = args.id_prefix + "-" +
                       std::to_string(next_id_.fetch_add(1, std::memory_order_relaxed));
            task->session_id = args.session_id;
            task->label = args.label;
            task->pid = args.pid;
            task->started_at = std::chrono::steady_clock::now();
            task->session_lifetime = args.handles.session_lifetime;
            std::lock_guard<std::mutex> lock(mutex_);
            tasks_[args.session_id].push_back(task);
            PruneFinishedLocked(tasks_[args.session_id]);
        }
    }
    if (refused) {
        // The caller launches the real process BEFORE this cap check (the
        // check must be authoritative, so the fork precedes it). On refusal
        // `args` dies here with its body never run -- nobody would drain,
        // kill, reap, or forget that child: a live orphan group, a zombie at
        // exit, and a stale pgid in the atexit sweep set that pid reuse turns
        // into a wrong-target kill. Run the containment cleanup now -- OUTSIDE
        // start_mutex_, released above: cleanup can call
        // BoundedReapAfterKill, which blocks for up to ~5s, and holding the
        // shared start gate across that would wedge every OTHER session's
        // Start (refusals included) behind this one, contradicting the
        // lock's own documented "check + registration only" scope.
        if (args.cleanup) {
            try {
                args.cleanup();
            } catch (...) {
            }
        }
        return std::nullopt;
    }

    // STARTED goes out before any output delta can (the watcher does not
    // exist yet), so a client never sees output for a task it was not told
    // about.
    try {
        EmitEvent(args.handles, *task, BackgroundTaskEvent::State::kStarted);
    } catch (...) {
        // A throwing handle callback must not leave a registered, running task
        // behind an exception: the watcher still starts and owns the child.
    }

    // The containment wrapper. Every plugin seam runs under a guard because
    // plugin code is arbitrary; a detached thread body is the one place where
    // an uncaught exception does not merely fail a call -- it calls
    // std::terminate and takes every session in the process down. The body's
    // own failure paths should degrade to task-failed values; this catches
    // what those paths cannot (a throw out of a handle callback, out of the
    // allocator itself). Best-effort throughout: the first exception already
    // means something is broken, and a second must not escape.
    //
    // Detached, never joined: the task may outlive the turn, the worker, and
    // the session. Everything the thread touches is owned -- the shared
    // TaskState, the handles (channels-backed), the body's captures -- so no
    // teardown path can strand it on freed memory. The process statics it
    // logs through are the exception: those the exit destroys, so the
    // watcher is counted, and the registry's owner waits for the count
    // before the exit (WaitForWatchers).
    //
    // std::thread's constructor allocates and can throw (resource exhaustion)
    // -- and by this point the task is already registered and announced as
    // STARTED. Contained here rather than in the watcher's guard, because the
    // watcher thread is precisely what failed to come into existence: run the
    // cleanup, mark the task terminal so CountRunning never wedges the
    // session at its limit on a task that will never report.
    // The watcher is built inside the try too: copying `cleanup` and the
    // handles into it allocates, and a throw there would leave the task
    // registered and STARTED with nobody to end it.
    try {
        auto body = std::move(args.body);
        // `cleanup` is copied into the watcher, not moved: the thread-creation
        // failure path below still needs the original to kill the launched child.
        const auto cleanup = args.cleanup;
        auto guarded = [task, body = std::move(body), cleanup,
                        handles = args.handles]() mutable {
            // Every step guarded, the log included (a logger can throw too): an
            // exception out of here is std::terminate on a detached thread. A
            // task whose body already stored its terminal state keeps it -- its
            // terminal event is out, and a second would contradict it.
            const auto contain = [&](const char* what) {
                if (cleanup) {
                    try {
                        cleanup();
                    } catch (...) {
                    }
                }
                if (handles.logger) {
                    try {
                        handles.logger->error("{}[{}] task {}: watcher failed: {}", "task",
                                              task->session_id, task->id, what);
                    } catch (...) {
                    }
                }
                if (!StateIsRunning(static_cast<BackgroundTaskEvent::State>(
                        task->state.load(std::memory_order_acquire)))) {
                    return;
                }
                try {
                    EmitEvent(handles, *task, BackgroundTaskEvent::State::kFailed);
                } catch (...) {
                }
                StoreTerminal(*task, BackgroundTaskEvent::State::kFailed);
            };
            try {
                body(*task, handles);
            } catch (const std::exception& e) {
                contain(e.what());
            } catch (...) {
                contain("unknown exception");
            }
        };
        // The slot is given back after `guarded` and every capture in it
        // are released (a capture's destructor can close a pipe, end a
        // session's channels) -- which is why it is boxed: released by hand,
        // not by the thread's teardown after the count. A thread that fails
        // to start destroys the lambda, and the slot with it.
        auto work = std::make_unique<decltype(guarded)>(std::move(guarded));
        std::thread([slot = std::move(slot), work = std::move(work)]() mutable {
            (*work)();
            work.reset();
            slot.Release();
        }).detach();
    } catch (...) {
        if (args.cleanup) {
            try {
                args.cleanup();
            } catch (...) {
            }
        }
        // The log and the event before the terminal state, as everywhere:
        // once the state reads terminal, nothing touches the handles again.
        try {
            common::Logger& logger =
                args.handles.logger ? *args.handles.logger : common::DefaultLogger();
            logger.error("{}[{}] task {}: watcher could not be set up; task killed", "task",
                         task->session_id, task->id);
        } catch (...) {
        }
        try {
            EmitEvent(args.handles, *task, BackgroundTaskEvent::State::kFailed);
        } catch (...) {
        }
        StoreTerminal(*task, BackgroundTaskEvent::State::kFailed);
        if (error != nullptr) {
            *error = "failed to start background task (its watcher could not be set up)";
        }
        return std::nullopt;
    }

    return task->id;
}

std::vector<TaskRegistry::TaskInfo> TaskRegistry::List(const std::string& session_id) {
    std::vector<TaskInfo> running, finished;
    std::vector<std::shared_ptr<TaskState>> snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto it = tasks_.find(session_id); it != tasks_.end()) snapshot = it->second;
    }
    const auto now = std::chrono::steady_clock::now();
    for (const auto& task : snapshot) {
        TaskInfo info;
        info.id = task->id;
        info.label = task->label;
        info.pid = task->pid;
        info.state = static_cast<BackgroundTaskEvent::State>(
            task->state.load(std::memory_order_acquire));
        // Read after the state (acquire): a terminal state's run time is set.
        const std::int64_t ran = task->ran_ms.load(std::memory_order_relaxed);
        info.elapsed_ms = !StateIsRunning(info.state) && ran >= 0
                              ? ran
                              : std::chrono::duration_cast<std::chrono::milliseconds>(
                                    now - task->started_at)
                                    .count();
        if (StateIsRunning(info.state)) {
            running.push_back(std::move(info));
        } else {
            finished.push_back(std::move(info));
        }
    }
    // Finished tasks, newest first: the ones that just completed are the ones
    // the operator is looking for. Running keeps registry order (oldest first
    // -- the one that has been running longest is the one to check on).
    std::reverse(finished.begin(), finished.end());
    running.insert(running.end(), finished.begin(), finished.end());
    return running;
}

std::size_t TaskRegistry::CountRunning(const std::string& session_id) {
    std::size_t count = 0;
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto it = tasks_.find(session_id); it != tasks_.end()) {
        for (const auto& task : it->second) {
            const auto state = static_cast<BackgroundTaskEvent::State>(
                task->state.load(std::memory_order_acquire));
            if (StateIsRunning(state)) ++count;
        }
    }
    return count;
}

TaskRegistry::~TaskRegistry() { (void)WaitForWatchers(kWatcherWindDownCeiling); }

bool TaskRegistry::WaitForWatchers(std::chrono::milliseconds bound) {
    std::unique_lock<std::mutex> lock(watchers_->mu);
    return watchers_->cv.wait_for(lock, bound, [this] { return watchers_->live == 0; });
}

void TaskRegistry::EraseSession(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = tasks_.find(session_id);
    if (it == tasks_.end()) return;
    std::erase_if(it->second,
                  [](const auto& task) { return task->session_lifetime.expired(); });
    if (it->second.empty()) tasks_.erase(it);
}

}  // namespace minimal::sidecar
