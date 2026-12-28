#pragma once

// client policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>

#include "minimal/client/sdk/policy.hpp"
#include "minimal/common/units.hpp"

namespace minimal::client {

// --- server connection ----------------------------------------------------------

// The gRPC handshake with a server whose socket already accepted a raw
// connect: a live server answers in well under this. (No socket, or a refused
// one, is decided by the raw connect alone -- gRPC would retry a dead target
// until this deadline.)
inline constexpr std::chrono::milliseconds kServerProbeTimeout = std::chrono::seconds(2);
// A spawned server must become reachable within this -- one budget for
// waiting on another client's spawn and for our own: a cold start (plugins,
// database, provider discovery kicked off) takes seconds; this reports a
// server that will never come up without leaving the user staring for long.
inline constexpr std::chrono::milliseconds kServerStartupTimeout = std::chrono::seconds(25);
// The raw-connect cadence while waiting for a spawned server (or another
// client's spawn lock): a connect to a unix socket costs microseconds, so
// this only bounds how late a server that just bound is noticed.
inline constexpr std::chrono::milliseconds kServerSpawnPollInterval{50};
// The spawned server closes every descriptor above its status pipe up to
// this (or the soft open-file limit, if lower) before exec: whatever a client
// thread opened meanwhile must not live on in the server. Above any client's
// real descriptor count, and a bounded number of close() calls post-fork.
inline constexpr int kSpawnInheritedFdCeiling = 4096;
// The channel's connect wait once a server is known reachable.
inline constexpr std::chrono::seconds kChannelConnectTimeout{5};
// Servers found draining, one after another, before a connect gives up: each
// handover waits for the exiting server to be gone, so a second one is
// already a server that exited the moment it started; a third is a loop.
inline constexpr int kMaxServerHandovers = 2;

// Unary RPC deadlines. Every call is bounded: a wedged (or still-spawning)
// server surfaces as DEADLINE_EXCEEDED, never a hang of the asking thread.
// Listings, lookups, deletes, one scrollback page:
inline constexpr std::chrono::seconds kUnaryDeadline{2};
// Session creation and plugin calls touch the database or plugin code:
inline constexpr std::chrono::seconds kCreateDeadline{5};
inline constexpr std::chrono::seconds kPluginCallDeadline{5};
// `minimal plugin call` from a shell: a plugin method may do real work (fetch
// over the network, scan a store), and the operator can always Ctrl+C.
inline constexpr std::chrono::minutes kPluginCliCallDeadline{5};
// A server's confirmation of a client's presence, its first answer on a fresh
// connection: as long as the connect itself may take.
inline constexpr std::chrono::seconds kPresenceConfirmDeadline{5};
// A model-list refresh waits on every discover entry's catalog fetch.
inline constexpr std::chrono::seconds kListModelsRefreshDeadline{15};
// @-mention suggestions answer while the user types.
inline constexpr std::chrono::milliseconds kSuggestPathsDeadline{250};
// Detach waits this long for its writer to flush before cancelling: any
// healthy round trip, far short of hanging quit.
inline constexpr std::chrono::seconds kDetachJoinTimeout{2};
// A TERMINATE whose stream did not finish cleanly is resent on a fresh call
// bounded by this: as long as any healthy round trip, and it runs on the
// closing path after Detach's own bound already elapsed.
inline constexpr std::chrono::seconds kTerminateRetryDeadline{2};

// Outbound events queued on one stream: a whole turn's control traffic
// several times over; past it the stream is stalled and Send() refuses.
inline constexpr std::size_t kStreamSendQueueCap = 256;
// RPCs queued for a background RPC worker; the stream closer queues a
// group's worth of Detach/Close jobs, which must never be refused.
inline constexpr std::size_t kRpcQueueCapacity = 64;
inline constexpr std::size_t kStreamCloserQueueCapacity = 1024;

// --- headless prompt input ------------------------------------------------------

// The largest prompt `-p -` (stdin) or `--prompt-file` reads: past any model's
// context window (2M tokens at ~4 bytes each), far below the wire's
// kMaxWireMessageBytes. It stops a wrong file -- a log, a device -- before it
// is read into memory and sent.
inline constexpr std::size_t kMaxHeadlessPromptBytes = 8 * common::kMiB;

// --- `minimal status-bar` ---------------------------------------------------------

// The width a sample render is measured against when stdout is not a
// terminal: a common terminal width, wide enough to show every segment of
// the bundled layout.
inline constexpr int kStatusBarSampleWidth = 120;

// --- paging -----------------------------------------------------------------------

// Messages per scrollback page, and the pages one refresh job may walk before
// yielding: a bounded job cannot wedge the worker behind a huge delta.
inline constexpr std::int32_t kScrollbackPageSize = 100;
inline constexpr int kMaxScrollbackPagesPerRefresh = 50;
// Failed-refresh backoff (from the second consecutive failure): doubling from
// the base to the ceiling, so a slow server is retried soon and a dead one
// is not hammered.
inline constexpr std::chrono::milliseconds kScrollbackRetryBase{250};
inline constexpr std::chrono::milliseconds kScrollbackRetryMax = std::chrono::seconds(5);
// Consecutive refresh failures before the tab shows a visible error notice.
inline constexpr int kScrollbackFailureNoticeAfter = 3;

// --- memory bounds (ui.json defaults) ----------------------------------------------

// Messages kept in a tab's scrollback window; older ones reload on scroll.
inline constexpr int kDefaultScrollbackWindowMaxMessages = 2000;
// One tool's live output kept per row (head and tail); the persisted result
// is the record.
inline constexpr int kDefaultToolOutputBufferBytes = 64 * static_cast<int>(common::kKiB);
// Below this, the head + marker + tail split of a tool's output has no room;
// a ui.json value under it is raised to it.
inline constexpr int kMinToolOutputBufferBytes = 4 * static_cast<int>(common::kKiB);
// Live text of the streaming turn: far past what a human reads mid-turn; the
// turn-end refresh re-fetches the persisted text.
inline constexpr std::size_t kLiveTextCapBytes = 2 * common::kMiB;
// Live segments of the streaming turn (newest kept; the status bar says so).
inline constexpr std::size_t kMaxLiveSegments = 100;

// --- display widths and previews ------------------------------------------------------

// A live tool's one-line summary (the tab activity, the tools panel).
inline constexpr std::size_t kLiveToolSummaryBytes = 200;
// An attachment longer than this starts collapsed.
inline constexpr std::size_t kAttachmentCollapseThresholdChars = 2000;
// `minimal -l`'s name column.
inline constexpr std::size_t kSessionListNameColumnChars = 48;


// Slot ids for compaction rows start here, far past any real message index,
// so the two id spaces never meet.
inline constexpr int kCompactionSlotBase = 1 << 20;

// --- loops --------------------------------------------------------------------------

// The UI's background tick (running-tool redraws, notice expiry): smooth
// enough for a spinner, cheap enough to run for a whole session.
inline constexpr std::chrono::milliseconds kUiTick{50};
// Headless: how long a Ctrl-C waits for the turn handle to exist (it races
// the turn's start), and the poll inside that wait.
inline constexpr std::chrono::milliseconds kHeadlessCancelWait = std::chrono::seconds(5);
inline constexpr std::chrono::milliseconds kHeadlessCancelPoll{5};
// Headless: how long a Ctrl-C lets the cancelled turn report its end
// (TurnCompletedEvent, the jsonl stream's last word on it) before the
// session is terminated. A cancel the server honours lands in a round trip.
inline constexpr std::chrono::milliseconds kHeadlessCancelSettleWait = std::chrono::seconds(5);
// A plugin's write to the terminal (an OSC 52 copy) waits at most this long
// IN TOTAL for a full, non-blocking tty to drain before giving up: far past
// any terminal that is reading, short enough that one that never will (a
// suspended job's pty) costs the UI thread a pause, not a hang.
inline constexpr std::chrono::milliseconds kTerminalWriteStall = std::chrono::seconds(1);

// --- chat view ---------------------------------------------------------------------

// Highlighted code blocks cached (MRU): a screenful of blocks and some
// scrollback.
inline constexpr std::size_t kHighlightCacheCap = 64;


// --- prompt editor -------------------------------------------------------------------

// @-mention suggestions: this many per query.
inline constexpr int kMentionSuggestionCount = 20;
// An @-mention query with no answer this long is asked again: its job is
// droppable, and an evicted one never answers. Past any queue wait a live
// worker gives the RPC's own deadline (kSuggestPathsDeadline).
inline constexpr std::chrono::seconds kMentionQueryRetryAfter{2};
// Prompt history: entries kept (far past what arrow-up recall is used for),
// and the persisted file's cap (a pasted log must not make every submit
// rewrite megabytes).
inline constexpr std::size_t kMaxPromptHistoryEntries = 500;
inline constexpr std::size_t kMaxPromptHistoryFileBytes = common::kMiB;
// What startup reads of that file at most: the cap above counts entry text,
// and JSON escaping can grow it (a control byte becomes six), so the read
// cap leaves that room -- a larger file is not one this client wrote, and is
// not worth stalling the first frame over.
inline constexpr std::size_t kMaxPromptHistoryReadBytes = 8 * kMaxPromptHistoryFileBytes;
// A permission, confirmation or ask modal that arrives while the user is
// typing waits until the keys stop for this long: shown at once, the rest of
// a sentence lands in it and a space or digit answers it unread. Longer than
// the pauses between words, short enough not to read as a hang.
inline constexpr std::chrono::milliseconds kModalRevealSettle{750};

// --- layout -----------------------------------------------------------------------------

// Below this terminal height only the critical rows (editor, status bar) are
// kept, so a fixed-size row is never squeezed to nothing and overdrawn.
inline constexpr int kCriticalTerminalHeight = 8;
// Rows the tab body (the conversation) keeps however many panels are open:
// panels share what is left, so a few lines of the reply stay readable while
// a panel is up.
inline constexpr int kMinChatBodyRows = 5;
// The status bar's left and right groups never touch: at least this many
// columns between them, or a full bar read "cr 17klocal/model".
inline constexpr std::size_t kStatusGroupGap = 2;

// --- plugins -------------------------------------------------------------------------

// Consecutive throws from one plugin surface (a status segment, an observer)
// before it is skipped for the rest of the session: a broken plugin must not
// log an error per repaint, and one transient failure is forgiven.
inline constexpr int kMaxPluginThrows = 3;

}  // namespace minimal::client
