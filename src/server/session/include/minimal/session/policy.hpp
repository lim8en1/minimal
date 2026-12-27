#pragma once

// session policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

namespace minimal::session {

// Ceiling on one page of messages, for every pager (the scrollback RPCs and
// HistoryWindow alike). Load-bearing: the store binds `limit + 1` to probe for
// more, and an unbounded page pulls a whole transcript in one response -- the
// O(n) blowup keyset paging exists to prevent. Generous against any sane pager.
inline constexpr int kMaxHistoryPageSize = 1000;

// Rows handled per lock hold when deleting or loading a whole transcript.
// Releasing the lock between chunks lets other sessions' appends interleave
// with a long delete or resume; a few hundred rows keep each hold short.
inline constexpr int kRowsPerLockedChunk = 500;

// How long a connection to the session database waits on another's lock
// before failing: the server's own connection against --check's read-only
// probe, and the probe against the server. Both hold locks briefly, so a few
// seconds turn a collision into a wait instead of an error.
inline constexpr int kBusyTimeoutMs = 5000;

// Rows a data migration reads into memory at once before rewriting them.
// Message rows can each be hundreds of KB (a tool result), so a whole table
// at once is unbounded; a few hundred keeps a chunk small and the per-chunk
// query overhead negligible. Every chunk is in the one migration transaction.
inline constexpr int kMigrationRowsPerChunk = 256;

// Appends between passive WAL checkpoints (and between retries of a failed
// one): keeps the WAL from growing without bound while a busy session
// writes, without checkpointing on every append.
inline constexpr int kCheckpointAppends = 200;

// The largest structured turn result a run record keeps (last_result_json).
// The record outlives the transcript a purge removes, so it must stay small:
// a node's submit_result is a few KB; anything past this is cut, not stored.
inline constexpr int kRunRecordResultCapBytes = 16 * 1024;

// The longest group public name. Names are typed on command lines and shown
// in one picker row beside a count and an output path; a slug past this is a
// sentence, not a name.
inline constexpr int kGroupNameMaxChars = 64;

// How many trailing ULID characters disambiguate a colliding group name
// (`review-main` -> `review-main-7k2q`): the ULID's random tail, so two
// collisions in one project are vanishingly unlikely to collide again.
inline constexpr int kGroupNameSuffixChars = 4;

}  // namespace minimal::session
