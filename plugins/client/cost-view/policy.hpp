#pragma once

// cost-view policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>

namespace minimal::client::cost_view {

// Below a cent the cost shows four decimals: "$0.0042" rather than a "$0.00"
// that reads as free.
inline constexpr double kSubCentUsd = 0.01;
// A ">= $X" floor is cut down to the shown digit, not rounded; this many
// ULPs of the scaled figure are forgiven first as the multiply's binary
// noise, so 0.29 (0.28999...) still reads "$0.29" -- and $1.999999995,
// really below $2, still reads "$1.99".
inline constexpr double kCostFloorSlackUlps = 4.0;

// The cost segment's place in the status bar's give-way order: above the
// plugin default -- spend is decision-relevant -- below live core state.
inline constexpr int kStatusSegmentPriority = 40;

// Where the segments sit: on the left, right after session-status's
// {tokens} (left 20) -- spend reads with the context it bought -- the cost
// first, the token breakdown after it.
inline constexpr int kCostOrder = 30;
inline constexpr int kTokenDetailOrder = 40;

// How often the open spend panel asks for its report again. Spend moves by
// the turn (seconds to minutes apart) -- often enough to follow a running
// session. The server rebuilds the report (a read of every stored session)
// only when a turn lands, the rates change or the local hour turns, so an
// idle panel's polls are cheap.
inline constexpr std::chrono::milliseconds kSpendRefreshInterval = std::chrono::seconds(10);

// The spend panel's bars at their longest (the window's largest bucket):
// wide enough to tell buckets apart, narrow enough to leave the label and
// cost on one line of a side panel.
inline constexpr int kSpendBarWidth = 20;

// A page key scrolls the bucket list this many rows: about the panel's
// height, less a row to keep the reader's place.
inline constexpr int kSpendPageRows = 6;

}  // namespace minimal::client::cost_view
