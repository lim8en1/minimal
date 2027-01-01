#pragma once

// Client policy: the TUI (display, loops, prompt editor, layout, plugin
// surfaces). Every value here is a judgment call, not a fact or a derivation,
// and states why it is what it is. See ARCHITECTURE.md "Policy constants". The
// client's policy is one file per topic, so a new constant recompiles only the
// code that reads its topic.

#include <chrono>
#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::client {

// --- display widths and previews ------------------------------------------------------

// A live tool's one-line summary (the tab activity, the tools panel).
inline constexpr std::size_t kLiveToolSummaryBytes = 200;
// An attachment longer than this many bytes starts collapsed.
inline constexpr std::size_t kAttachmentCollapseThresholdBytes = 2000;
// Slot ids for compaction rows start here, far past any real message index,
// so the two id spaces never meet.
inline constexpr int kCompactionSlotBase = 1 << 20;

// --- startup -------------------------------------------------------------------------

// Startup's logged warnings printed before the TUI takes the terminal
// (startup_warnings.hpp): a screenful, so a misconfiguration that warns per
// file or per entry cannot scroll the first ones away; the rest are counted.
inline constexpr std::size_t kStartupWarningsHeld = 40;

// --- loops --------------------------------------------------------------------------

// The UI's background tick (running-tool redraws, notice expiry): smooth
// enough for a spinner, cheap enough to run for a whole session.
inline constexpr std::chrono::milliseconds kUiTick{50};
// A plugin's write to the terminal (an OSC 52 copy) waits at most this long
// IN TOTAL for a full, non-blocking tty to drain before giving up: far past
// any terminal that is reading, short enough that one that never will (a
// suspended job's pty) costs the UI thread a pause, not a hang.
inline constexpr std::chrono::milliseconds kTerminalWriteStall = std::chrono::seconds(1);
// Each write of it, once the fd polls writable: no more than a blocking tty
// (or pipe) takes without waiting -- POSIX's PIPE_BUF floor.
inline constexpr std::size_t kTerminalWriteChunk = 512;

// --- chat view ---------------------------------------------------------------------

// Highlighted code blocks cached (MRU): a screenful of blocks and some
// scrollback.
inline constexpr std::size_t kHighlightCacheCap = 64;
// Kept parse trees (the incremental base of a block's next reparse), each
// with its block's source: the blocks highlighted most recently.
inline constexpr std::size_t kHighlightTreeCacheCap = 16;

// --- prompt editor -------------------------------------------------------------------

// /-command catalog scopes kept (CommandCatalogCache, least recently read
// dropped): a scope is a tab's session or project, so a long TUI session that
// opened and closed many tabs does not keep every one's list. More than the
// tabs one works across; a dropped scope just refetches when next read.
inline constexpr std::size_t kCommandCatalogScopesKept = 32;

// @-mention suggestions: this many per query.
inline constexpr int kMentionSuggestionCount = 20;
// An @-mention query with no answer this long is asked again: its job is
// droppable, and an evicted one never answers. Past any queue wait a live
// worker gives the RPC's own deadline (kSuggestPathsDeadline, rpc_policy.hpp).
inline constexpr std::chrono::seconds kMentionQueryRetryAfter{2};
// A scope's slash-command list is refetched by a read at most this often
// (CommandCatalogCache).
inline constexpr std::chrono::seconds kCommandCatalogMinRefresh{2};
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
// A panel's content rows (ui.json panel_height), at most: a dozen tool rows or
// a short plugin list, while a 40-row terminal keeps most of the
// conversation. ui.json may set fewer, down to the floor: a header and a row
// or two are the least a panel is worth opening for.
inline constexpr int kDefaultPanelRows = 12;
inline constexpr int kMinPanelRows = 3;
// The side column's width (ui.json side_panel.width), border included: room
// for a tree row's indent, glyph and a short title, while an 100-column
// terminal keeps 68 for the chat.
inline constexpr int kDefaultSidePanelColumns = 32;
// Narrower and a row is all indent and ellipsis; the cap keeps a typo from
// asking for a column no terminal has.
inline constexpr int kMinSidePanelColumns = 16;
inline constexpr int kMaxSidePanelColumns = 120;
// Below this terminal width a side view is drawn over the chat instead of
// beside it, and only while it has the keyboard: at 80 columns a docked
// 32-column side view would leave the conversation 48.
inline constexpr int kSidePanelOverlayBelowColumns = 100;
// What the chat, panels and editor keep beside a docked side view however
// wide side_panel.width is; a wider side view overlays instead.
inline constexpr int kMinMainColumnsBesideSide = 40;
// The status bar's left and right groups never touch: at least this many
// columns between them, or a full bar read "cr 17klocal/model".
inline constexpr std::size_t kStatusGroupGap = 2;

// --- plugins -------------------------------------------------------------------------

// Consecutive throws from one plugin surface (a status segment, an observer)
// before it is skipped for the rest of the session: a broken plugin must not
// log an error per repaint, and one transient failure is forgiven.
inline constexpr int kMaxPluginThrows = 3;

// The turn counters the observer pump keeps for views no tab shows now (their
// slot may still be alive, within its detach grace, and shown again): the
// oldest forgotten past this many. A view id is never reused, so one kept
// too long is only memory.
inline constexpr std::size_t kObserverUnshownViews = 64;

}  // namespace minimal::client
