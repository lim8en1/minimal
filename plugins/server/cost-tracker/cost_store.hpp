#pragma once

// The plugin's persistent cost history, over PluginStorage -- the shared
// namespaced KV store, never a private file format ("a plugin must call
// these, never reimplement" is the same rule that put path_confinement on the
// ABI surface).
//
// SHAPE. A session's history is a HEAD value plus sealed CHUNKS, every value
// bounded (kHistoryChunkBytes, policy.hpp) far under PluginStorage's per-value
// cap. One value per session overran that cap at a few thousand turns: every
// append threw from then on, and the history froze with its budget
// undercounted.
//   head  "sessions/<session_id>": {"parent_session_id": "...",
//          "project_root": "...", "chunk_gen": G, "chunks": K, "turns": [...]}
//   chunk "turns/<session_id>/<G>/<k>" for k in [0, K): a JSON array of turns
// The session's turns are chunk 0..K-1, then the head's "turns" (the tail),
// in order. A turn is {"model", "at", "in", "out", "cr", "cw", "reported",
// "partial", "fs", "ls", "pv"}; "pv" is the provider the turn's requests
// went to ("name", "host", "port", "listed"), for pricing by who served it.
// "partial" marks a lower-bound count (UsageRecord::usage_partial); records
// written before it existed decode it false -- such turns were recorded
// whole-or-unpriced, so a partial turn from then stays unpriced.
// "fs"/"ls" are the turn's transcript seq bounds; records written before they
// existed lack them and decode with the -1 sentinel (never re-cut on rewind).
// "project_root" is the session's project directory, pinned by the first
// write like the parent; heads older than it decode with it empty.
//
// WHY THIS SHAPE. An append rewrites only the head: one bounded read and one
// bounded write per turn, however long the session. When the tail outgrows
// the bound, the append seals it into chunks first. Every reader wants a
// whole session (totals, /cost, the spend fold), so a period layout would buy
// nothing a reader uses, and a session's own turns can outgrow any period.
// A head from before chunks -- one value holding every turn -- is this shape
// with no chunks; its next append seals it.
//
// COMMIT POINT. The head is the only value a reader starts from, and it is
// written last: a seal writes its chunks, then the head that counts them; a
// Save writes the whole history under the next chunk_gen, then the head,
// then deletes the old generation. A write that fails part way leaves the
// head as it was (a chunk past its count is never read, and the next seal
// overwrites it).
//
// THREADING. Writes (the observer thread) and reads (handler threads, the
// budget gate, the push hub) take one reader/writer lock per storage, shared
// by every CostStore over it: a read sees a whole history, never a head
// whose chunks a Save is replacing. The lock admits in arrival order
// (fair_shared_mutex.hpp): a caller waits only for those that came before
// it, so a stream of reads cannot hold the appends off, nor a run of
// writes the reads.
//
// LIFETIME. Histories survive session termination and are deliberately NOT
// purged on OnSessionEnded (a resumed session keeps its history), nor on
// OnSessionDeleted: a history is the spend record, which -- like a run record
// outliving its transcript -- outlives the session (project totals and group
// budgets count it). Growth is a head per session that ever ran a turn, plus
// a chunk per kHistoryChunkBytes of its turns.
//
// DEGRADE, NOT CRASH. storage may be null (a host without the seam): every
// method still compiles, AppendTurn becomes a no-op, Load reports empty, and
// available() lets callers answer with a clear message instead of fake data.
//
// CORRUPTION. A head or chunk that fails to decode, or a chunk the head
// counts that is missing, throws -- the checklist convention.
// Silent loss of a cost history is worse than an error the command surfaces;
// the observer catches, logs, and moves on, so a corrupt session never wedges
// a turn.

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "cost_model.hpp"
#include "fair_shared_mutex.hpp"
#include "minimal/plugins/plugin_storage.hpp"

namespace minimal::cost_tracker {

// The session a session's cost rolls up into: a child session's launcher --
// the edge of the unit it runs in. A session that tops its own unit (a
// `minimal run` its launcher's process started included) rolls up into
// nothing. Stored as the head's parent_session_id, the key every head --
// older ones included -- carries.
inline std::string RollupParentOf(const std::string& launched_by_session_id, int depth) {
    return depth > 0 ? launched_by_session_id : std::string();
}

struct SessionHistory {
    std::string parent_session_id;
    std::string project_root;  // "" when the head predates it
    std::vector<TurnRecord> turns;
};

class CostStore {
public:
    // Borrowed; may be null. Process lifetime either way (never dlclosed).
    explicit CostStore(plugins::PluginStorage* storage);

    bool available() const { return storage_ != nullptr; }

    // Throws std::runtime_error on I/O failure or a corrupt stored head (its
    // turns included); the sealed chunks are not read, and a corrupt one
    // surfaces on Load.
    void AppendTurn(const std::string& session_id, const std::string& parent_session_id,
                    const std::string& project_root, const TurnRecord& turn);
    // Several records in one write, all or none: one turn's records, one per
    // model that served it (CostSessionObserver). Throws like AppendTurn.
    void AppendTurns(const std::string& session_id, const std::string& parent_session_id,
                     const std::string& project_root, std::span<const TurnRecord> turns);

    // Empty turns (and empty parent and project) when the session has none
    // recorded.
    SessionHistory Load(const std::string& session_id) const;

    // The session's parent and project, turns left empty: the head alone,
    // for a reader that needs no turns (the session index's build).
    SessionHistory LoadFields(const std::string& session_id) const;

    // Overwrites the session's history wholesale -- the OnSessionRewound
    // rollback path. Throws like AppendTurn, a stored head that cannot be read
    // included. Past its commit it also deletes every chunk of the session
    // its new head does not count -- the replaced generation's, and any a
    // failed write left behind.
    void Save(const std::string& session_id, const SessionHistory& history);

    // Every session id with a stored history, sorted -- one a rewind emptied
    // included (its head keeps the pinned parent and project).
    std::vector<std::string> SessionIds() const;

    // Bumped by every history write (AppendTurn, Save) through ANY
    // CostStore over the same storage: the counter belongs to the storage,
    // not to this instance. plugins.db is locked to one server process, so
    // an unchanged generation means unchanged histories.
    std::uint64_t history_generation() const {
        return shared_->generation.load(std::memory_order_acquire);
    }

    // The history_generation() at `session_id`'s last write through any
    // CostStore over the same storage; 0 when it was not written since the
    // process started. A reader that remembers a session's fold keys it on
    // this: read it BEFORE the Load, and a write racing the load leaves the
    // memory under an older stamp, which the next read finds moved.
    std::uint64_t session_generation(const std::string& session_id) const;

    // One snapshot per rate source, under FetchedRatesKey(source_name): separate
    // blobs so each refreshes (and corrupts) independently.
    std::optional<FetchedRates> GetFetchedRates(const std::string& source_name) const;
    // Throws std::runtime_error on I/O failure.
    void SetFetchedRates(const std::string& source_name, const FetchedRates& rates);
    // Deletes every snapshot whose source is not in `configured` -- a source
    // removed or renamed in rate_sources -- and returns their names, sorted.
    std::vector<std::string> PruneFetchedRates(const std::vector<std::string>& configured);

    // What every CostStore over one storage shares (cost_store.hpp
    // "THREADING"); public only so the .cpp's per-storage registry can
    // name it.
    struct Shared {
        std::atomic<std::uint64_t> generation{0};
        FairSharedMutex mu;  // histories: shared to read, exclusive to write
        // session_generation(): one entry per session written by this
        // process -- the sessions it ran turns for, as the index holds.
        std::mutex stamps_mu;
        std::unordered_map<std::string, std::uint64_t> stamps;
    };

private:
    plugins::PluginStorage* storage_;  // borrowed; may be null
    std::shared_ptr<Shared> shared_;   // one per storage_
};

}  // namespace minimal::cost_tracker
