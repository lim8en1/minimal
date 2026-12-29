#pragma once

// Client policy: units of work -- the member index and the session slots a
// tab keeps attached (unit_index.hpp, state.hpp). Every value here is a
// judgment call, not a fact or a derivation, and states why it is what it is.
// See ARCHITECTURE.md "Policy constants".

#include <chrono>
#include <cstddef>

namespace minimal::client {

// Members the client remembers across every open unit. The live set is
// bounded by the server's run limits (a handful per run, a runner's
// parallelism per group); this is far past that, so only ended members of a
// long session are ever evicted -- their history is the server's to page.
inline constexpr std::size_t kUnitIndexCapacity = 512;

// Members one listing of a unit or a group pages into the index when its tab
// opens (the most recently active; the index takes them oldest first): its
// ended members are members too, and a tab opened from the store knows of no
// launch. Half the index, so one long unit's history never fills it -- the
// rest holds the other open units', and the index evicts ended members
// before live ones. What is older the tree pages from the store.
inline constexpr std::size_t kUnitListingMaxMembers = kUnitIndexCapacity / 2;

// How long a member's stream stays attached after nothing needs it any more
// (not shown, not waiting, not a unit's root). Long enough that stepping
// through a unit and back does not re-attach (and re-fetch) every member;
// short enough that a 30-member unit does not keep 30 streams.
inline constexpr std::chrono::seconds kSlotDetachGrace{30};

}  // namespace minimal::client
