#pragma once

// tasks policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>

namespace minimal::tasks {

// Finished tasks kept per session, newest first: enough to see what just
// happened -- the operator's question -- without the index growing with
// every command a long session backgrounds. Running tasks are never pruned
// (their producers cap them).
inline constexpr std::size_t kMaxFinishedPerSession = 20;

// Pushes for a burst of task events (several commands backgrounded in one
// round) coalesce over this window: one update, still faster than the eye.
inline constexpr std::chrono::milliseconds kPushDebounce{50};

// --- wait_tasks, wait_task -----------------------------------------------------------

// How long one wait_tasks or wait_task call waits when the model names no wait_s: a
// build or a test suite finishes inside it; a hang comes back as "still
// running" in minutes, and the model decides whether to wait again.
inline constexpr std::chrono::seconds kDefaultWaitTimeout = std::chrono::minutes(10);
// The ceiling on a model-supplied wait_s. A wait ends on turn cancel and
// session end, so it never strands anything -- but the turn shows no progress
// meanwhile, and an hour is long enough for a headless review to finish.
inline constexpr std::chrono::seconds kMaxWaitTimeout = std::chrono::hours(1);

// A producer reports a task finished BEFORE it stages the result (sidecar::
// TaskRegistry::Finish; the python interpreter formats it in between), and
// the index learns of the end through the observer dispatch: a finished task
// whose result is not staged yet is retried this long after the index saw it
// end. The window it covers is microseconds to milliseconds; past it, a
// result that is not staged is taken to have been delivered at a turn
// boundary -- an inference, not a check: it may instead have been dropped
// (the queue refused it, or the task was killed with its session), which is
// why the note the model gets names the message without vouching it is above.
inline constexpr std::chrono::milliseconds kResultStagingGrace{500};
// The retry cadence inside that grace.
inline constexpr std::chrono::milliseconds kResultStagingRetry{10};
// The index is fed asynchronously (observer dispatch): a task started a
// moment ago may not be in it yet. An answer of "nothing pending" or "no such
// task" first waits this long for the index to catch up.
inline constexpr std::chrono::milliseconds kIndexSettle{250};
// The backstop poll for a context whose cancellation is not event-driven (no
// cancel token): a cancelled wait still returns within this.
inline constexpr std::chrono::milliseconds kCancelPollInterval{250};
// A task's label (a command line, a subagent's brief) as quoted in a
// wait_tasks result: enough to tell the tasks apart on one line.
inline constexpr std::size_t kWaitLabelChars = 80;

}  // namespace minimal::tasks
