#pragma once

// Client policy: RPC deadlines and send queues. Every value here is a judgment
// call, not a fact or a derivation, and states why it is what it is. See
// ARCHITECTURE.md "Policy constants". The client's policy is one file per
// topic, so a new constant recompiles only the code that reads its topic.

#include <chrono>
#include <cstddef>

namespace minimal::client {

// --- deadlines ----------------------------------------------------------------

// Unary RPC deadlines. Every call is bounded: a wedged (or still-spawning)
// server surfaces as DEADLINE_EXCEEDED, never a hang of the asking thread.
// Listings, lookups, small updates, one scrollback page:
inline constexpr std::chrono::seconds kUnaryDeadline{2};
// A fork copies a whole transcript and a delete cascades through children,
// launched runs or a group: store work that grows with what it touches. Past
// its deadline the client reports a failure the server may already have
// committed (a retry then forks twice), so the bound is a wedge's, not a
// listing's.
inline constexpr std::chrono::seconds kStoreMutationDeadline{15};
// Session creation and plugin calls touch the database or plugin code:
inline constexpr std::chrono::seconds kCreateDeadline{5};
inline constexpr std::chrono::seconds kPluginCallDeadline{5};
// `minimal plugin call` from a shell: a plugin method may do real work (fetch
// over the network, scan a store), and the operator can always Ctrl+C.
inline constexpr std::chrono::minutes kPluginCliCallDeadline{5};
// A server's confirmation of a client's presence, its first answer on a fresh
// connection: as long as the connect itself may take.
inline constexpr std::chrono::seconds kPresenceConfirmDeadline{5};
// A model-list refresh waits on every discover entry's catalog fetch.
inline constexpr std::chrono::seconds kListModelsRefreshDeadline{15};
// @-mention suggestions answer while the user types.
inline constexpr std::chrono::milliseconds kSuggestPathsDeadline{250};
// Detach waits this long for its writer to flush before cancelling, and as
// long again for its reader to finish: any healthy round trip, far short of
// hanging quit. Each wait is bounded on its own, so a wedged server costs up
// to twice this, plus kTerminateRetryDeadline for a TERMINATE said again.
inline constexpr std::chrono::seconds kDetachJoinTimeout{2};
// A TERMINATE whose stream did not finish cleanly is resent on a fresh call
// bounded by this: as long as any healthy round trip, and it runs on the
// closing path after Detach's own bound already elapsed.
inline constexpr std::chrono::seconds kTerminateRetryDeadline{2};
// Outbound events queued on one stream: a whole turn's control traffic
// several times over; past it the stream is stalled and Send() refuses.
inline constexpr std::size_t kStreamSendQueueCap = 256;

// Room for one cross-process request id ("<prefix>-<pid>-<16 hex>-<counter>"):
// a short prefix and three integers, with slack.
inline constexpr std::size_t kRequestIdBufferBytes = 96;
// RPCs queued for a background RPC worker; past it the oldest droppable job
// goes (rpc_queue.hpp).
inline constexpr std::size_t kRpcQueueCapacity = 64;
// The stream closer's queue: a group's worth of Detach/Close jobs, which must
// never be refused.
inline constexpr std::size_t kStreamCloserQueueCapacity = 1024;

}  // namespace minimal::client
