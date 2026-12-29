#pragma once

// rpc policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::rpc {

// --- event fan-out (EventBroadcaster) -------------------------------------------

// Bytes buffered for one live subscriber: a ceiling that catches a stalled
// client, not a tuning knob. Overflow drops oldest and latches a resync; the
// transcript, not the buffer, is the durable log. (The event-count bound is
// common::kDefaultEventQueueMaxSize.)
inline constexpr std::size_t kSubscriberMaxBytes = 64 * common::kMiB;
// The zero-subscriber backlog: nobody reads it, so it is pure resident memory
// per detached session, kept far below a live subscriber's.
inline constexpr std::size_t kBacklogMaxBytes = 8 * common::kMiB;

// --- observer streams (OpenSession) -------------------------------------------------

// How long an observer's stream waits, once its session ended, for a resume
// elsewhere to open it again (the resume's construction: a transcript load, a
// provider resolve) before it reports the end. Generous: a resume that has
// the handoff will normally publish within it, and an end that is final
// returns at once (nothing is reserved under the id).
inline constexpr std::chrono::milliseconds kObserverFollowWait = std::chrono::seconds(30);
// How often that wait checks whether the stream is closing: the bound on how
// long a leaving watcher's handler lingers.
inline constexpr std::chrono::milliseconds kObserverFollowPoll{100};
// Refusals held for an observer's stream during that wait: what a client
// that keeps writing while it watches is owed, well past any real one.
inline constexpr std::size_t kObserverPendingMax = 64;

// --- beside-turn command pool (CommandExecutor) -------------------------------------

// Threads and queued tasks for commands run off the reader thread: a handful
// of concurrent /help-style commands; past the backlog a request is refused.
inline constexpr std::size_t kCommandExecutorThreads = 4;
inline constexpr std::size_t kCommandExecutorBacklog = 64;
// A beside-turn command that runs longer than this is abandoned (its thread
// keeps running, uncounted): far past any listing or report.
inline constexpr std::chrono::milliseconds kCommandDeadline = std::chrono::minutes(1);
// Abandoned command threads tolerated before the executor refuses work: a
// command that wedges every time must not accumulate threads forever.
inline constexpr std::size_t kMaxAbandonedCommands = 8;
// Same-key commands in flight at once.
inline constexpr std::size_t kMaxCommandsPerKey = 2;
// The deadline watchdog's tick: a fraction of the deadline, capped so a long
// deadline is still checked often, floored so a tiny one does not spin.
inline constexpr int kWatchdogTicksPerDeadline = 4;
inline constexpr std::chrono::milliseconds kMaxWatchdogTick{250};
inline constexpr std::chrono::milliseconds kMinWatchdogTick{10};

// --- wire prompts (WirePrompt) ------------------------------------------------------

// How often a parked prompt re-reads whether a client is attached, for the
// unattended timeout: an attach or detach is noticed within this, and the
// timeout overshoots by at most this.
inline constexpr std::chrono::milliseconds kUnattendedPollSlice{200};

// --- server lifecycle ---------------------------------------------------------------

// In-flight RPCs get this long to finish at shutdown before they are
// cancelled: a turn mid-stream finishes or is cut, never left to wedge exit.
inline constexpr std::chrono::milliseconds kShutdownGrace = std::chrono::seconds(30);
// Housekeeping tick (idle exit, checkpoints): the idle grace is honored
// within a quarter second.
inline constexpr std::chrono::milliseconds kHousekeepingTick{250};
// How often a plugin-subscription stream rechecks its client's cancellation
// while nothing is being sent.
inline constexpr std::chrono::milliseconds kSubscriptionCancelPoll{500};
// Bytes a plugin subscription may have pushed and its client not yet taken:
// a ceiling that catches a stalled client, not a tuning knob. Past it the
// stream ends (RESOURCE_EXHAUSTED) -- a plugin's pushes carry no resync to
// drop some of them by -- and the producer's Push answers false.
inline constexpr std::size_t kPluginSubscriptionMaxBytes = 8 * common::kMiB;
// How often a status watch (WatchSessions) rechecks its client's
// cancellation while nothing changes in its scope.
inline constexpr std::chrono::milliseconds kWatchCancelPoll{500};
// What one watch remembers it last sent, per member, to skip a change that
// reads the same: past this many members it forgets (and may send a row
// again unchanged -- harmless, a status replaces the row whole).
inline constexpr std::size_t kWatchSentMemoMax = 4096;
// How often a client's presence call checks that its client is still there:
// a departed client is noticed -- and the idle exit's grace starts -- within
// this. A wake every tenth of a second per connected client costs nothing.
inline constexpr std::chrono::milliseconds kPresenceCancelPoll{100};
// How long a starting server waits for its first call ("awaiting first
// client") before its idle exit may run: a client that spawned it connects
// within milliseconds of the bind, so this only bounds a spawner that died
// or gave up -- generous for a loaded machine, short enough that a no-show
// does not leave a server behind for long.
inline constexpr std::chrono::milliseconds kFirstClientWait = std::chrono::seconds(30);
// How long a shutdown by signal waits for the spawn lock a client holds:
// one mid-probe lets go within a handshake, one mid-spawn once its server
// answers (or its start fails). Past this the server shuts down without the
// lock, as an operator's signal must not hang on a stuck client.
inline constexpr std::chrono::milliseconds kSignalExitLockWait = std::chrono::seconds(5);
// How often that wait retries the lock.
inline constexpr std::chrono::milliseconds kSignalExitLockPoll{50};

// --- paging and answers ---------------------------------------------------------------

// Page size when settings.json leaves scrollback_page_size unset: a screenful
// or two of messages per round trip.
inline constexpr int kDefaultPageSize = 100;

// SuggestPaths' page when the client names none: a completion popup shows a
// screenful, and every suggestion is a directory read.
inline constexpr int kDefaultPathSuggestions = 50;
// A plugin prompt's answer from the wire: answers are small structured
// choices; past this one reads as dismissed.
inline constexpr std::size_t kMaxPluginPromptAnswerBytes = 256 * common::kKiB;

}  // namespace minimal::rpc
