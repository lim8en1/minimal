#pragma once

// config policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "minimal/common/units.hpp"

namespace minimal::config {

// --- settings.json tools.* defaults (also LoopConfig's) ------------------------

// Tool calls from one assistant turn run concurrently up to this width: the
// common fan-out (a few reads, a grep) at once, without a turn monopolizing
// the machine. 1 reproduces sequential dispatch.
inline constexpr int kDefaultMaxParallelToolCalls = 4;

// One tool call's serialized input: far past any real call, small enough
// that a runaway model output cannot ride into every later request.
inline constexpr std::int64_t kDefaultMaxToolInputBytes = 10 * common::kMiB;
// One result's text, sized for a context window rather than a disk: ~64-128k
// tokens of dense output at most, past any useful single result. Plugins cap
// lower on their own (bash 64 KiB); this is the backstop for MCP and any tool
// that caps nothing.
inline constexpr std::int64_t kDefaultMaxToolResultBytes = 256 * common::kKiB;
// ...and one result's share of the model's context window, in percent: with
// the window known, the cap is the smaller of the two (10% of 128k tokens is
// ~26 KB at agent::kConservativeBytesPerToken, of 200k ~40 KB, of 1M ~200 KB).
// Roughly the plugins' own 64 KiB on large windows, tighter on small ones, so
// a few cut results still leave the window to the conversation.
inline constexpr std::int64_t kDefaultMaxToolResultWindowPercent = 10;

// The pool starts one thread per slot, per session: past this a value is a
// resource-exhaustion typo, not a tuning choice.
inline constexpr int kMaxParallelToolCalls = 64;

// A result's client-only display payload (a diff, a table): past this it is
// dropped and the client shows the text. Room for a large diff; a display
// payload is never the record.
inline constexpr std::int64_t kDefaultMaxToolDisplayBytes = 128 * common::kKiB;

// How long a tool call that can move to the background (bash, python_exec)
// holds the turn before it does: a build step or a test run finishes inside
// it, and longer work keeps running as a background task instead of the
// model guessing a kill deadline it cannot know. The work is preserved; only
// the waiting moves.
inline constexpr std::chrono::seconds kDefaultToolAutoDetach = std::chrono::minutes(2);
// The longest one call's work may run, foreground and background together:
// the only automatic kill, a safety net for the operator's machine rather
// than a budget for the work -- a long build, a test suite or a headless
// review legitimately runs for hours.
inline constexpr std::chrono::seconds kDefaultToolMaxRuntime = std::chrono::hours(48);

// --- settings.json compaction.* -----------------------------------------------

// Share of the working history a compaction replaces with the summary: most of
// it, so the window actually frees, while the newest part stays verbatim for
// the turn in progress.
inline constexpr int kDefaultCompactionReplacePercent = 80;

// --- settings.json tools_view / context_contributors ---------------------------

// Trailing stdout lines kept per running tool for the tools view: a screenful
// and some scrollback.
inline constexpr std::int64_t kDefaultToolsViewStdoutBufferLines = 100;

// --- settings.json sessions.* / server.* ----------------------------------------

// A quiescent detached session is reaped after this. Long enough to step away
// and re-attach to the live session; collecting it later is lossless anyway
// (re-attach becomes resume).
inline constexpr std::chrono::seconds kDefaultDetachedIdleTtl = std::chrono::minutes(30);

// A session no client ever attaches to is terminated after this: a safety net
// against a non-conforming client, far past a real client's create-then-attach.
inline constexpr std::chrono::seconds kDefaultInitialAttachGuard{10};

// The shipped retention classes (settings sessions.retention_classes; the
// operator overrides or adds to them). `default`: an unlinked headless run is
// worth a month of "what did that run do?" and no longer. `runs`: a run
// another session launched (a review's nodes) is checked within days -- its
// transcript is evidence for a finding -- and is clutter after a week.
// `scratch`: purged as soon as the session ends, keeping the run record.
inline constexpr std::chrono::seconds kDefaultRetentionClassDefault = std::chrono::hours(24 * 30);
inline constexpr std::chrono::seconds kDefaultRetentionClassRuns = std::chrono::hours(24 * 7);
inline constexpr std::chrono::seconds kDefaultRetentionClassScratch{0};
// The longest duration a retention class may name: a century is "never" for
// any transcript, and the bound keeps a session's expiry (its last activity
// plus the duration, in milliseconds) far inside int64 -- an unbounded one
// wrapped, which read as long expired and purged the whole class.
inline constexpr std::chrono::seconds kMaxRetentionDuration = std::chrono::days(36500);

// The server exits this long after its last client, session and pending task
// are gone: long enough for back-to-back headless runs (`minimal run` in a
// loop) to reuse one server instead of each paying a cold start, short
// enough that a server nobody needs is gone at once.
inline constexpr std::chrono::milliseconds kDefaultIdleGrace = std::chrono::seconds(1);

// How long a failed discovery stays negative-cached before the next resolve
// retries it: a dead catalog is not hammered once per request, and a
// restarted local server is picked up within half a minute.
inline constexpr std::chrono::milliseconds kDiscoveryRetryBackoff{30000};

// An interactive client's start refreshes a provider's model list only when
// its persisted listing is at least this old: a catalog gains or drops models
// on a scale of days, while a user restarts the TUI (or opens several at
// once) on a scale of seconds -- and each restart is a fresh server, since
// it exits soon after its last client. Five minutes makes back-to-back
// starts cost no fetch and no 429 from a shared endpoint, and still picks up
// a newly served model within one coffee; ctrl+r refreshes regardless.
inline constexpr std::chrono::seconds kDiscoveryRefreshMinAge = std::chrono::minutes(5);

// The persisted discovery listings file (<data dir>/model-discovery.json): a
// few hundred models with their listing rows is ~1 MiB (OpenRouter's whole
// catalog with metadata is the large case); past this the file is not ours
// or not sane, and reading it would cost more than the fetch it saves.
inline constexpr std::uintmax_t kMaxDiscoveryCacheBytes = 32 * common::kMiB;

// --- settings.json provider_retry.* ---------------------------------------------

// A provider request that fails retryably (transport, 408, 429, 5xx) is retried
// this many times, with exponential backoff from the base delay up to the
// ceiling. The defaults ride out about two minutes of outage (an overloaded
// backend, a local server restarting): a long unattended run that died on a
// thirty-second blip lost everything its turn had not yet persisted. A human
// watching sees a notice per retry and can cancel any wait.
inline constexpr int kDefaultProviderMaxRetries = 8;
inline constexpr std::chrono::milliseconds kDefaultProviderRetryBaseDelay{1000};
inline constexpr std::chrono::milliseconds kDefaultProviderRetryMaxDelay =
    std::chrono::seconds(60);
// Past this, a retry count is a typo, not a policy: the backoff ceiling alone
// makes it hours of waiting.
inline constexpr int kMaxProviderMaxRetries = 100;

// settings.json `fallback_models` and a preset's `fallback_models:`: each
// entry can take a full retry cycle (minutes at the defaults) before the next
// is tried, so a list past this is a misconfiguration, not a policy.
inline constexpr std::size_t kMaxFallbackModels = 8;

// --- `minimal plugin` CLI ---------------------------------------------------------------

// The value column in `minimal plugin show`: a typical value fits; a long one
// is printed whole after the column instead of widening it for every row.
inline constexpr std::size_t kPluginCliValueColumnCap = 40;

// --- trusted_projects.json ----------------------------------------------------

// How long recording a trust answer waits for another server recording one in
// the same config dir: a write takes milliseconds, so this only ever expires
// on a wedged holder -- and then the operator sees an error, not a hang.
inline constexpr std::chrono::milliseconds kTrustFileLockWait = std::chrono::seconds(2);
inline constexpr std::chrono::milliseconds kTrustFileLockPoll{10};

// Project roots whose trust unit (git root) is remembered per server: far past
// the projects one server's sessions span; past it the memo starts over.
inline constexpr std::size_t kTrustRootMemoEntries = 256;

// A config value quoted back in an error message (secrets.json's hosts): a
// real host is tens of bytes; past this the message says "..." rather than
// echoing a pasted blob.
inline constexpr std::size_t kMaxQuotedConfigValueBytes = 128;

}  // namespace minimal::config
