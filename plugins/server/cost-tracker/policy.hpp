#pragma once

// cost-tracker policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::cost_tracker {

// Rate tables (LiteLLM, OpenRouter) are fetched with this budget (a few MB
// over the internet) and refreshed when older than this many days: prices
// change by the month, not the hour.
inline constexpr std::chrono::milliseconds kDefaultRatesFetchTimeout = std::chrono::seconds(30);
inline constexpr int kDefaultRatesRefreshDays = 7;

// A stored history's values (cost_store.hpp "SHAPE") stay about this size:
// the head's tail of turns is sealed into a chunk once it would pass it.
// Every turn rewrites the head under the commit lock a budget check waits
// on, so it is small -- a few hundred turns -- while a long session still
// reads in a handful of values. Far under PluginStorage's per-value cap,
// which a single turn could only reach with absurd model or provider names.
inline constexpr std::size_t kHistoryChunkBytes = 64 * common::kKiB;

// Totals pushes coalesce over this window: a turn's usage events arrive in a
// burst, and the status segment needs one update for it.
inline constexpr std::chrono::milliseconds kPushDebounce{200};

// `spend` / `/cost by` windows when the caller names no count: a day of
// hours, a month of days, a quarter of weeks, a year of months -- each the
// span the next-coarser period summarizes in one row.
inline constexpr int kDefaultSpendHours = 24;
inline constexpr int kDefaultSpendDays = 30;
inline constexpr int kDefaultSpendWeeks = 12;
inline constexpr int kDefaultSpendMonths = 12;
// The most buckets one report holds: a year of days. Past it a table stops
// being read, and the report would still have to scan the whole store.
inline constexpr int kMaxSpendBuckets = 366;
// A project report built while the session database could not place older
// histories is answered from the cache this long before the listing is
// tried again: the panel polls every few seconds, and each retry rebuilds
// the whole report.
inline constexpr std::chrono::seconds kIncompleteReportRetry{30};

// One `totals_many` call's session ids: a list view's page of rows (the
// member tree's live runs whole plus a stored page) stays well under it.
// It bounds the answer and the subtree walks; the histories read are the
// union of the ids' subtrees, each read once a call (and only when written
// since the last call: kMaxRememberedFolds) -- a few hundred rows, not a
// store.
inline constexpr std::size_t kMaxTotalsManySessions = 1000;

// How often a reader of the store and the in-flight table reads the store
// outside the commit lock before it reads it under the lock instead
// (commit_read.hpp): a write landing in between is once a turn, so a second
// try almost always holds; a third would only wait out a busy server.
inline constexpr int kStoredReadAttempts = 2;

// Folded stored totals remembered per session (the totals pushes, the budget
// gate): the live sessions of a busy server, and a page of rows, fit well
// under it. Past it one entry goes for each one added -- a cost of a
// re-read, never of a wrong figure.
inline constexpr std::size_t kMaxRememberedFolds = 4096;

}  // namespace minimal::cost_tracker
