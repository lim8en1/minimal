#pragma once

// cost-tracker policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>

namespace minimal::cost_tracker {

// Rate tables (LiteLLM, OpenRouter) are fetched with this budget (a few MB
// over the internet) and refreshed when older than this many days: prices
// change by the month, not the hour.
inline constexpr std::chrono::milliseconds kDefaultRatesFetchTimeout = std::chrono::seconds(30);
inline constexpr int kDefaultRatesRefreshDays = 7;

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
// union of the ids' subtrees, each read once a call, and the call holds
// turn commits back while it reads -- a few hundred rows, not a store.
inline constexpr std::size_t kMaxTotalsManySessions = 1000;

}  // namespace minimal::cost_tracker
