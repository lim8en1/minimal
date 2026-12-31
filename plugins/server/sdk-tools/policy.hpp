#pragma once

// sdk-tools policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>

namespace minimal::sdk_tools {

// --- plugins.d/sdk-tools.json defaults ------------------------------------------------

// One tool call, from the moment it is pushed to the client (routing and the
// bind wait come before it): the tool is the SDK user's own code and may do
// real work (a build, a query, a human-in-the-loop step), so the bound is
// generous; a hung client still frees the turn eventually.
inline constexpr std::chrono::milliseconds kDefaultCallTimeout = std::chrono::minutes(10);
// How long a call from a session no client has bound waits for a bind when
// several clients serve its toolset: covers the gap between a subagent
// child's first tool call and its parent client's bind of it.
inline constexpr std::chrono::milliseconds kDefaultBindWait = std::chrono::seconds(2);

// --- connection internals -------------------------------------------------------------

// The watcher's cadence: how fast a vanished client is noticed (its pending
// calls fail and its toolsets unpublish). Well under any human-visible delay.
inline constexpr std::chrono::milliseconds kWatchInterval = std::chrono::milliseconds(250);
// A heartbeat push: what makes a dead subscription surface as a failed Push
// even on a transport that would otherwise only notice on the next call.
inline constexpr std::chrono::milliseconds kHeartbeatInterval = std::chrono::seconds(15);
// A waiting tool call re-checks for cancellation and disconnect at least this
// often, even if no wake-up arrives.
inline constexpr std::chrono::milliseconds kWaitSlice = std::chrono::milliseconds(500);
// Sessions looked at when routing a subagent's call to the client that bound
// it or an ancestor -- the calling session, then up to 15 parent links: far
// past any real nesting; stops a cycle.
inline constexpr std::size_t kMaxParentDepth = 16;
// 32-bit words of randomness in a client token. The token only keeps
// connections apart (anything that reaches the socket is the local user), so
// 128 bits is ample against accidental collision.
inline constexpr std::size_t kTokenWords = 4;
// One tool name as providers accept it (OpenAI and Anthropic both cap
// function names at 64 characters).
inline constexpr std::size_t kMaxToolNameBytes = 64;  // NOLINT(readability-magic-numbers): provider limit

}  // namespace minimal::sdk_tools
