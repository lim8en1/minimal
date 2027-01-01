#pragma once

// The generic drain-and-reap runner: poll a launched process's parent-side
// pipe ends into per-pipe sinks until EOF, cancellation, or the deadline;
// then reap, killing the whole group first on any abnormal stop. This is the
// loop every one-shot execution in the tree shares -- bash's synchronous
// path, bash's background watcher, and the python plugin's captured helper
// runs were three hand-rolled copies of it, differing only in per-pipe sink
// policy and cancel source.
//
// Semantics preserved from the originals (see tools-bash's bash_tool.cpp
// history for the reasoning):
//   - Sliced polling so cancellation and the deadline are noticed within one
//     slice, not at the deadline.
//   - EOF on the pipes does NOT mean the child is gone -- it can close its
//     stdio and keep running -- so reaping is deadline-bounded WNOHANG, and
//     an unreaped child gets the group killed before a bounded post-kill
//     wait. "Bounded by SIGKILL" does not hold for a process stuck in
//     uninterruptible disk sleep (D state); the generous ceiling exists so
//     the caller reports an undetermined status instead of hanging forever.
//   - ECHILD is flagged (reap_error), never read as "exit 0": a pid reaped
//     out from under us leaves wait_status meaningless.

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "minimal/sidecar/process.hpp"

namespace minimal::sidecar {

// One pipe's accumulation policy and result.
struct PipeSink {
    enum class Mode {
        kCapped,   // head+tail CappedBuffer; `emit` (optional) taps live chunks
        kBounded,  // accumulate up to `cap` bytes; past it, latch `overflow`,
                   // clear the payload, and keep draining (discard)
        kDiscard,  // read and throw away (a channel that must drain or the
                   // child blocks writing it, but whose content is unwanted)
        kSource,   // the child READS this pipe: the parent writes `payload`,
                   // interleaved with the draining, then closes it -- EOF
                   // tells the child the payload is complete. Empty payload:
                   // closed before the first poll. Writing stops quietly if
                   // the child exits or closes its end first.
    };
    Mode mode = Mode::kDiscard;
    std::int64_t cap = 0;
    std::function<void(std::string_view)> emit;  // kCapped only; may be empty
    // kCapped only; may be empty. Receives the whole stream once it passes
    // `cap` (CappedBuffer's spill), e.g. a tools::ToolOutputSpill.
    std::function<void(std::string_view)> spill;
    std::string payload;                         // kSource only

    // Whether this pipe counts toward DrainOptions::idle_after_reap_ms's
    // "detached grandchild" check. True for a sink a caller's OWN child is
    // expected to hold open only for as long as ITS OWN stdio stays
    // connected (stdout/stderr) -- a grandchild still holding one of those
    // open after the shell exits means the user's own command left
    // something backgrounded without redirecting its stdio, which is
    // exactly the "fully redirect the child's stdio" advice that outcome
    // exists to give. False for an internal-only channel a caller adds for
    // its OWN bookkeeping (bash's fd-9 state trailer): the user never
    // redirects it and has no way to close it, so a grandchild inheriting
    // it says nothing about the user's command and must never trigger a
    // kill or that advice on its own.
    bool detect_detached_grandchild = true;

    // Results (filled by DrainAndReap):
    std::string text;        // kCapped: rendered (with the omission marker);
                             // kBounded: raw payload (empty once overflowed)
    bool overflow = false;   // kBounded only
    std::size_t dropped = 0; // kBounded: bytes beyond the cap
    std::size_t total = 0;   // kCapped: bytes read in total (> cap: cut)
};

struct DrainOptions {
    std::int64_t timeout_ms = 0;   // 0 = no deadline (cancellation still applies)
    // Fail-fast for a detached grandchild: once the direct child IS reaped, a
    // pipe still open means some grandchild inherited it. 0 (default) keeps
    // today's semantics -- wait for EOF or the deadline. A positive value
    // starts an idle countdown on still-open pipes at that point: any data
    // resets it (a streaming grandchild stays alive, deadline-bounded as
    // ever); quiet for this long closes the pipes, kills the group, and
    // reports detached_grandchild. May only fire AFTER the child is reaped --
    // a live shell that goes quiet (slow build, test pause) is normal and
    // must never be killed by an idle rule.
    std::int64_t idle_after_reap_ms = 0;
    // Returns true to stop draining WITHOUT killing: the live process and its
    // still-open parent fds come back in DrainOutcome::proc (pipes already at
    // EOF are closed there), the sinks hold what was read so far, and nothing
    // is reaped or forgotten -- the caller now owns the child and passes it
    // to another DrainAndReap (bash's alt+b: a foreground command continues
    // as a background task). Polled where `stop` is, after it: a cancel that
    // lands in the same slice wins. Empty = never.
    std::function<bool()> handoff;
};

struct DrainOutcome {
    bool cancelled = false;  // `stop` returned true
    bool timed_out = false;
    // poll() failed, or a read() on an output pipe did (that pipe's rest is
    // lost). The message names which: "poll: <cause>" or "read: <cause>".
    bool io_error = false;
    std::string io_error_message;
    // waitpid returned -1 (ECHILD): the pid was reaped out from under us, so
    // wait_status is meaningless and must not be read as "exit 0".
    bool reap_error = false;
    // idle_after_reap_ms fired: the shell was reaped and a grandchild that
    // inherited the output pipe was quiet past the idle window, so the group
    // was killed. wait_status is the SHELL's real status (valid, reaped);
    // the caller appends its own advisory on top of the normal result.
    bool detached_grandchild = false;
    int wait_status = 0;
    std::vector<PipeSink> sinks;  // the sinks, filled
    // DrainOptions::handoff fired. `proc` is the still-running child, NOT
    // reaped; every other status field is unset but io_error, which a read
    // error before the handoff sets (that pipe's rest is lost) -- a caller
    // resuming the drain carries it into the final outcome. A kSource sink's `payload`
    // has its already-written prefix removed, so a resumed drain continues
    // the feed instead of repeating it. A kBounded sink passed back in keeps
    // accumulating into its `text`. A kCapped sink does not: its head+tail
    // buffer lives in one drain, so a resumed drain's `text` and `total` are
    // that drain's alone (its spill starts at its own cap) -- the caller
    // keeps this drain's text and joins the parts, as bash's refused
    // ctrl+alt+b does.
    bool handed_off = false;
    Launched proc;
};

// Returns true to stop draining (and kill the group). Polled at the top of
// every slice and inside the reap loop -- a tool's turn cancellation and a
// watcher's session-death poll both come through here.
using StopCheck = std::function<bool()>;

// Takes the Launched by value: it owns the ScopedFds, and after this call
// they have been drained and closed. Always reaps (or flags reap_error) and
// calls ForgetPgid before returning -- unless DrainOptions::handoff fired, in
// which case the Launched comes back in DrainOutcome::proc untouched. A
// Launched whose fds are partly closed (a handed-off one) drains only the
// open ones.
DrainOutcome DrainAndReap(Launched proc, std::vector<PipeSink> sinks,
                          const DrainOptions& options, const StopCheck& stop);

}  // namespace minimal::sidecar
