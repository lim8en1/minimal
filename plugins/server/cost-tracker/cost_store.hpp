#pragma once

// The plugin's persistent cost history, over PluginStorage -- the shared
// namespaced KV store, never a private file format ("a plugin must call
// these, never reimplement" is the same rule that put path_confinement on the
// ABI surface).
//
// SHAPE. One blob per session, key "sessions/<session_id>", value JSON:
//   {"parent_session_id": "...", "project_root": "...", "turns": [{"model",
//    "at", "in", "out", "cr", "cw", "reported", "partial", "fs", "ls", "pv"}, ...]}
// "pv" is the provider the turn's requests went to ("name", "host", "port", "listed"),
// for pricing by who served it.
// "partial" marks a lower-bound count (UsageRecord::usage_partial); blobs
// written before it existed decode it false -- such turns were recorded
// whole-or-unpriced, so a partial turn from then stays unpriced.
// "fs"/"ls" are the turn's transcript seq bounds; blobs written before they
// existed lack them and decode with the -1 sentinel (never re-cut on rewind).
// "project_root" is the session's project directory, pinned by the first
// write like the parent; blobs older than it decode with it empty.
// One blob (not one row per turn) because the only readers are /cost and the
// .rpc service, both of which want the whole session anyway, and the write
// path is turn-granularity (seconds apart), so read-modify-write under
// PluginStorage's per-call mutex is free.
//
// LIFETIME. Blobs survive session termination and are deliberately NOT purged
// on OnSessionEnded (a resumed session keeps its history), nor on
// OnSessionDeleted: a blob is the spend record, which -- like a run record
// outliving its transcript -- outlives the session (project totals and group
// budgets count it). Growth is one small row per session that ever ran a
// turn; DeletePrefix exists if a cleanup command is ever wanted.
//
// DEGRADE, NOT CRASH. storage may be null (a host without the seam): every
// method still compiles, AppendTurn becomes a no-op, Load reports empty, and
// available() lets callers answer with a clear message instead of fake data.
//
// CORRUPTION. A blob that fails to decode throws -- the checklist convention.
// Silent loss of a cost history is worse than an error the command surfaces;
// the observer catches, logs, and moves on, so a corrupt session never wedges
// a turn.

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "cost_model.hpp"
#include "minimal/plugins/plugin_storage.hpp"

namespace minimal::cost_tracker {

// The session a session's cost rolls up into: a child session's launcher --
// the edge of the unit it runs in. A session that tops its own unit (a
// `minimal run` its launcher's process started included) rolls up into
// nothing. Stored as the blob's parent_session_id, the key every blob --
// older ones included -- carries.
inline std::string RollupParentOf(const std::string& launched_by_session_id, int depth) {
    return depth > 0 ? launched_by_session_id : std::string();
}

struct SessionHistory {
    std::string parent_session_id;
    std::string project_root;  // "" when the blob predates it
    std::vector<TurnRecord> turns;
};

class CostStore {
public:
    // Borrowed; may be null. Process lifetime either way (never dlclosed).
    explicit CostStore(plugins::PluginStorage* storage);

    bool available() const { return storage_ != nullptr; }

    // Throws std::runtime_error on I/O failure or a corrupt stored blob.
    void AppendTurn(const std::string& session_id, const std::string& parent_session_id,
                    const std::string& project_root, const TurnRecord& turn);

    // Empty turns (and empty parent and project) when the session has none
    // recorded.
    SessionHistory Load(const std::string& session_id) const;

    // Overwrites the session's blob wholesale -- the OnSessionRewound rollback
    // path. Same throw-on-failure contract as AppendTurn.
    void Save(const std::string& session_id, const SessionHistory& history);

    // Every session id with a recorded turn, sorted.
    std::vector<std::string> SessionIds() const;

    // Bumped by every session-blob write (AppendTurn, Save) through ANY
    // CostStore over the same storage: the counter belongs to the storage,
    // not to this instance. plugins.db is locked to one server process, so
    // an unchanged generation means unchanged histories.
    std::uint64_t history_generation() const {
        return history_generation_->load(std::memory_order_acquire);
    }

    // One snapshot per rate source, under FetchedRatesKey(source_name): separate
    // blobs so each refreshes (and corrupts) independently.
    std::optional<FetchedRates> GetFetchedRates(const std::string& source_name) const;
    // Throws std::runtime_error on I/O failure.
    void SetFetchedRates(const std::string& source_name, const FetchedRates& rates);
    // Deletes every snapshot whose source is not in `configured` -- a source
    // removed or renamed in rate_sources -- and returns their names, sorted.
    std::vector<std::string> PruneFetchedRates(const std::vector<std::string>& configured);

private:
    plugins::PluginStorage* storage_;  // borrowed; may be null
    std::shared_ptr<std::atomic<std::uint64_t>> history_generation_;  // shared per storage_
};

}  // namespace minimal::cost_tracker
