#pragma once

// A reader that sums the store and the in-flight table must see each turn on
// one side of the observer's commit (store append, then ClearTurn), never on
// both or neither -- so the table is read under InFlightUsage::LockCommits.
// The store need not be: reading a long history there would hold every
// commit back for the decode. ReadThenLockCommits reads the stored side
// first, unlocked, then takes the lock; the reading is current when no
// history was written meanwhile (the store's generation says), and then the
// caller reads the table under the lock it is handed. When writes keep
// landing, the last attempt is the caller's to redo under the lock.

#include <cstdint>
#include <mutex>

#include "cost_store.hpp"
#include "in_flight.hpp"
#include "policy.hpp"

namespace minimal::cost_tracker {

struct CommitView {
    std::unique_lock<std::mutex> lock;  // InFlightUsage::LockCommits, held
    // False when every attempt raced a write: the stored reading is stale,
    // and the caller reads it again under `lock`.
    bool stored_current = false;
};

// `read_stored` reads the store (may throw: the throw propagates, no lock
// held). Called up to kStoredReadAttempts times.
template <typename ReadStored>
CommitView ReadThenLockCommits(const CostStore& store, const InFlightUsage& in_flight,
                               ReadStored&& read_stored) {
    for (int attempt = 0; attempt < kStoredReadAttempts; ++attempt) {
        const std::uint64_t generation = store.history_generation();
        read_stored();
        auto lock = in_flight.LockCommits();
        if (store.history_generation() == generation) return CommitView{std::move(lock), true};
    }
    return CommitView{in_flight.LockCommits(), false};
}

}  // namespace minimal::cost_tracker
