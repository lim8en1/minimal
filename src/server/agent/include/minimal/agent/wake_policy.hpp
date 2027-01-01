#pragma once

// When should a parked session worker stop waiting? One pure function over a
// snapshot of the session's state, so every rule -- and the order they apply in
// -- is stated in one place and table-testable, instead of living inside a
// condition-variable lambda.
//
// The snapshot is taken under the session mutex. Its fields are cheap to read
// (queue emptiness, an O(1) check of the history's last message), so they are
// gathered eagerly rather than lazily.

namespace minimal::agent {

struct WakeInputs {
    bool terminated = false;
    // The work queue.
    bool queue_empty = true;
    bool queue_has_runnable = false;  // WorkQueue::HasRunnable(paused)
    bool paused = false;
    // Out-of-band injections (background results, subagent completions).
    bool wake_on_injection = false;
    bool worker_idle = true;
    bool injections_pending = false;
    bool injections_have_user_text = false;
    // The history ends in unanswered user text AND the last turn ended with a
    // natural model stop (the steering sweep's gate).
    bool unanswered_after_natural_turn = false;
    // The history ends in out-of-band messages (background results, subagent
    // completions) after a natural model stop: they landed during the turn's
    // last provider call, and its final flush appended them unanswered.
    bool notice_unanswered_after_natural_turn = false;
    // The same tail after a turn that FAILED on a transient error, within the
    // rewake bound (kMaxFailedTurnRewakes): results the failed turn flushed
    // into the history before its provider call gave up.
    bool notice_unanswered_after_failed_turn = false;
    bool continuation_pending = false;
    // The pause gate differs from what the store last took: the worker
    // wakes to write it down, then waits again. A write, never work -- it
    // runs no held turn and no wake turn.
    bool pause_unsaved = false;
};

inline bool WorkerShouldProceed(const WakeInputs& in) {
    if (in.terminated) return true;
    // A pause (or resume, or cancel) the store has not taken yet: the worker
    // stores it before anything else, so a close right after a /pause --
    // idle exit, SIGTERM, a kill -- still finds it on the row. Session's
    // worker writes and waits again; it takes no item for this.
    if (in.pause_unsaved) return true;
    // Queued work: run it unless the pause holds every item (turns only).
    if (in.queue_has_runnable) return true;
    // Paused, the worker still writes down what arrives -- a signal, a
    // task's result, a steered message -- as a flush-only item with no
    // provider call, so nothing the session holds is lost if it closes
    // before the resume (Session::RunArrivalsFlush). Held turns beside it
    // stay held.
    if (in.paused) return in.worker_idle && in.injections_pending;
    // Queued-but-held work never falls through to the wake paths -- and
    // unpaused, every queued item is runnable.
    if (!in.queue_empty) return false;
    // Idle and not paused: the wake paths.
    // An out-of-band message wakes an idle worker only when the setting says so
    // -- a wake is a real provider call the user did not ask for.
    if (in.wake_on_injection && in.worker_idle && in.injections_pending) return true;
    // The same message, a moment earlier: it landed while the turn's last
    // reply was streaming, so the final flush took it out of the queue and
    // appended it after that reply. Without this it waits, unanswered, for a
    // user turn -- and a headless run, told the session is idle, exits
    // without the result it was waiting for.
    if (in.wake_on_injection && in.worker_idle && in.notice_unanswered_after_natural_turn) {
        return true;
    }
    // The same message, flushed into a turn that then failed: no reply ever
    // answered it, and nothing else will start a turn that does -- a lead
    // waiting on its last task would settle with the result unread. Bounded
    // by the session (it stops reporting this past kMaxFailedTurnRewakes),
    // so a dead backend costs a few more failed turns, not a loop. User text
    // left by a failed turn stays the user's to resend (the sweep below).
    if (in.wake_on_injection && in.worker_idle && in.notice_unanswered_after_failed_turn) {
        return true;
    }
    // Real-time steering sweep: a steering message that missed its turn's flush
    // is a human prompt sitting unanswered. It wakes the worker REGARDLESS of
    // wake_on_injection -- a user message is explicit intent, which a
    // background result is not. Keyed on the HISTORY (the durable record) as
    // well as the queue: the turn's final flush may already have drained the
    // queue and appended the message unanswered.
    if (in.injections_have_user_text || in.unanswered_after_natural_turn) return true;
    // The explicit-resume kick raced a still-running final round: the turn then
    // ended Paused, the continuation survived, and this is what turns it into
    // the actual continuation.
    return in.continuation_pending;
}

}  // namespace minimal::agent
