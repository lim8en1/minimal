#pragma once

// agent policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "minimal/common/units.hpp"

namespace minimal::agent {

// --- plugin stops ------------------------------------------------------------

// The longest stop code a plugin may give (stop_code.hpp): an id a script
// matches on, not a sentence -- a few words joined by underscores fit with
// room to spare; past it, a "code" is prose in disguise.
inline constexpr std::size_t kMaxStopCodeChars = 48;

// --- token counts ------------------------------------------------------------

// The ratio for SIZING a cap that must hold in tokens (a tool result's share
// of the window), deliberately pessimistic: dense output -- paths, hex, JSON,
// escaped control bytes -- tokenizes at 1-2 bytes per token, so a cap sized
// at the usual 4 would let through two to four times the tokens it was
// meant to allow. A bound on a core mechanism, not a count: counting is the
// token counters' (token_counter.hpp).
inline constexpr std::int64_t kConservativeBytesPerToken = 2;

// The floor under a window-derived tool-result cap: a tiny or misreported
// window must still leave room for an error message and a spill note.
inline constexpr std::int64_t kMinToolResultCapBytes = 4096;

// After the provider refused a request as too large, the counted context is
// known to be short of the real one, by an amount no counter says: so the
// elision that makes it fit counts it at this percent. Sized for the default
// bytes-per-token guess, which dense output undercounts by about what
// kConservativeBytesPerToken says (4 vs 2); an exact counter only elides
// more than it had to.
inline constexpr std::int64_t kOverflowCountPercent = 200;

// How long one token count may take before the session stops waiting and
// asks the next counter: a local count answers in milliseconds and a remote
// one in well under a second, and a turn must not stall on a dead counter.
inline constexpr std::chrono::milliseconds kTokenCountBudget{2000};
// Failures in a row (a throw, the budget run out) before a session skips a
// counter for kTokenCountBackoff: a rate limit or a counting server that is
// down, asked again every round, would cost the budget each time.
inline constexpr int kTokenCountFailureLimit = 3;
inline constexpr std::chrono::seconds kTokenCountBackoff{60};

// --- session traversal ----------------------------------------------------------

// Rows per page while a step-back scans the active tail, newest first, for the
// latest assistant message. That message is almost always within the last
// few rows (its tool results, a late completion); paging only bounds the odd
// transcript where it is not.
inline constexpr int kStepBackScanPageSize = 32;

// Rows per page while a rewind under a compaction boundary loads the kept
// prefix, oldest first. The prefix becomes the working set whole; paging only
// stops the read at the cut, so the rows it discards are never decoded.
inline constexpr int kRewindPrefixPageSize = 256;

// --- bounded queues: ceilings against a runaway producer, not tuning knobs ----

// The session worker's queue (turns, commands, rewinds). One turn can run for
// minutes; a client streaming turns faster than that is refused past this,
// long after any human-paced backlog.
inline constexpr std::size_t kMaxQueuedWorkItems = 32;

// Messages staged for an idle parent session (subagent results, task
// completions). Each producer is itself rate-limited (the subagents plugin's
// max_concurrent, tools-bash's max_background_tasks), so this is far above any legitimate
// backlog.
inline constexpr std::size_t kMaxPendingInjections = 64;

// --- waits -------------------------------------------------------------------

// Shared budget for activating a preset's tool-source members (MCP connect +
// tools/list) at session start. A local server answers in well under it; a
// dead one costs this much once instead of stalling the session.
inline constexpr std::chrono::seconds kToolSourceStartupBudget{5};

// The detached-session reaper's tick: a fraction of the attach guard keeps
// every deadline within one tick of its target without a timer per session;
// the floor keeps a tiny guard (tests, direct construction) from spinning.
inline constexpr int kReapTicksPerAttachGuard = 4;
inline constexpr std::chrono::milliseconds kMinReapInterval{250};

// --- failed turns ------------------------------------------------------------

// How many times in a row a turn that failed on a transient provider error is
// followed by a wake turn of its own, when it left task results or notices
// unanswered in the history. Each wake turn already runs the provider retry
// policy in full (settings.json provider_retry: minutes of backoff), so a
// backend still down after it is likely down for good; two more rounds ride
// out one longer outage without turning a dead backend into a loop.
inline constexpr int kMaxFailedTurnRewakes = 2;

// --- tool results and output budget ------------------------------------------

// FitOutputCap: the request's max_tokens leaves the window this margin for
// the estimate being off -- a percent of the window, but never less than the
// minimum -- and never drops below the floor (a reply needs some room even
// when the estimate says the window is full; the backend has the last word).
inline constexpr std::int64_t kOutputCapMarginPercent = 2;
inline constexpr std::int64_t kOutputCapMinMarginTokens = 4096;
inline constexpr std::int64_t kOutputCapFloorTokens = 1024;

// Overflow recovery elides the largest tool result to a stub of this size; a
// result already this small is left alone (eliding it frees nothing).
inline constexpr std::int64_t kElisionTargetBytes = 500;
inline constexpr std::int64_t kElisionMinBytes = 1000;

// The room every request keeps free for a compaction to run in: the
// summarizer re-sends the whole history plus its instruction and needs room
// for the summary it writes. A tool round's results are shrunk to leave this
// much of the window unused, and a compaction whose own request would not
// fit with it elides tool results first -- otherwise one oversized result
// leaves a session that can neither continue nor compact.
inline constexpr std::int64_t kCompactionHeadroomPercent = 10;
inline constexpr std::int64_t kCompactionHeadroomMinTokens = 8192;

// What a tool result keeps, at least, when a round has to be shrunk to the
// room left in the window: enough for an error line and the spill note.
inline constexpr std::int64_t kMinFittedResultBytes = 1024;

// A compaction whose history is still at least this percent of its old size
// "freed little" and says so (the summary is about as large as what it
// replaced, or the kept tail is most of the history).
inline constexpr std::int64_t kCompactionFreedLittlePercent = 90;

// --- @-mentions ---------------------------------------------------------------

// A mention is a convenience window, not a substitute for the read tool: past
// these the block says it was truncated and the model reads more itself.
inline constexpr int kMentionMaxLines = 1000;
inline constexpr int kMentionMaxLineLength = 2000;
// Directory mentions: levels below the mentioned directory, and entries.
inline constexpr int kMentionTreeMaxDepth = 3;
inline constexpr std::size_t kMentionTreeMaxEntries = 500;
// Per message: without these, N mentions read N windows into one prompt.
// Past either, the mention stays verbatim for the model to read itself.
inline constexpr int kMaxMentionsPerMessage = 32;
inline constexpr std::size_t kMaxMentionBytesPerMessage = 8 * common::kMiB;

// Path suggestions returned when the client asks without a limit: more than
// a picker shows, few enough to walk cheaply.
inline constexpr int kDefaultMentionSuggestLimit = 50;

// --- retention (retention_sweeper.hpp) ----------------------------------------

// The periodic sweep, for a server that runs for days (server start and every
// session leaving the registry wake it too, and those are what a short-lived
// server relies on). Expiry is measured in minutes at the finest, so a
// quarter hour late is never noticed.
inline constexpr std::chrono::minutes kRetentionSweepInterval{15};

// Sessions purged per batch before the sweeper yields the store: each purge
// is a chunked transcript delete, and a backlog of thousands (a class edited
// down) must not hold every other session's appends behind one pass.
inline constexpr std::size_t kPurgeSessionsPerPass = 50;

// A class-0 row with no messages younger than this is not expired: it is
// most likely a session between its row being minted and its registration
// (milliseconds; a slow provider resolve, seconds). A minute is far past
// that and still "purged when it ends" to anyone watching.
inline constexpr std::chrono::seconds kRetentionNewRowGrace{60};

// One pass expiring more sessions than this is logged as such: the likely
// cause is an edit to retention_classes, and the operator should hear about
// it from the log rather than from a missing transcript.
inline constexpr std::size_t kRetentionMassExpiryLogThreshold = 20;

// A group still "running" with no live member and no member activity for
// this long was abandoned (its tool died before `group finish`): the sweeper
// closes it as done -- outcome unknown -- and its members' retention applies
// from then on. Generous: a review's merger resumes its planner minutes
// after the planner ended, and a night's batch can idle for hours.
inline constexpr std::chrono::hours kAbandonedGroupIdle{24};

// --- the status watch (session_status_hub.hpp) ---------------------------------

// Members whose change one watcher has not yet taken. Each member is queued
// once however often it changes, so this bounds the DISTINCT members a slow
// watcher can fall behind on -- far past a unit's live set (a run's
// max_per_run) or a group's parallelism; past it the watcher is resynced
// with a fresh snapshot instead of growing.
inline constexpr std::size_t kStatusWatchQueueMax = 512;
// Members one snapshot carries: live ones first, then the most recently
// ended. A scope larger than this is a listing's job (ListSessions pages it),
// not a status read's.
inline constexpr std::size_t kStatusWatchSnapshotMax = 256;
// How long, and how many, sessions that left the registry stay in the hub,
// so a watch opened just after a member ended still shows how it ended. Past
// either the stored row (ListSessions) is the record.
inline constexpr std::chrono::minutes kStatusEndedRetention{10};
inline constexpr std::size_t kStatusEndedMax = 1024;

// --- display -----------------------------------------------------------------

// A session's default name (from its first turn): a tab label, not a summary.
inline constexpr std::size_t kDefaultSessionNameMaxChars = 60;

// How much of a tool's request a permission prompt quotes (a subagent's task,
// an ask question): enough to judge the call on one line.
inline constexpr std::size_t kPermissionPreviewChars = 100;


}  // namespace minimal::agent
