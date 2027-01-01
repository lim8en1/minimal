#pragma once

// mcp policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "minimal/common/units.hpp"
#include "minimal/sidecar/policy.hpp"

namespace minimal::mcp {

// --- plugins.json mcp.config defaults -------------------------------------------------

// Connect (spawn + initialize, or the http handshake): a local server is up in
// a second or two; a slow npx cold start fits; a dead one is reported.
inline constexpr std::chrono::milliseconds kDefaultConnectTimeout = std::chrono::seconds(10);
// One request: tool calls can do real work (a search, a build query).
inline constexpr std::chrono::milliseconds kDefaultRequestTimeout = std::chrono::minutes(1);
// tools/list pages followed (http): far past any real catalog; stops a server
// that paginates forever.
inline constexpr std::int64_t kDefaultMaxListPages = 100;
// The most max_list_pages accepts: the cap exists to stop a server that
// paginates forever, and a value past this would disable it in effect (every
// page waits up to the request timeout).
inline constexpr std::int64_t kMaxListPagesCeiling = 10000;
// Floor between restart attempts for a failed server: a crash loop is not
// respawned in a tight loop.
inline constexpr std::chrono::milliseconds kDefaultRestartCooldown = std::chrono::seconds(30);

// --- tool names ------------------------------------------------------------------------

// Longest `mcp__<server>__<tool>` sent as a request tool name. A provider
// constraint, the strictest one we send to: OpenAI function names stop at 64
// (Anthropic accepts 128). Over it, the provider rejects the whole request,
// not the one tool. Applied here to MCP names only: they come from a remote
// server nobody here wrote. Plugin tool names and plugins.json aliases are
// not checked against it.
inline constexpr std::size_t kMaxToolNameBytes = 64;

// --- connection internals -------------------------------------------------------------

// A server verified alive is not re-pinged within this: a dedup for
// near-simultaneous session checks, not a liveness cache -- a server that died
// seconds ago must still be caught by the next check.
inline constexpr std::chrono::milliseconds kVerifiedTtl = std::chrono::seconds(2);
// One stdio line (a JSON-RPC message): far past any conforming message;
// an unterminated stream is a misbehaving child and the connection drops.
inline constexpr std::size_t kMaxStdioLineBytes = 16 * common::kMiB;
// One plain-JSON HTTP response: the same message as a stdio line, so the same
// bound. The SSE-capable streaming POST buffers nothing itself, so the HTTP
// transport's own body cap does not reach it. An SSE answer is bounded per
// event by net's kMaxSsePendingBytes (1 MiB) instead (README.md says so).
inline constexpr std::size_t kMaxHttpResponseBytes = kMaxStdioLineBytes;
// A server's whole tools/list, every page's response together: the listing
// is held for the server process's life, and a real catalog is a small
// fraction of one message's bound -- past it, a server is paging out memory,
// not tools.
inline constexpr std::size_t kMaxToolListingBytes = kMaxStdioLineBytes;
// Text content of one tool result before the agent's own result cap applies:
// keeps a hostile response from forcing a huge transient copy.
inline constexpr std::size_t kMaxToolResultText = common::kMiB;
// Shutdown: how long a worker gets to leave a call in flight before it is
// detached, and how long a stdio child gets to exit before SIGKILL.
inline constexpr std::chrono::milliseconds kWorkerJoinGrace{250};
inline constexpr std::chrono::milliseconds kChildTerminateGrace = std::chrono::seconds(5);
// How long the plugin's shutdown waits for the threads a teardown detached
// (McpConnection::WaitForThreads): a wedged worker, and the stdio child's
// escalation. Each one is ending by then: the child had SIGTERM, and is
// SIGKILLed past the grace and reaped (kPostKillReapCeiling), which ends a
// stdio call; an http call's transfer is aborted, noticed at libcurl's next
// progress check (about once a second while idle) -- plus a second for that
// and the call's unwinding. Past it a thread is stuck (a D-state child); the
// exit goes on without it.
inline constexpr std::chrono::milliseconds kTeardownWindDownCeiling =
    kChildTerminateGrace + sidecar::kPostKillReapCeiling + std::chrono::seconds(1);
// The dead-connection reaper's backstop wakeup (a notify normally wakes it).
inline constexpr std::chrono::milliseconds kReaperBackstop{500};
// How often a write the server's pipe is not taking checks whether the
// connection closed meanwhile: teardown is noticed this soon.
inline constexpr std::chrono::milliseconds kWritePollSlice{100};

}  // namespace minimal::mcp
