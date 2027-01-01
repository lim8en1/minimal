#include "minimal/client/session_components.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <utility>

#include "minimal/client/sdk/utf8.hpp"
#include "minimal/common/notice_tags.hpp"
#include "minimal/common/signal_frame.hpp"
#include "minimal/proto/struct_json.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::client {

namespace {

// LiveTurnSegment::segment_id's source: one counter for the whole client, not
// one per buffer. A tab's chat pane shows one member at a time and keys its
// streams and render caches on the id, so ids must not repeat across the
// sessions it switches between, nor across a slot's SessionState replaced for
// the same session. Starts at 1: 0 is the "no id" value. Stream threads push
// segments for different sessions at once.
std::uint64_t NextSegmentId() {
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

// Appended ONCE when a streaming buffer (flat accumulation or a single live
// segment) hits kLiveTextCapBytes; further deltas are dropped
// after it -- the transcript is authoritative, the turn-end refresh
// re-fetches the full persisted text.
constexpr std::string_view kStreamingTruncationMarker =
    "\n··· live text truncated -- the full text is in the transcript ···\n";

// Appends to a capped flat accumulation: truncate once, append the marker,
// drop further deltas (appending past the cap would make it decorative).
void AppendFlatCapped(std::string& buffer, bool& truncated, std::string_view text) {
    if (truncated) return;
    buffer.append(text);
    if (buffer.size() > kLiveTextCapBytes) {
        buffer = common::TruncateUtf8Bytes(buffer, kLiveTextCapBytes);
        buffer.append(kStreamingTruncationMarker);
        truncated = true;
    }
}

// Rebuilds a flat accumulation from the segments of `kind` that `keep`
// selects, through the capped append: the cap and its marker hold after a
// rebuild as after any delta, and nothing past the cap is ever materialized
// (a hundred 2 MiB segments joined first was 200 MiB). Text blocks are
// joined by the blank block separator, thinking concatenated without one.
template <typename Segments, typename Keep>
void RebuildFlat(std::string& buffer, bool& truncated, const Segments& segments,
                 LiveTurnSegment::Kind kind, const Keep& keep) {
    buffer.clear();
    truncated = false;
    for (const auto& segment : segments) {
        if (segment.kind != kind || segment.text.empty() || !keep(segment)) continue;
        if (kind == LiveTurnSegment::Kind::Text && !buffer.empty()) {
            AppendFlatCapped(buffer, truncated, "\n\n");
        }
        AppendFlatCapped(buffer, truncated, segment.text);
        if (truncated) return;
    }
}

constexpr std::string_view kToolOutputTrimMarker =
    "\n··· live output trimmed -- the full result is in the transcript ···\n";

// The published tool-output shape for a cap: head 1/4 + marker + tail,
// mirroring the server's persisted-result cap. Defensive floor: ui_config.cpp
// rejects a bound below the marker's own size, but a cap that cannot hold the
// head AND the marker degrades to a plain keep-the-tail truncation (no head,
// no marker) -- always safe, never an underflowed budget.
struct ToolOutputBudget {
    std::size_t head = 0;
    std::size_t tail = 0;
    bool marker = false;
};

ToolOutputBudget ToolOutputBudgetFor(std::size_t cap) {
    const std::size_t head = cap / 4;
    if (head + kToolOutputTrimMarker.size() >= cap) return {0, cap, false};
    return {head, cap - head - kToolOutputTrimMarker.size(), true};
}

// The exact, capped view of a row's split working buffer. Both cuts land on a
// codepoint boundary: the head by TruncateUtf8, the tail by ceiling its start
// (the raw head/tail split itself can fall inside a multi-byte sequence).
std::string PublishToolOutput(const ToolExecutionState& row, std::size_t cap) {
    if (!row.output_over_cap) return row.output_head + row.output_tail;
    const ToolOutputBudget budget = ToolOutputBudgetFor(cap);
    const std::string& tail = row.output_tail;
    const std::size_t start =
        Utf8CeilToBoundary(tail, tail.size() > budget.tail ? tail.size() - budget.tail : 0);
    std::string out;
    if (budget.marker) {
        out = common::TruncateUtf8Bytes(row.output_head, budget.head);
        out += kToolOutputTrimMarker;
    }
    out.append(tail, start, std::string::npos);
    return out;
}
}  // namespace

// --- PendingPrompts ------------------------------------------------------------

namespace {
// Every session's prompts draw from one sequence, so a unit's order across
// its sessions is arrival order.
std::atomic<std::uint64_t> g_prompt_arrivals{0};
}  // namespace

void PendingPrompts::Push(Request request) {
    const auto id_of = [](const Request& entry) -> const std::string& {
        return std::visit([](const auto& r) -> const std::string& { return r.request_id; }, entry);
    };
    const std::string& id = id_of(request);
    for (auto& entry : queue_) {
        if (id_of(entry.request) == id) {
            entry.request = std::move(request);
            return;
        }
    }
    queue_.push_back(Entry{std::move(request),
                           g_prompt_arrivals.fetch_add(1, std::memory_order_relaxed) + 1});
}

void PendingPrompts::SetPermission(PendingPermission request) { Push(std::move(request)); }

void PendingPrompts::SetConfirmation(PendingConfirmation request) { Push(std::move(request)); }

void PendingPrompts::SetPluginPrompt(PendingPluginPrompt request) { Push(std::move(request)); }

bool PendingPrompts::ClearFor(std::string_view request_id) {
    const auto before = queue_.size();
    std::erase_if(queue_, [request_id](const Entry& entry) {
        return std::visit([request_id](const auto& r) { return r.request_id == request_id; },
                          entry.request);
    });
    return queue_.size() != before;
}

void PendingPrompts::ClearAll() { queue_.clear(); }

bool PendingPrompts::RetainOnly(const std::set<std::string>& open) {
    const auto before = queue_.size();
    std::erase_if(queue_, [&open](const Entry& entry) {
        return std::visit([&open](const auto& r) { return !open.contains(r.request_id); },
                          entry.request);
    });
    return queue_.size() != before;
}

std::optional<PendingPermission> PendingPrompts::permission() const {
    return Front<PendingPermission>();
}

std::optional<PendingConfirmation> PendingPrompts::confirmation() const {
    return Front<PendingConfirmation>();
}

std::optional<PendingPluginPrompt> PendingPrompts::plugin_prompt() const {
    return Front<PendingPluginPrompt>();
}

// --- ToolRunTracker --------------------------------------------------------------
// Every handler keys on tool_use_id, never on position: dispatch is parallel
// (ARCHITECTURE.md "Tool dispatch is parallel", width 4 by default), and
// start/delta/finish events interleave and resolve in completion order.

bool ToolRunTracker::Has(std::string_view tool_use_id) const {
    return std::any_of(rows_.begin(), rows_.end(), [&](const ToolExecutionState& row) {
        return row.tool_use_id == tool_use_id;
    });
}

void ToolRunTracker::Start(const v1::ToolExecutionEvent& evt) {
    ToolExecutionState tool;
    tool.tool_use_id = evt.tool_use_id();
    tool.tool_name = evt.tool_name();
    tool.summary = evt.summary();
    tool.input = std::make_shared<const nlohmann::json>(proto::StructToJson(evt.input()));
    tool.started_at_unix_ms = std::chrono::milliseconds(evt.started_at_unix_ms());
    tool.backgroundable = evt.backgroundable();
    tool.started = true;
    rows_.push_back(std::move(tool));
    BumpVersion();   // a new row the panel must show
}

void ToolRunTracker::OutputDelta(const std::string& tool_use_id, const std::string& chunk) {
    for (auto it = rows_.rbegin(); it != rows_.rend(); ++it) {
        if (it->tool_use_id != tool_use_id || !it->started) continue;   // the active execution
        // Cap AT APPEND (track R2): render-time truncation alone let a chatty
        // tool (a build, a `tail -f`) grow client memory for the whole turn.
        // The bound is AMORTIZED here (the tail compacts at 2x its budget) and
        // EXACT at publish (PublishToolOutput) -- the running-tools panel
        // renders only published views, so no overshoot is ever visible
        // (session_state_test.cpp, "tool output deltas stay bounded").
        const auto cap = static_cast<std::size_t>(output_cap_bytes_);
        const ToolOutputBudget budget = ToolOutputBudgetFor(cap);
        std::string_view rest = chunk;
        // The head keeps UTF-8's 3 continuation bytes of slack past its
        // budget: the publish-time cut (TruncateUtf8) decides "does this cut
        // split a character" from the byte AFTER the cut, which must be held.
        const std::size_t head_fill = budget.head == 0 ? 0 : budget.head + 3;
        if (it->output_head.size() < head_fill) {
            const std::size_t take = std::min(head_fill - it->output_head.size(), rest.size());
            it->output_head.append(rest.substr(0, take));
            rest.remove_prefix(take);
        }
        it->output_tail.append(rest);
        if (it->output_head.size() + it->output_tail.size() > cap) it->output_over_cap = true;
        if (it->output_over_cap && it->output_tail.size() > 2 * budget.tail) {
            // Each compaction discards at least budget.tail bytes, so the
            // total moved is O(total output), not O(output x cap / chunk).
            it->output_tail.erase(
                0, Utf8CeilToBoundary(it->output_tail, it->output_tail.size() - budget.tail));
        }
        it->output_dirty = true;
        BumpVersion();   // the panel's live-tail rows changed
        return;
    }
}

ToolRunTracker::Finished ToolRunTracker::Finish(const std::string& tool_use_id,
                                                const v1::ToolExecutionEvent& evt) {
    for (auto it = rows_.rbegin(); it != rows_.rend(); ++it) {
        if (it->tool_use_id != tool_use_id || !it->started) continue;   // the matching active tool
        it->is_error = evt.has_is_error() ? evt.is_error() : false;
        it->duration = std::chrono::milliseconds(evt.duration_ms());
        BumpVersion();   // status/duration the panel shows
        // A BACKGROUND row's launching call finishing means only its
        // synchronous half returned; the process keeps running
        // (ARCHITECTURE.md "Background bash rows"). Flipping `started` here
        // would drop its live deltas and read it as done.
        if (it->is_background) return Finished::Background;
        it->started = false;
        return Finished::Foreground;
    }
    return Finished::None;
}

// ARCHITECTURE.md "Background bash rows": the event rides the SAME id as the
// ToolExecutionEvent that acked the launching call, so STARTED typically finds
// the row Start opened and promotes it. A row already finished or swept
// REOPENS ("a client keyed by tool_use_id alone must tolerate a row reopening
// after its finish event").
bool ToolRunTracker::BackgroundTask(const v1::BackgroundTaskEvent& evt) {
    const bool is_terminal = evt.state() != v1::BackgroundTaskEvent::STARTED;
    const bool is_error = evt.state() == v1::BackgroundTaskEvent::FAILED ||
                          evt.state() == v1::BackgroundTaskEvent::TIMED_OUT ||
                          evt.state() == v1::BackgroundTaskEvent::KILLED;
    BumpVersion();   // a promoted, updated or reopened row
    for (auto& row : rows_) {
        if (row.tool_use_id != evt.tool_use_id()) continue;
        row.is_background = true;
        row.started = !is_terminal;
        // This run's outcome alone: a reopened row drops an earlier end's
        // error, and no row keeps the launching call's ack duration -- the
        // task's own runtime is not on the wire.
        row.is_error = is_terminal && is_error;
        row.duration = std::chrono::milliseconds{-1};
        if (!evt.command().empty()) row.summary = evt.command();
        return false;
    }
    ToolExecutionState row;
    row.tool_use_id = evt.tool_use_id();
    row.tool_name = evt.tool_name();
    row.summary = evt.command();
    row.is_background = true;
    row.started = !is_terminal;
    row.is_error = is_terminal && is_error;
    rows_.push_back(std::move(row));
    return true;
}

void ToolRunTracker::SweepForTurnEnd() {
    const std::size_t before = rows_.size();
    std::erase_if(rows_, [](const ToolExecutionState& row) { return !IsLiveBackground(row); });
    if (rows_.size() != before) BumpVersion();
}

void ToolRunTracker::SweepForResync() {
    const std::size_t before = rows_.size();
    std::erase_if(rows_, [](const ToolExecutionState& row) {
        return row.started && !row.is_background;
    });
    if (rows_.size() != before) BumpVersion();
}

void ToolRunTracker::EraseIf(const std::function<bool(const ToolExecutionState&)>& drop) {
    const std::size_t before = rows_.size();
    std::erase_if(rows_, drop);
    if (rows_.size() != before) BumpVersion();
}

bool ToolRunTracker::AnyForegroundRunning() const {
    return std::any_of(rows_.begin(), rows_.end(), [](const ToolExecutionState& row) {
        return row.started && !row.is_background;
    });
}

std::size_t ToolRunTracker::CountBackgroundable() const {
    return static_cast<std::size_t>(
        std::count_if(rows_.begin(), rows_.end(), [](const ToolExecutionState& row) {
            return row.started && !row.is_background && row.backgroundable;
        }));
}

bool ToolRunTracker::AnyRunning() const {
    return std::any_of(rows_.begin(), rows_.end(),
                       [](const ToolExecutionState& row) { return row.started; });
}

bool ToolRunTracker::Done(std::string_view tool_use_id) const {
    for (const auto& row : rows_) {
        if (row.tool_use_id == tool_use_id) return !row.started;
    }
    return true;   // swept: by definition done
}

std::optional<std::chrono::milliseconds> ToolRunTracker::FastestRunningElapsed() const {
    std::optional<std::chrono::milliseconds> newest_start;
    for (const auto& row : rows_) {
        if (!row.started || row.started_at_unix_ms.count() < 0) continue;
        if (!newest_start.has_value() || row.started_at_unix_ms > *newest_start) {
            newest_start = row.started_at_unix_ms;
        }
    }
    if (!newest_start.has_value()) return std::nullopt;
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch());
    return std::max(std::chrono::milliseconds(0), now_ms - *newest_start);
}

std::vector<ToolExecutionState> ToolRunTracker::Copy(bool include_output) const {
    // Field-by-field, ALWAYS: the working buffer (up to the output cap per
    // tool) never leaves the tracker. With include_output, the copy carries
    // `buffered_output` -- a shared, immutable view republished (one copy)
    // only when the working buffer changed since the last publish, so
    // repeated fetches between deltas cost a refcount bump per tool.
    std::vector<ToolExecutionState> out;
    out.reserve(rows_.size());
    for (const auto& row : rows_) {
        ToolExecutionState t;
        t.tool_use_id = row.tool_use_id;
        t.tool_name = row.tool_name;
        t.summary = row.summary;
        t.input = row.input;
        t.started_at_unix_ms = row.started_at_unix_ms;
        t.duration = row.duration;
        t.started = row.started;
        t.is_error = row.is_error;
        t.is_background = row.is_background;
        t.backgroundable = row.backgroundable;
        if (include_output) {
            if (row.buffered_output == nullptr || row.output_dirty) {
                row.buffered_output = std::make_shared<const std::string>(
                    PublishToolOutput(row, static_cast<std::size_t>(output_cap_bytes_)));
                row.output_dirty = false;
            }
            t.buffered_output = row.buffered_output;
        }
        out.push_back(std::move(t));
    }
    return out;
}

// --- ScrollbackWindow --------------------------------------------------------------

namespace {

// How many of the window's `rows` it keeps, counted from its newest end
// (`from_newest`, the front) or its oldest: at most `max_messages`, and no
// more than kScrollbackWindowMaxBytes of them by wire size -- yet always one,
// so a single row past the budget still shows.
std::size_t RowsToKeep(const std::vector<v1::StoredMessage>& rows, bool from_newest,
                       int max_messages) {
    const std::size_t cap = std::min(rows.size(), static_cast<std::size_t>(max_messages));
    std::size_t bytes = 0;
    for (std::size_t kept = 0; kept < cap; ++kept) {
        bytes += (from_newest ? rows[kept] : rows[rows.size() - 1 - kept]).ByteSizeLong();
        if (bytes > kScrollbackWindowMaxBytes && kept > 0) return kept;
    }
    return cap;
}

}  // namespace

// use_count() is a relaxed read, and 1 is exact here: a holder gets the rows
// only from page_view(), under the owner's lock, or from another holder -- so
// with none, none can appear meanwhile. The acquire fence orders the writes
// that follow after the last holder's reads (its drop is a release).
std::vector<v1::StoredMessage>& ScrollbackWindow::MutableRows() {
    if (page_.use_count() == 1) {
        std::atomic_thread_fence(std::memory_order_acquire);
    } else {
        page_ = std::make_shared<std::vector<v1::StoredMessage>>(*page_);
    }
    return *page_;
}

std::vector<v1::StoredMessage>& ScrollbackWindow::ClearedRows() {
    if (page_.use_count() == 1) {
        std::atomic_thread_fence(std::memory_order_acquire);
        page_->clear();
    } else {
        page_ = std::make_shared<std::vector<v1::StoredMessage>>();
    }
    return *page_;
}

template <typename Range>
void ScrollbackWindow::MergeCompactions(const Range& incoming) {
    bool changed = false;
    for (const auto& evt : incoming) {
        const bool held = std::any_of(compactions_.begin(), compactions_.end(),
                                      [&evt](const v1::CompactionEvent& have) {
                                          return have.at_seq() == evt.at_seq() &&
                                                 have.created_at_unix_ms() ==
                                                     evt.created_at_unix_ms();
                                      });
        if (held) continue;
        compactions_.push_back(evt);
        changed = true;
    }
    if (!changed) return;
    std::stable_sort(compactions_.begin(), compactions_.end(),
                     [](const v1::CompactionEvent& a, const v1::CompactionEvent& b) {
                         return a.at_seq() != b.at_seq()
                                    ? a.at_seq() < b.at_seq()
                                    : a.created_at_unix_ms() < b.created_at_unix_ms();
                     });
    compactions_shared_ = std::make_shared<const std::vector<v1::CompactionEvent>>(compactions_);
}

void ScrollbackWindow::MergeCompaction(const v1::CompactionEvent& evt) {
    MergeCompactions(std::array<v1::CompactionEvent, 1>{evt});
}

ScrollbackWindow::Coverage ScrollbackWindow::ApplyPage(const v1::GetMessagesResponse& resp,
                                                       bool delta, bool newest) {
    Coverage coverage;
    // refresh_seq answers the frame's latch for its NEWEST fetch only: an
    // older page (or a rewind) resolving meanwhile read as that fetch done,
    // marked its generation fetched, and a later failure of the real fetch
    // was never retried.
    if (newest) {
        refresh_succeeded_ = true;   // resolved OK, even when the page is empty
        failures_ = 0;               // a success ends any failure streak (and its notice)
    }
    // A resync's replace (Resync): this newest page IS the window now, rows
    // and compactions alike -- nothing held before survives it.
    const bool replace = replace_pending_ && newest && !delta;
    if (replace) {
        replace_pending_ = false;
        resync_last_seq_.reset();   // NewestSeq is the server's again
        compactions_.clear();
        compactions_shared_ = std::make_shared<const std::vector<v1::CompactionEvent>>();
    }
    MergeCompactions(resp.compactions());
    if (resp.messages().empty()) {
        if (replace) {
            // Nothing persisted any more (a rewind to the start, a clear):
            // the window empties, and that is a change to render.
            if (!page_->empty()) ClearedRows();
            trimmed_ = false;
            gap_ = false;
            last_loaded_seq_ = -1;
            has_earlier_ = resp.has_more();
            if (newest) ++refresh_seq_;
            coverage.applied = true;
            return coverage;
        }
        // A delta fetch that returns nothing proves nothing about OLDER
        // history -- has_more on an after_seq response means "more newer
        // rows", which is definitionally false for an empty one. The
        // load-older affordance must not move.
        if (!delta) has_earlier_ = resp.has_more();
        if (newest) ++refresh_seq_;   // a resolved attempt (successful RPC, empty page)
        return coverage;
    }

    // Set when the newest-slice assign below trims the fetched page to the
    // configured cap -- distinct from trimmed_, which specifically means
    // NEWER rows were evicted; this is the opposite direction (we chose to
    // keep fewer than the full fetch), so it only needs to correct
    // has_earlier_.
    bool assign_capped = false;
    if (delta) {
        // ASCENDING rows newer than the cursor the fetch was submitted with:
        // merge onto the window's newest end, never replacing it. Rows the
        // window already holds (a racing duplicate fetch, or the window's
        // front having moved past part of the page between submit and apply)
        // are skipped; a discontinuity against the held newest seq records
        // gap_ exactly as the older-page stitch below does -- rows are only
        // ever APPENDED server-side, so a hole here means rows were discarded
        // (a rewind race that the epoch guard missed, or a redo) and a full
        // refresh must reconcile the window.
        const std::int64_t held_newest = NewestSeq();
        std::vector<v1::StoredMessage> fresh;   // ascending -> reversed into desc
        for (const auto& stored : resp.messages()) {
            if (stored.seq() <= held_newest) continue;   // already held
            fresh.push_back(stored);
        }
        if (!fresh.empty()) {
            std::int64_t expected_prev = held_newest;   // each accepted row must be exactly one newer
            for (const auto& stored : fresh) {
                if (stored.seq() != expected_prev + 1) gap_ = true;
                expected_prev = stored.seq();
            }
            // Ascending -> the descending window's front, in ONE insert: a
            // row-at-a-time insert(begin()) shifted the whole window per row.
            auto& rows = MutableRows();
            rows.insert(rows.begin(), fresh.rbegin(), fresh.rend());
            // Caught up to the server's newest: anything an older-page load
            // evicted from the window's NEWEST end is visible again. (A gap
            // INSIDE the window is a different flag and stays.)
            if (!resp.has_more()) trimmed_ = false;
            // Sliding window, oldest end only. Rows the caps evict there are
            // fetchable earlier pages -- the conservative rule Rewind applies
            // (true costs at most one empty load-older round trip). Without
            // it, a window that grew up from the transcript's first rows kept
            // has_earlier_ false forever and "load older" was wedged.
            if (const auto keep = RowsToKeep(rows, /*from_newest=*/true, max_messages_);
                keep < rows.size()) {
                rows.resize(keep);
                has_earlier_ = true;
            }
        }
    } else if (replace || page_->empty() || resp.messages(0).seq() > page_->front().seq()) {
        // Newer than what we hold (or a resync's replace) -- keep only the
        // contiguous newest slice.
        auto& rows = ClearedRows();
        rows.assign(resp.messages().begin(), resp.messages().end());
        trimmed_ = false;
        gap_ = false;   // same reset as the newest-slice refresh's other boundary flag
        // RequestScrollback always asks for up to 100 rows, independent of
        // the caps -- without this, a newest apply could exceed them
        // outright, and the next older-page load's eviction would evict rows
        // just shown instead of only the ones it fetched.
        if (const auto keep = RowsToKeep(rows, /*from_newest=*/true, max_messages_);
            keep < rows.size()) {
            rows.resize(keep);
            assign_capped = true;
        }
    } else {
        // Older than (or overlapping) what we hold: append, SKIPPING rows we
        // already hold. The assign branch above must only ever fire when the
        // page's newest seq is genuinely newer than the window's -- a
        // duplicate in-flight "load older" fetch returns the same before_seq
        // page, and its apply taking the assign branch REPLACED the window
        // with the older page: the newest rows vanished from the view.
        const std::int64_t oldest_held = page_->back().seq();
        // Contiguity stitch: walking the page's DESC-order rows, each must be
        // exactly one below the previous seq we hold/accepted. A row BELOW
        // that expectation means seqs are missing between window and page --
        // a server-side hole the eviction marker cannot describe; gap_
        // records it, and the newest-slice refresh clears both.
        std::int64_t expected_prev = oldest_held - 1;
        std::vector<const v1::StoredMessage*> older;
        for (const auto& stored : resp.messages()) {
            if (stored.seq() >= oldest_held) continue;   // already held (or a raced duplicate)
            if (stored.seq() > expected_prev) continue;  // duplicate within this page
            if (stored.seq() < expected_prev) gap_ = true;
            expected_prev = stored.seq() - 1;
            older.push_back(&stored);
        }
        // A page that adds nothing (a duplicate fetch) leaves the rows as
        // they are: no copy for a holder, no new identity for the chat view.
        if (!older.empty()) {
            auto& rows = MutableRows();
            for (const auto* stored : older) rows.push_back(*stored);
        }
        // Sliding window (track R2): an older-page load evicts from the
        // NEWEST end to hold the caps -- flagged (trimmed_) and rendered as a
        // boundary marker, never a silent gap. A delta fetch that catches
        // back up to the server's newest clears it (the branch above).
        if (const auto keep = RowsToKeep(*page_, /*from_newest=*/false, max_messages_);
            keep < page_->size()) {
            auto& rows = MutableRows();
            const auto excess = rows.size() - keep;
            rows.erase(rows.begin(), rows.begin() + static_cast<std::ptrdiff_t>(excess));
            trimmed_ = true;
        }
    }

    // What the applied rows prove persisted (content-matched retirement --
    // see LiveTurnBuffer::Retire).
    for (const auto& stored : resp.messages()) {
        const bool assistant = stored.message().role() == v1::ROLE_ASSISTANT;
        for (const auto& block : stored.message().content()) {
            if (block.has_tool_result()) {
                coverage.answered_tool_ids.insert(block.tool_result().tool_use_id());
            } else if (assistant && block.has_text()) {
                coverage.assistant_text.push_back({stored.seq(), block.text().text()});
            } else if (assistant && block.has_thinking()) {
                coverage.assistant_thinking.push_back({stored.seq(), block.thinking().text()});
            }
        }
    }

    last_loaded_seq_ = page_->empty() ? -1 : page_->back().seq();
    // The server's own has_more() may say false while assign_capped means we
    // kept less than the full fetch -- "load older" must not read as
    // exhausted then. A delta apply leaves the flag alone: has_more on an
    // after_seq response speaks about NEWER rows.
    if (!delta) has_earlier_ = resp.has_more() || assign_capped;
    RetireEchoes(resp);
    if (newest) ++refresh_seq_;
    coverage.applied = true;
    return coverage;
}

// Retire optimistic echoes whose persisted row just landed. Entries pair with
// their rows in FIFO order (the server queue is FIFO; each entry produces
// exactly one text-bearing user row when its turn pops), so the applied
// page's typed USER rows newer than the OLDEST entry's baseline retire
// entries front-to-back, one row per entry. Not an echo's row: the running
// turn's output (assistant rows), injected tool-result-only user rows, and
// the user rows the server writes itself or delivers framed -- a task's
// result, a final-round or turn-end notice, a signal (WrapSignal's
// `<signal ...>` frame). Counting those retired an echo before its row came.
// (Another client's message to the same session still counts: nothing on
// the row says whose it was.)
//
// A row counts ONCE: two overlapping fetches can both return it, and counted
// again it retired the next echo, whose row had not landed (its message and
// its cancel gone from the transcript while its turn still queued).
void ScrollbackWindow::RetireEchoes(const v1::GetMessagesResponse& resp) {
    if (echoes_.empty()) return;
    const std::int64_t counted_from = std::max(echoes_.front().baseline_seq, echo_rows_through_);
    std::size_t user_text_rows = 0;
    for (const auto& stored : resp.messages()) {
        if (stored.seq() <= counted_from) continue;
        if (stored.message().role() != v1::ROLE_USER) continue;
        for (const auto& block : stored.message().content()) {
            if (!block.has_text() || block.text().text().empty()) continue;
            const std::string& text = block.text().text();
            if (!common::IsServerNoticeText(text) &&
                !common::IsSignalFrame(text)) {
                ++user_text_rows;
                echo_rows_through_ = std::max(echo_rows_through_, stored.seq());
            }
            break;
        }
    }
    const auto retire_count = std::min(user_text_rows, echoes_.size());
    echoes_.erase(echoes_.begin(), echoes_.begin() + static_cast<std::ptrdiff_t>(retire_count));
}

// SessionRewoundEvent: the transcript tail was cut (rewind) or restored
// (redo). The durable record moved under the window.
void ScrollbackWindow::Rewind(std::int64_t truncated_to_seq, std::int64_t active_last_seq) {
    // Compactions that ran on the rewound-away rows go with them (a redo's
    // restored rows bring theirs back on the refetch).
    const auto keep_up_to = truncated_to_seq < 0 ? std::int64_t{-2} : active_last_seq;
    const std::size_t before = compactions_.size();
    std::erase_if(compactions_,
                  [keep_up_to](const v1::CompactionEvent& evt) { return evt.at_seq() > keep_up_to; });
    if (compactions_.size() != before) {
        compactions_shared_ = std::make_shared<const std::vector<v1::CompactionEvent>>(compactions_);
    }
    if (truncated_to_seq < 0) {
        // REDO: the restored rows are unknown client-side -- clear the whole
        // window so the refresh refetches them from the top.
        if (!page_->empty()) ClearedRows();
        has_earlier_ = true;
        trimmed_ = false;   // nothing held, so nothing newer evicted from it
    } else {
        // Descending window: the cut rows sit at the FRONT.
        const auto cut = std::find_if(page_->begin(), page_->end(),
                                      [active_last_seq](const v1::StoredMessage& m) {
                                          return m.seq() <= active_last_seq;
                                      }) -
                         page_->begin();
        if (cut > 0) {
            auto& rows = MutableRows();
            rows.erase(rows.begin(), rows.begin() + cut);
        }
        // Conservative: rows survived -> older pages may exist; setting true
        // when they don't just costs one empty "load older" round trip.
        has_earlier_ = !page_->empty() ? true : has_earlier_;
        // The rows an older-page load evicted from the newest end are newer
        // than the window's front: gone with the cut unless the front is
        // still below the transcript's new end. Left set, the marker outlived
        // them -- the newest refresh that clears it only fires for a page
        // newer than the front, and nothing newer exists.
        if (page_->empty() || page_->front().seq() >= active_last_seq) trimmed_ = false;
    }
    last_loaded_seq_ = page_->empty() ? -1 : page_->back().seq();
    // The window was rebuilt wholesale: any previously-detected stitching gap
    // describes rows that no longer exist in it.
    gap_ = false;
    // The rewound turn's echo has nothing left to retire it.
    echoes_.clear();
    if (truncated_to_seq >= 0) {
        // Rows past the cut are gone: their seqs are the next rows', uncounted.
        echo_rows_through_ = std::min(echo_rows_through_, active_last_seq);
        // The window was trimmed to the active transcript, so its newest seq
        // is the server's again: a resync's last_seq is older than this
        // rewind. Unless a replace is still owed (a redo or resync emptied or
        // staled the window): then the rewind's own end is the floor.
        if (replace_pending_) {
            resync_last_seq_ = active_last_seq;
        } else {
            resync_last_seq_.reset();
        }
    } else {
        // REDO: the transcript runs to active_last_seq again, though the
        // emptied window holds none of it. Until the refetch replaces the
        // window (as a resync's does), that is what anything persisted from
        // now lands past -- a new echo's baseline, the live segments' floor
        // -- and the restored user rows, old ones, retire no new echo.
        replace_pending_ = true;
        resync_last_seq_ = active_last_seq;
        echo_rows_through_ = active_last_seq;
    }
    // No refresh_seq bump: a rewind resolves no fetch. The one in flight
    // across it resolves itself (its job always runs and sees the epoch
    // moved: DiscardStale), and resolving the frame's latch here instead let
    // the NEXT fetch's latch be resolved by that stale discard. Nor does the
    // facade's fetch bump stop an ALREADY-IN-FLIGHT fetch from applying its
    // (now stale) response -- that is the epoch's job (RequestScrollback
    // captures it at submit time).
    ++rewind_epoch_;
}

void ScrollbackWindow::Resync(const v1::ResyncSnapshot* snapshot) {
    replace_pending_ = true;
    // No refresh_seq bump, as for a rewind: a fetch in flight across it sees
    // the epoch moved and discards itself (DiscardStale).
    ++rewind_epoch_;
    started_before_ack_ = 0;   // its ack is either listed in the snapshot or lost
    // No snapshot: no server word on its last seq, and an older floor (a
    // redo's) may name seqs the gap cut. The window's own newest it is.
    resync_last_seq_.reset();
    if (snapshot == nullptr) return;
    // Until the replace lands, the window's newest seq may name rows a
    // swallowed rewind cut: an echo submitted meanwhile measures from the
    // server's own last seq.
    resync_last_seq_ = snapshot->last_seq();
    // A rewind the gap swallowed may have cut counted rows: nothing past the
    // server's last seq is held, so nothing past it stays counted.
    echo_rows_through_ = std::min(echo_rows_through_, snapshot->last_seq());
    ReconcileEchoes(*snapshot);
}

// The server's queued turns REPLACE what the echoes say is waiting. An
// acknowledged echo whose turn is not listed ran or was cancelled inside the
// gap (its row comes with the replacing page, or never). An unacknowledged one
// is matched only where this client's own acks place it: its turn id falls
// between the acked echoes around it (each stream's submissions are acked in
// order), so a turn another client queued with the same text is never taken
// for it unless it sits in that very range. One with an acked echo AFTER it
// reached the server: listed, it gets its id; not listed, it is done. One with
// no acked echo after it may not have reached the server yet, and keeps
// waiting for its ack.
//
// Baselines follow the snapshot's last_seq: a listed turn persists its row
// past it, and a waiting one's baseline is clamped to it (a rewind inside the
// gap may have cut below the old one, and its row cannot precede last_seq
// unless it ran -- in which case the clamp still lets that row retire it).
void ScrollbackWindow::ReconcileEchoes(const v1::ResyncSnapshot& snapshot) {
    const auto& queued = snapshot.queued_turns();
    const std::int64_t last_seq = snapshot.last_seq();
    const auto listed = [&queued](const auto& matches) -> const v1::TurnQueuedEvent* {
        for (const auto& turn : queued) {
            if (matches(turn)) return &turn;
        }
        return nullptr;
    };
    std::vector<PendingUserMessage> kept;
    std::uint64_t lower = 0;   // the nearest acked echo's id before this one
    for (std::size_t i = 0; i < echoes_.size(); ++i) {
        auto& echo = echoes_[i];
        if (echo.turn_id != 0) {
            lower = echo.turn_id;
            const std::uint64_t id = echo.turn_id;
            const auto* turn =
                listed([id](const v1::TurnQueuedEvent& t) { return t.turn_id() == id; });
            if (turn == nullptr) continue;   // ran or was cancelled inside the gap
            echo.steered = turn->steered();
            echo.started = false;            // listed: still waiting
            echo.baseline_seq = last_seq;
            kept.push_back(std::move(echo));
            continue;
        }
        std::optional<std::uint64_t> upper;   // the nearest acked echo's id after it
        for (std::size_t j = i + 1; j < echoes_.size() && !upper; ++j) {
            if (echoes_[j].turn_id != 0) upper = echoes_[j].turn_id;
        }
        if (!upper) {
            echo.baseline_seq = std::min(echo.baseline_seq, last_seq);
            kept.push_back(std::move(echo));
            continue;
        }
        const auto* turn = listed([&echo, lower, &upper](const v1::TurnQueuedEvent& t) {
            return t.turn_id() > lower && t.turn_id() < *upper && t.text() == echo.text;
        });
        if (turn == nullptr) continue;   // reached the server and is done
        echo.turn_id = turn->turn_id();
        echo.steered = turn->steered();
        echo.started = false;
        echo.baseline_seq = last_seq;
        lower = echo.turn_id;
        kept.push_back(std::move(echo));
    }
    echoes_ = std::move(kept);
}

void ScrollbackWindow::SubmitEcho(const std::string& text) {
    PendingUserMessage entry;
    entry.text = text;
    entry.baseline_seq = PersistedFloor();
    entry.submitted_at_unix_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count();
    echoes_.push_back(std::move(entry));
}

void ScrollbackWindow::EchoQueued(std::uint64_t turn_id, const std::string& text, bool steered) {
    // An ack for an echo that already carries the id: a resync's snapshot
    // listed it ahead of this event, which was queued behind the notice.
    if (std::any_of(echoes_.begin(), echoes_.end(),
                    [turn_id](const PendingUserMessage& e) { return e.turn_id == turn_id; })) {
        return;
    }
    // The server acks submissions in queue order; match the id to the OLDEST
    // still-unassigned echo with the same text. An event with no matching
    // echo is another client's submission -- ignored.
    for (auto& entry : echoes_) {
        if (entry.turn_id == 0 && entry.text == text) {
            entry.turn_id = turn_id;
            entry.steered = steered;
            entry.started = turn_id == started_before_ack_;
            return;
        }
    }
}

void ScrollbackWindow::EchoStarted(std::uint64_t turn_id) {
    for (auto& entry : echoes_) {
        if (entry.turn_id == turn_id) {
            entry.started = true;
            return;
        }
    }
    started_before_ack_ = turn_id;
}

bool ScrollbackWindow::EchoCanceled(std::uint64_t turn_id, bool removed) {
    if (!removed) {
        return std::any_of(echoes_.begin(), echoes_.end(),
                           [turn_id](const PendingUserMessage& e) { return e.turn_id == turn_id; });
    }
    for (auto it = echoes_.begin(); it != echoes_.end(); ++it) {
        if (it->turn_id == turn_id) {
            echoes_.erase(it);
            break;
        }
    }
    return false;
}

int ScrollbackWindow::NoteFailure(bool newest) {
    // The streak is the newest fetch's, as only its success ends one: an
    // older page's failure neither counts nor says anything (0).
    if (!newest) return 0;
    refresh_succeeded_ = false;   // resolved with a failure
    ++refresh_seq_;               // resolved (no content change) -- a mismatch retries next frame
    return ++failures_;
}

void ScrollbackWindow::DiscardStale(bool newest) {
    if (!newest) return;
    refresh_succeeded_ = true;
    ++refresh_seq_;
}

bool ScrollbackWindow::TryBeginOlderFetch() {
    if (older_fetch_pending_) return false;
    older_fetch_pending_ = true;
    return true;
}

// --- LiveTurnBuffer ----------------------------------------------------------------

// A NEW TURN begins only after the previous one ENDED (TurnCompleted/Error):
// message stops fire between tool cycles WITHIN a turn, so arming on
// is_streaming_ alone would re-key the stream mid-turn. The first event of the
// new turn -- text, thinking or a tool call, whichever arrives first -- bumps
// turn_seq_ and clears BOTH flat accumulations. Both: the turn-end refresh
// (async) owns clearing the previous turn's tails (ClearIfTurn), and
// whichever path arms first consumes turn_ended_ -- three copies of this once
// each cleared only their own buffer, so a thinking-first turn kept the old
// turn's text tail and fused the next text onto it.
bool LiveTurnBuffer::Arm() {
    if (!turn_ended_) return false;
    ++turn_seq_;
    turn_ended_ = false;
    text_.clear();
    text_truncated_ = false;
    thinking_.clear();
    thinking_truncated_ = false;
    return true;
}

void LiveTurnBuffer::PushSegment(LiveTurnSegment::Kind kind, std::uint64_t turn,
                                 const std::string& tool_use_id) {
    segments_.push_back(LiveTurnSegment{.kind = kind,
                                        .turn_seq = turn,
                                        .segment_id = NextSegmentId(),
                                        .tool_use_id = tool_use_id});
    segments_.back().opened_after_seq = persisted_through_;
    // Only the first text/thinking segment after a gap can continue a block
    // that began in it: every later one opens at a block boundary the client
    // saw. A tool marker leaves the mark -- a reopened background row's is no
    // block boundary, and a whole block matched by its tail is still matched.
    if (kind != LiveTurnSegment::Kind::Tool && gap_after_seq_.has_value()) {
        segments_.back().head_missed = true;
        segments_.back().gap_after_seq = *gap_after_seq_;
        gap_after_seq_.reset();
    }
}

// Per-segment cap: the flat budget and shape. The APPEND is guarded, not just
// the resize: once text_truncated is set, further deltas for the segment are
// dropped entirely, or the string keeps growing past the cap (deep-copied
// every frame) without ever growing the visible text.
void LiveTurnBuffer::AppendCapped(LiveTurnSegment& segment, std::string_view text) {
    if (segment.text_truncated) return;
    segment.text.append(text);
    if (segment.text.size() > kLiveTextCapBytes) {
        segment.text = common::TruncateUtf8Bytes(segment.text, kLiveTextCapBytes);
        segment.text.append(kStreamingTruncationMarker);
        segment.text_truncated = true;
    }
    // Invalidate the copy-on-publish view (see LiveTurnSegment): the next deep
    // snapshot republishes this segment -- once, not per consumer.
    segment.text_dirty = true;
}

bool LiveTurnBuffer::AppendText(std::string_view text) {
    // Track C4: a NEW segment starts on a fresh turn (no segments), a block
    // boundary (is_streaming_ false -- the previous block's stop finalized
    // it), or when the most recent segment is a TOOL marker (text resumed
    // after a tool call) -- so the view shows text and tool activity
    // interleaved in arrival order.
    const bool new_segment = segments_.empty() || !is_streaming_ ||
                             segments_.back().kind != LiveTurnSegment::Kind::Text;
    // turn_ended_ still true means THIS append is the new turn's first -- it
    // bumps turn_seq_ below, so the segment must already carry that value.
    const std::uint64_t segment_turn = turn_ended_ ? turn_seq_ + 1 : turn_seq_;
    if (new_segment) PushSegment(LiveTurnSegment::Kind::Text, segment_turn);
    AppendCapped(segments_.back(), text);
    Trim();
    // A new BLOCK within the same turn (text -> tool -> text, thinking ->
    // text): without a separator the two blocks' raw markdown fuses into one
    // document (an unclosed fence from block one would eat block two); a
    // blank line is the break ComposeDocument puts between rendered blocks.
    if (!turn_ended_ && !is_streaming_ && !text_.empty() && !text_truncated_) {
        text_.append("\n\n");
    }
    const bool starting_new_turn = Arm();
    AppendFlatCapped(text_, text_truncated_, text);
    is_streaming_ = true;
    return starting_new_turn;
}

// Thinking gets the text path's budget and turn arming, a SEPARATE flat
// accumulation, and its own segment kind: reasoning is one of the turn's
// blocks in arrival order (typically the first).
bool LiveTurnBuffer::AppendThinking(std::string_view text) {
    // ARMING RUNS BEFORE THE APPENDS: the clear inside Arm would otherwise
    // wipe this very delta when it is the turn's first. It also stamps the
    // turn so ClearIfTurn retires (or keeps) thinking and text consistently.
    const bool starting_new_turn = Arm();
    thinking_turn_seq_ = turn_seq_;
    // Only the BYTES are dropped past the cap: the segment tracking below
    // still runs, so a turn past 2 MiB of reasoning still opens segments.
    AppendFlatCapped(thinking_, thinking_truncated_, text);
    // reasoning -> text -> reasoning stays three segments in arrival order.
    const bool new_segment = segments_.empty() || !is_streaming_ ||
                             segments_.back().kind != LiveTurnSegment::Kind::Thinking;
    if (new_segment) PushSegment(LiveTurnSegment::Kind::Thinking, turn_seq_);
    AppendCapped(segments_.back(), text);
    Trim();
    is_streaming_ = true;
    return starting_new_turn;
}

void LiveTurnBuffer::PushToolMarker(const std::string& tool_use_id) {
    // Between turns (a reopened background row) the marker is the next
    // turn's, as AppendText stamps it: with the ended turn's seq, that turn's
    // ClearIfTurn retired it.
    PushSegment(LiveTurnSegment::Kind::Tool, turn_ended_ ? turn_seq_ + 1 : turn_seq_, tool_use_id);
    // Same count cap the delta paths enforce: a tool-only run would otherwise
    // grow the segments by one marker per call with no upper bound.
    Trim();
}

// Oldest-first, but Text/Thinking go before Tool markers: a marker is a tiny
// struct, and its disappearance mid-turn is exactly the "tool calls invisible
// until finished" failure -- the persisted rows that would replace it only
// arrive with the refresh. A Tool marker is trimmed only when the turn is
// entirely tool calls. The NEWEST segment is never the victim: it is the
// one streaming now, and erasing it (every other one a Tool marker) dropped
// the answer as it arrived, delta after delta. The cut itself is never
// rendered as a segment: the latch it sets is what the status bar's
// {activity} suffix reports.
void LiveTurnBuffer::Trim() {
    if (segments_.size() <= kMaxLiveSegments) return;
    view_truncated_ = true;
    while (segments_.size() > kMaxLiveSegments) {
        const auto newest = std::prev(segments_.end());
        auto victim = std::find_if(segments_.begin(), newest, [](const LiveTurnSegment& s) {
            return s.kind != LiveTurnSegment::Kind::Tool;
        });
        if (victim == newest) victim = segments_.begin();   // the rest all tools: drop the oldest
        segments_.erase(victim);
    }
}

void LiveTurnBuffer::DiscardAttempt() {
    gap_after_seq_.reset();   // the retried attempt streams its blocks whole
    if (turn_ended_) return;   // nothing of a new turn has streamed
    is_streaming_ = false;
    // A tool marker means its round's response arrived whole, so the failed
    // attempt is everything of this turn after the last one.
    bool dropped = false;
    while (!segments_.empty() && segments_.back().kind != LiveTurnSegment::Kind::Tool &&
           segments_.back().turn_seq == turn_seq_) {
        segments_.pop_back();
        dropped = true;
    }
    if (!dropped) return;
    // Rebuild the turn's flat accumulations from what survives, by
    // ClearIfTurn's rule (text blocks joined by a blank line).
    const auto this_turn = [this](const LiveTurnSegment& segment) {
        return segment.turn_seq == turn_seq_;
    };
    RebuildFlat(text_, text_truncated_, segments_, LiveTurnSegment::Kind::Text, this_turn);
    if (thinking_turn_seq_ == turn_seq_) {
        RebuildFlat(thinking_, thinking_truncated_, segments_, LiveTurnSegment::Kind::Thinking,
                    this_turn);
    }
}

void LiveTurnBuffer::Clear() {
    text_.clear();
    text_truncated_ = false;
    thinking_.clear();
    thinking_truncated_ = false;
    is_streaming_ = false;
    segments_.clear();
    view_truncated_ = false;
}

void LiveTurnBuffer::CaptureFinalTools(const std::vector<ToolExecutionState>& rows) {
    // The chat view used to render a marker whose row was swept as NOTHING;
    // whenever the post-turn refresh was late or never came, the turn's tool
    // calls simply vanished. Output buffers are not copied: the live row
    // never renders them.
    for (auto& segment : segments_) {
        if (segment.kind != LiveTurnSegment::Kind::Tool || segment.final_tool) continue;
        for (const auto& row : rows) {
            if (row.tool_use_id != segment.tool_use_id || ToolRunTracker::IsLiveBackground(row)) {
                continue;
            }
            auto copy = std::make_shared<ToolExecutionState>();
            copy->tool_use_id = row.tool_use_id;
            copy->tool_name = row.tool_name;
            copy->summary = row.summary;
            copy->input = row.input;
            copy->started_at_unix_ms = row.started_at_unix_ms;
            copy->duration = row.duration;
            // Captured as the turn ends: a foreground call with no finish
            // will get none, and kept "started" it rendered as running --
            // spinner and growing elapsed -- until a persisted row landed.
            copy->started = false;
            copy->is_error = row.is_error;
            copy->is_background = row.is_background;
            segment.final_tool = std::move(copy);
            break;
        }
    }
}

void LiveTurnBuffer::ClearIfTurn(std::uint64_t turn_seq) {
    // Retire the live material of the turns the persisted page covers (seq <=
    // the captured turn) -- keeping anything a NEWER turn has streamed since
    // the fetch was submitted. A blanket clear was the stale-clear bug (the
    // next turn lost its opening deltas); a blanket keep double-rendered the
    // retired turn against the rows that now cover it.
    const auto keep_end = std::stable_partition(
        segments_.begin(), segments_.end(),
        [turn_seq](const LiveTurnSegment& segment) { return segment.turn_seq > turn_seq; });
    if (keep_end == segments_.begin()) {
        Clear();   // nothing survives: the classic clear
        return;
    }
    // The thinking accumulation is turn-stamped: retire it exactly when the
    // persisted page covers its turn.
    if (thinking_turn_seq_ <= turn_seq) {
        thinking_.clear();
        thinking_truncated_ = false;
    }
    // Rebuild the flat text from the surviving text segments (the blank-line
    // break mirrors the within-turn block separator). The rebuild drops
    // whatever pushed the old buffer past the cap (retired segments go with
    // their turn), so the budget starts fresh -- and holds.
    segments_.erase(keep_end, segments_.end());
    // This turn's alone: Arm emptied the flat text for it, and an older
    // turn's unretired segment folded back in would read as its text.
    RebuildFlat(text_, text_truncated_, segments_, LiveTurnSegment::Kind::Text,
                [this](const LiveTurnSegment& segment) { return segment.turn_seq == turn_seq_; });
    // The retired segments are exactly what a count-cap overflow would have
    // dropped; once the page covering them landed, the latch no longer holds.
    view_truncated_ = false;
}

void LiveTurnBuffer::Retire(const std::set<std::string>& answered_tool_ids,
                            const std::vector<ScrollbackWindow::Block>& assistant_text,
                            const std::vector<ScrollbackWindow::Block>& assistant_thinking,
                            const std::function<bool(const std::string&)>& tool_done) {
    // Exact equality for Text/Thinking: the live segment IS the concatenation
    // of the block's deltas, and the persisted block is the same block
    // server-side. A cap-truncated segment never equals its block (the marker
    // tail is client-side presentation loss), so it matches by prefix, with
    // the marker stripped before comparing. A segment opened after a stream
    // gap (head_missed) may hold only the block's tail: it matches a block
    // persisted after the gap that it ends -- or, truncated too, one it
    // occurs in -- once its block is closed. While open nothing can cover it
    // yet; and a short tail would end some older block, hence the seq bound.
    // Its own message is the first assistant row past that bound, so only a
    // block of that message, or of a later one in a late page, that ends the
    // same way could stand in for it.
    // The open block is the newest segment while one streams; a tool marker
    // on top closes it here even without the block's stop (the next delta
    // opens a new segment anyway). A reopened background row's marker landing
    // mid-block does too, which the seq bound covers: no assistant row past it
    // is persisted before the gap block's own message. By id:
    // stable_partition may test a segment from a buffer of its own.
    const std::uint64_t open_block =
        is_streaming_ && !segments_.empty() && segments_.back().kind != LiveTurnSegment::Kind::Tool
            ? segments_.back().segment_id
            : 0;
    // One block covers ONE segment, and only one opened before it was
    // persisted: matched freely, a persisted "ok" retired a newer turn's "ok"
    // too, and the open block itself when its partial text happened to equal
    // an older block.
    std::vector<bool> text_used(assistant_text.size(), false);
    std::vector<bool> thinking_used(assistant_thinking.size(), false);
    const auto text_matches = [open_block](const LiveTurnSegment& segment,
                                           const std::vector<ScrollbackWindow::Block>& blocks,
                                           std::vector<bool>& used) {
        if (blocks.empty()) return false;
        std::string_view body = segment.text;
        if (segment.text_truncated) {
            const auto cut = body.rfind(kStreamingTruncationMarker);
            if (cut != std::string_view::npos) body.remove_suffix(body.size() - cut);
        }
        const auto matches = [&](const ScrollbackWindow::Block& block) {
            if (block.seq <= segment.opened_after_seq) return false;
            if (segment.head_missed) {
                if (segment.segment_id == open_block || body.empty() ||
                    block.seq <= segment.gap_after_seq) {
                    return false;
                }
                return segment.text_truncated ? block.text.find(body) != std::string::npos
                                              : std::string_view(block.text).ends_with(body);
            }
            if (segment.text_truncated) {
                return !body.empty() && std::string_view(block.text).starts_with(body);
            }
            return block.text == segment.text;
        };
        for (std::size_t i = 0; i < blocks.size(); ++i) {
            if (used[i] || !matches(blocks[i])) continue;
            used[i] = true;
            return true;
        }
        return false;
    };
    const auto covered = [&](const LiveTurnSegment& segment) {
        if (segment.kind == LiveTurnSegment::Kind::Tool) {
            // A still-running tool never retires even though its result row
            // reached the page: only its ACK result is persisted (a
            // background row's process keeps producing output; a foreground
            // row still on the pool has not finished).
            return answered_tool_ids.contains(segment.tool_use_id) && tool_done(segment.tool_use_id);
        }
        return segment.kind == LiveTurnSegment::Kind::Text
                   ? text_matches(segment, assistant_text, text_used)
                   : text_matches(segment, assistant_thinking, thinking_used);
    };
    // Decided oldest first, once each (the partition below makes no promise
    // about the order or number of its predicate's calls).
    std::set<std::uint64_t> retired;
    for (const auto& segment : segments_) {
        if (covered(segment)) retired.insert(segment.segment_id);
    }
    const auto keep_end =
        std::stable_partition(segments_.begin(), segments_.end(), [&](const LiveTurnSegment& s) {
            return retired.count(s.segment_id) == 0;
        });
    if (keep_end == segments_.begin()) {
        Clear();   // the turn's whole live tail is covered by the page
        return;
    }
    // is_streaming_ describes the OPEN block, which is by construction the
    // LAST segment (a tool marker is only pushed after its block closed). If
    // the surviving tail ends on a Tool marker, the open-block notion goes
    // with it, so the next delta opens a fresh segment instead of fusing onto
    // a retired one. Checked on the SURVIVORS (after the erase):
    // stable_partition moved the covered segments to the end.
    // A retired open block closes too, whatever survives it (its page beat
    // the block's stop): left open, the next delta fused onto the surviving
    // Text tail -- an older block.
    segments_.erase(keep_end, segments_.end());
    if ((!segments_.empty() && segments_.back().kind == LiveTurnSegment::Kind::Tool) ||
        (open_block != 0 && retired.contains(open_block))) {
        is_streaming_ = false;
    }
    // Rebuild the flat accumulations from the survivors, in the shapes the
    // append paths maintain -- this turn's only (see ClearIfTurn).
    const auto this_turn = [this](const LiveTurnSegment& segment) {
        return segment.turn_seq == turn_seq_;
    };
    RebuildFlat(text_, text_truncated_, segments_, LiveTurnSegment::Kind::Text, this_turn);
    RebuildFlat(thinking_, thinking_truncated_, segments_, LiveTurnSegment::Kind::Thinking,
                this_turn);
    view_truncated_ = false;   // see ClearIfTurn
}

std::vector<LiveTurnSegment> LiveTurnBuffer::CopySegments() const {
    // Field-copy: the working `text` never leaves the buffer. Each
    // text-bearing segment's copy-on-publish view is rebuilt -- one copy of
    // that ONE segment -- only when it changed since the last deep snapshot,
    // so settled segments share their view and only the newest pays per delta.
    std::vector<LiveTurnSegment> out;
    out.reserve(segments_.size());
    for (const auto& segment : segments_) {
        LiveTurnSegment s;
        s.kind = segment.kind;
        s.turn_seq = segment.turn_seq;
        s.segment_id = segment.segment_id;
        s.text_truncated = segment.text_truncated;
        s.head_missed = segment.head_missed;
        s.gap_after_seq = segment.gap_after_seq;
        s.opened_after_seq = segment.opened_after_seq;
        s.tool_use_id = segment.tool_use_id;
        s.final_tool = segment.final_tool;
        if ((segment.kind == LiveTurnSegment::Kind::Text ||
             segment.kind == LiveTurnSegment::Kind::Thinking) &&
            !segment.text.empty()) {
            if (segment.text_view == nullptr || segment.text_dirty) {
                segment.text_view = std::make_shared<const std::string>(segment.text);
                segment.text_dirty = false;
            }
            s.text_view = segment.text_view;
        }
        out.push_back(std::move(s));
    }
    return out;
}

}  // namespace minimal::client
